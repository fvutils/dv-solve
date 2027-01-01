"""A solve with many learnt clauses stops within about its limit.

A limit is counted in work (dvs_ctx_work), not read from a clock. The learnt
clauses' watch lists and the trail index of each conflict analysis were not
counted, though their cost grows with the clauses kept: here each conflict
rules out one value of z, and a one-second limit took 4 to 14 s, a ten-second
one minutes (soundness regression r_7d680ff935).
"""
from __future__ import annotations

from dv_solve.builder import SolveProblemBuilder
from dv_solve.ctx import SOLVE_TIMEOUT, SolveCtx
from dv_solve.problem import BIN_BAND, BIN_LSHR, BIN_NEQ

from .solver_work import conflicts

LIMIT_MS = 1000
# Conflicts a solve reaches before it stops: at most 9348 when written. Each
# is charged for the clauses it reads, so fewer fit than at a conflict's flat
# charge: 39427 with the clause work not counted.
MAX_CONFLICTS = 20_000


def test_learnt_clause_work_counts_against_the_limit():
    """1 >> (z & z) != 0 has the one solution z == 0, found value by value."""
    b = SolveProblemBuilder()
    b.add_var(0, 32, False, 0, 0xFFFFFFFF)
    z = b.expr_var(0)
    b.add_constraint(b.expr_binary(
        BIN_NEQ,
        b.expr_binary(BIN_LSHR, b.expr_const(1, False, 32),
                      b.expr_binary(BIN_BAND, z, z)),
        b.expr_const(0, False, 32)))
    ctx = SolveCtx(b.finalize()[0], engine="cdcl", oracle=False)
    try:
        for seed in (1, 2):
            rc = ctx.solve(seed=seed, use_lcg=True, time_limit_ms=LIMIT_MS)
            # If the search learns to solve this, the test needs a new problem.
            assert rc == SOLVE_TIMEOUT, seed
            assert 0 < conflicts(ctx) < MAX_CONFLICTS, (seed, conflicts(ctx))
            ctx.reset()
    finally:
        ctx.destroy()
