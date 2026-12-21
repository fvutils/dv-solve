"""Fidelity of the randomize() drivers (tests/perf/vlt_protocol.py) to real
Verilator: a simulation is compiled and run with z3 behind a logging wrapper,
and the driver must say to the solver what it said.

Verilator's protocol changed when UniGen2 became its default sampler, so each
driver is checked against the versions it models:

- **5.054 and later** (what ivpm installs), `Session5055`: exact. The class is
  seeded with srandom() and the driver uses the same generator, so every byte
  sent and every value returned must be equal. A release that changes the
  protocol fails here; that is the signal to update the driver.
- **Before that** (5.046, which the perf runs pin), `Session`: the same commands
  in the same order, with each XOR-hash assert reduced to its shape (the hash
  bit and the number of bits it covers), and for `a < b` the same distribution
  of values (two-sample chi-square on each variable's marginal).

The Verilator is the one tests.perf.tools finds: the pinned one if fetched
(DVS_PERF_TOOLS), else packages/verilator. Tests for the other protocol skip.
Needs a C++ compiler and z3.
"""
from __future__ import annotations

import os
import random
import re
import shutil
import subprocess
from collections import Counter

import pytest

# tests.perf measures child CPU time with the POSIX-only resource module.
pytest.importorskip("resource")

from tests.perf import tools, vlt_protocol
from tests.perf.rand_benches import Bench

N = 2000

_A_LT_B_SV = """
class C;
  rand bit [5:0] a;
  rand bit [5:0] b;
  constraint c { a < b; }
endclass
module t;
  initial begin
    C c = new;
    for (int i = 0; i < %d; i++) begin
      if (!c.randomize()) $display("FAIL");
      $display("V %%0d %%0d", c.a, c.b);
    end
    $finish;
  end
endmodule
"""

_ADDR_SV = """
class C;
  rand bit [31:0] addr;
  constraint c { addr[1:0] == 0; addr >= 32'h1000_0000; addr < 32'h5000_0000; }
endclass
module t;
  initial begin
    C c = new;
    for (int i = 0; i < %d; i++) begin
      if (!c.randomize()) $display("FAIL");
      $display("V %%0d", c.addr);
    end
    $finish;
  end
endmodule
"""


def _tool(name):
    try:
        return tools.path(name)
    except Exception:
        return None


_VLT, _Z3 = _tool("verilator"), _tool("z3")
_VERSION = tools.version("verilator") if _VLT else None
_HAVE = bool(_VERSION and _Z3 and shutil.which("c++"))
# The perf job sets DVS_REQUIRE_FIDELITY: there a skip would let unverified
# swizzle numbers through, so a missing tool is a failure instead.
_REQUIRED = bool(os.environ.get("DVS_REQUIRE_FIDELITY"))
pytestmark = pytest.mark.skipif(not _HAVE and not _REQUIRED,
                                reason="needs Verilator, a C++ compiler and z3")
_UNIGEN2 = _HAVE and tuple(int(x) for x in _VERSION.split(".")[:2]) >= (5, 54)
_hash_protocol = pytest.mark.skipif(_UNIGEN2, reason=f"Verilator {_VERSION} samples with UniGen2")
_unigen2_protocol = pytest.mark.skipif(_HAVE and not _UNIGEN2,
                                       reason=f"Verilator {_VERSION} predates UniGen2")


@pytest.fixture(autouse=True)
def _tools_present():
    assert _HAVE, "the fidelity test needs Verilator, a C++ compiler and z3"


def _real(tmp_path, sv: str, n: int) -> tuple:
    """Compile and run `sv` with real Verilator + z3: (transcript, value rows)."""
    (tmp_path / "t.sv").write_text(sv % n)
    subprocess.run([str(_VLT), "--binary", "-Wno-fatal", "-Wno-lint", "--Mdir",
                    str(tmp_path / "obj"), "-o", "sim", str(tmp_path / "t.sv")],
                   check=True, capture_output=True)
    log = tmp_path / "trans.smt2"
    wrap = tmp_path / "solver.sh"
    wrap.write_text(f'#!/bin/sh\ntee -a "{log}" | "{_Z3}" -in\n')
    wrap.chmod(0o755)
    out = subprocess.run([str(tmp_path / "obj" / "sim")], capture_output=True, text=True,
                         env={**os.environ, "VERILATOR_SOLVER": str(wrap)}, check=True)
    rows = [tuple(int(x) for x in ln.split()[1:]) for ln in out.stdout.splitlines()
            if ln.startswith("V ")]
    assert "FAIL" not in out.stdout
    return log.read_text(encoding="utf-8"), rows


_HASH = re.compile(r"\(assert \(= #b[01] \(bvxor((?: \(\(_ extract \d+ \d+\) [\w.]+\))+)\)\)\)")


def _shape(transcript: str) -> list:
    """Per randomize(): its commands, constraint text and hash bits abstracted."""
    calls, cur = [], []
    for ln in transcript.splitlines():
        ln = ln.strip()
        if not ln:
            continue
        m = _HASH.fullmatch(ln)
        if m:
            cur.append(f"HASH/{m.group(1).count('extract')}")
        elif ln.startswith("(assert "):
            cur.append("ASSERT")
        else:
            cur.append(ln)
        if ln == "(reset)":
            calls.append(tuple(cur))
            cur = []
    if "(check-sat)" in cur:
        # Verilator's last (reset) is still in its stream buffer when the
        # simulation exits, so the last call ends without one.
        calls.append(tuple(cur) + ("(reset)",))
    return calls[1:]                     # [0] is getSolver()'s liveness probe


def _driver(bench: Bench, n: int) -> tuple:
    log, rows = [], []
    s = vlt_protocol.Session([_Z3, "-in"], bench.widths, bench.smt_vlt(), log=log)
    rng = random.Random(1)
    try:
        for _ in range(n):
            m, _ = s.randomize(rng)
            rows.append(tuple(m[k] for k in bench.names))
    finally:
        s.close()
    return "".join(log), rows


def _same_commands(real: str, ours: str, n_asserts: tuple):
    rs, os_ = _shape(real), _shape(ours)
    assert len(rs) == len(os_)
    for r, o in zip(rs, os_):
        # The constraint asserts differ in number (each side's encoding);
        # everything else, including each hash's width, must match. The number
        # of hash rounds depends on z3's answers, so it may differ per call.
        def norm(c, k):
            out, seen = [], 0
            for x in c:
                if x == "ASSERT":
                    seen += 1
                    if seen == 1:
                        out.append("ASSERTS")
                    continue
                out.append(x)
            assert seen == k
            return out
        rn, on = norm(r, n_asserts[0]), norm(o, n_asserts[1])
        cut = lambda c: c[:c.index("(check-sat)") + 1]        # noqa: E731
        assert cut(rn) == cut(on)
        hashes = lambda c: {x for x in c if x.startswith("HASH/")}   # noqa: E731
        assert hashes(rn) == hashes(on)
        assert rn[-1] == on[-1] == "(reset)"


def _two_sample_p(xs: list, ys: list) -> float:
    from scipy.stats import chi2_contingency
    keys = sorted(set(xs) | set(ys))
    cx, cy = Counter(xs), Counter(ys)
    return float(chi2_contingency([[cx[k] for k in keys], [cy[k] for k in keys]])[1])


@_hash_protocol
def test_a_lt_b_commands_and_distribution(tmp_path):
    real_log, real_rows = _real(tmp_path, _A_LT_B_SV, N)
    ours_log, our_rows = _driver(Bench("a_lt_b"), N)
    _same_commands(real_log, ours_log, (1, 1))
    assert len(real_rows) == len(our_rows) == N
    for i in range(2):                   # a, b marginals
        p = _two_sample_p([r[i] for r in real_rows], [r[i] for r in our_rows])
        assert p > 0.001, f"variable {i}: real Verilator and the driver differ (p={p:.2g})"


@_hash_protocol
def test_wide_hash_commands(tmp_path):
    real_log, _ = _real(tmp_path, _ADDR_SV, 20)
    ours_log, _ = _driver(Bench("addr_aligned"), 20)
    # Verilator splits `addr[1:0] == 0, lo <= addr < hi` into three asserts,
    # as the benchmark does.
    _same_commands(real_log, ours_log, (3, 3))
    assert "HASH/16" in "".join(_shape(ours_log)[0])


_SEEDED_SV = """
class C;
%s
endclass
module t;
  initial begin
    C c = new;
    c.srandom(%d);
    for (int i = 0; i < %%d; i++) begin
      if (!c.randomize()) $display("FAIL");
      $display("V %s", %s);
    end
    $finish;
  end
endmodule
"""

# One per path through UniGen2, by the size of the solution space:
_EXACT = {
    # enumerated whole (at most 60 solutions)
    "tiny": ({"a": 4, "b": 4}, "a < b; b < 6;", 60),
    # XORs cut out cells of a countable size
    "hashed": ({"a": 6, "b": 6}, "a < b;", 200),
    # too large to count: 10 XORs, and each solution pushed off the last one
    "large": ({"addr": 32, "kind": 3, "len": 9},
              "addr[1:0] == 0; addr >= 32'h1000_0000; len inside {[1:256]}; kind != 5;", 40),
    # a value wider than 64 bits
    "wide": ({"k": 2, "w": 100}, "w[7:0] == 8'h5a; k != 0;", 40),
}


@_unigen2_protocol
@pytest.mark.parametrize("seed", [1, 7])
@pytest.mark.parametrize("name", sorted(_EXACT))
def test_unigen2_commands_and_values_are_exact(tmp_path, name, seed):
    widths, cons, n = _EXACT[name]
    decl = "\n".join(f"  rand bit [{w - 1}:0] {v};" for v, w in widths.items())
    sv = _SEEDED_SV % (decl + f"\n  constraint c {{ {cons} }}", seed,
                       " ".join(["%%0d"] * len(widths)), ", ".join(f"c.{v}" for v in widths))
    real_log, real_rows = _real(tmp_path, sv, n)
    # Verilator's encoding of the constraints is its own: take it from the log.
    first = real_log.split("(reset)\n")[1].split("(check-sat)")[0]
    text = re.findall(r"^\(assert \(= #b1 (.*)\)\)$", first, re.M)
    assert text

    log, rows = [], []
    s = vlt_protocol.Session5055([_Z3, "-in"], widths, text, log=log)
    rng = vlt_protocol.VlRNG(seed)
    try:
        for _ in range(n):
            m, _ = s.randomize(rng)
            rows.append(tuple(m[v] for v in widths))
    finally:
        s.close()
    ours, real = "".join(log).splitlines(), real_log.splitlines()
    for i, (o, r) in enumerate(zip(ours, real)):
        assert o == r, f"line {i + 1}"
    assert len(ours) == len(real)
    assert rows == real_rows
