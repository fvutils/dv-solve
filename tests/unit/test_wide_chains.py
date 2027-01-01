"""Chains of selects and of if/else steps over wide variables.

The chain passes (`DVS_TC_OFF`, `DVS_FC_OFF` turn them off) see variables of
33 to 64 bits whose values agree in their low 32 bits or lie next to a word
boundary, and ends tied to a variable over 64 bits. Each problem is small
enough to know every answer: an end value is reachable or it is not, and each
model must be a walk."""
from __future__ import annotations

import random

import pytest

from dv_solve.builder import SolveProblemBuilder
from dv_solve.ctx import SOLVE_UNSAT, CompileUnsatError, SolveCtx
from dv_solve.problem import BIN_EQ, BIN_GTE, BIN_LTE, BIN_OR, UN_NOT

Q, STEPS = 5, 4
SWITCHES = ("DVS_FC_OFF", "DVS_TC_OFF")


@pytest.fixture(params=["passes on", "passes off"])
def passes(request, monkeypatch):
    for s in SWITCHES:
        if request.param == "passes off":
            monkeypatch.setenv(s, "1")
        else:
            monkeypatch.delenv(s, raising=False)


def _solve(b, lcg, n):
    """The values of the first n variables, or None when unsat."""
    buf, _ = b.finalize()
    try:
        ctx = SolveCtx(buf)
    except CompileUnsatError:
        return None
    rc = ctx.solve(seed=1, use_lcg=lcg)
    if rc == SOLVE_UNSAT:
        return None
    assert rc == 0
    assert ctx.validate_model() == 0
    return [ctx.get_value(i) for i in range(n)]


def _eq(b, x, y):
    return b.expr_binary(BIN_EQ, x, y)


def _tie(b, vid, end, w):
    """A 128-bit variable whose bits from 64 up hold the end of the chain."""
    b.add_var(vid, 128, False, 0, (1 << 63) - 1)
    b.add_constraint(_eq(b, b.expr_extract(b.expr_var(vid), 63 + w, 64), b.expr_var(end)))


@pytest.mark.parametrize("tied", [False, True])
@pytest.mark.parametrize("w", [33, 48, 63, 64])
def test_select_chain(w, tied, passes):
    # t[k+1] == next[t[k]]; the last step reads a table of wide values that
    # differ only above bit 31.
    nxt = [2, 0, 4, 1, 3]
    top = [(i << 32 if w > 34 else (i & 1) << 32 | i >> 1) | 1 << 20 for i in range(Q)]
    for start in range(Q):
        s = start
        for _ in range(STEPS):
            s = nxt[s]
        for want in range(Q):
            b = SolveProblemBuilder()
            full = (1 << w) - 1
            for i in range(STEPS + 2 + 2 * Q):
                b.add_var(i, w, False, 0, full)
            tab, tops = STEPS + 2, STEPS + 2 + Q
            for i in range(Q):
                b.add_constraint(_eq(b, b.expr_var(tab + i), b.expr_const(nxt[i], width=w)))
                b.add_constraint(_eq(b, b.expr_var(tops + i), b.expr_const(top[i], width=w)))
            for k in range(STEPS):
                b.add_constraint(b.expr_array_select(tab, Q, b.expr_var(k + 1), b.expr_var(k)))
            b.add_constraint(b.expr_array_select(tops, Q, b.expr_var(STEPS + 1), b.expr_var(STEPS)))
            b.add_constraint(_eq(b, b.expr_var(0), b.expr_const(start, width=w)))
            b.add_constraint(_eq(b, b.expr_var(STEPS + 1), b.expr_const(top[want], width=w)))
            if tied:
                _tie(b, STEPS + 2 + 2 * Q, STEPS + 1, w)
            got = _solve(b, want % 2 == 1, STEPS + 2)
            assert (got is not None) == (want == s), (start, want)
            if got:
                assert got[-1] == top[s]
                assert all(got[k + 1] == nxt[got[k]] for k in range(STEPS))


@pytest.mark.parametrize("tied", [False, True])
@pytest.mark.parametrize("w,base", [(33, 0), (33, (1 << 32) - 3), (48, (1 << 32) - 3),
                                    (48, (1 << 47) - 3), (63, (1 << 62) - 3),
                                    (64, (1 << 62) - 3)])
def test_implication_chain(w, base, tied, passes):
    # t[k] == base+a -> t[k+1] in base+graph[a], across a word or sign boundary.
    R = random.Random(w * 7 + base % 11)
    graph = [sorted(R.sample(range(Q), 1 if a % 2 else 2)) for a in range(Q)]
    reach = {0}
    for _ in range(STEPS):
        reach = {y for a in reach for y in graph[a]}
    for want in range(Q):
        b = SolveProblemBuilder()
        c = lambda x: b.expr_const(base + x, width=w)
        for i in range(STEPS + 1):
            b.add_var(i, w, False, 0, (1 << w) - 1)
            b.add_constraint(b.expr_binary(BIN_GTE, b.expr_var(i), c(0)))
            b.add_constraint(b.expr_binary(BIN_LTE, b.expr_var(i), c(Q - 1)))
        for k in range(STEPS):
            for a in range(Q):
                b.add_constraint(b.expr_binary(
                    BIN_OR, b.expr_unary(UN_NOT, _eq(b, b.expr_var(k), c(a))),
                    b.expr_in_set(b.expr_var(k + 1), [c(y) for y in graph[a]])))
        b.add_constraint(_eq(b, b.expr_var(0), c(0)))
        b.add_constraint(_eq(b, b.expr_var(STEPS), c(want)))
        if tied:
            _tie(b, STEPS + 1, STEPS, w)
        got = _solve(b, want % 2 == 1, STEPS + 1)
        assert (got is not None) == (want in reach), want
        if got:
            assert all(got[k + 1] - base in graph[got[k] - base] for k in range(STEPS))
