#!/usr/bin/env python3
"""Spread of the routes each solver mode picks over many seeds.

For each instance and mode, runs mesh_dvs.py once per seed (in a subprocess,
120 s timeout) with `--routes` and counts:
  sets   distinct route sets (all paths together) among the OK runs
  per    distinct routes per path (list, one per path)
  top    per path, how many runs picked its most common route
  short  runs whose lengths equal the witness lengths (shortest)

Usage: spread.py [--seeds N] [--enc reach] [--modes cp,lcg,fair,lcg+fair] INST.json...
Prints one JSON line per instance/mode.
"""
import argparse, json, os, subprocess, sys
from collections import Counter

HERE = os.path.dirname(os.path.abspath(__file__))
FLAGS = {"cp": [], "lcg": ["--lcg"], "fair": ["--fair"], "lcg+fair": ["--lcg", "--fair"]}


def main(argv=None):
    ap = argparse.ArgumentParser()
    ap.add_argument("inst", nargs="+")
    ap.add_argument("--seeds", type=int, default=20)
    ap.add_argument("--enc", default="reach")
    ap.add_argument("--modes", default="cp,lcg,fair,lcg+fair")
    ap.add_argument("--extra", default="--disj arc --short tight --time-ms 100000")
    a = ap.parse_args(argv)
    for path in a.inst:
        for mode in a.modes.split(","):
            sets, per, nshort, nok, fails, tsum = set(), None, 0, 0, [], 0.0
            for seed in range(1, a.seeds + 1):
                cmd = [sys.executable, os.path.join(HERE, "mesh_dvs.py"), path,
                       "--enc", a.enc, "--seed", str(seed), "--routes",
                       *a.extra.split(), *FLAGS[mode]]
                try:
                    out = subprocess.run(cmd, capture_output=True, text=True, timeout=120).stdout
                    r = json.loads(out.strip().splitlines()[-1])
                except Exception as ex:
                    fails.append(f"{seed}:{type(ex).__name__}")
                    continue
                if r["status"] != "OK" or r["check"] != "OK":
                    fails.append(f"{seed}:{r['status']}/{r['check']}")
                    continue
                nok += 1
                tsum += r["solve_s"]
                routes = tuple(tuple(p) for p in r["routes"])
                sets.add(routes)
                if per is None:
                    per = [Counter() for _ in routes]
                for i, p in enumerate(routes):
                    per[i][p] += 1
                nshort += r["lengths"] == r["witness"]
            print(json.dumps({
                "inst": os.path.basename(path).removesuffix(".json"), "mode": mode,
                "ok": nok, "seeds": a.seeds, "shortest": nshort, "sets": len(sets),
                "per_path": [len(s) for s in per] if per else None,
                "top": [max(c.values()) for c in per] if per else None,
                "mean_solve_s": round(tsum / nok, 3) if nok else None, "fails": fails}),
                flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
