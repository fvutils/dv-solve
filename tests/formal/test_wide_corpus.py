"""Wide-variable corpus: real-world constraint shapes and fuzz leftovers.

Files in ``smt2/wide_corpus/`` (see the README there):

  * ``sNN_<shape>_{sat,unsat}.smt2`` -- one constraint shape from the survey
    in docs/design/wide_vars_corpus.md (section 2, S1-S20), at 128/256 bits.
  * ``fuzz_wNNN_{sat,unsat}.smt2`` -- the wrap-around add/sub problems on
    which the CDCL wide path answered "unknown" (tests/formal/fuzz_wide_cdcl.py,
    seeds 1..300).

The expected answer is the file-name suffix (also checked against z3 when it
is on PATH). Each file runs three ways of dv-solve-smt2:

  * bitblast: ``--engine=bitblast``; must answer, and match.
  * cdcl-first: default engine with DV_WIDE_CDCL=1: CDCL on a short budget,
    then the bit-blaster; must answer every file, and match.
  * cdcl: ``--engine=cdcl`` with DV_NO_BITBLAST=1, so a refused compile
    answers "unknown" instead of quietly falling back to the bit-blaster.
    Must match; "unknown" is allowed (xfail) only for files listed in
    ``smt2/wide_corpus/cdcl_unknown.txt``. A listed file that CDCL now
    answers fails, so the list shrinks as C1/C2 land.

A sat answer's model (get-value) is checked by fixing every variable to its
value and re-solving with z3 (else the bit-blaster): it must stay sat.

Binary: $DVS_SMT2_BIN, else build/dv-solve-smt2, else build-dev/.
Files listed in cdcl_unknown.txt get only LISTED_TIMEOUT_S on CDCL, so a
listed file CDCL learns to answer slowly stays xfail; tests/formal/
fuzz_wide_cdcl.py remains the full-time check for the fuzz problems.
"""
from __future__ import annotations

import os
import re
import shutil
import subprocess
import tempfile
from pathlib import Path

import pytest

_REPO = Path(__file__).resolve().parents[2]
CORPUS = Path(__file__).resolve().parent / "smt2" / "wide_corpus"
TIMEOUT_S = 60.0
LISTED_TIMEOUT_S = 3.0


def _binary() -> Path | None:
    env = os.environ.get("DVS_SMT2_BIN")
    cands = [Path(env)] if env else [_REPO / "build" / "dv-solve-smt2",
                                      _REPO / "build-dev" / "dv-solve-smt2"]
    return next((c for c in cands if c.is_file()), None)


_BIN = _binary()
_Z3 = shutil.which("z3")
_FILES = sorted(CORPUS.glob("*.smt2"))


def _cdcl_unknown() -> set[str]:
    p = CORPUS / "cdcl_unknown.txt"
    if not p.is_file():
        return set()
    return {ln.split("#")[0].strip() for ln in p.read_text().splitlines()} - {""}


_CDCL_UNKNOWN = _cdcl_unknown()


def _run(args: list[str], text: str, env_extra: dict | None = None,
         timeout: float = TIMEOUT_S) -> str:
    env = dict(os.environ)
    env.pop("LD_LIBRARY_PATH", None)
    env.update(env_extra or {})
    with tempfile.NamedTemporaryFile("w", suffix=".smt2", delete=False) as f:
        f.write(text)
        path = f.name
    try:
        p = subprocess.run(args + [path], capture_output=True, text=True,
                           timeout=timeout, env=env)
        return p.stdout
    except subprocess.TimeoutExpired:
        return "timeout"
    finally:
        os.unlink(path)


def _status(out: str) -> str:
    first = out.strip().splitlines()[0].strip() if out.strip() else "error"
    return first if first in ("sat", "unsat", "unknown", "timeout") else "error"


def _solve(engine: str, text: str, timeout: float = TIMEOUT_S) -> str:
    if engine == "cdcl-first":   # default engine, wide problems try CDCL first
        return _run([str(_BIN)], text, {"DV_WIDE_CDCL": "1"}, timeout)
    extra = {"DV_NO_BITBLAST": "1"} if engine == "cdcl" else None
    return _run([str(_BIN), f"--engine={engine}"], text, extra, timeout)


def _model_holds(text: str, out: str) -> str | None:
    """None if the get-value model satisfies `text`, else why not."""
    vals = dict(re.findall(r"\(\s*([A-Za-z_][\w.]*)\s+(#[bx][0-9a-fA-F]+)\s*\)", out))
    names = re.findall(r"\(declare-const\s+(\S+)\s", text)
    missing = [n for n in names if n not in vals]
    if missing:
        return f"model lacks {missing}: {out!r}"
    body = re.sub(r"\((check-sat|get-value|get-model|exit)\b[^\n]*\n?", "", text)
    body += "".join(f"(assert (= {n} {vals[n]}))\n" for n in names)
    body += "(check-sat)\n"
    if _Z3:
        res = _status(_run([_Z3], body))
    else:
        res = _status(_solve("bitblast", body))
    return None if res == "sat" else f"model re-check answered {res}"


def _expected(f: Path) -> str:
    return f.stem.rsplit("_", 1)[1]


@pytest.mark.parametrize("smt2_file", _FILES, ids=[f.stem for f in _FILES])
def test_wide_corpus(smt2_file: Path):
    if _BIN is None:
        pytest.skip("dv-solve-smt2 binary not built")
    exp = _expected(smt2_file)
    assert exp in ("sat", "unsat"), f"name must end _sat/_unsat: {smt2_file.name}"
    text = smt2_file.read_text()
    if _Z3:
        z3 = _status(_run([_Z3], text))
        assert z3 == exp, f"z3 says {z3}, file name says {exp}"

    bb_out = _solve("bitblast", text)
    bb = _status(bb_out)
    assert bb == exp, f"bitblast answered {bb}, expected {exp}"
    if bb == "sat":
        why = _model_holds(text, bb_out)
        assert why is None, f"bitblast {why}"

    # CDCL first with the bit-blaster as retry (DV_WIDE_CDCL=1): a stall or a
    # refused compile escalates, so every file must be answered, listed or not.
    cf_out = _solve("cdcl-first", text)
    cf = _status(cf_out)
    assert cf == exp, f"cdcl-first answered {cf}, expected {exp}"
    if cf == "sat":
        why = _model_holds(text, cf_out)
        assert why is None, f"cdcl-first {why}"

    # A listed file gets LISTED_TIMEOUT_S: CDCL's own give-up on the fuzz
    # files takes ~10 s each, and a timeout counts as the listed unknown.
    listed = smt2_file.stem in _CDCL_UNKNOWN
    cdcl_out = _solve("cdcl", text, LISTED_TIMEOUT_S if listed else TIMEOUT_S)
    cdcl = _status(cdcl_out)
    if cdcl in ("unknown", "timeout") and listed:
        pytest.xfail(f"cdcl {cdcl} (listed in cdcl_unknown.txt)")
    assert cdcl == exp, f"cdcl answered {cdcl}, expected {exp}"
    if cdcl == "sat":
        why = _model_holds(text, cdcl_out)
        assert why is None, f"cdcl {why}"
    assert not listed, ("cdcl now answers this file: remove it from "
                        "cdcl_unknown.txt")
