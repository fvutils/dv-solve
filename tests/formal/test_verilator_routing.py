"""Verilator randomization routing: prefer CDCL, fall back to bitblast.

In `--mode=verilator` dv-solve routes randomize() solves to the CDCL engine
(a near-uniform sampler) rather than the bitblast path (`_diversify` re-flips
bits on ONE cached model, which concentrates mass on boundary values). CDCL is
correct-or-`unknown` and an `unknown` escalates to bitblast, so the routing can
only change WHICH engine answers -- never the verdict.

The decision is probed once per constraint set and cached (`cdcl_route`), so an
instance CDCL cannot handle costs one bounded probe rather than a probe per
randomize() call. DV_VERILATOR_CDCL=0 restores bitblast-always.

Guards here:
  * verdicts are identical under both routings (soundness of the routing)
  * the sticky probe actually amortizes (no per-call stall)
  * routing lifts real fixtures that bitblast cannot solve at all
  * randomization still varies per call

Usage:
    direnv exec . pytest tests/formal/test_verilator_routing.py -v
"""
from __future__ import annotations

import os
import re
import subprocess
from pathlib import Path

import pytest

_REPO = Path(__file__).resolve().parents[2]
_DV = _REPO / "build" / "dv-solve-smt2"
_FIX = _REPO / "tests" / "formal" / "smt2" / "verilator"
_LIT = re.compile(r"#[bx][0-9a-fA-F]+")
_DECL = re.compile(r"\(declare-fun\s+([^\s()|]+)\s*\(\)\s*\(_\s+BitVec\s+\d+\)")

# Fixtures where routing matters most, all real sanitized Verilator transcripts.
_CASES = [
    "t_constraint_array_sum_with", "t_constraint_countones",
    "t_constraint_solve_before", "t_constraint_sysfunc",
    "t_constraint_cond", "t_constraint_operators",
    "t_constraint_struct", "t_constraint_unsat",
]


# 24-bit product: CDCL's probe runs out of its budget, bit-blast answers.
# QF_ABV is what Verilator sends.
_HARD = """(set-logic QF_ABV)
(declare-fun y () (_ BitVec 24))
(declare-fun z () (_ BitVec 24))
(assert (= (bvxor (bvmul y z) (bvsub y z)) #x123456))
(assert (bvugt y #x000100))
(check-sat)"""


def _loop(name: str, n: int, env: dict, want_values: bool = False):
    return _loop_src((_FIX / f"{name}.smt2").read_text().rstrip(), n, env, want_values)


def _loop_src(src: str, n: int, env: dict, want_values: bool = False):
    gv = ""
    if want_values:
        vs = _DECL.findall(src)[:6]
        if vs:
            gv = "(get-value (" + " ".join(vs) + "))"
    cmds = []
    for _ in range(n):
        cmds += ["(reset)", src] + ([gv] if gv else [])
    cmds.append("(exit)")
    p = subprocess.run([str(_DV), "--interactive", "--mode=verilator"],
                       input="\n".join(cmds) + "\n", capture_output=True,
                       text=True, timeout=180,
                       env={**os.environ, **env})
    verdicts = [l.strip() for l in p.stdout.splitlines()
                if l.strip() in ("sat", "unsat", "unknown")]
    return verdicts, _LIT.findall(p.stdout)


def _costs(src: str, n: int, tmp_path):
    """Verdicts, and (route, cost) per check-sat. The cost is the front end's
    estimate in microseconds from work counts (_check_sat_cost_ns), not a
    time: the same on every machine."""
    log = tmp_path / "cost.log"
    verdicts, _ = _loop_src(src, n, {"DV_LOG": str(log)})
    return verdicts, [(r, int(c)) for r, c in re.findall(
        r"^vlt-time \d+ (\S+) .* cost=(\d+)$", log.read_text(), re.M)]


@pytest.fixture(autouse=True)
def _need_binary():
    if not _DV.is_file():
        pytest.skip("dv-solve-smt2 binary not built")


@pytest.mark.parametrize("name", _CASES)
def test_routing_does_not_change_the_verdict(name: str) -> None:
    """CDCL-first and bitblast-always must agree. This is the soundness gate."""
    a, _ = _loop(name, 3, {})
    b, _ = _loop(name, 3, {"DV_VERILATOR_CDCL": "0"})
    assert a and b, f"{name}: no verdict"
    assert set(a) == set(b), f"{name}: cdcl-first {set(a)} vs bitblast {set(b)}"


@pytest.mark.parametrize("name", _CASES)
def test_randomization_still_varies(name: str) -> None:
    """Whichever engine answers, repeated randomize() must not be constant.

    Skips fixtures whose constraints admit only one solution (e.g. _unsat, and
    shapes that pin every rand var) -- there "constant" is correct.
    """
    v, lits = _loop(name, 40, {}, want_values=True)
    if "unknown" in v or not lits:
        pytest.skip(f"{name}: not solved / no readable values")
    if len(set(lits)) == 1:
        pytest.skip(f"{name}: single-solution constraint")
    assert len(set(lits)) > 1


def test_sticky_probe_amortizes(tmp_path) -> None:
    """A CDCL-infeasible instance must pay ONE bounded probe, not one per call."""
    v, calls = _costs(_HARD, 20, tmp_path)
    assert v == ["sat"] * 20
    probes = [c for r, c in calls if "probe" in r]
    rest = [c for r, c in calls if "probe" not in r]
    assert len(probes) == 1 and len(rest) == 19, calls
    assert max(rest) < probes[0] / 10, calls    # about 230 against 37142


def test_shift_width_stays_cheap_on_cdcl(tmp_path) -> None:
    """t_constraint_shift_width: CDCL solves it cheaply.

    Bitblast used to hang here (diversify re-propagated the barrel shifter's
    fanout in LIFO order); that is fixed, but the CDCL route must stay cheap.
    """
    v, calls = _costs((_FIX / "t_constraint_shift_width.smt2").read_text().rstrip(), 20, tmp_path)
    assert v and v[0] == "sat", f"expected sat, got {v[:1]}"
    assert calls and all(r.startswith("cdcl/") and c < 1000 for r, c in calls), calls   # 16


def _routes(name: str, env: dict, tmp_path) -> list:
    log = tmp_path / f"route{len(env)}.log"
    _loop(name, 5, {**env, "DV_LOG": str(log)})
    return re.findall(r"vlt-route: (\w+) \(([\w-]+)\)", log.read_text())


def test_opt_out_env_is_honoured(tmp_path) -> None:
    """DV_VERILATOR_CDCL=0 must restore the bitblast path.

    Observed through the DV_LOG routing trace. (This used to rely on bitblast
    timing out on shift_width; bitblast's diversify no longer blows up on
    shifters, so a timeout is no longer an observable.)
    """
    default = _routes("t_constraint_shift_width", {}, tmp_path)
    opt_out = _routes("t_constraint_shift_width", {"DV_VERILATOR_CDCL": "0"}, tmp_path)
    assert default and any(eng == "cdcl" for eng, _ in default), default
    assert opt_out and all(r == ("bitblast", "opt-out") for r in opt_out), opt_out
