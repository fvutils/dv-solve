"""Entries of docs/solver_bug_backlog.md that no longer reproduce, kept so.

Each test names its entry. Builder problems run on AUTO and on CDCL; SMT-LIB2
scripts run in the default engine, with ``--engine=cdcl`` and in Verilator mode.
"""
import itertools
import subprocess
from pathlib import Path

import pytest

from dv_solve.builder import SolveProblemBuilder
from dv_solve.ctx import CompileUnsatError, SolveCtx, SOLVE_OK, SOLVE_UNSAT
from dv_solve.problem import (
    BIN_AND, BIN_BAND, BIN_EQ, BIN_LT, BIN_MOD)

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
