"""Time each wide-variable corpus file on CDCL and on the bit-blaster (item A4).

    python3 tests/perf/wide_corpus_bench.py run --bin build-dev/dv-solve-smt2 --out wide.json
    python3 tests/perf/wide_corpus_bench.py compare A.json B.json

Arms (each a dv-solve-smt2 invocation per file):
  bitblast  --engine=bitblast
  default   no flags (the route users get: CDCL, falling back to the bit-blaster)
  cdcl      --engine=cdcl with DV_NO_BITBLAST=1 (no fallback; "unknown"/refusals
            are recorded as such, their time is not a solve time)
  cdcl-first  no flags, DV_WIDE_CDCL=1 (item C2: wide problems try CDCL on the
            one-shot budget, then the bit-blaster; DV_QFBV_CDCL_WORK in the
            caller's environment sets that budget). Since C3b this is the
            default: no flags, ~2 ms (SMT2_WIDE_CDCL_WORK work units)
  wide-off  DV_WIDE_CDCL=0: the pre-C3b default (width-only wide problems go
            straight to the bit-blaster)

Each file/arm: median wall time of --reps runs (a run slower than --slow_s
is not repeated). The answer is checked against the file name (_sat/_unsat);
a wrong answer is recorded as "WRONG". Files: tests/formal/smt2/wide_corpus/*.smt2.
Run it alone on the host: other load moves the numbers.
"""
import argparse
import json
import math
import os
import statistics
import subprocess
import sys
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
CORPUS = HERE.parent / "formal" / "smt2" / "wide_corpus"
ARMS = {
    "bitblast": (["--engine=bitblast"], {}),
    "default": ([], {}),
    "cdcl": (["--engine=cdcl"], {"DV_NO_BITBLAST": "1"}),
    "cdcl-first": ([], {"DV_WIDE_CDCL": "1"}),
    "wide-off": ([], {"DV_WIDE_CDCL": "0"}),
}


def expected(f: Path) -> str:
    return "unsat" if f.stem.endswith("_unsat") else "sat"


def run_one(binp, f, arm, timeout):
    flags, extra = ARMS[arm]
    env = dict(os.environ)
    env.pop("LD_LIBRARY_PATH", None)
    env.update(extra)
    t0 = time.perf_counter()
    try:
        p = subprocess.run([binp, *flags, str(f)], env=env, capture_output=True,
                           text=True, timeout=timeout)
        out = p.stdout.strip().splitlines()
        ans = out[0].strip() if out else ("error" if p.returncode else "none")
        if ans.startswith("(error") or ans.startswith("error"):
            ans = "error"
    except subprocess.TimeoutExpired:
        ans = "timeout"
    dt = time.perf_counter() - t0
    if ans in ("sat", "unsat") and ans != expected(f):
        ans = "WRONG"
    return ans, dt


def cmd_run(a):
    files = sorted(Path(a.dir).glob(a.glob))
    arms = a.arms.split(",")
    res = {"bin": str(Path(a.bin).resolve()), "reps": a.reps, "files": {}}
    for f in files:
        row = {}
        for arm in arms:
            ts, ans = [], None
            for _ in range(a.reps):
                ans, dt = run_one(a.bin, f, arm, a.timeout)
                ts.append(dt)
                if dt > a.slow_s or ans in ("timeout", "WRONG"):
                    break
            row[arm] = {"ans": ans, "s": statistics.median(ts), "n": len(ts)}
        res["files"][f.name] = row
        print(f.name, " ".join(f"{k}={v['ans']}:{v['s']:.3f}" for k, v in row.items()),
              flush=True)
    Path(a.out).write_text(json.dumps(res, indent=1))
    summarize(res, arms)


def summarize(res, arms):
    print("\narm       decided  unknown  other  total_s  geomean_s(decided)")
    for arm in arms:
        dec, unk, oth, tot, logs = 0, 0, 0, 0.0, []
        for row in res["files"].values():
            r = row.get(arm)
            if not r:
                continue
            tot += r["s"]
            if r["ans"] in ("sat", "unsat"):
                dec += 1
                logs.append(math.log(max(r["s"], 1e-4)))
            elif r["ans"] == "unknown":
                unk += 1
            else:
                oth += 1
        gm = math.exp(sum(logs) / len(logs)) if logs else float("nan")
        print(f"{arm:9} {dec:7d}  {unk:7d}  {oth:5d}  {tot:7.2f}  {gm:.4f}")


def cmd_compare(a):
    A = json.loads(Path(a.a).read_text())
    B = json.loads(Path(a.b).read_text())
    arms = sorted({k for r in A["files"].values() for k in r})
    print("arm       both_decided  geomean B/A   A_only  B_only")
    for arm in arms:
        logs, ao, bo = [], 0, 0
        for name, ra in A["files"].items():
            rb = B["files"].get(name, {}).get(arm)
            ra = ra.get(arm)
            if not ra or not rb:
                continue
            da, db = ra["ans"] in ("sat", "unsat"), rb["ans"] in ("sat", "unsat")
            if da and db:
                logs.append(math.log(max(rb["s"], 1e-4) / max(ra["s"], 1e-4)))
            elif da:
                ao += 1
            elif db:
                bo += 1
        gm = math.exp(sum(logs) / len(logs)) if logs else float("nan")
        print(f"{arm:9} {len(logs):12d}  {gm:11.3f}  {ao:6d}  {bo:6d}")


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    sp = ap.add_subparsers(dest="cmd", required=True)
    r = sp.add_parser("run")
    r.add_argument("--bin", required=True, help="dv-solve-smt2 to time")
    r.add_argument("--out", required=True)
    r.add_argument("--arms", default="bitblast,default,cdcl")
    r.add_argument("--glob", default="*.smt2")
    r.add_argument("--dir", default=str(CORPUS),
                   help="directory of *_sat/*_unsat .smt2 files (default: the corpus;"
                        " scaled sets come from gen_wide_scaled.py)")
    r.add_argument("--reps", type=int, default=3)
    r.add_argument("--slow_s", type=float, default=2.0)
    r.add_argument("--timeout", type=float, default=60.0)
    c = sp.add_parser("compare")
    c.add_argument("a")
    c.add_argument("b")
    a = ap.parse_args(argv)
    {"run": cmd_run, "compare": cmd_compare}[a.cmd](a)


if __name__ == "__main__":
    sys.exit(main())
