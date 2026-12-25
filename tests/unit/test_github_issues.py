"""The repros of GitHub issues #2 to #7 (fvutils/dv-solve), and close variants.

Each runs on AUTO (what ``dvs_solver_new`` gives) and on CDCL (what
``dvs_solver_create`` gives, as the reports used).
"""
import itertools

import pytest

from dv_solve.builder import SolveProblemBuilder
from dv_solve.ctx import (
    CompileIncompleteError, CompileUnsatError, SolveCtx, SOLVE_OK, SOLVE_UNSAT)
from dv_solve.handle import RANDOMIZE_OK, RANDOMIZE_UNSAT, SolveHandle
from dv_solve.problem import (
    BIN_ADD, BIN_DIV, BIN_EQ, BIN_GT, BIN_GTE, BIN_LSHIFT, BIN_LT, BIN_LTE,
    BIN_OR, BIN_RSHIFT, BIN_SDIV)

BIG = 0xB3A4000000000000      # bit 63 set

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
    (0, 156, -29, SOLVE_UNSAT),
    (0, -29, 156, SOLVE_OK),
    (1, 156, -29, SOLVE_UNSAT),          # the control: a variable declared
    (1, -29, 156, SOLVE_OK),
])
def test_3_constant_constraint(engine, n_vars, lhs, rhs, want):
    b = _u8s(n_vars)
    b.add_constraint(b.expr_binary(
        BIN_LTE, b.expr_const(lhs, True), b.expr_const(rhs, True)))
    assert _verdict(b, engine)[1] == want


def _constant(b, shape, true):
    """A Boolean expression with no variable, true or false."""
    c = b.expr_const
    if shape == "const":
        return c(int(true))
    if shape == "or":
        return b.expr_binary(BIN_OR, b.expr_binary(BIN_EQ, c(1), c(2)),
                             b.expr_binary(BIN_EQ, c(3), c(3 if true else 4)))
    if shape == "in_set":
        return b.expr_in_set(c(3 if true else 9), [c(1), c(3)])
    return b.expr_binary(BIN_EQ, b.expr_cast(c(260), 8), c(4 if true else 5))


@pytest.mark.parametrize("true", [True, False])
@pytest.mark.parametrize("shape", ["const", "or", "in_set", "cast"])
def test_3_no_variables_on_every_path(shape, true):
    """Compiled, soft, added later, and through a handle."""
    want = SOLVE_OK if true else SOLVE_UNSAT
    b = SolveProblemBuilder()
    b.add_constraint(_constant(b, shape, true))
    assert _verdict(b, "auto")[1] == want
    assert _verdict(b, "cdcl")[1] == want

    handle = SolveHandle(b.finalize_bytes(), [])
    assert handle.randomize(1)[0] == (RANDOMIZE_OK if true else RANDOMIZE_UNSAT)
    handle.close()

    ctx = _ctx(SolveProblemBuilder(), "cdcl")
    added = ctx.add_constraint(b.finalize()[0])
    assert added == 0 and ctx.solve(seed=1) == want if true else added == -2

    soft = SolveProblemBuilder()
    soft.add_soft_constraint(_constant(soft, shape, true), 0)
    assert _verdict(soft, "auto")[1] == SOLVE_OK


# ---- #4: expr_cast to the operand's own width -----------------------------

@engines
@pytest.mark.parametrize("k,k_width,lo,want", [
    (4, 0, 10, SOLVE_OK),     # as reported
    (4, 32, 10, SOLVE_OK),
    (260, 32, 0, SOLVE_UNSAT),  # a wrong model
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


@engines
@pytest.mark.parametrize("shape,want", [
    ("sdiv", SOLVE_UNSAT), ("shift", SOLVE_OK), ("shift_signed", SOLVE_OK)])
def test_4_a_narrow_operator_in_a_wider_context(engine, shape, want):
    """The same loss, without a cast: x is s8 -128, y is u3 4."""
    b = SolveProblemBuilder()
    b.add_var(0, 8, True, -128, -128)
    b.add_var(1, 3, False, 4, 4)
    x, y = b.expr_var(0), b.expr_var(1)
    if shape == "sdiv":             # -128 / -1 is -128 at 8 bits, never 128
        e = b.expr_binary(BIN_SDIV, x, b.expr_const(-1, True, 8))
        k = b.expr_const(128, width=32, is_signed=True)
    elif shape == "shift":          # the amount y + y is 0 at 3 bits
        e = b.expr_binary(BIN_RSHIFT, b.expr_const(5), b.expr_binary(BIN_ADD, y, y))
        k = b.expr_const(5)
    else:                           # the amount -128 / -64 is a signed 2
        e = b.expr_binary(BIN_LSHIFT, b.expr_const(1),
                          b.expr_binary(BIN_DIV, x, b.expr_const(-64, True)))
        k = b.expr_const(4)
    b.add_constraint(b.expr_binary(BIN_EQ, e, k))
    assert _verdict(b, engine)[1] == want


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
    ("cdcl", None),
    ("auto", "soft"),
    ("auto", "order"),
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


def _sum_problem(doms, k, terms):
    """sum(terms) == k; ``doms`` are (width, signed, lo, hi)."""
    b = SolveProblemBuilder()
    for i, d in enumerate(doms):
        b.add_var(i, *d)
    b.add_constraint(b.expr_sum(b.expr_const(k, k < 0),
                                [b.expr_var(t) for t in terms]))
    return b


U3, S3 = (3, False, 0, 7), (3, True, -4, 3)


@engines
@pytest.mark.parametrize("doms,terms", [
    ([U3], [0]),
    ([S3], [0]),
    ([U3, S3], [0, 1]),
    ([S3, S3, S3], [0, 1, 2]),
    ([U3, S3], [0, 0, 1]),            # a repeated summand
    ([S3], [0, 0, 0]),
])
def test_5_sum_against_enumeration(engine, doms, terms):
    """Every k around the reachable range, with every model where few exist."""
    points = list(itertools.product(*(range(d[2], d[3] + 1) for d in doms)))
    for k in range(-16, 25):
        sols = {p for p in points if sum(p[t] for t in terms) == k}
        ctx, r = _verdict(_sum_problem(doms, k, terms), engine)
        assert r == (SOLVE_OK if sols else SOLVE_UNSAT), k
        if not sols:
            continue
        seen = set()
        for seed in range(1, 1 + 12 * len(sols) if len(sols) <= 4 else 6):
            ctx, r = _verdict(_sum_problem(doms, k, terms), engine)
            assert ctx.solve(seed=seed, fair_pick=True) == SOLVE_OK
            seen.add(tuple(ctx.get_value(i) for i in range(len(doms))))
        assert seen <= sols, k
        if len(sols) <= 4:
            assert seen == sols, k


U40, S40 = (40, False, 0, 2**40 - 1), (40, True, -2**39, 2**39 - 1)


@engines
@pytest.mark.parametrize("doms,k,want", [
    ([U40] * 2, 2**40 + 5, SOLVE_OK),
    ([U40] * 2, 2**41 - 2, SOLVE_OK),
    ([U40] * 2, 2**41 - 1, SOLVE_UNSAT),
    ([S40] * 2, -2**40, SOLVE_OK),
    ([S40] * 2, -2**40 - 1, SOLVE_UNSAT),
    ([(32, False, 0, 2**32 - 1)] * 2, 2**32 + 1, SOLVE_OK),
    ([(32, False, 0, 2**32 - 1)], 2**31, SOLVE_OK),
    ([(32, False, 0, 2**32 - 1)], -2**31, SOLVE_UNSAT),
    ([(8, False, 0, 255)] * 2, 2**63 - 1, SOLVE_UNSAT),
    ([(8, False, 0, 255)] * 2, -2**63, SOLVE_UNSAT),
    ([(8, False, 0, 255)] * 100, 0, SOLVE_OK),
    ([(8, False, 0, 255)] * 100, 12345, SOLVE_OK),
    ([(8, False, 0, 255)] * 100, 25501, SOLVE_UNSAT),
    ([], 0, SOLVE_OK),
    ([], 3, SOLVE_UNSAT),
])
def test_5_sum_edges(engine, doms, k, want):
    ctx, r = _verdict(_sum_problem(doms, k, range(len(doms))), engine)
    assert r == want
    if want == SOLVE_OK:
        assert sum(ctx.get_value(i) for i in range(len(doms))) == k


@pytest.mark.parametrize("doms,k", [
    ([(64, False, 0, -1)] * 2, 5),              # beyond the propagator's int64
    ([(64, True, -2**63, 2**63 - 1)] * 2, -5),
])
def test_5_sum_too_wide_for_cdcl(doms, k):
    """CDCL says it cannot, and AUTO solves it: never a wrong answer."""
    with pytest.raises(CompileIncompleteError):
        _ctx(_sum_problem(doms, k, [0, 1]), "cdcl")
    ctx, r = _verdict(_sum_problem(doms, k, [0, 1]), "auto")
    assert r == SOLVE_OK
    assert ctx.get_value(0) + ctx.get_value(1) == k


@engines
@pytest.mark.parametrize("k,want", [(300, SOLVE_OK), (600, SOLVE_UNSAT)])
def test_5_sum_added_later(engine, k, want):
    u8 = [(8, False, 0, 255)] * 2
    ctx = _ctx(_u8s(2), engine)
    added = ctx.add_constraint(_sum_problem(u8, k, [0, 1]).finalize()[0])
    if want == SOLVE_UNSAT and added == -2:
        return
    assert added == 0 and ctx.solve(seed=1) == want
    if want == SOLVE_OK:
        assert ctx.get_value(0) + ctx.get_value(1) == k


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
