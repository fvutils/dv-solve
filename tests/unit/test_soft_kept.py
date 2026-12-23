"""The soft constraints a solve remembers from the last one.

A solve that had to relax soft constraints records which it kept, and the next
one starts from them (dvs_search.c, _soft_kept_usable). The record is a
shortcut only: the softs kept must still be the ones the problem defines. In
order of preference (their priorities differ here), each soft that is
satisfiable together with the hard constraints and the softs kept before it. The
tests find that set by brute force and compare it on every call of random
sequences that change what the record rests on: pins, checkpoint scopes, added
constraints and softs, randc cycles, and work limits.
"""
from __future__ import annotations

import itertools
import random

import pytest

from dv_solve.builder import SolveProblemBuilder
from dv_solve.ctx import SOLVE_OK, SOLVE_TIMEOUT, SOLVE_UNSAT, SolveCtx
from dv_solve.handle import RANDOMIZE_OK, RANDOMIZE_UNSAT, SolveHandle
from dv_solve.problem import (BIN_ADD, BIN_BXOR, BIN_EQ, BIN_LT, BIN_LTE,
                              BIN_NEQ, BIN_OR, VAR_RANDC, VAR_STATE)

NV, W, TOP = 4, 8, 3          # variables 0..3, each 0..TOP
ALL = list(itertools.product(range(TOP + 1), repeat=NV))


def _rel(r, soft):
    """A random relation: (its expression in a builder, its truth). A soft is
    never a plain `!=`, which has a known false UNSAT of its own."""
    i, j, l = r.sample(range(NV), 3)
    k, q = r.randrange(TOP + 1), r.randrange(2 * TOP + 1)
    t = r.randrange(5 if soft else 7)
    def e(b):
        v, c = b.expr_var, lambda x: b.expr_const(x, False, W)
        bi = b.expr_binary
        return (lambda: bi(BIN_EQ, bi(BIN_ADD, v(i), v(j)), c(q)),
                lambda: bi(BIN_LTE, v(i), v(j)),
                lambda: bi(BIN_LT, v(i), v(j)),
                lambda: bi(BIN_EQ, v(i), c(k)),
                lambda: bi(BIN_EQ, bi(BIN_BXOR, v(i), v(j)), v(l)),
                lambda: bi(BIN_NEQ, v(i), v(j)),
                lambda: bi(BIN_OR, bi(BIN_EQ, v(i), c(k)), bi(BIN_LT, v(j), v(l))))[t]()
    f = (lambda m: m[i] + m[j] == q, lambda m: m[i] <= m[j], lambda m: m[i] < m[j],
         lambda m: m[i] == k, lambda m: m[i] ^ m[j] == m[l], lambda m: m[i] != m[j],
         lambda m: m[i] == k or m[j] < m[l])[t]
    return e, f


def _priority(r, softs):
    """One no other soft has: which of two equal ones goes is not specified."""
    return r.choice([p for p in range(1, 40) if p not in [q for q, _ in softs]])


def _best(models, softs):
    """The models a solve may return, or [] : `softs` are (priority, truth)."""
    for _, f in sorted(softs, key=lambda s: s[0]):
        models = [m for m in models if f(m)] or models
    return models


def _problem(r, n_hard, n_soft, kinds=()):
    b = SolveProblemBuilder()
    for v in range(NV):
        b.add_var(v, W, False, 0, TOP)
    for v, k in kinds:
        b.set_var_kind(v, k)
    hard, soft = [], []
    for _ in range(n_hard):
        e, f = _rel(r, False)
        if any(f(m) and all(h(m) for h in hard) for m in ALL):
            b.add_constraint(e(b))
            hard.append(f)
    for _ in range(n_soft):
        e, f = _rel(r, True)
        p = _priority(r, soft)
        b.add_soft_constraint(e(b), p)
        soft.append((p, f))
    return b, hard, soft


def _values(c):
    return tuple(c.get_value(v) for v in range(NV))


@pytest.mark.parametrize("lcg", [False, True])
@pytest.mark.parametrize("part", range(4))
def test_context(lcg, part):
    """One context through pins, resets, scopes, and additions in and out of
    a scope; at times with a work limit, which may only give up."""
    clashes = scoped = refused = 0
    for case in range(60):
        r = random.Random(1000 * part + case)
        b, hard, soft = _problem(r, r.randrange(1, 4), r.randrange(3, 8))
        c = SolveCtx(b.finalize()[0], engine="cdcl", oracle=False)
        keep = []                              # problems added stay alive

        def add(hard, soft):
            """With a new hard or soft constraint; None if it was refused."""
            a = SolveProblemBuilder()
            is_soft = r.random() < 0.4
            e, f = _rel(r, is_soft)
            if is_soft:
                p = _priority(r, soft)
                a.add_soft_constraint(e(a), p)
                soft = soft + [(p, f)]
            else:
                if not any(f(m) and all(h(m) for h in hard) for m in ALL):
                    return hard, soft          # keep the problem satisfiable
                a.add_constraint(e(a))
                hard = hard + [f]
            buf = a.finalize()[0]
            keep.append((a, buf))
            rc = c.add_constraint(buf)
            # An add propagates with every soft on, and calls a clash with one
            # unsat (-2). That is not this test's subject.
            assert rc in (0, -2), case
            return (hard, soft) if rc == 0 else None

        def solve(hard, soft, pins):
            nonlocal clashes
            models = [m for m in ALL if all(f(m) for f in hard)
                      and all(m[v] == x for v, x in pins)]
            good = _best(models, soft)
            seed = r.randrange(1, 1 << 30)
            if r.random() < 0.15:              # give up early, or be right
                rc = c.solve(seed=seed, use_lcg=lcg, max_conflicts=1, max_restarts=1)
                if rc == SOLVE_OK:
                    assert _values(c) in models, case
                else:
                    assert rc == SOLVE_TIMEOUT or not models, (case, rc)
                return
            rc = c.solve(seed=seed, use_lcg=lcg)
            assert rc == (SOLVE_OK if models else SOLVE_UNSAT), (case, pins)
            if models:
                assert _values(c) in good, (case, pins)
                clashes += not all(f(good[0]) for _, f in soft)

        for _ in range(25):
            pins = []
            if r.random() < 0.5:               # few pins, so that they recur
                pins = [(r.randrange(2), r.randrange(2))]
            what = r.random()
            if what < 0.35:                    # adds, then the pin, in a scope
                cp = c.checkpoint()
                new = (hard, soft)
                for _ in range(r.randrange(0, 3)):
                    new = new and add(*new)
                refused += new is None
                if new and (not pins or c.pin(*pins[0])):
                    for _ in range(r.randrange(1, 3)):
                        solve(*new, pins)
                        c.reset()
                    scoped += 1
                c.restore(cp)
            elif what < 0.42:
                new = add(hard, soft)
                if new is None:
                    refused += 1
                    break
                hard, soft = new
            if pins and not c.pin(*pins[0]):
                c.reset()
                continue
            solve(hard, soft, pins)
            c.reset()
        c.destroy()
    # The record is in use, in scopes too, and few adds were refused.
    assert clashes > 300 and scoped > 200, (clashes, scoped, refused)


@pytest.mark.parametrize("part", range(4))
def test_handle(part):
    """randomize() with a STATE value that changes and comes back, and a
    randc variable whose cycle, once over, allows its values again."""
    clashes = restarts = 0
    for case in range(60):
        r = random.Random(77000 + 1000 * part + case)
        kinds = [(0, VAR_STATE)] + ([(1, VAR_RANDC)] if case % 2 else [])
        b, hard, soft = _problem(r, r.randrange(0, 3), r.randrange(3, 8), kinds)
        h = SolveHandle(b.finalize_bytes(), vars=[(W, False)] * NV)
        seen, x = set(), 0
        for call in range(40):
            if r.random() < 0.25:
                x = r.randrange(2)
            models = [m for m in ALL if m[0] == x and all(f(m) for f in hard)]
            left = [m for m in models if m[1] not in seen]
            if case % 2 and models and not left:
                seen, left = set(), models     # the next cycle
                restarts += 1
            rc, v, _ = h.randomize(r.randrange(1, 1 << 30), {0: x})
            assert rc == (RANDOMIZE_OK if models else RANDOMIZE_UNSAT), (case, call)
            if not models:
                seen = set()
                continue
            good = _best(left, soft)
            assert tuple(v[i] for i in range(NV)) in good, (case, call)
            clashes += not all(f(good[0]) for _, f in soft)
            if case % 2:
                seen.add(v[1])
        h.close()
    assert clashes > 300 and restarts > 30


def test_limit_reached_is_no_answer():
    """A solve that relaxes softs under a small limit gives a solution or gives
    up. The last search of the relaxation could run out and still be called
    solved, with values that break the hard constraints."""
    solved = 0
    for case in range(400):
        r = random.Random(5000 + case)
        b, hard, soft = _problem(r, r.randrange(1, 4), r.randrange(3, 8))
        c = SolveCtx(b.finalize()[0], engine="cdcl", oracle=False)
        for seed in range(1, 21):
            rc = c.solve(seed=seed, use_lcg=False, max_conflicts=1, max_restarts=1)
            assert rc in (SOLVE_OK, SOLVE_TIMEOUT), (case, seed)
            if rc == SOLVE_OK:
                solved += 1
                assert all(f(_values(c)) for f in hard), (case, seed)
            c.reset()
        c.destroy()
    assert solved > 1000
