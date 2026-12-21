"""A problem the search gives up on is given up on quickly the next time
(_solver_solve in src/c/dvs_search.c).

DVS_SOLVE_TIMEOUT sends the caller to another engine. A randomize() loop
re-solves one problem, and a problem the search thrashes on paid the whole
default budget on every call. Once a default-budget solve has given up, later
solves of the same problem -- on the same context after reset(), or on a new
context compiled from the same problem -- stop after a small multiple of the
work any solve of it needed, so the caller escalates at once.
"""
from __future__ import annotations

import ctypes

from dv_solve.builder import SolveProblemBuilder
from dv_solve.problem import BIN_BXOR, BIN_EQ, BIN_MUL, BIN_SUB
from dv_solve.ctx import SolveCtx, SOLVE_TIMEOUT

LIMIT_S = 3.0     # the default budget, shortened for the test (converted to work)


def _mix():
    """(a * b) ^ (a - b) == 1234567890 over 16-bit fields (no solution): the
    search thrashes. (Nothing inverts a product through an xor with a
    difference. Earlier examples here now solve: `a * b == c * c + 12345` by
    the square and divisor rules; `a * (a ^ b) == K` and `a * (a | b) == K`
    since the xor and the or bound their results (_fire_bvbin_64,
    _fire_bounds_bxor_64, _fire_bounds_bor_64); `(a * b) ^ (a + b) == K`
    by the search's known bits (dvs_kb.c), which refute it at once.)"""
    b = SolveProblemBuilder()
    try:
        for i in range(2):
            b.add_var(i, 16, False, 0, 0xFFFF)
        v = b.expr_var
        e = lambda x: b.expr_extend(x, 16, 32, False)
        b.add_constraint(b.expr_binary(
            BIN_EQ,
            b.expr_binary(BIN_BXOR, b.expr_binary(BIN_MUL, e(v(0)), e(v(1))),
                          b.expr_binary(BIN_SUB, e(v(0)), e(v(1)))),
            b.expr_const(1234567890, width=32)))
        buf, _sz = b.finalize()
    finally:
        b.destroy()
    return buf


def _solve(ctx, seed, **opts):
    """The result, and whether the cut for a problem given up on before ended
    it. The reason, not the time taken: what a unit of work costs varies."""
    ctx.reset()
    rc = ctx.solve(seed=seed, fair_pick=True, **opts)
    fn = ctx._lib.dvs_solver_bail_reason_str
    fn.restype, fn.argtypes = ctypes.c_char_p, [ctypes.c_void_p]
    return rc, b"earlier solve" in fn(ctx._ctx)


def test_thrashing_problem_escalates_at_once(monkeypatch):
    monkeypatch.setenv("DV_CDCL_TIME_LIMIT", str(LIMIT_S))
    ctx = SolveCtx(_mix(), engine="cdcl")
    try:
        assert _solve(ctx, 1) == (SOLVE_TIMEOUT, False)     # the whole budget
        for seed in (2, 3, 4):
            assert _solve(ctx, seed) == (SOLVE_TIMEOUT, True), seed
    finally:
        ctx.destroy()
    # A context compiled afresh from the same problem remembers too.
    ctx = SolveCtx(_mix(), engine="cdcl")
    try:
        assert _solve(ctx, 5) == (SOLVE_TIMEOUT, True)
        # A solve with a budget of its own is not cut short.
        assert _solve(ctx, 6, time_limit_ms=int(LIMIT_S * 1000)) == (SOLVE_TIMEOUT, False)
    finally:
        ctx.destroy()
