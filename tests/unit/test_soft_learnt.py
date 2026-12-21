"""Learnt clauses and relaxed soft constraints.

A soft constraint's assumption is a root bound, and a learnt clause drops its
root literals. The relaxation loop (dvs_search.c) kept clauses learnt under a
soft constraint after relaxing it, so they went on as hard ones: satisfiable
softs were dropped, or the answer was a false UNSAT. Only with clause learning
on, which a handle uses. Now the clauses go when the active set changes.
"""
from __future__ import annotations

import pytest

from dv_solve.builder import SolveProblemBuilder
from dv_solve.ctx import SOLVE_OK, SolveCtx
from dv_solve.handle import RANDOMIZE_OK, SolveHandle
from dv_solve.problem import BIN_ADD, BIN_BAND, BIN_BXOR, BIN_GT, VAR_RAND, VAR_RANDC


def _builder(kind=VAR_RAND):
    b = SolveProblemBuilder()
    for v in range(3):
        b.add_var(v, 4, False, 0, 15)
    b.set_var_kind(0, kind)
    return b


def _k(b, v):
    return b.expr_const(v, False, 4)


def _false_soft(b):
    """v1 ^ v1 > (1 & v1): never true, but only search finds it out."""
    x = b.expr_var(1)
    b.add_soft_constraint(b.expr_binary(BIN_GT, b.expr_binary(BIN_BXOR, x, x),
                                        b.expr_binary(BIN_BAND, _k(b, 1), x)), 3)


def _two_softs(b):
    """v1 in {2,3,8} is preferred to v1 + 1 == 2."""
    x = b.expr_var(1)
    b.add_soft_constraint(b.expr_in_set(x, [_k(b, v) for v in (2, 3, 8)]), 1)
    b.add_soft_constraint(b.expr_in_set(b.expr_binary(BIN_ADD, x, _k(b, 1)), [_k(b, 2)]), 2)


@pytest.mark.parametrize("lcg", [False, True])
def test_context(lcg):
    """Solves and re-solves of one context, inside a checkpoint and out."""
    for add, good in ((_false_soft, range(16)), (_two_softs, (2, 3, 8))):
        for seed in range(1, 21):
            b = _builder()
            add(b)
            c = SolveCtx(b.finalize()[0], engine="cdcl", oracle=False)
            for k in range(3):
                assert c.solve(seed=seed + 100 * k, use_lcg=lcg) == SOLVE_OK, (seed, k)
                assert c.get_value(1) in good, (seed, k)
                c.reset()
                cp = c.checkpoint()
                assert c.solve(seed=seed + 100 * k + 50, use_lcg=lcg) == SOLVE_OK, (seed, k)
                assert c.get_value(1) in good, (seed, k)
                c.restore(cp)
                c.reset()
            c.destroy()


@pytest.mark.parametrize("add,good", [(_false_soft, range(16)), (_two_softs, (2, 3, 8))])
def test_handle(add, good):
    b = _builder()
    add(b)
    h = SolveHandle(b.finalize_bytes(), vars=[(4, False)] * 3)
    for seed in range(1, 101):
        rc, v, _ = h.randomize(seed)
        assert rc == RANDOMIZE_OK and v[1] in good, (seed, rc, v)


def test_randc_goes_on_past_the_soft_values():
    """soft v0 in {6, 11}: those two first, then the rest of the cycle. The
    false UNSAT restarted the cycle, which repeated 6 and 11."""
    b = _builder(VAR_RANDC)
    b.add_soft_constraint(b.expr_in_set(b.expr_var(0), [_k(b, 6), _k(b, 11)]), 1)
    h = SolveHandle(b.finalize_bytes(), vars=[(4, False)] * 3)
    got = [h.randomize(s)[1][0] for s in range(1, 49)]
    for k in range(0, 48, 16):
        assert sorted(got[k:k + 16]) == list(range(16)) and set(got[k:k + 2]) == {6, 11}
