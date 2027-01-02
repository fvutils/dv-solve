"""Constraint forms the CDCL compile refused, or got wrong, under a guard.

A soft constraint, an ite branch and an operand of && || ! are compiled as a
0/1 variable g <-> constraint. `sum`, `countones`, `clog2` and `array_select`
had no such form, nor had a value of several bits used as a condition: a soft
one was left out. Each is tied to g here, some variables are pinned, and the
verdict and the model are compared with Python's own evaluation. Below: wrong
answers the same comparison found, and SV operators over 64 bits that are
narrowed onto CDCL (dvs_narrow.c). docs/solver_bug_backlog.md B146-B149.
"""
from __future__ import annotations

import ctypes
import random

import pytest

from dv_solve.builder import SolveProblemBuilder
from dv_solve.ctx import CompileUnsatError, SOLVE_OK, SOLVE_UNSAT, SolveCtx
from dv_solve.handle import RANDOMIZE_OK, RANDOMIZE_UNSAT, SolveHandle
from dv_solve.problem import (BIN_ADD, BIN_BAND, BIN_BXOR, BIN_DIV, BIN_EQ, BIN_GT, BIN_GTE,
                              BIN_LT, BIN_LTE, BIN_MOD, BIN_MUL, BIN_NEQ, BIN_OR, BIN_RSHIFT,
                              BIN_SUB, UN_NOT, VAR_STATE)

_M64 = (1 << 64) - 1


def _i64(v):
    """v as the int64 the builder takes: a 64-bit pattern."""
    return v - (1 << 64) if v >> 63 else v


def _range(w, s):
    return (-(1 << (w - 1)), (1 << (w - 1)) - 1) if s else (0, (1 << w) - 1)


def _add(b, i, w, s=False):
    lo, hi = _range(w, s)
    b.add_var(i, w, s, lo, _i64(hi) if not s else hi)


def _pat(v, w):
    return v & ((1 << w) - 1)


_VALUES = ("add", "band", "ite")   # used as a condition: true when not 0


def _build(b, kind, n):
    """The node over variables 0 (result), 1 (index, condition), 2.. ."""
    V = b.expr_var
    xs = [V(i) for i in range(2, n)]
    if kind == "sum":
        return b.expr_sum(V(0), xs)
    if kind == "countones":
        return b.expr_countones(V(0), V(2))
    if kind == "clog2":
        return b.expr_clog2(V(0), V(2))
    if kind == "sel":
        return b.expr_array_select(2, n - 2, V(0), V(1))
    if kind == "ite":
        return b.expr_ite(V(1), V(2), V(3))
    return b.expr_binary(BIN_ADD if kind == "add" else BIN_BAND, V(2), V(3))


def _result(kind, v, ty):
    """What variable 0 must be, or None: never true."""
    if kind == "sum":
        return sum(v[2:])
    x = _pat(v[2], ty[2][0])
    if kind == "countones":
        return bin(x).count("1")
    if kind == "clog2":
        return 0 if x <= 1 else (x - 1).bit_length()
    return v[2 + v[1]] if 0 <= v[1] < len(v) - 2 else None


def _holds(kind, v, ty):
    if kind == "ite":
        return (v[2] if v[1] else v[3]) != 0
    if kind == "add":
        return _pat(v[2] + v[3], ty[2][0]) != 0
    if kind == "band":
        return _pat(v[2] & v[3], ty[2][0]) != 0
    r = _result(kind, v, ty)
    return r is not None and v[0] == r


def _case(rng, kind):
    n = 4 if kind in _VALUES else 3 if kind in ("countones", "clog2") else rng.randint(3, 6)
    ws = rng.choice([[1, 2, 3, 4, 8], [1, 3, 8, 31, 32, 33, 63, 64]])
    ty = [(rng.choice(ws), rng.random() < 0.35) for _ in range(n)]
    if kind == "sel":
        ty[2:] = [(w, ty[0][1]) for w, _ in ty[2:]]
    if kind in _VALUES:
        ty[3] = ty[2]
    if kind == "sum":   # 64 unsigned bits may pass int64, and are left to bit-blast
        ty = [(min(w, 40), s) for w, s in ty]
    ty = [(max(w, 2) if s else w, s) for w, s in ty]
    v = []
    for w, s in ty:
        lo, hi = _range(w, s)
        v.append(rng.choice([lo, hi, 0, 1, rng.randint(lo, hi), min(hi, rng.randint(0, 5))]))
    if kind not in _VALUES and rng.random() < 0.6:
        r = _result(kind, v, ty)
        if r is not None and _range(*ty[0])[0] <= r <= _range(*ty[0])[1]:
            v[0] = r
    return ty, v


@pytest.mark.parametrize("kind", ["sum", "countones", "clog2", "sel", "ite", "add", "band"])
def test_guarded_form_against_evaluator(kind):
    rng = random.Random(kind)
    for case in range(400):
        ty, vals = _case(rng, kind)
        n = g = len(ty)
        b = SolveProblemBuilder()
        for i, (w, s) in enumerate(ty):
            _add(b, i, w, s)
        b.add_var(g, 1, False, 0, 1)
        one = b.expr_const(1, False, 1)
        # g -> node, !g -> !node
        b.add_constraint(b.expr_binary(BIN_OR, b.expr_binary(BIN_NEQ, b.expr_var(g), one),
                                       _build(b, kind, n)))
        b.add_constraint(b.expr_binary(BIN_OR, b.expr_binary(BIN_EQ, b.expr_var(g), one),
                                       b.expr_unary(UN_NOT, _build(b, kind, n))))
        free = set(rng.sample(range(n), rng.choice([0, 0, 1, 2])))
        for i in set(range(n)) - free:
            w, s = ty[i]
            c = b.expr_const(vals[i] if s else _i64(vals[i]), s, w)
            b.add_constraint(b.expr_binary(BIN_EQ, b.expr_var(i), c))
        want = rng.choice([0, 1, None])
        if want is not None:
            b.add_constraint(b.expr_binary(BIN_EQ, b.expr_var(g), b.expr_const(want, False, 1)))
        what = (kind, case, ty, vals, sorted(free), want)
        try:
            ctx = SolveCtx(b.finalize()[0])     # CompileIncompleteError: left out
            assert ctx.engine == "cdcl", what
            rc = ctx.solve(seed=case + 1)
        except CompileUnsatError:
            rc = 1
        if rc == 1:
            assert want is not None, what
            assert free or _holds(kind, vals, ty) != bool(want), what
            if free:    # the values of `vals` themselves would do
                assert _holds(kind, vals, ty) != bool(want), what
            continue
        assert rc == 0, what
        m = [ctx.get_value(i) if ty[i][1] else _pat(ctx.get_value(i), ty[i][0]) for i in range(n)]
        assert all(m[i] == vals[i] for i in range(n) if i not in free), (what, m)
        assert _holds(kind, m, ty) == bool(ctx.get_value(g)), (what, m)
        assert want is None or ctx.get_value(g) == want, (what, m)


@pytest.mark.parametrize("kind", ["sum", "countones", "clog2", "sel", "ite", "add", "band"])
def test_soft_form_holds_and_yields(kind):
    """Soft: holds when it can, and gives way when it cannot."""
    for blocked in (False, True):
        ty = [(8, False)] * 5
        b = SolveProblemBuilder()
        for i, (w, s) in enumerate(ty):
            _add(b, i, w, s)
        n = 5 if kind in ("sum", "sel") else 4
        b.add_soft_constraint(_build(b, kind, n), 1)
        if blocked:
            b.add_constraint(b.expr_unary(UN_NOT, _build(b, kind, n)))
        ctx = SolveCtx(b.finalize()[0])
        for seed in range(1, 15):
            assert ctx.solve(seed=seed) == 0
            m = [_pat(ctx.get_value(i), 8) for i in range(n)]
            assert _holds(kind, m, ty) == (not blocked), (seed, m)


# ---------------------------------------------------------------------------
# Wrong answers, all in hard constraints too
# ---------------------------------------------------------------------------

@pytest.mark.parametrize("cond", [-8, -1, 0, 1, 2, 7])
def test_ite_condition_is_nonzero(cond):
    """`x == (c ? 5 : 9)` took a negative c as false (B146)."""
    b = SolveProblemBuilder()
    _add(b, 0, 8)
    _add(b, 1, 4, True)
    b.add_constraint(b.expr_binary(BIN_EQ, b.expr_var(1), b.expr_const(cond, True, 4)))
    b.add_constraint(b.expr_binary(BIN_EQ, b.expr_var(0), b.expr_ite(
        b.expr_var(1), b.expr_const(5, False, 8), b.expr_const(9, False, 8))))
    ctx = SolveCtx(b.finalize()[0])
    assert ctx.solve(seed=1) == 0
    assert ctx.get_value(0) == (5 if cond else 9)


def test_sum_of_unsigned_64():
    """`100 == u64 + u8` was unsat: 100 - 255 read as a huge lower bound (B147)."""
    for total in (0, 100, (1 << 63) + 5, _M64):
        b = SolveProblemBuilder()
        for i, w in enumerate((64, 64, 8)):
            _add(b, i, w)
        b.add_constraint(b.expr_sum(b.expr_var(0), [b.expr_var(1), b.expr_var(2)]))
        b.add_constraint(b.expr_binary(BIN_EQ, b.expr_var(0), b.expr_const(_i64(total), False, 64)))
        ctx = SolveCtx(b.finalize()[0])
        for seed in range(1, 6):
            assert ctx.solve(seed=seed) == 0, total
            assert _pat(ctx.get_value(1), 64) + ctx.get_value(2) == total


@pytest.mark.parametrize("engine", ["auto", "cdcl"])
@pytest.mark.parametrize("fix,ok", [
    ({2: 5}, True), ({0: 1 << 63, 1: 5}, True), ({2: _M64}, True),
    ({0: 1 << 63, 1: 1 << 63}, False), ({0: _M64, 1: 7}, False)])
def test_sum_with_a_full_range_64_bit_result(engine, fix, ok):
    """`r == a + b` over full-range u64: r == 5 was unsat, and 2^63 + 2^63 gave
    0 (B145). expr_sum is exact, so a total over 64 bits has no solution."""
    b = SolveProblemBuilder()
    for i in range(3):
        b.add_var(i, 64, False, 0, -1)
    b.add_constraint(b.expr_sum(b.expr_var(2), [b.expr_var(0), b.expr_var(1)]))
    for i, v in fix.items():
        b.add_constraint(b.expr_binary(BIN_EQ, b.expr_var(i), b.expr_const_wide(v, 64)))
    try:
        ctx = SolveCtx(b.finalize()[0], engine=engine)
    except CompileUnsatError:
        assert not ok
        return
    with ctx:
        for s in range(5):
            ctx.reset()
            assert ctx.solve(seed=s + 1, fair_pick=True) == (SOLVE_OK if ok else SOLVE_UNSAT)
            if ok:
                v = [ctx.get_value(i) & _M64 for i in range(3)]
                assert v[0] + v[1] == v[2]
                assert all(v[i] == x for i, x in fix.items())


@pytest.mark.parametrize("engine", ["auto", "cdcl"])
def test_soft_sum_and_countones_alone(engine):
    """A soft sum or $countones was dropped without a word (B144)."""
    for kind in ("sum", "ones"):
        b = SolveProblemBuilder()
        for i in range(2):
            b.add_var(i, 8, False, 0, 255)
        b.add_soft_constraint(
            b.expr_sum(b.expr_const(300), [b.expr_var(0), b.expr_var(1)]) if kind == "sum"
            else b.expr_countones(b.expr_const(8), b.expr_var(0)), 1)
        with SolveCtx(b.finalize()[0], engine=engine) as ctx:
            for s in range(5):
                ctx.reset()
                assert ctx.solve(seed=s + 1, fair_pick=True) == SOLVE_OK
                x, y = ctx.get_value(0), ctx.get_value(1)
                assert x + y == 300 if kind == "sum" else x == 255


def test_unsigned_64_as_condition():
    """A full-range u64 (upper bound stored as -1) passed for a 0/1 guard (B148)."""
    b = SolveProblemBuilder()
    _add(b, 0, 64)
    _add(b, 1, 8)
    b.add_constraint(b.expr_binary(BIN_OR, b.expr_unary(UN_NOT, b.expr_var(0)), b.expr_binary(
        BIN_EQ, b.expr_var(1), b.expr_const(5, False, 8))))
    b.add_constraint(b.expr_binary(BIN_GT, b.expr_var(0), b.expr_const(9, False, 64)))
    ctx = SolveCtx(b.finalize()[0])
    for seed in range(1, 21):
        assert ctx.solve(seed=seed) == 0
        assert ctx.get_value(1) == 5


_CMP = {BIN_EQ: lambda a, c: a == c, BIN_NEQ: lambda a, c: a != c, BIN_LT: lambda a, c: a < c,
        BIN_LTE: lambda a, c: a <= c, BIN_GT: lambda a, c: a > c, BIN_GTE: lambda a, c: a >= c}


@pytest.mark.parametrize("op", sorted(_CMP))
def test_unsigned_64_against_constants(op):
    """`x != K` was not enforced for K >= 2^63: K was held as negative (B149)."""
    ks = [0, 1, (1 << 63) - 1, 1 << 63, (1 << 63) + 1, _M64 - 1, _M64]
    for k in ks:
        for swap in (False, True):
            b = SolveProblemBuilder()
            _add(b, 0, 64)
            b.set_var_kind(0, VAR_STATE)
            x, c = b.expr_var(0), b.expr_const(_i64(k), False, 64)
            b.add_constraint(b.expr_binary(op, c, x) if swap else b.expr_binary(op, x, c))
            h = SolveHandle(b.finalize_bytes(), vars=[(64, False)])
            for v in ks:
                want = _CMP[op](k, v) if swap else _CMP[op](v, k)
                rc = h.randomize(1, state={0: v})[0]
                assert rc == (RANDOMIZE_OK if want else RANDOMIZE_UNSAT), (k, v, swap)


_ARITH = {BIN_ADD: lambda x, k: x + k, BIN_SUB: lambda x, k: x - k, BIN_MUL: lambda x, k: x * k,
          BIN_DIV: lambda x, k: x // k, BIN_MOD: lambda x, k: x % k, BIN_BAND: lambda x, k: x & k,
          BIN_BXOR: lambda x, k: x ^ k}


@pytest.mark.parametrize("op", sorted(_ARITH))
def test_unsigned_64_operator_with_large_constant(op):
    rng = random.Random(op)
    for case in range(40):
        k = rng.choice([1 << 63, (1 << 63) + 1, _M64, _M64 - 6, rng.getrandbits(64) | 1 << 63])
        x = rng.choice([0, 1, 3, 1 << 63, _M64, rng.getrandbits(64)])
        y = _ARITH[op](x, k) & _M64
        b = SolveProblemBuilder()
        _add(b, 0, 64)
        _add(b, 1, 64)
        b.set_var_kind(0, VAR_STATE)
        b.add_constraint(b.expr_binary(BIN_EQ, b.expr_var(1), b.expr_binary(
            op, b.expr_var(0), b.expr_const(_i64(k), False, 64))))
        rc, v, _ = SolveHandle(b.finalize_bytes(), vars=[(64, False)] * 2).randomize(
            case + 1, state={0: x})
        assert rc == RANDOMIZE_OK and v[1] == y, (hex(x), hex(k), hex(y), rc, v)


# ---------------------------------------------------------------------------
# Over 64 bits, narrowed onto CDCL: a tight range solves without giving up
# ---------------------------------------------------------------------------

_T = 1 << 63
_NARROWED = {   # op, second operand (None: variable 1), low, high, the function
    "u63+u63": (63, BIN_ADD, None, _T + 5, _T + 10, lambda x, y: x + y),
    "u32*u32": (32, BIN_MUL, None, _T, _T + (1 << 40), lambda x, y: x * y),
    "div": (64, BIN_DIV, 10, 10**18, 10**18 + 2, lambda x, y: x // 10),
    "mod": (64, BIN_MOD, 1000, 7, 9, lambda x, y: x % 1000),
    "shr": (64, BIN_RSHIFT, None, 100, 103, lambda x, y: x >> y),
}


@pytest.mark.parametrize("name", sorted(_NARROWED))
def test_narrowed_operator_in_a_tight_range(name, tmp_path, monkeypatch):
    log = tmp_path / "dv.log"
    monkeypatch.setenv("DV_LOG", str(log))
    w, op, k, lo, hi, fn = _NARROWED[name]
    b = SolveProblemBuilder()
    for i in range(3):
        _add(b, i, w)
    y = b.expr_const_wide(k, 66) if k else b.expr_extend(b.expr_var(1), w, 66, False)
    if op == BIN_RSHIFT:
        y = b.expr_extract(b.expr_var(1), 5, 0)
    e = b.expr_binary(op, b.expr_extend(b.expr_var(0), w, 66, False), y)
    b.add_constraint(b.expr_binary(BIN_GTE, e, b.expr_const_wide(lo, 66)))
    b.add_constraint(b.expr_binary(BIN_LTE, e, b.expr_const_wide(hi, 66)))
    b.add_soft_constraint(b.expr_binary(BIN_EQ, b.expr_extract(b.expr_var(2), 3, 0),
                                        b.expr_const(5, False, 4)), 1)
    h = SolveHandle(b.finalize_bytes(), vars=[(w, False)] * 3)
    for seed in range(1, 11):
        rc, v, _ = h.randomize(seed)
        assert rc == RANDOMIZE_OK
        assert lo <= fn(v[0], v[1] & 63 if op == BIN_RSHIFT else v[1]) <= hi and v[2] & 15 == 5
    assert not log.exists() or "cdcl-uncompiled" not in log.read_text()


def test_give_up_is_handed_to_bitblast():
    """CDCL runs out of its budget on x[28:0] * x[30:0] mod 2^33 in a tight
    range; the call failed. Now bit-blast decides it, for good."""
    b = SolveProblemBuilder()
    _add(b, 0, 32)
    _add(b, 1, 4)

    def low(k):
        return b.expr_extend(b.expr_extract(b.expr_var(0), k - 1, 0), k, 33, False)

    lo, hi = 5797792794, 5797792814
    e = b.expr_binary(BIN_MUL, low(29), low(31))
    b.add_constraint(b.expr_binary(BIN_GTE, e, b.expr_const(lo, False, 33)))
    b.add_constraint(b.expr_binary(BIN_LTE, e, b.expr_const(hi, False, 33)))
    b.add_soft_constraint(b.expr_binary(BIN_EQ, b.expr_var(1), b.expr_const(5, False, 4)), 1)
    h = SolveHandle(b.finalize_bytes(), vars=[(32, False), (4, False)])
    for seed in range(1, 6):
        rc, v, _ = h.randomize(seed)
        assert rc == RANDOMIZE_OK
        x = v[0]
        p = (x & ((1 << 29) - 1)) * (x & ((1 << 31) - 1))
        assert lo <= p & ((1 << 33) - 1) <= hi and v[1] == 5
        # The CDCL context is gone: else the problem no longer tests this
        assert h._lib.dvs_handle_engine(ctypes.c_void_p(h._h)) != 1   # DVS_ENGINE_CDCL


# ---------------------------------------------------------------------------
# A slice's range reaches its operand, not only a single value of it
# ---------------------------------------------------------------------------

@pytest.mark.parametrize("w,hi,lo", [(16, 11, 0), (32, 30, 0), (40, 30, 0), (40, 35, 5), (64, 62, 0)])
@pytest.mark.parametrize("op", [BIN_ADD, BIN_SUB])
def test_tight_range_over_two_slices_stays_on_cdcl(w, hi, lo, op):
    """With a decided, b's slice has a few values left; b's bounds did not
    move until it had one, so b was guessed until the budget was gone."""
    k = hi - lo + 1
    W = k + 1
    rng = (1 << k) + 5 if op == BIN_ADD else 1 << (k - 2)
    b = SolveProblemBuilder()
    for i in range(2):
        _add(b, i, w)
    x, y = (b.expr_extend(b.expr_extract(b.expr_var(i), hi, lo), k, W, False) for i in range(2))
    e = b.expr_binary(op, x, y)
    b.add_constraint(b.expr_binary(BIN_GTE, e, b.expr_const(_i64(rng), False, W)))
    b.add_constraint(b.expr_binary(BIN_LTE, e, b.expr_const(_i64(rng + 5), False, W)))
    ctx = SolveCtx(b.finalize()[0])
    for seed in range(1, 11):
        # few conflicts: more would hand the problem to bit-blast
        assert ctx.solve(seed=seed, use_lcg=True, max_conflicts=100, max_restarts=10) == 0
        assert ctx.engine == "cdcl"
        s = [_pat(ctx.get_value(i), w) >> lo & ((1 << k) - 1) for i in range(2)]
        assert rng <= (s[0] + s[1] if op == BIN_ADD else s[0] - s[1]) <= rng + 5


def test_slice_ranges_against_brute_force():
    """r1 <= a[h1:l1] <= r2 and the same of a second slice, over a's window."""
    rng = random.Random(7)
    for case in range(1500):
        w = rng.randint(1, 7)
        lo, hi = sorted(rng.randrange(1 << w) for _ in range(2))
        b = SolveProblemBuilder()
        b.add_var(0, w, False, lo, hi)
        cons = []
        for _ in range(2):
            l, h = sorted(rng.randrange(w) for _ in range(2))
            r1, r2 = sorted(rng.randrange(1 << (h - l + 1)) for _ in range(2))
            cons.append((h, l, r1, r2))
            x = b.expr_extract(b.expr_var(0), h, l)
            b.add_constraint(b.expr_binary(BIN_GTE, x, b.expr_const(r1, False, h - l + 1)))
            b.add_constraint(b.expr_binary(BIN_LTE, x, b.expr_const(r2, False, h - l + 1)))

        def ok(a):
            return all(r1 <= a >> l & ((1 << (h - l + 1)) - 1) <= r2 for h, l, r1, r2 in cons)

        sols = {a for a in range(lo, hi + 1) if ok(a)}
        what = (case, w, lo, hi, cons)
        try:
            ctx = SolveCtx(b.finalize()[0])
            rc = ctx.solve(seed=case + 1)
        except CompileUnsatError:
            rc = 1
        assert rc == (0 if sols else 1), what
        assert rc or ctx.get_value(0) in sols, what
