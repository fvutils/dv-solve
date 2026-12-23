"""A solve with many learnt clauses stops within about its limit.

A limit is counted in work (dvs_ctx_work), not read from a clock. The learnt
clauses' watch lists and the trail index of each conflict analysis were not
counted, though their cost grows with the clauses kept: here each conflict
rules out one value of z, and a one-second limit took 4 to 14 s, a ten-second
one minutes (soundness regression r_7d680ff935).
"""
from __future__ import annotations

import time

from dv_solve.builder import SolveProblemBuilder
from dv_solve.ctx import SOLVE_TIMEOUT, SolveCtx
from dv_solve.problem import BIN_BAND, BIN_LSHR, BIN_NEQ

LIMIT_MS = 1000
# CPU seconds for two solves: 0.4 when written, 17 with the work not counted.
# The limit is not a wall time, so this leaves room for a slow host or build.
BOUND_S = 5.0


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
        t0 = time.process_time()
        for seed in (1, 2):
            rc = ctx.solve(seed=seed, use_lcg=True, time_limit_ms=LIMIT_MS)
            # If the search learns to solve this, the test needs a new problem.
            assert rc == SOLVE_TIMEOUT, seed
            ctx.reset()
        assert time.process_time() - t0 < BOUND_S
    finally:
        ctx.destroy()
