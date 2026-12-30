"""No cutoff in a solve reads the clock, so a seed gives the same values anywhere.

A search stopped by a wall-clock limit answers, or hands over to the other
engine, at a point that depends on the machine's speed and load: the same seed
then gives other values. Every limit counts work instead
(docs/deterministic_routing_plan.md).
"""
from __future__ import annotations

import os
import re
import shutil
import subprocess
import sys
from pathlib import Path

import pytest

_ROOT = Path(__file__).resolve().parents[2]
_EXE = _ROOT / "build" / "dv-solve-smt2"
_SRC = _ROOT / "src" / "c"

# Who may read the clock, and what for. None of it decides anything.
_REPORTING = {
    "dvs_bbsolver.c": "DV_BB_STATS and DV_LOG times",
    "dvs_contradiction.c": "elapsed_sec",
    "dvs_costguided.c": "elapsed_sec",
    "dvs_oracle.c": "the solve time given to the oracle report",
    "dvs_oracle_core.c": "waiting for an external reference solver",
    "dvs_placement.c": "elapsed_sec",
    "smt2/smt2_frontend.c": "DV_LOG times and the DV_VLT_STALL_US test hook",
    "smt2/smt2_main.c": "--stats",
}

# A clock that leaps hours, at random, between any two reads.
_FAKE_CLOCK = r"""
#include <time.h>
#include <sys/time.h>
static long now = 1000000;
static unsigned s = 12345;
static long next(void) { s = s * 1103515245u + 12345u; return now += (s >> 16) % 20000; }
int clock_gettime(clockid_t c, struct timespec *t) { (void)c; t->tv_sec = next(); t->tv_nsec = 0; return 0; }
int gettimeofday(struct timeval *t, void *z) { (void)z; t->tv_sec = next(); t->tv_usec = 0; return 0; }
time_t time(time_t *p) { time_t v = next(); if (p) *p = v; return v; }
"""


def test_only_reporting_reads_the_clock():
    pat = re.compile(r"\b(clock_gettime|gettimeofday|clock|time)\s*\(\s*(CLOCK_|NULL|&|\))")
    found = {p.relative_to(_SRC).as_posix() for p in _SRC.rglob("*.c")
             if not {"sat", "compat"} & set(p.relative_to(_SRC).parts)
             and pat.search(p.read_text(encoding="utf-8", errors="replace"))}
    assert found <= set(_REPORTING), "new clock reads: %s" % sorted(found - set(_REPORTING))


def _solve(script, args=(), **env):
    e = {k: v for k, v in os.environ.items() if not k.startswith("DV_")}
    return subprocess.run([str(_EXE), *args], input=script, capture_output=True, text=True,
                          timeout=120, env=dict(e, **env))


needs_exe = pytest.mark.skipif(not _EXE.is_file(), reason="dv-solve-smt2 not built")

_VARS = "(declare-const y (_ BitVec {w}))(declare-const z (_ BitVec {w}))"
_NE, _EQ = "(assert (not (= z y)))", "(assert (= z y))"

# A CDCL answer, one search that exhausts its budget and hands over to the
# bit-blaster, and values drawn after it.
_SCRIPTS = {
    "eq_against_ne": _VARS.format(w=33) + _NE + "(check-sat)(get-value (y z))(push 1)" + _EQ
                     + "(check-sat)(pop 1)(check-sat)(get-value (y z))",
    "product": "(declare-const y (_ BitVec 24))(declare-const z (_ BitVec 24))"
               "(assert (= (bvxor (bvmul y z) (bvsub y z)) #x123456))(assert (bvugt y #x000100))"
               "(check-sat)(get-value (y z))(assert (bvugt z #x000100))(check-sat)(get-value (y z))",
}


@needs_exe
@pytest.mark.skipif(sys.platform != "linux" or not shutil.which("cc"), reason="needs LD_PRELOAD")
@pytest.mark.parametrize("name", sorted(_SCRIPTS))
@pytest.mark.parametrize("args", [(), ("--mode=verilator",)], ids=["default", "verilator"])
def test_a_leaping_clock_changes_nothing(tmp_path, name, args):
    (tmp_path / "clk.c").write_text(_FAKE_CLOCK)
    so = tmp_path / "clk.so"
    subprocess.run(["cc", "-shared", "-fPIC", "-o", str(so), str(tmp_path / "clk.c")], check=True)
    script = "(set-option :produce-models true)(set-logic QF_BV)" + _SCRIPTS[name]
    real = _solve(script, args)
    assert "sat" in real.stdout and "unknown" not in real.stdout, real.stdout + real.stderr
    assert _solve(script, args, LD_PRELOAD=str(so)).stdout == real.stdout


@needs_exe
@pytest.mark.parametrize("w", [16, 33, 64, 128, 300])
@pytest.mark.parametrize("args", [(), ("--mode=verilator",)], ids=["default", "verilator"])
@pytest.mark.parametrize("check", ["(check-sat)", "(check-sat-assuming (p))"])
def test_equality_against_disequality_added_later(w, args, check):
    """`y == z` added after `y != z` was compiled: CDCL refutes it one value at a
    time, 340000 conflicts and 10 s in Verilator mode, unless its budget is
    bounded. DV_LOG reports the conflicts of a search that gave up."""
    r = _solve("(set-logic QF_BV)(declare-const p Bool)" + _VARS.format(w=w) + _NE
               + "(check-sat)(push 1)" + _EQ + check, args, DV_LOG="1")
    out = [l for l in r.stdout.split() if l in ("sat", "unsat", "unknown")]
    assert out == ["sat", "unsat"], r.stdout + r.stderr
    conflicts = [int(n) for n in re.findall(r"conflicts=(\d+)", r.stderr)]
    assert max(conflicts, default=0) < 5000, r.stderr
