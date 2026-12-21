"""A comparison of variables wider than 128 bits, used as a value.

Such a variable is split into 64-bit limbs, and its own id is the lowest one's.
`p == (x == u)`, an ite condition and a gated `x == K` read the id as the whole
variable: they compared 64 bits, and with those equal and p false answered a
wrong unsat. And --mode=verilator answered sat with a wide constraint it had not
compiled, as nothing checked the model against it.
"""
from __future__ import annotations

import subprocess
from pathlib import Path

import pytest

_EXE = Path(__file__).resolve().parents[2] / "build" / "dv-solve-smt2"
pytestmark = pytest.mark.skipif(not _EXE.is_file(), reason="dv-solve-smt2 not built")

_DECL = ("(set-logic QF_BV)(declare-const x (_ BitVec {w}))(declare-const u (_ BitVec {w}))"
         "(declare-const p Bool)(declare-const n (_ BitVec 8))")
_LOW_EQUAL = ("(assert (= ((_ extract 63 0) x) (_ bv5 64)))"
              "(assert (= ((_ extract 63 0) u) (_ bv5 64)))")


def _run(body, w, mode):
    r = subprocess.run([str(_EXE), "--interactive", *mode], input=_DECL.format(w=w) + body,
                       capture_output=True, text=True, timeout=60)
    return r.stdout.split()


@pytest.mark.parametrize("mode", [[], ["--mode=verilator"]], ids=["default", "verilator"])
@pytest.mark.parametrize("w", [100, 129, 200, 256])
@pytest.mark.parametrize("term", [
    "(= p (= x u))",
    "(= p (not (distinct x u)))",
    "(= (_ bv5 8) (ite (= x u) (_ bv5 8) (_ bv7 8)))",
    "(= n (ite (= x u) (_ bv5 8) (_ bv7 8)))",
    "(=> (not p) (= x (_ bv5 {w})))",
])
def test_every_limb_counts(term, w, mode):
    term = term.format(w=w)
    forced = {"(= (_": "(assert true)", "(= n ": "(assert (= n (_ bv7 8)))"}.get(term[:5], "(assert (not p))")
    if term.startswith("(= (_"):
        term = term.replace("(= (_ bv5 8) (ite", "(= (_ bv7 8) (ite", 1)
    out = _run(_LOW_EQUAL + f"(assert {term}){forced}(check-sat)", w, mode)
    assert out == ["sat"]
    # x and u equal contradicts all but the last, which says x is 5.
    same = "(assert (= x u))"
    want = "sat" if term.startswith("(=> ") else "unsat"
    out = _run(_LOW_EQUAL + f"(assert {term}){forced}{same}(check-sat)", w, mode)
    assert out == [want]


@pytest.mark.parametrize("mode", [[], ["--mode=verilator"]], ids=["default", "verilator"])
@pytest.mark.parametrize("w", [65, 128, 256])
def test_a_constraint_left_uncompiled_is_not_a_sat(w, mode):
    out = _run("(assert (not (xor (bvult x u) (bvuge x u))))(check-sat)", w, mode)
    assert out == ["unsat"]
