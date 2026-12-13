#!/usr/bin/env python3
"""Random 65..128-bit problems: the CDCL wide path against the bit-blaster.

Each problem declares a few variables of one wide width and asserts the
shapes CDCL enforces natively on wide variables (docs/design/wide_vars.md,
section 0): a variable compared with a constant or with another variable
(= distinct bvult bvule bvugt bvuge), and `r == a + b` / `r == a - b` with a
and b variables or constants. The script runs dv-solve-smt2 twice:

  cdcl:     --engine=cdcl with DV_NO_BITBLAST=1, so a refused compile
            answers unknown instead of falling back to the bit-blaster
  bitblast: --engine=bitblast

and reports a failure when the two disagree on sat/unsat or CDCL's model
breaks an assertion (checked here in Python). A CDCL unknown (the shape was
refused or the search gave up) is counted apart, and is a failure only with
--strict.

  python3 tests/formal/fuzz_wide_cdcl.py --bin build-dev/dv-solve-smt2 \
      [--n 200] [--seed 1] [--keep DIR]
"""
from __future__ import annotations

import argparse
import os
import random
import re
import subprocess
import sys

WIDTHS = [65, 72, 96, 100, 127, 128]
CMPS = ["=", "distinct", "bvult", "bvule", "bvugt", "bvuge"]


def _const(rng: random.Random, w: int) -> int:
    m = (1 << w) - 1
    pick = rng.randrange(8)
    if pick == 0:
        return rng.randrange(16)
    if pick == 1:
        return m - rng.randrange(16)
    if pick == 2:
        return ((1 << 64) + rng.randrange(-8, 8)) & m
    if pick == 3:
        return ((1 << (w - 1)) + rng.randrange(-8, 8)) & m
    if pick == 4:
        return rng.randrange(1 << 64)
    return rng.randrange(1 << w)


def _lit(v: int, w: int, rng: random.Random) -> str:
    if v < (1 << 63) and rng.random() < 0.5:
        return f"(_ bv{v} {w})"
    if w % 4 == 0 and rng.random() < 0.5:
        return "#x" + format(v, f"0{w // 4}x")
    return "#b" + format(v, f"0{w}b")


def generate(seed: int):
    """(smt2 text, width, var names, assertion list as Python tuples)."""
    rng = random.Random(seed)
    w = rng.choice(WIDTHS)
    nv = rng.randint(2, 4)
    names = [f"v{i}" for i in range(nv)]
    asserts = []          # ("cmp", op, x, y) / ("arith", sub, r, a, b); x/y/a/b name or int
    for _ in range(rng.randint(1, 5)):
        kind = rng.randrange(3)
        if kind == 0:
            asserts.append(("cmp", rng.choice(CMPS), rng.choice(names), _const(rng, w)))
        elif kind == 1:
            x, y = rng.sample(names, 2)
            asserts.append(("cmp", rng.choice(CMPS), x, y))
        else:
            r = rng.choice(names)
            ops = [rng.choice(names) if rng.random() < 0.7 else _const(rng, w) for _ in range(2)]
            if all(isinstance(o, int) for o in ops):
                ops[0] = rng.choice(names)
            asserts.append(("arith", rng.random() < 0.5, r, ops[0], ops[1]))
    def term(t):
        return t if isinstance(t, str) else _lit(t, w, rng)
    lines = ["(set-logic QF_BV)"]
    lines += [f"(declare-const {n} (_ BitVec {w}))" for n in names]
    for a in asserts:
        if a[0] == "cmp":
            _, op, x, y = a
            if rng.random() < 0.5 or op in ("=", "distinct"):
                lines.append(f"(assert ({op} {term(x)} {term(y)}))")
            else:   # same relation, operands swapped
                sw = {"bvult": "bvugt", "bvule": "bvuge", "bvugt": "bvult", "bvuge": "bvule"}[op]
                lines.append(f"(assert ({sw} {term(y)} {term(x)}))")
        else:
            _, sub, r, x, y = a
            e = f"({'bvsub' if sub else 'bvadd'} {term(x)} {term(y)})"
            lines.append(f"(assert (= {r} {e}))" if rng.random() < 0.5
                         else f"(assert (= {e} {r}))")
    lines += ["(check-sat)", f"(get-value ({' '.join(names)}))"]
    return "\n".join(lines) + "\n", w, names, asserts


def check_model(w, asserts, val):
    m = (1 << w) - 1
    g = lambda t: val[t] if isinstance(t, str) else t
    for a in asserts:
        if a[0] == "cmp":
            _, op, x, y = a
            x, y = g(x), g(y)
            ok = {"=": x == y, "distinct": x != y, "bvult": x < y, "bvule": x <= y,
                  "bvugt": x > y, "bvuge": x >= y}[op]
        else:
            _, sub, r, x, y = a
            ok = g(r) == ((g(x) - g(y)) if sub else (g(x) + g(y))) & m
        if not ok:
            return a
    return None


def run(binp, path, engine, timeout):
    env = dict(os.environ)
    env.pop("LD_LIBRARY_PATH", None)
    if engine == "cdcl":
        env["DV_NO_BITBLAST"] = "1"
    try:
        p = subprocess.run([binp, f"--engine={engine}", path], capture_output=True,
                           text=True, timeout=timeout, env=env)
    except subprocess.TimeoutExpired:
        return "timeout", ""
    out = p.stdout.strip().splitlines()
    return (out[0] if out else "none"), p.stdout


def parse_values(text):
    vals = {}
    for name, lit in re.findall(r"\((\w+) (#[bx][0-9a-fA-F]+|\(_ bv\d+ \d+\))\)", text):
        if lit.startswith("#b"):
            vals[name] = int(lit[2:], 2)
        elif lit.startswith("#x"):
            vals[name] = int(lit[2:], 16)
        else:
            vals[name] = int(lit.split()[1][2:])
    return vals


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", required=True)
    ap.add_argument("--n", type=int, default=200)
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--timeout", type=float, default=20)
    ap.add_argument("--keep", default="/tmp/fuzz_wide_cdcl")
    ap.add_argument("--strict", action="store_true",
                    help="count a CDCL unknown as a failure")
    a = ap.parse_args()
    os.makedirs(a.keep, exist_ok=True)
    stats = {"sat": 0, "unsat": 0}
    fails = []
    unknowns = []
    for s in range(a.seed, a.seed + a.n):
        text, w, names, asserts = generate(s)
        path = os.path.join(a.keep, f"w{s}.smt2")
        with open(path, "w") as f:
            f.write(text)
        rc, out = run(a.bin, path, "cdcl", a.timeout)
        rb, _ = run(a.bin, path, "bitblast", a.timeout)
        why = None
        if rc not in ("sat", "unsat"):
            # Sound but incomplete: counted apart from wrong answers unless
            # --strict (the search on wide bounds has no learning yet).
            unknowns.append((s, rc, rb))
            print(f"UNKNOWN seed={s} {path}: cdcl {rc}, bitblast {rb}", flush=True)
            if a.strict:
                why = f"cdcl answered {rc}"
            else:
                continue
        elif rb in ("sat", "unsat") and rc != rb:
            why = f"cdcl {rc} vs bitblast {rb}"
        elif rc == "sat":
            vals = parse_values(out)
            if set(vals) != set(names):
                why = f"model incomplete: {sorted(vals)}"
            else:
                bad = check_model(w, asserts, vals)
                if bad:
                    why = f"model breaks {bad}"
        if why:
            fails.append((s, why))
            print(f"FAIL seed={s} {path}: {why}", flush=True)
        else:
            stats[rc] += 1
            os.unlink(path)
    unk_sat = sum(1 for _, _, rb in unknowns if rb == "sat")
    print(f"problems={a.n} sat={stats['sat']} unsat={stats['unsat']} "
          f"unknown={len(unknowns)} (bitblast sat={unk_sat}) fails={len(fails)}")
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
