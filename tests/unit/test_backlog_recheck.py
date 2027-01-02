"""Entries of docs/solver_bug_backlog.md that no longer reproduce, kept so.

Each test names its entry; what still fails of one is a strict xfail. Builder problems run on AUTO and on CDCL; SMT-LIB2
scripts run in the default engine, with ``--engine=cdcl`` and in Verilator mode.
"""
import itertools
import subprocess
from pathlib import Path

import pytest

from dv_solve.builder import SolveProblemBuilder
from dv_solve.ctx import (
    CompileIncompleteError, CompileUnsatError, SolveCtx, SOLVE_OK, SOLVE_UNSAT)
from dv_solve.problem import (
    BIN_ADD, BIN_AND, BIN_BAND, BIN_DIV, BIN_EQ, BIN_GT, BIN_LT, BIN_MOD, BIN_MUL,
    BIN_OR, BIN_SUB, UN_NOT)

_EXE = Path(__file__).resolve().parents[2] / "build" / "dv-solve-smt2"

engines = pytest.mark.parametrize("engine", ["auto", "cdcl"])
modes = pytest.mark.parametrize("args", [
    (), ("--engine=cdcl",), ("--mode=verilator",)], ids=["default", "cdcl", "verilator"])
logics = pytest.mark.parametrize("logic", ["QF_BV", "QF_ABV"])


def _smt2(script, args=()):
    if not _EXE.is_file():
        pytest.skip("dv-solve-smt2 not built")
    r = subprocess.run([str(_EXE), *args], input=script, capture_output=True,
                       text=True, timeout=60)
    return r.stdout.split()


def _decl(names, w):
    return "".join(f"(declare-const {n} (_ BitVec {w}))" for n in names)


def _verdict(b, engine, **kw):
    try:
        ctx = SolveCtx(b.finalize()[0], engine=engine)
    except CompileUnsatError:
        return None, SOLVE_UNSAT
    return ctx, ctx.solve(seed=1, fair_pick=True, **kw)


# ---- B15: (not (and ...)) asserted after a check-sat ----------------------

@modes
@logics
@pytest.mark.parametrize("w", [3, 32, 64])
def test_b15_blocking_clauses_after_a_check(logic, args, w):
    """Block all six models one at a time: sat until none is left."""
    s = (f"(set-logic {logic})" + _decl("xy", w)
         + f"(assert (bvult x (_ bv3 {w})))(assert (bvult y (_ bv2 {w})))(check-sat)")
    for x, y in itertools.product(range(3), range(2)):
        s += f"(assert (not (and (= x (_ bv{x} {w})) (= y (_ bv{y} {w})))))(check-sat)"
    assert _smt2(s, args) == ["sat"] * 6 + ["unsat"]


# ---- B17: concat of three or more operands --------------------------------

@modes
@logics
@pytest.mark.parametrize("n,w", [(3, 1), (3, 8), (5, 3), (10, 1)])
def test_b17_nary_concat(logic, args, n, w):
    vs = [f"v{i}" for i in range(n)]
    vals = [(5 * i + 3) % (1 << w) for i in range(n)]
    word = 0
    for v in vals:
        word = word << w | v
    s = (f"(set-logic {logic})" + _decl(vs, w)
         + f"(assert (= (concat {' '.join(vs)}) (_ bv{word} {n * w})))(check-sat)")
    # each operand is its own slice of the word, first operand highest
    same = " ".join(f"(= {v} (_ bv{k} {w}))" for v, k in zip(vs, vals))
    s += f"(assert (not (and {same})))(check-sat)"
    assert _smt2(s, args) == ["sat", "unsat"]


@modes
def test_b17_unigen_hash(args):
    """A hash constraint as UniGen2 writes it: a concat of xor chains."""
    s = ("(set-logic QF_BV)" + _decl("abcd", 1)
         + "(assert (= (concat (bvxor a b) (bvxor b c) (bvxor c d) (bvxor a d)) #b1011))"
           "(check-sat)")
    assert _smt2(s, args) == ["unsat"]             # the four xor to 0
    assert _smt2(s.replace("#b1011", "#b1010"), args) == ["sat"]


# ---- B30: a cycle of strict comparisons -----------------------------------

@modes
@pytest.mark.parametrize("w", [8, 32, 64, 65])
@pytest.mark.parametrize("lt", ["bvult", "bvslt"])
def test_b30_strict_cycle_smt2(args, lt, w):
    head = "(set-logic QF_BV)" + _decl("abc", w)
    for body in (f"(assert ({lt} a b))(assert ({lt} b a))",
                 f"(assert ({lt} a b))(assert ({lt} b c))(assert ({lt} c a))",
                 f"(assert ({lt} a b))(assert (= b c))(assert ({lt} c a))"):
        assert _smt2(head + body + "(check-sat)", args) == ["unsat"], body


@engines
@pytest.mark.parametrize("w,signed", [(8, False), (32, False), (32, True), (64, False), (64, True)])
@pytest.mark.parametrize("n", [2, 3, 4])
@pytest.mark.parametrize("joined", [False, True])
def test_b30_strict_cycle(engine, w, signed, n, joined):
    b = SolveProblemBuilder()
    for i in range(n):
        lo = -(1 << (w - 1)) if signed else 0
        hi = (1 << (w - 1)) - 1 if signed else -1 if w == 64 else (1 << w) - 1
        b.add_var(i, w, signed, lo, hi)
    cs = [b.expr_binary(BIN_LT, b.expr_var(i), b.expr_var((i + 1) % n)) for i in range(n)]
    if joined:
        e = cs[0]
        for c in cs[1:]:
            e = b.expr_binary(BIN_AND, e, c)
        cs = [e]
    for c in cs:
        b.add_constraint(c)
    assert _verdict(b, engine)[1] == SOLVE_UNSAT


# ---- B102: a 64-bit variable with its low bits forced to zero -------------

@engines
@pytest.mark.parametrize("form", ["slice", "mask", "mod"])
@pytest.mark.parametrize("k", [1, 4, 8])
def test_b102_aligned_draws_have_no_step(engine, form, k):
    """The top four bits are uniform; the upper half came up 20% less often."""
    stats = pytest.importorskip("scipy.stats")
    b = SolveProblemBuilder()
    b.add_var(0, 64, False, 0, -1)
    x, low = b.expr_var(0), (1 << k) - 1
    b.add_constraint(b.expr_binary(BIN_EQ, {
        "slice": lambda: b.expr_extract(x, k - 1, 0),
        "mask": lambda: b.expr_binary(BIN_BAND, x, b.expr_const(low)),
        "mod": lambda: b.expr_binary(BIN_MOD, x, b.expr_const(low + 1)),
    }[form](), b.expr_const(0)))
    top = [0] * 16
    with SolveCtx(b.finalize()[0], engine=engine) as ctx:
        for s in range(8000):
            ctx.reset()
            assert ctx.solve(seed=s + 1, fair_pick=True) == SOLVE_OK
            v = ctx.get_value(0) & (2**64 - 1)
            assert v & low == 0
            top[v >> 60] += 1
    assert stats.chisquare(top).pvalue > 1e-4, top


# ---- B105: 64-bit unsigned division of a widened 32-bit variable ----------

@engines
@pytest.mark.parametrize("signed", [False, True])
@pytest.mark.parametrize("scale", [1, 1 << 20])
@pytest.mark.parametrize("op,r", [
    (BIN_LT, 65536), (BIN_LT, 0), (BIN_EQ, 5), (BIN_GT, 170), (BIN_GT, 1 << 40)])
def test_b105_wide_division(engine, signed, scale, op, r):
    """``(longint'(x) * scale) / 24000000`` against a constant."""
    k = 24_000_000
    b = SolveProblemBuilder()
    b.add_var(0, 32, False, 0, 2**32 - 1)
    num = b.expr_cast(b.expr_var(0), 64, signed)
    if scale > 1:
        num = b.expr_binary(BIN_MUL, num, b.expr_const(scale, signed, 64))
    q = b.expr_binary(BIN_DIV, num, b.expr_const(k, signed, 64))
    b.add_constraint(b.expr_binary(op, q, b.expr_const(r, signed, 64)))
    top = (2**32 - 1) * scale // k
    want = {BIN_LT: r > 0, BIN_EQ: -(-r * k // scale) * scale // k == r and r <= top,
            BIN_GT: top > r}[op]
    ctx, rc = _verdict(b, engine)
    assert rc == (SOLVE_OK if want else SOLVE_UNSAT)
    if want:
        got = (ctx.get_value(0) & 0xffffffff) * scale // k
        assert {BIN_LT: got < r, BIN_EQ: got == r, BIN_GT: got > r}[op], got


# ---- B107, B108: every (x, y) of two 4-bit variables ----------------------

def _wrong(engine, build, holds):
    """The (x, y) the solver judges otherwise than ``holds``."""
    out = []
    for x, y in itertools.product(range(16), repeat=2):
        b = SolveProblemBuilder()
        b.add_var(0, 4, False, 0, 15)
        b.add_var(1, 4, False, 0, 15)
        vx, vy = b.expr_var(0), b.expr_var(1)
        b.add_constraint(build(b, vx, vy))
        b.add_constraint(b.expr_binary(BIN_EQ, vx, b.expr_const(x)))
        b.add_constraint(b.expr_binary(BIN_EQ, vy, b.expr_const(y)))
        rc = _verdict(b, engine)[1]
        assert rc in (SOLVE_OK, SOLVE_UNSAT)
        if (rc == SOLVE_OK) != holds(x, y):
            out.append((x, y))
    return out


def _int(b, v):
    return b.expr_const(v, True, 32)


def _plus(b, y, k):
    return b.expr_binary(BIN_ADD, y, _int(b, k))


@engines
@pytest.mark.parametrize("build,holds", [
    (lambda b, x, y: b.expr_in_range(x, _int(b, 1), y), lambda x, y: 1 <= x <= y),
    (lambda b, x, y: b.expr_in_range(x, y, _int(b, 12)), lambda x, y: y <= x <= 12),
    (lambda b, x, y: b.expr_in_range(
        x, _int(b, 1), b.expr_binary(BIN_SUB, _int(b, 9), _int(b, 2))),
     lambda x, y: 1 <= x <= 7),
    (lambda b, x, y: b.expr_in_set(x, [y, _int(b, 3)]), lambda x, y: x in (y, 3)),
    (lambda b, x, y: b.expr_unary(UN_NOT, b.expr_in_set(x, [y, _int(b, 3)])),
     lambda x, y: x not in (y, 3)),
    (lambda b, x, y: b.expr_in_range(
        x, y, b.expr_binary(BIN_ADD, y, b.expr_const(3, False, 4))),
     lambda x, y: y <= x <= (y + 3) % 16),
], ids=["1:y", "y:12", "1:9-2", "y,3", "not y,3", "y:y+3 at 4 bits"])
def test_b107_membership(engine, build, holds):
    assert _wrong(engine, build, holds) == []


@engines
@pytest.mark.xfail(strict=True, reason="B107: a computed element wider than the "
                   "value is evaluated at the value's width, and wraps")
@pytest.mark.parametrize("build,holds", [
    (lambda b, x, y: b.expr_in_range(x, y, _plus(b, y, 3)), lambda x, y: y <= x <= y + 3),
    (lambda b, x, y: b.expr_in_set(x, [_plus(b, y, 3)]), lambda x, y: x == y + 3),
    (lambda b, x, y: b.expr_in_ranges(
        x, [(y, _plus(b, y, 3)), (_int(b, 1), _int(b, 2))]),
     lambda x, y: y <= x <= y + 3 or 1 <= x <= 2),
], ids=["range", "set", "ranges"])
def test_b107_wider_computed_element(engine, build, holds):
    assert _wrong(engine, build, holds) == []


def _ones(v):
    return bin(v).count("1")


@pytest.mark.parametrize("build,holds,cdcl", [
    (lambda b, x, y: b.expr_countones(b.expr_const(2), b.expr_binary(BIN_BAND, x, y)),
     lambda x, y: _ones(x & y) == 2, False),
    (lambda b, x, y: b.expr_countones(_plus(b, y, 1), x), lambda x, y: _ones(x) == y + 1,
     False),
    (lambda b, x, y: b.expr_binary(
        BIN_OR, b.expr_countones(b.expr_const(2), x), b.expr_binary(BIN_EQ, y, _int(b, 3))),
     lambda x, y: _ones(x) == 2 or y == 3, True),
    (lambda b, x, y: b.expr_unary(UN_NOT, b.expr_countones(b.expr_const(2), x)),
     lambda x, y: _ones(x) != 2, True),
], ids=["operand", "result", "or", "not"])
def test_b108_countones_in_an_expression(build, holds, cdcl):
    """AUTO solves them all. CDCL alone compiles $countones as an operand of a
    boolean operator, and refuses one of or equal to a computed value."""
    assert _wrong("auto", build, holds) == []
    if cdcl:
        assert _wrong("cdcl", build, holds) == []
        return
    with pytest.raises(CompileIncompleteError):
        _wrong("cdcl", build, holds)


# ---- B110: a bitwise-and with clause learning -----------------------------

@pytest.mark.parametrize("w", [8, 16, 64])
def test_b110_and_with_learning(w):
    """AUTO only: with engine="cdcl" learning is still slow here."""
    b = SolveProblemBuilder()
    for i in range(2):
        b.add_var(i, w, False, 0, -1 if w == 64 else (1 << w) - 1)
    b.add_constraint(b.expr_binary(
        BIN_EQ, b.expr_binary(BIN_BAND, b.expr_var(1), b.expr_var(0)), b.expr_const(31)))
    with SolveCtx(b.finalize()[0]) as ctx:
        for s in range(50):
            ctx.reset()
            assert ctx.solve(seed=s + 1, use_lcg=True, max_restarts=5) == SOLVE_OK
            assert ctx.get_value(0) & ctx.get_value(1) & ((1 << w) - 1) == 31
