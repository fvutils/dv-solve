"""An order compare of two split wide variables solves on every seed.

`a < b` over two split variables (64-bit limbs) is built from the top limb
down as `lt_i | (eq_i & acc)`, with `lt_i` (a_i < b_i) and `eq_i`
(a_i == b_i) as two separate reified guards. Bounds propagation cannot see
that both can't hold, so a search that set both shaved one value per round
off the two limbs until the trail cap aborted the solve as a timeout: a
128-bit `a > K && a < b` came back SOLVE_TIMEOUT on 12 seeds in 40, through
SolveCtx (the SMT-LIB2 front end hid it by moving to the bit-blaster when
its CDCL budget ran out). The compile now states the two exclusive.
"""

from __future__ import annotations

import pytest

from dv_solve.builder import SolveProblemBuilder
from dv_solve.ctx import SOLVE_OK, SOLVE_UNSAT, CompileUnsatError, SolveCtx
from dv_solve.problem import BIN_GT, BIN_GTE, BIN_LT, BIN_LTE

_NO_BOUND = (1 << 63) - 1   # hi == INT64_MAX: a wide variable with no declared range


def _problem(width, op, k_op, k):
    p = SolveProblemBuilder()
    p.add_var(0, width, False, 0, _NO_BOUND)
    p.add_var(1, width, False, 0, _NO_BOUND)
    p.add_constraint(p.expr_binary(k_op, p.expr_var(0), p.expr_const_wide(k, width)))
    p.add_constraint(p.expr_binary(op, p.expr_var(0), p.expr_var(1)))
    return p.finalize()[0]


@pytest.mark.parametrize("width", [100, 128, 200, 300])
@pytest.mark.parametrize("op", [BIN_LT, BIN_LTE, BIN_GT, BIN_GTE])
@pytest.mark.parametrize("k_op", [BIN_GT, BIN_LT])
def test_order_compare_solves_on_every_seed(width, op, k_op):
    k = 1 << (width - 2) if k_op == BIN_GT else (1 << (width - 1)) + 12345
    buf = _problem(width, op, k_op, k)
    for seed in range(10):
        ctx = SolveCtx(buf, engine="cdcl")
        try:
            assert ctx.solve(seed=seed) == SOLVE_OK, f"seed {seed}"
            assert ctx.validate_model() == 0, f"seed {seed}"
        finally:
            ctx.destroy()


@pytest.mark.parametrize("width", [128, 200])
def test_order_compare_unsat_is_found(width):
    # a > top - 2 and a < b leaves b only the top value: a < b < top + 1, and
    # b < a + 1 as well makes it unsatisfiable.
    top = (1 << width) - 1
    p = SolveProblemBuilder()
    p.add_var(0, width, False, 0, _NO_BOUND)
    p.add_var(1, width, False, 0, _NO_BOUND)
    p.add_constraint(p.expr_binary(BIN_GT, p.expr_var(0), p.expr_const_wide(top - 2, width)))
    p.add_constraint(p.expr_binary(BIN_LT, p.expr_var(0), p.expr_var(1)))
    p.add_constraint(p.expr_binary(BIN_LTE, p.expr_var(1), p.expr_var(0)))
    buf = p.finalize()[0]
    for seed in range(5):
        try:
            ctx = SolveCtx(buf, engine="cdcl")
        except CompileUnsatError:
            continue   # the compile's own bounds prove it: also an answer
        try:
            assert ctx.solve(seed=seed) == SOLVE_UNSAT, f"seed {seed}"
        finally:
            ctx.destroy()


@pytest.mark.parametrize("width", [65, 128, 200, 4096])
def test_values_read_back_whole(width):
    """SolveCtx.get_value_wide gives the whole value; get_value its low 64 bits."""
    k = (1 << (width - 1)) + 0x1234567890ABCDE
    p = SolveProblemBuilder()
    p.add_var(0, width, False, 0, _NO_BOUND)
    p.add_var(1, width, False, 0, _NO_BOUND)
    p.add_var(2, 32, False, 0, (1 << 32) - 1)
    p.add_constraint(p.expr_binary(BIN_GT, p.expr_var(0), p.expr_const_wide(k, width)))
    p.add_constraint(p.expr_binary(BIN_LT, p.expr_var(0), p.expr_var(1)))
    p.add_constraint(p.expr_binary(BIN_LT, p.expr_var(2), p.expr_const(78)))
    p.add_constraint(p.expr_binary(BIN_GT, p.expr_var(2), p.expr_const(76)))
    ctx = SolveCtx(p.finalize()[0])
    try:
        for seed in range(5):
            ctx.reset()
            assert ctx.solve(seed=seed) == SOLVE_OK
            a, b = ctx.get_value_wide(0, width), ctx.get_value_wide(1, width)
            assert k < a < b < 1 << width
            assert ctx.get_value(0) & (2**64 - 1) == a & (2**64 - 1)
            assert ctx.get_value_wide(2, 32) == ctx.get_value(2) == 77
    finally:
        ctx.destroy()


def test_signed_read_is_twos_complement():
    p = SolveProblemBuilder()
    p.add_var(0, 100, True, -(1 << 63), _NO_BOUND)
    p.add_constraint(p.expr_binary(BIN_LT, p.expr_var(0),
                                   p.expr_const_wide((1 << 100) - 5, 100, is_signed=True)))
    p.add_constraint(p.expr_binary(BIN_GT, p.expr_var(0),
                                   p.expr_const_wide((1 << 100) - 7, 100, is_signed=True)))
    ctx = SolveCtx(p.finalize()[0])
    try:
        assert ctx.solve(seed=1) == SOLVE_OK
        assert ctx.get_value_wide(0, 100, is_signed=True) == -6
        assert ctx.get_value_wide(0, 100) == (1 << 100) - 6
    finally:
        ctx.destroy()
