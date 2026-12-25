"""The repros of GitHub issues #2 to #7 (fvutils/dv-solve), and close variants.

Each runs on AUTO (what ``dvs_solver_new`` gives) and on CDCL (what
``dvs_solver_create`` gives, as the reports used). A test marked
xfail(strict) is a defect that is still open: the change that fixes it
removes its mark.
"""
import pytest

from dv_solve.builder import SolveProblemBuilder
from dv_solve.ctx import (
    CompileIncompleteError, CompileUnsatError, SolveCtx, SOLVE_OK, SOLVE_UNSAT)
from dv_solve.problem import (
    BIN_ADD, BIN_EQ, BIN_GT, BIN_GTE, BIN_LT, BIN_LTE, BIN_OR)

BIG = 0xB3A4000000000000      # bit 63 set

ISSUE3 = pytest.mark.xfail(
    strict=True, raises=AssertionError,
    reason="#3: a problem with no variables ignores its constraints")
ISSUE4 = pytest.mark.xfail(
    strict=True, raises=AssertionError,
    reason="#4: a cast to its operand's width is lost in a wider context")
ISSUE5 = pytest.mark.xfail(
    strict=True, raises=CompileIncompleteError,
    reason="#5: CDCL does not compile expr_sum with a constant result")

engines = pytest.mark.parametrize("engine", ["auto", "cdcl"])


def _u8s(n):
    b = SolveProblemBuilder()
    for i in range(n):
        b.add_var(i, 8, False, 0, 255)
    return b


def _verdict(b, engine):
    try:
        ctx = _ctx(b, engine)
    except CompileUnsatError:
        return None, SOLVE_UNSAT         # the compile proved it
    return ctx, ctx.solve(seed=1, fair_pick=True)


def _ctx(b, engine):
    buf, _ = b.finalize()
    return SolveCtx(buf, engine=engine)


# ---- #2: 64-bit unsigned, bit 63 set, against a narrower operand ----------

@engines
@pytest.mark.parametrize("shape,want", [
    ("gt", SOLVE_OK), ("or", SOLVE_OK), ("lt", SOLVE_UNSAT)])
def test_2_u64_against_a_narrower_operand(engine, shape, want):
    b = SolveProblemBuilder()
    b.add_var(0, 64, False, 0, -1)
    b.add_var(1, 8, False, 0, 255)
    be, c = b.expr_var(0), b.expr_var(1)
    b.add_constraint(b.expr_binary(BIN_EQ, be, b.expr_const_wide(BIG, 64)))
    b.add_constraint(b.expr_binary(BIN_EQ, c, b.expr_const(158)))
    b.add_constraint({
        "gt": lambda: b.expr_binary(BIN_GT, be, c),
        "lt": lambda: b.expr_binary(BIN_LT, be, c),
        "or": lambda: b.expr_binary(BIN_OR, b.expr_binary(BIN_LT, c, be),
                                    b.expr_binary(BIN_EQ, c, b.expr_const(0))),
    }[shape]())
    ctx, r = _verdict(b, engine)
    assert r == want
    if want == SOLVE_OK:
        assert ctx.get_value(0) & (2**64 - 1) == BIG
        assert ctx.get_value(1) == 158


# ---- #3: constraints of a problem with no variables -----------------------

@engines
@pytest.mark.parametrize("n_vars,lhs,rhs,want", [
    pytest.param(0, 156, -29, SOLVE_UNSAT, marks=ISSUE3),
    (0, -29, 156, SOLVE_OK),
    (1, 156, -29, SOLVE_UNSAT),          # the control: a variable declared
    (1, -29, 156, SOLVE_OK),
])
def test_3_constant_constraint(engine, n_vars, lhs, rhs, want):
    b = _u8s(n_vars)
    b.add_constraint(b.expr_binary(
        BIN_LTE, b.expr_const(lhs, True), b.expr_const(rhs, True)))
    assert _verdict(b, engine)[1] == want


# ---- #4: expr_cast to the operand's own width -----------------------------

@engines
@pytest.mark.parametrize("k,k_width,lo,want", [
    pytest.param(4, 0, 10, SOLVE_OK, marks=ISSUE4),     # as reported
    pytest.param(4, 32, 10, SOLVE_OK, marks=ISSUE4),
    pytest.param(260, 32, 0, SOLVE_UNSAT, marks=ISSUE4),  # a wrong model
    (4, 8, 10, SOLVE_OK),
    (200, 32, 10, SOLVE_OK),
])
def test_4_cast_of_a_sum(engine, k, k_width, lo, want):
    """8'(a + b) == k, a >= lo."""
    b = _u8s(2)
    total = b.expr_binary(BIN_ADD, b.expr_var(0), b.expr_var(1))
    b.add_constraint(b.expr_binary(
        BIN_EQ, b.expr_cast(total, 8), b.expr_const(k, width=k_width)))
    b.add_constraint(b.expr_binary(BIN_GTE, b.expr_var(0), b.expr_const(lo)))
    ctx, r = _verdict(b, engine)
    assert r == want
    if want == SOLVE_OK:
        x, y = ctx.get_value(0), ctx.get_value(1)
        assert (x + y) & 255 == k and x >= lo


# ---- #5: $countones and sum with a constant result ------------------------

@engines
@pytest.mark.parametrize("k,want", [(3, SOLVE_OK), (9, SOLVE_UNSAT)])
def test_5_countones_constant_result(engine, k, want):
    b = _u8s(1)
    b.add_constraint(b.expr_countones(b.expr_const(k), b.expr_var(0)))
    ctx, r = _verdict(b, engine)
    assert r == want
    if want == SOLVE_OK:
        assert bin(ctx.get_value(0)).count("1") == k


@pytest.mark.parametrize("k,want", [(300, SOLVE_OK), (600, SOLVE_UNSAT)])
@pytest.mark.parametrize("engine,extra", [
    ("auto", None),
    pytest.param("cdcl", None, marks=ISSUE5),
    pytest.param("auto", "soft", marks=ISSUE5),
    pytest.param("auto", "order", marks=ISSUE5),
])
def test_5_sum_constant_result(engine, extra, k, want):
    """A soft constraint or a solve order keeps an AUTO context on CDCL."""
    b = _u8s(2)
    b.add_constraint(b.expr_sum(b.expr_const(k), [b.expr_var(0), b.expr_var(1)]))
    if extra == "soft":
        b.add_soft_constraint(
            b.expr_binary(BIN_EQ, b.expr_var(0), b.expr_const(100)), 0)
    elif extra == "order":
        b.set_var_order(0, 1)
    ctx, r = _verdict(b, engine)
    assert r == want
    if want == SOLVE_OK:
        assert ctx.get_value(0) + ctx.get_value(1) == k
        if extra == "soft":
            assert ctx.get_value(0) == 100


# ---- #6: a pin against a soft constraint ----------------------------------

@engines
def test_6_pin_beats_a_soft(engine):
    b = _u8s(1)
    b.add_soft_constraint(b.expr_binary(BIN_EQ, b.expr_var(0), b.expr_const(5)), 0)
    ctx = _ctx(b, engine)
    assert ctx.pin(0, 7)
    assert ctx.solve(seed=1, fair_pick=True) == SOLVE_OK
    assert ctx.get_value(0) == 7


# ---- #7: dist on the result of $countones ---------------------------------

@engines
@pytest.mark.parametrize("size_first", [False, True])
def test_7_dist_with_countones(engine, size_first):
    n = 2000
    weights = {8: 1, 16: 1, 32: 2, 64: 4}
    b = SolveProblemBuilder()
    b.add_var(0, 8, False, 0, 255)       # size
    b.add_var(1, 64, False, 0, -1)       # byte_en
    b.add_dist(0, [dict(lo=v, hi=v, weight=w) for v, w in weights.items()])
    b.add_constraint(b.expr_in_set(b.expr_var(0), [b.expr_const(v) for v in weights]))
    b.add_constraint(b.expr_countones(b.expr_var(0), b.expr_var(1)))
    if size_first:
        b.set_var_order(0, 1)            # stage 1 is first, stage 0 last
    ctx = _ctx(b, engine)
    seen = dict.fromkeys(weights, 0)
    for seed in range(1, n + 1):
        ctx.reset()
        assert ctx.solve(seed=seed, fair_pick=True) == SOLVE_OK
        size = ctx.get_value(0)
        assert bin(ctx.get_value(1) & (2**64 - 1)).count("1") == size
        seen[size] += 1
    chi2 = sum((seen[v] - n * w / 8) ** 2 / (n * w / 8) for v, w in weights.items())
    assert chi2 < 16.27, seen            # 3 degrees of freedom, p = 0.001
