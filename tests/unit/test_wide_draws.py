"""Soft constraints, dists and randc in problems solved on bit-blast.

A handle solves a problem on bit-blast when a variable is over 64 bits, or an
expression over 64 bits cannot be narrowed (wide_solve, dvs_handle.c). Soft
constraints are then kept by priority, as CDCL keeps them, and the values of
randc and dist variables are drawn, then checked by solving. Also here: the
other forms a handle used to refuse (typed operators, all-different over 32
bits) and 64-bit set membership. docs/refusal_coverage.md.
"""
from __future__ import annotations

from collections import Counter

import pytest

from dv_solve.builder import SolveProblemBuilder
from dv_solve.handle import RANDOMIZE_ERROR, RANDOMIZE_OK, RANDOMIZE_UNSAT, SolveHandle
from dv_solve.problem import (BIN_ADD, BIN_EQ, BIN_GT, BIN_GTE, BIN_LT, BIN_LTE, BIN_LSHIFT, BIN_LSHR,
                              BIN_MOD, BIN_MUL, BIN_NEQ, BIN_SDIV, BIN_SGE, BIN_SGT, BIN_SLE, BIN_SLT,
                              BIN_SMOD, BIN_SREM, BIN_UDIV, BIN_UGE, BIN_UGT, BIN_ULE, BIN_ULT,
                              BIN_UREM, VAR_RAND, VAR_RANDC, VAR_STATE)

_FULL = (1 << 63) - 1   # "no range", over 64 bits
W = 100


def _c(b, v, w):
    return b.expr_const_wide(v, w) if w > 64 else b.expr_const(v, False, w)


def _problem(*small):
    """x (100 bits, nonzero), then variables of the (width, kind) given."""
    b = SolveProblemBuilder()
    b.add_var(0, W, False, 0, _FULL)
    b.add_constraint(b.expr_binary(BIN_NEQ, b.expr_var(0), _c(b, 0, W)))
    for i, (w, kind) in enumerate(small, 1):
        b.add_var(i, w, False, 0, (1 << w) - 1 if w < 64 else _FULL if w > 64 else -1)
        b.set_var_kind(i, kind)
    return b, [(W, False)] + [(w, False) for w, _ in small]


def _run(b, vars_, n, state=None, first=1):
    ok, why = b.validate()
    assert ok, why
    h = SolveHandle(b.finalize_bytes(), vars=vars_)
    out = []
    for s in range(first, first + n):
        rc, v, _ = h.randomize(s, state=state)
        assert rc == RANDOMIZE_OK, (s, rc)
        out.append(v)
    return out


def _is(b, var, val, w):
    return b.expr_binary(BIN_EQ, b.expr_var(var), _c(b, val, w))


# --- soft constraints -----------------------------------------------------

def test_soft_priority():
    """Of two soft constraints that exclude each other the preferred one (the
    lower number) holds, whichever was added first; one that fits holds."""
    for swap in (False, True):
        b, vs = _problem((8, VAR_RAND), (8, VAR_RAND))
        for pri in ((2, 1) if swap else (1, 2)):
            b.add_soft_constraint(_is(b, 0, 1000 + pri, W), pri)
        b.add_soft_constraint(_is(b, 1, 9, 8), 5)
        b.add_soft_constraint(b.expr_binary(BIN_GT, b.expr_var(2), _c(b, 255, 8)), 0)  # never
        assert all(v[0] == 1001 and v[1] == 9 for v in _run(b, vs, 3))


_WIDE_OPS = {
    "shl": (BIN_LSHIFT, lambda k, x, m: (k << x) & m),
    "mul": (BIN_MUL, lambda k, x, m: (k * x) & m),
    "add": (BIN_ADD, lambda k, x, m: (k + x) & m),
    "mod": (BIN_MOD, lambda k, x, m: k % x if x else None),
}


@pytest.mark.parametrize("w", [64, 65, 100])
@pytest.mark.parametrize("op", sorted(_WIDE_OPS))
def test_soft_wide_expression(op, w):
    """A soft constraint of an expression over 64 bits, with no variable over
    64 bits, holds when it can: CDCL cannot compile it, and dropped it. One
    that can never hold, and is preferred, does not take the other with it."""
    code, fn = _WIDE_OPS[op]
    m = (1 << w) - 1
    k = {"shl": 1, "mul": (1 << 62) + 3, "add": m - 20, "mod": (1 << 63) + 11}[op]
    want = fn(k, 13, m)
    good = {x for x in range(256) if fn(k, x, m) == want}
    never = next(v for v in range(1, 600) if v not in {fn(k, x, m) for x in range(256)})
    b = SolveProblemBuilder()
    b.add_var(0, 8, False, 0, 255)
    b.add_constraint(b.expr_binary(BIN_NEQ, b.expr_var(0), _c(b, 0, 8)))
    e = b.expr_binary(code, _c(b, k, w), b.expr_var(0))
    b.add_soft_constraint(b.expr_binary(BIN_EQ, e, _c(b, never, w)), 1)
    b.add_soft_constraint(b.expr_binary(BIN_EQ, e, _c(b, want, w)), 2)
    got = {v[0] for v in _run(b, [(8, False)], 6)}
    assert got <= good


def test_soft_follows_state():
    """Which soft constraints hold is decided for each call's STATE values."""
    b, vs = _problem((8, VAR_STATE), (8, VAR_RAND))
    b.add_constraint(b.expr_binary(BIN_LT, b.expr_var(2), b.expr_var(1)))
    b.add_soft_constraint(_is(b, 2, 50, 8), 1)
    h = SolveHandle(b.finalize_bytes(), vars=vs)
    for s, k in enumerate([200, 200, 10, 10, 200, 0, 0, 51]):
        rc, v, _ = h.randomize(s + 1, state={1: k})
        assert rc == (RANDOMIZE_UNSAT if k == 0 else RANDOMIZE_OK)
        if k:
            assert v[2] < k and (v[2] == 50) == (k > 50)


# --- dist -------------------------------------------------------------------

def _share(vals, pred):
    return sum(map(pred, vals)) / len(vals)


def test_dist_weights():
    """:= weighs each value, :/ the range."""
    b, vs = _problem((8, VAR_RAND))
    b.add_dist(1, [{"lo": 1, "hi": 1, "weight": 2},
                   {"lo": 10, "hi": 13, "weight": 1},
                   {"lo": 100, "hi": 199, "weight": 2, "is_per_value": False}])
    got = [v[1] for v in _run(b, vs, 600)]
    assert abs(_share(got, lambda x: x == 1) - 0.25) < 0.07
    assert abs(_share(got, lambda x: 10 <= x <= 13) - 0.50) < 0.08
    assert abs(_share(got, lambda x: 100 <= x <= 199) - 0.25) < 0.07


def test_dist_on_the_wide_variable():
    b, vs = _problem()
    b.add_dist(0, [{"lo": 7, "hi": 7, "weight": 1}, {"lo": 8, "hi": 9, "weight": 1}])
    c = Counter(v[0] for v in _run(b, vs, 450))
    assert set(c) == {7, 8, 9} and all(abs(n / 450 - 1 / 3) < 0.09 for n in c.values()), c


def test_dist_gives_way_to_constraints():
    """Entries the constraints exclude are not drawn; with none left the
    variable takes what the constraints leave."""
    for lo, want in ((6, {7}), (7, set(range(8, 256)))):
        b, vs = _problem((8, VAR_RAND))
        b.add_constraint(b.expr_binary(BIN_GT, b.expr_var(1), _c(b, lo, 8)))
        b.add_dist(1, [{"lo": 1, "hi": 5, "weight": 9}, {"lo": 7, "hi": 7, "weight": 1}])
        assert {v[1] for v in _run(b, vs, 12)} <= want


def test_dist_reads_state_and_wide_bounds():
    """add_dist_ex: a guard, a weight from STATE, and bounds over 64 bits."""
    b, vs = _problem((8, VAR_STATE))
    big = 1 << 90
    b.add_dist_ex(0, [{"lo": _c(b, big, W), "hi": _c(b, big + 3, W), "weight": b.expr_var(1),
                       "is_per_value": False},
                      {"lo": _c(b, 5, W), "weight": _c(b, 1, 8), "is_per_value": False}],
                  guard=b.expr_binary(BIN_NEQ, b.expr_var(1), _c(b, 255, 8)))
    assert {v[0] for v in _run(b, vs, 6, {1: 0})} == {5}
    got = [v[0] for v in _run(b, vs, 300, {1: 3})]
    assert set(got) == {5, big, big + 1, big + 2, big + 3}
    assert abs(_share(got, lambda x: x == 5) - 0.25) < 0.09
    assert not {v[0] for v in _run(b, vs, 6, {1: 255})} & {5, big, big + 1, big + 2, big + 3}


def test_dist_reads_a_rand_value():
    """y's weights follow the value x's low bits were given."""
    b, vs = _problem((2, VAR_RAND), (8, VAR_RAND))
    b.add_dist_ex(2, [{"lo": _c(b, 0, 8), "weight": b.expr_var(1), "is_per_value": False},
                      {"lo": _c(b, 1, 8), "weight": _c(b, 1, 8), "is_per_value": False}])
    b.add_constraint(b.expr_binary(BIN_LTE, b.expr_var(2), _c(b, 1, 8)))
    zero, calls = Counter(), Counter()
    for v in _run(b, vs, 500):
        calls[v[1]] += 1
        zero[v[1]] += v[2] == 0
    assert set(calls) == {0, 1, 2, 3} and zero[0] == 0
    for k in (1, 2, 3):
        assert abs(zero[k] / calls[k] - k / (k + 1)) < 0.18, (k, zero, calls)


# --- randc ------------------------------------------------------------------

def test_randc_cycles():
    """Each value once per cycle, also when a constraint cuts the domain."""
    b, vs = _problem((3, VAR_RANDC), (2, VAR_RANDC))
    b.add_constraint(b.expr_binary(BIN_NEQ, b.expr_var(1), _c(b, 5, 3)))
    got = _run(b, vs, 28)
    for var, n in ((1, 7), (2, 4)):
        if var == 2:
            continue   # cut short whenever the other variable's cycle ends
        for k in range(0, 28, n):
            assert len({v[var] for v in got[k:k + n]}) == n
    assert {v[1] for v in got} == set(range(8)) - {5}


def test_randc_beats_soft():
    """The cycle is hard, the soft constraint is not."""
    b, vs = _problem((2, VAR_RANDC))
    b.add_soft_constraint(_is(b, 1, 2, 2), 1)
    got = [v[1] for v in _run(b, vs, 8)]
    assert sorted(got[:4]) == sorted(got[4:]) == [0, 1, 2, 3]
    assert got[0] == got[4] == 2


def test_randc_over_64_bits_is_refused():
    b, vs = _problem((70, VAR_RANDC))
    ok, why = b.validate()
    assert not ok and why.startswith("UNSUPPORTED_WIDTH:") and "randc" in why
    assert SolveHandle(b.finalize_bytes(), vars=vs).randomize(1)[0] == RANDOMIZE_ERROR


def test_same_seeds_same_values():
    def draw():
        b, vs = _problem((4, VAR_RANDC), (8, VAR_RAND))
        b.add_dist(2, [{"lo": 0, "hi": 99, "weight": 1}])
        b.add_soft_constraint(b.expr_binary(BIN_GT, b.expr_var(2), _c(b, 50, 8)), 1)
        return _run(b, vs, 20)
    assert draw() == draw()


# --- arrays, unreadable widths ----------------------------------------------

def test_array_of_wide_elements_with_soft():
    b = SolveProblemBuilder()
    b.add_array(0, 70, False, VAR_RAND)
    b.foreach_begin(0, 0)
    i = b.expr_loop_index(0)
    b.add_constraint(b.expr_binary(BIN_GT, b.expr_elem(0, i), _c(b, 1 << 65, 70)))
    b.add_soft_constraint(b.expr_binary(BIN_LT, b.expr_elem(0, i), _c(b, (1 << 65) + 9, 70)), 1)
    b.foreach_end()
    ok, why = b.validate()
    assert ok, why
    h = SolveHandle(b.finalize_bytes(), vars=[], arrays=[(70, False)])
    for s in range(1, 5):
        rc, _, (e,) = h.randomize(s, arrays=[[0] * 3])
        assert rc == RANDOMIZE_OK and all(1 << 65 < x < (1 << 65) + 9 for x in e), e


@pytest.mark.parametrize("signed", [False, True])
def test_declared_range_over_64_bits(signed):
    """A declared range holds, read by a constraint or not."""
    lo, hi = (-5, 5) if signed else (3, 1000)
    b = SolveProblemBuilder()
    b.add_var(0, 90, signed, lo, hi)
    b.add_var(1, 90, signed, lo, hi)
    b.add_constraint(b.expr_binary(BIN_NEQ, b.expr_var(1), b.expr_const_wide(4, 90, signed)))
    got = _run(b, [(90, signed)] * 2, 40)
    assert all(lo <= v[k] <= hi for v in got for k in (0, 1)) and len({v[0] for v in got}) > 5


# --- typed operators, all-different, membership ---------------------------

def _s(x, w):
    return x - (1 << w) if x >> (w - 1) else x


def _tdiv(a, b):
    return abs(a) // abs(b) * (1 if (a < 0) == (b < 0) else -1)


_CMP = {BIN_ULT: (0, lambda a, b: a < b), BIN_ULE: (0, lambda a, b: a <= b),
        BIN_UGT: (0, lambda a, b: a > b), BIN_UGE: (0, lambda a, b: a >= b),
        BIN_SLT: (1, lambda a, b: a < b), BIN_SLE: (1, lambda a, b: a <= b),
        BIN_SGT: (1, lambda a, b: a > b), BIN_SGE: (1, lambda a, b: a >= b)}
_VAL = {BIN_UDIV: (0, lambda a, b: a // b), BIN_UREM: (0, lambda a, b: a % b),
        BIN_SDIV: (1, _tdiv), BIN_SREM: (1, lambda a, b: a - b * _tdiv(a, b)),
        BIN_SMOD: (1, lambda a, b: a % b), BIN_LSHR: (0, lambda a, b: a >> b)}


@pytest.mark.parametrize("w", [6, 40, 70])
@pytest.mark.parametrize("soft", [False, True])
def test_typed_operators_in_a_handle(w, soft):
    """Every typed operator, against Python; the operands are STATE, so the
    answer is exact: OK or UNSAT, or the one value."""
    vals = [0, 1, 3, (1 << w) - 1, 1 << (w - 1), (1 << (w - 1)) - 1, (1 << w) - 3]
    for op, (sg, fn) in {**_CMP, **_VAL}.items():
        b = SolveProblemBuilder()
        full = (1 << w) - 1 if w < 64 else _FULL
        for v in range(3):
            b.add_var(v, w, False, 0, full)
        b.set_var_kind(0, VAR_STATE)
        b.set_var_kind(1, VAR_STATE)
        e = b.expr_binary(op, b.expr_var(0), b.expr_var(1))
        b.add_constraint(e if op in _CMP else b.expr_binary(BIN_EQ, b.expr_var(2), e))
        if soft:
            b.add_soft_constraint(_is(b, 2, 3, w), 1)
        ok, why = b.validate()
        assert ok, why
        h = SolveHandle(b.finalize_bytes(), vars=[(w, False)] * 3)
        for i, x in enumerate(vals):
            for y in vals[i % 2::2]:
                if op in _VAL and y == 0:
                    continue
                p, q = (_s(x, w), _s(y, w)) if sg else (x, y)
                want = fn(p, q)
                rc, v, _ = h.randomize(1, state={0: x, 1: y})
                if op in _CMP:
                    assert rc == (RANDOMIZE_OK if want else RANDOMIZE_UNSAT), (op, x, y)
                else:
                    assert rc == RANDOMIZE_OK and v[2] == want & ((1 << w) - 1), (op, x, y)


@pytest.mark.parametrize("w", [33, 64, 80])
@pytest.mark.parametrize("soft", [False, True])
def test_all_different_over_32_bits(w, soft):
    """Four variables over four values: a permutation; five: none."""
    for n in (4, 5):
        b = SolveProblemBuilder()
        base = (1 << (w - 1)) + 5
        for v in range(n):
            b.add_var(v, w, False, 0, (1 << w) - 1 if w < 64 else -1 if w == 64 else _FULL)
            k = base - (1 << 64) if w == 64 else base
            lo, hi = ((b.expr_const(k, False, w), b.expr_const(k + 3, False, w)) if w <= 64
                      else (_c(b, base, w), _c(b, base + 3, w)))
            b.add_constraint(b.expr_binary(BIN_GTE, b.expr_var(v), lo))
            b.add_constraint(b.expr_binary(BIN_LTE, b.expr_var(v), hi))
        b.add_all_different(list(range(n)))
        if soft:
            b.add_soft_constraint(b.expr_binary(BIN_EQ, b.expr_var(0), b.expr_var(1)), 1)
        ok, why = b.validate()
        assert ok, why
        h = SolveHandle(b.finalize_bytes(), vars=[(w, False)] * n)
        for s in range(1, 6):
            rc, v, _ = h.randomize(s)
            assert rc == (RANDOMIZE_OK if n == 4 else RANDOMIZE_UNSAT)
            if n == 4:
                assert sorted(v.values()) == [base + i for i in range(4)]


@pytest.mark.parametrize("vals", [[3], [3, 9], [(1 << 63) + 1], [3, (1 << 63) + 1, (1 << 64) - 1]])
def test_membership_of_an_unsigned_64_bit_variable(vals):
    """The set propagator compared bounds as signed: [0, 2^64-1] read as
    empty, and `x inside {3}` answered UNSAT."""
    b = SolveProblemBuilder()
    b.add_var(0, 64, False, 0, -1)
    b.add_constraint(b.expr_in_set(b.expr_var(0), [
        b.expr_const(v - (1 << 64) if v >> 63 else v, False, 64) for v in vals]))
    assert {v[0] for v in _run(b, [(64, False)], 40)} == set(vals)
