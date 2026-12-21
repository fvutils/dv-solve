"""Incremental SMT-LIB2 protocol test.

Drives ``dv-solve-smt2`` over a pipe with the BMC unroll pattern:
push -> declare/assert new step -> check-sat -> pop.  Validates that
the solver gives correct answers across multiple push/pop cycles
and across check-sat-assuming.

Usage:
    direnv exec . pytest tests/formal/test_incremental_protocol.py -v
"""
from __future__ import annotations

import subprocess
from pathlib import Path

import pytest

_REPO_ROOT = Path(__file__).resolve().parents[2]
_DV_SOLVE = _REPO_ROOT / "build" / "dv-solve-smt2"


def _run_interactive(commands: str, timeout_s: float = 10.0) -> tuple[str, str, int]:
    """Pipe `commands` into dv-solve-smt2 interactive mode."""
    if not _DV_SOLVE.is_file():
        pytest.skip("dv-solve-smt2 binary not built")
    proc = subprocess.run(
        [str(_DV_SOLVE), "--interactive"],
        input=commands,
        capture_output=True,
        text=True,
        timeout=timeout_s,
    )
    return proc.stdout, proc.stderr, proc.returncode


def _results(stdout: str) -> list[str]:
    """Extract the sat/unsat/unknown lines from solver stdout."""
    return [
        line.strip()
        for line in stdout.splitlines()
        if line.strip() in ("sat", "unsat", "unknown")
    ]


def test_basic_push_pop():
    cmds = """
(set-logic QF_BV)
(declare-const x (_ BitVec 8))
(assert (bvuge x (_ bv42 8)))
(check-sat)
(push 1)
(assert (bvult x (_ bv50 8)))
(check-sat)
(pop 1)
(push 1)
(assert (bvuge x (_ bv200 8)))
(check-sat)
(pop 1)
(check-sat)
(exit)
"""
    out, _, _ = _run_interactive(cmds)
    assert _results(out) == ["sat", "sat", "sat", "sat"]


def test_push_pop_with_unsat():
    cmds = """
(set-logic QF_BV)
(declare-const x (_ BitVec 8))
(assert (bvuge x (_ bv200 8)))
(check-sat)
(push 1)
(assert (bvult x (_ bv50 8)))
(check-sat)
(pop 1)
(check-sat)
(exit)
"""
    out, _, _ = _run_interactive(cmds)
    assert _results(out) == ["sat", "unsat", "sat"]


@pytest.mark.parametrize("first", ["(xor true (= x (_ bv0 4)))",
                                   "(ite true true (bvugt x (_ bv3 4)))"])
def test_asserts_after_a_partly_compiled_check_are_enforced(first):
    # B58: when compile left part of the first problem uncompiled (validation
    # and escalation cover that), the frontend never marked the context
    # compiled, so every later assertion was silently dropped: `false`
    # answered sat. Found by the soundness campaign's incremental door.
    cmds = f"""
(set-logic QF_BV)
(declare-const x (_ BitVec 4))
(assert {first})
(check-sat)
(push 1)
(assert (= x (_ bv1 4)))
(assert (= x (_ bv2 4)))
(check-sat)
(pop 1)
(push 1)
(assert false)
(check-sat)
(pop 1)
(exit)
"""
    out, _, _ = _run_interactive(cmds)
    assert _results(out) == ["sat", "unsat", "unsat"]


def test_check_sat_assuming():
    cmds = """
(set-logic QF_BV)
(declare-const x (_ BitVec 8))
(declare-const p Bool)
(assert (bvuge x (_ bv42 8)))
(check-sat)
(check-sat-assuming (p))
(check-sat-assuming ((not p)))
(exit)
"""
    out, _, _ = _run_interactive(cmds)
    assert _results(out) == ["sat", "sat", "sat"]


def test_get_model():
    cmds = """
(set-logic QF_BV)
(declare-const x (_ BitVec 8))
(assert (bvuge x (_ bv42 8)))
(check-sat)
(get-model)
(exit)
"""
    out, _, _ = _run_interactive(cmds)
    assert "sat" in out
    assert "define-fun x" in out


def test_echo_and_get_info():
    cmds = """
(echo "hello")
(get-info :name)
(get-info :version)
(exit)
"""
    out, _, _ = _run_interactive(cmds)
    assert '"hello"' in out
    assert "dv-solve-smt2" in out


def test_bmc_style_unroll():
    """Drive a BMC-style unroll: push, assert per-step, check, pop, repeat."""
    cmds = """
(set-logic QF_BV)
(declare-const x (_ BitVec 8))
(assert (bvuge x (_ bv1 8)))
(check-sat)
(push 1)
(assert (bvule x (_ bv5 8)))
(check-sat)
(pop 1)
(push 1)
(assert (bvule x (_ bv10 8)))
(check-sat)
(pop 1)
(push 1)
(assert (bvuge x (_ bv200 8)))
(assert (bvule x (_ bv10 8)))
(check-sat)
(pop 1)
(check-sat)
(exit)
"""
    out, _, _ = _run_interactive(cmds)
    res = _results(out)
    assert res == ["sat", "sat", "sat", "unsat", "sat"], res


# ---------------------------------------------------------------------------
# B14 regression: an (assert) issued AFTER a (check-sat) must reach the solver.
#
# The bitblast engine reads fe->problem directly and, unlike CDCL, had no
# _flush_aux equivalent -- so post-first-solve asserts accumulated in the
# builder and were silently dropped, yielding a wrong `sat` on a problem the
# new assert had made unsatisfiable.  Found while evaluating Verilator PR#8042
# (UniGen2), whose model-enumeration loop depends entirely on this working.
# See docs/solver_bug_backlog.md B14.
# ---------------------------------------------------------------------------

def _run_with_args(commands: str, args: list[str], timeout_s: float = 20.0) -> str:
    if not _DV_SOLVE.is_file():
        pytest.skip("dv-solve-smt2 binary not built")
    proc = subprocess.run(
        [str(_DV_SOLVE), "--interactive", *args],
        input=commands, capture_output=True, text=True, timeout=timeout_s,
    )
    return proc.stdout


_B14_BODY = """(declare-fun a () (_ BitVec 3))
(assert (bvult a #b101))
(check-sat)
(assert (bvugt a #b110))
(check-sat)
(exit)
"""


@pytest.mark.parametrize("logic", ["QF_BV", "QF_ABV"])
@pytest.mark.parametrize("engine", ["cdcl", "bitblast", "auto"])
def test_b14_incremental_assert_reaches_solver(logic: str, engine: str) -> None:
    """`a < 5` then `a > 6` is unsat. Dropping the 2nd assert gives a wrong sat.

    Must hold on EVERY logic/engine pairing: real Verilator emits QF_ABV, which
    force-routes to bitblast -- the combination that was broken.
    """
    out = _run_with_args(f"(set-logic {logic})\n" + _B14_BODY, [f"--engine={engine}"])
    assert _results(out) == ["sat", "unsat"], (logic, engine, out)


def test_b14_blocking_clause_enumeration_yields_distinct_models() -> None:
    """The UniGen2 BSAT loop: check-sat / get-value / block, repeated.

    Before the fix the blocking clause was dropped and the solver returned the
    same model forever.  Enumerate the full 5-element domain of `a` and require
    every model to be distinct and the 6th query to be unsat.
    """
    cmds = ["(set-logic QF_ABV)",
            "(declare-fun a () (_ BitVec 3))",
            "(declare-fun b () (_ BitVec 3))",
            "(assert (bvult a #b101))",
            "(assert (= b #b000))"]
    # We cannot know offline which model comes back, so instead block all 5
    # legal values of `a` one at a time and require sat*5 then unsat -- which
    # only holds if every blocking clause actually reached the solver.
    for v in range(5):
        cmds += ["(check-sat)", "(get-value (a b))"]
        cmds.append(f"(assert (not (and (= a #b{v:03b}) (= b #b000))))")
    cmds += ["(check-sat)", "(exit)"]
    out = _run_with_args("\n".join(cmds) + "\n", [])
    res = _results(out)
    # The blocking clauses remove one candidate each; after all 5 the domain of
    # `a` under `a < 5` is exhausted.
    assert res == ["sat"] * 5 + ["unsat"], res


@pytest.mark.parametrize("width", [8, 65])
@pytest.mark.parametrize("cmds,expect", [
    ("(assert true)(check-sat)(push 1)(assert false)(check-sat)(pop 1)(check-sat)",
     ["sat", "unsat", "sat"]),
    ("(push 1)(assert (= x (_ bv1 {w})))(push 1)(assert (= x (_ bv2 {w})))(pop 1)(check-sat)",
     ["sat"]),
    ("(push 1)(assert (= x (_ bv1 {w})))(check-sat)(push 1)(assert (= x (_ bv2 {w})))"
     "(check-sat)(pop 1)(check-sat)(pop 1)(assert (= x (_ bv2 {w})))(check-sat)",
     ["sat", "unsat", "sat", "sat"]),
    ("(push 2)(assert (= x (_ bv3 {w})))(pop 2)(assert (= x (_ bv4 {w})))(check-sat)", ["sat"]),
])
def test_push_pop_with_wide_variables(width, cmds, expect):
    # B63: with a variable wider than 64 bits there is no CDCL context (bitblast
    # only). push failed and recorded no scope, or checkpointed a context that
    # was never compiled, and pop left the popped assertions in the builder the
    # bitblast path solves: a popped `false` answered unsat. Width 8 is the
    # CDCL-context control. Found by the nightly campaign's wide mode.
    out, _, _ = _run_interactive(
        f"(set-logic QF_BV)(declare-const x (_ BitVec {width})){cmds.format(w=width)}(exit)")
    assert _results(out) == expect


@pytest.mark.parametrize("width", [8, 65, 128])
def test_assumptions_with_wide_variables(width):
    # An assertion the CDCL context could not take (a wide variable, after a
    # compile) made that one check answer unknown before bit-blasting the rest.
    out, _, _ = _run_interactive(
        f"(set-logic QF_BV)(declare-const x (_ BitVec {width}))(declare-const p Bool)"
        f"(push 1)(assert (= x (_ bv1 {width})))(check-sat)"
        f"(push 1)(assert (=> p (= x (_ bv2 {width}))))"
        "(check-sat-assuming (p))(check-sat-assuming ((not p)))(pop 1)"
        "(check-sat-assuming (p))(exit)")
    assert _results(out) == ["sat", "unsat", "sat", "sat"]


def test_assumption_when_cdcl_cannot_compile_a_wide_problem():
    out, _, _ = _run_interactive(
        "(set-logic QF_BV)(declare-const y (_ BitVec 128))(declare-const z (_ BitVec 128))"
        "(declare-const q Bool)(assert (=> q (= y (bvadd z z))))(assert (= y (_ bv1 128)))"
        "(check-sat-assuming (q))(check-sat-assuming ((not q)))(check-sat)(exit)")
    assert _results(out) == ["unsat", "sat", "sat"]


@pytest.mark.parametrize("cap", [None, "64"])
@pytest.mark.parametrize("width", [8, 65, 128])
@pytest.mark.parametrize("cmds,expect", [
    ("(push 1)(check-sat)(assert (not (= x x)))(check-sat-assuming (p))(pop 1)(check-sat)",
     ["sat", "unsat", "sat"]),
    ("(push 1)(check-sat)(assert (not (= x x)))(push 1)(pop 1)(pop 1)(check-sat-assuming (p))",
     ["sat", "sat"]),
    ("(push 1)(assert (=> p (bvult x x)))(check-sat)(pop 1)(check-sat-assuming (p))",
     ["sat", "sat"]),
    ("(assert (bvult x y))(push 1)(push 1)(assert (= x y))(check-sat)(pop 1)(check-sat)"
     "(assert (= y (_ bv0 {w})))(check-sat)(pop 1)(check-sat)", ["unsat", "sat", "unsat", "sat"]),
])
def test_pop_of_the_scope_a_wide_problem_was_compiled_in(monkeypatch, cmds, expect, width, cap):
    # The push took no checkpoint of a wide problem; the check inside the scope
    # compiled a context, and the pop left the popped assertions in it: a wrong
    # unsat. cap: the same past the builder's retention cap.
    if cap:
        monkeypatch.setenv("DV_RETAIN_MAX_BYTES", cap)
    out, _, _ = _run_interactive(
        f"(set-logic QF_BV)(declare-const x (_ BitVec {width}))(declare-const y (_ BitVec {width}))"
        f"(declare-const p Bool){cmds.format(w=width)}(exit)")
    assert _results(out) == expect


_H = ("(set-logic QF_BV)(declare-fun x () (_ BitVec 4))(declare-fun y () (_ BitVec 4))"
      "(declare-fun c () (_ BitVec 3))")


@pytest.mark.parametrize("script,want", [
    # B71: the second push met the conflict as it flushed `x == 4`, failed,
    # and the pop then removed the scope holding `x == 4`.
    ("(assert (= x #x3))(push 1)(assert (= x #x4))(push 1)(pop 1)(check-sat)", ["unsat"]),
    ("(assert (= x y))(push 1)(assert (not (= x y)))(push 2)(pop 1)(check-sat)"
     "(pop 1)(check-sat)(pop 1)(check-sat)", ["unsat", "unsat", "sat"]),
    ("(assert (= x #x3))(push 1)(assert (= y #x4))(push 1)(assert (= y #x5))(check-sat)"
     "(pop 1)(check-sat)", ["unsat", "sat"]),
])
def test_push_after_conflicting_assert_keeps_the_scope(script, want):
    out, _, _ = _run_interactive(_H + script)
    assert _results(out) == want


@pytest.mark.parametrize("script", [
    # B72: after a compile with internal vars (the ite), two declarations got
    # the same var id, so z != w was z != z.
    "(assert (not (= x (ite (= c #b001) y x))))(check-sat)"
    "(declare-fun z () (_ BitVec 8))(declare-fun w () (_ BitVec 8))"
    "(assert (not (= z w)))(check-sat)",
    "(assert (not (= x (ite (= c #b001) y x))))(push 1)"
    "(declare-fun z () (_ BitVec 8))(declare-fun w () (_ BitVec 8))"
    "(assert (bvult z w))(check-sat)",
    "(assert (not (= x (ite (= c #b001) y x))))(push 1)"
    "(declare-fun S () (Array (_ BitVec 3) (_ BitVec 8)))(declare-fun i () (_ BitVec 3))"
    "(declare-fun j () (_ BitVec 3))(assert (not (= (select S i) (select S j))))(check-sat)",
])
def test_declarations_after_a_compile_get_distinct_ids(script):
    out, _, _ = _run_interactive(_H.replace("QF_BV", "QF_ABV") + script)
    assert _results(out)[-1] == "sat"


@pytest.mark.parametrize("script,want", [
    # B87: a >64-bit declaration after the CDCL compile made the next push's
    # flush fail; push returned without a scope, and the pop removed the
    # enclosing one with `x == 7` -- `sat`.
    ("(check-sat)(push 1)(assert (= x #x7))(declare-fun q () (_ BitVec 70))"
     "(push 1)(pop 1)(assert (= x #x8))(check-sat)", ["sat", "unsat"]),
    ("(check-sat)(push 1)(declare-fun q () (_ BitVec 70))(push 1)"
     "(assert (= ((_ extract 3 0) q) x))(pop 1)(assert (= x #x1))(check-sat)"
     "(pop 1)(assert (= x #x2))(check-sat)(assert (= x #x1))(check-sat)", ["sat", "sat", "sat", "unsat"]),
])
def test_push_after_a_wide_declaration_keeps_the_scope(script, want):
    out, err, _ = _run_interactive(_H + script)
    assert _results(out) == want, err
    assert "underflow" not in out


@pytest.mark.parametrize("script,want", [
    # Bit-blast session (fw-hdl plan piece 6.1): one instance across the
    # check-sats, scopes as selectors, ids reused after a pop.
    ("(declare-fun w () (_ BitVec 70))(assert (= x ((_ extract 3 0) w)))(check-sat)"
     "(push 1)(declare-fun v () (_ BitVec 4))(assert (= v #x5))(assert (= x v))(check-sat)"
     "(pop 1)(declare-fun u () (_ BitVec 8))(assert (= ((_ extract 3 0) u) x))"
     "(assert (not (= x #x5)))(check-sat)(push 1)(assert (= x #x5))(check-sat)(pop 1)(check-sat)",
     ["sat", "sat", "sat", "unsat", "sat"]),
    # A variable declared before a push and defined inside it is free again
    # after the pop.
    ("(declare-fun w () (_ BitVec 70))(declare-fun v () (_ BitVec 8))(check-sat)(check-sat)"
     "(push 1)(assert (= v #x05))(check-sat)(pop 1)(assert (= v #x06))(check-sat)",
     ["sat", "sat", "sat", "sat"]),
])
def test_bitblast_session_scopes(script, want):
    out, err, _ = _run_interactive(_H + script)
    assert _results(out) == want, err


_HB = _H + "(declare-fun b () Bool)(declare-fun p () Bool)"


@pytest.mark.parametrize("script,want", [
    # B89: `p == (not (x < 3))` is not compiled; check-sat-assuming had no
    # validation net and answered sat with x = 4 (the model check made it
    # `unknown`).
    ("(assert (= p (not (bvult x #x3))))(check-sat-assuming ((not p)))", ["sat"]),
    ("(assert (= p (not (bvult x #x3))))(assert (= x #x1))(check-sat-assuming (p))", ["unsat"]),
    # B88: an unsat compile kept its context uncompiled, then served it.
    ("(assert (bvult x x))(push 1)(check-sat-assuming (b))(check-sat-assuming (b))",
     ["unsat", "unsat"]),
    # ... and a flush conflict was forgotten by the next check-sat-assuming,
    # but goes with its scope.
    ("(push 1)(assert (bvugt y y))(check-sat-assuming (b))(check-sat-assuming (b))"
     "(pop 1)(check-sat-assuming (b))", ["unsat", "unsat", "sat"]),
    # ... and push flushed into a context holding the last model.
    ("(push 1)(check-sat)(assert p)(push 1)(check-sat-assuming (b))", ["sat", "sat"]),
])
def test_check_sat_assuming_cdcl(script, want):
    out, err, _ = _run_interactive(_HB + script)
    assert _results(out) == want, err


@pytest.mark.parametrize("script,want", [
    ("(assert (bvult x x))(push 1)(check-sat-assuming (b))(check-sat-assuming (b))",
     ["unsat", "unsat"]),
    ("(push 1)(assert (bvugt y y))(check-sat-assuming (b))(check-sat-assuming (b))"
     "(pop 1)(check-sat-assuming (b))", ["unsat", "unsat", "sat"]),
])
def test_check_sat_assuming_cdcl_without_the_net(script, want, monkeypatch):
    """B88 without the validation net and the escalation behind it: the
    context's own record of the conflict must answer."""
    monkeypatch.setenv("DV_VALIDATE_MODEL", "0")
    monkeypatch.setenv("DV_CHECK_MODEL", "0")
    out, err, _ = _run_interactive(_HB + script)
    assert _results(out) == want, err


def test_check_sat_assuming_wide_uses_the_session():
    """Assumptions over a >64-bit design answer from the bit-blast session
    (they used to be `unknown`), and get-unsat-assumptions has its core."""
    out, err, _ = _run_interactive(
        "(set-option :produce-models true)(set-logic QF_BV)"
        "(declare-fun s () (_ BitVec 80))(declare-fun p1 () Bool)(declare-fun p2 () Bool)"
        "(assert (= p1 (= ((_ extract 7 0) s) #x05)))(assert (= p2 (= ((_ extract 7 0) s) #x06)))"
        "(check-sat-assuming (p1))(get-value (((_ extract 7 0) s)))"
        "(check-sat-assuming (p1 p2))(get-unsat-assumptions)"
        "(check-sat-assuming (p2 (not p1)))(get-value (((_ extract 7 0) s)))(check-sat)")
    assert _results(out) == ["sat", "unsat", "sat", "sat"], err
    assert "#b00000101" in out and "(p1 p2)" in out and "#b00000110" in out


_CDCL_SEQ = "(set-option :produce-models true)(set-logic QF_BV)" \
            "(declare-fun a () (_ BitVec {w}))(declare-fun b () (_ BitVec {w}))"


@pytest.mark.parametrize("w", [4, 40])
@pytest.mark.parametrize("script, want, value", [
    # A bound an incremental assert sets at the root was dropped by the next
    # reset: the second check-sat solved without (= a 5) (B93).
    ("(assert (bvult a b))(check-sat)(assert (= a (_ bv5 {w})))(check-sat)(check-sat)",
     ["sat", "sat", "sat"], 5),
    ("(push 1)(check-sat)(pop 1)(assert (= a (_ bv5 {w})))(check-sat)"
     "(assert (bvult a b))(check-sat)", ["sat", "sat", "sat"], 5),
    ("(assert (bvule a b))(check-sat)(assert (distinct a (_ bv0 {w})))"
     "(assert (distinct a (_ bv1 {w})))(check-sat)(check-sat)", ["sat", "sat", "sat"], None),
    # A flush that met a root conflict in a live scope was forgotten by the
    # next check-sat in that scope (B92).
    ("(check-sat)(push 1)(assert (distinct a a))(check-sat)(assert (= a (_ bv1 {w})))(check-sat)"
     "(pop 1)(check-sat)", ["sat", "unsat", "unsat", "sat"], None),
])
def test_cdcl_incremental_without_the_net(w, script, want, value, monkeypatch):
    """CDCL incremental asserts, with no model check or validation to catch
    a context that lost one."""
    monkeypatch.setenv("DV_ENGINE", "cdcl")
    monkeypatch.setenv("DV_VALIDATE_MODEL", "0")
    monkeypatch.setenv("DV_CHECK_MODEL", "0")
    out, err, _ = _run_interactive(_CDCL_SEQ.format(w=w) + script.format(w=w)
                                   + "(get-value (a))")
    assert _results(out) == want, err
    if value is not None:
        assert f"#b{value:0{w}b}" in out, out
    elif want[-1] == "sat" and "distinct a (_ bv1" in script:
        assert f"#b{0:0{w}b}" not in out and f"#b{1:0{w}b}" not in out, out


def test_get_model_wide_values():
    """get-model printed the low 64 bits of a wider variable (B90)."""
    out, err, _ = _run_interactive(
        "(set-option :produce-models true)(set-logic QF_BV)"
        "(declare-fun x () (_ BitVec 100))(assert (= x (bvnot (_ bv0 100))))"
        "(check-sat)(get-model)")
    assert "(define-fun x () (_ BitVec 100) #b" + "1" * 100 + ")" in out, out + err


def test_quoted_and_simple_symbols_are_one_symbol():
    """|c| and c name the same symbol (SMT-LIB 2.6 §3.1); a get-value key
    echoes as written. A user name may look like an internal one (B91)."""
    out, err, _ = _run_interactive(
        "(set-option :produce-models true)(set-logic QF_BV)"
        "(declare-fun |c| () (_ BitVec 4))(declare-fun a () (_ BitVec 8))"
        "(assert (= (ite (bvult a #x05) a #x07) #x07))"
        "(declare-fun __aux2 () (_ BitVec 4))(declare-fun |a b| () Bool)"
        "(assert (= c #x3))(assert (= __aux2 |c|))(assert |a b|)"
        "(check-sat)(get-value (|c| c (bvadd |c| #x1) __aux2 |a b|))(get-model)")
    assert _results(out) == ["sat"], err
    assert "((|c| #b0011)" in out and "(c #b0011)" in out and "((bvadd |c| #x1) #b0100)" in out, out
    assert "(__aux2 #b0011)" in out and "(|a b| true)" in out, out
    assert "(define-fun __aux2 () (_ BitVec 4) (_ bv3 4))" in out, out
    assert "\\aux" not in out, out
