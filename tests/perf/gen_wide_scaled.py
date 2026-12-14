"""Seeded generator of scaled wide-variable QF_BV problems (milestone 4, item D1).

    python3 tests/perf/gen_wide_scaled.py --seed 1 --out tests/perf/wide_scaled
    python3 tests/perf/gen_wide_scaled.py --seed 1 --out /tmp/ws --check z3

Each family has a size knob (N fields / L chain links) and a width (96, 128,
256). File names end in _sat or _unsat, which is the expected answer (used by
wide_corpus_bench.py). Sat cases are built around a planted model; unsat cases
are made so by construction (pigeonhole, an empty range, a contradiction a
chain carries along). --check z3 runs z3 on every file and reports mismatches.

Families:
  uniq    N distinct wide fields in a range of R values (unsat: R = N-1, only N <= 8:
          pigeonhole at N=16 times z3 out)
  sorted  N strictly increasing fields between lo and hi, each with its own
          per-element window (unsat: hi - lo < N-1)
  chain   x_{i+1} = x_i +/- c_i over L links, x_0 in a range, x_L pinned
          (unsat: x_L pinned just outside the reachable range)
  slices  N fields linked by rotation (concat of two extracts) with a fixed
          field slice at each end (unsat: the far end disagrees)
  mix     N wide fields with distinct values whose low 32-bit slices are
          narrow vars in strictly increasing order under a narrow bound
          (unsat: the narrow bound leaves fewer than N values)
  many    N independent wide vars, each aligned (low bits zero) in its own
          range (unsat: one range holds no aligned value)
"""
import argparse
import random
import shutil
import subprocess
import sys
from pathlib import Path


def hexc(v, w):
    v %= 1 << w
    if w % 4 == 0:
        return "#x" + format(v, "0%dx" % (w // 4))
    return "#b" + format(v, "0%db" % w)


def decl(names, w):
    return ["(declare-const %s (_ BitVec %d))" % (n, w) for n in names]


def wrap(lines, names):
    return "\n".join(["(set-logic QF_BV)"] + lines + ["(check-sat)",
                     "(get-value (%s))" % " ".join(names[:8]), ""])


def g_uniq(rng, n, w, sat):
    if not sat and n > 8:   # pigeonhole: z3 times out (30 s) at n=16
        return None
    names = ["k%d" % i for i in range(n)]
    base = rng.getrandbits(w - 8) << 4
    r = n if sat else n - 1          # number of values in [base, base+r-1]
    lines = decl(names, w) + ["(assert (distinct %s))" % " ".join(names)]
    for k in names:
        lines.append("(assert (bvuge %s %s))" % (k, hexc(base, w)))
        lines.append("(assert (bvule %s %s))" % (k, hexc(base + r - 1, w)))
    return wrap(lines, names)


def g_sorted(rng, n, w, sat):
    names = ["a%d" % i for i in range(n)]
    lo = rng.getrandbits(w - 8)
    span = n - 1 + (rng.randrange(n) if sat else 0)
    hi = lo + span - (0 if sat else 1)
    lines = decl(names, w)
    lines.append("(assert (bvuge a0 %s))" % hexc(lo, w))
    lines.append("(assert (bvule a%d %s))" % (n - 1, hexc(hi, w)))
    for i in range(n - 1):
        lines.append("(assert (bvult a%d a%d))" % (i, i + 1))
    for i in range(n):   # per-element window, wide enough not to decide it alone
        lines.append("(assert (bvuge a%d %s))" % (i, hexc(lo + i // 2, w)))
        lines.append("(assert (bvule a%d %s))" % (i, hexc(hi + n, w)))
    return wrap(lines, names)


def g_chain(rng, n, w, sat):
    names = ["x%d" % i for i in range(n + 1)]
    lo = rng.getrandbits(w - 2)
    rngw = rng.randrange(1, 1 << 20)
    lines = decl(names, w)
    lines.append("(assert (bvuge x0 %s))" % hexc(lo, w))
    lines.append("(assert (bvule x0 %s))" % hexc(lo + rngw, w))
    off = 0
    for i in range(n):
        c = rng.getrandbits(w - 12)
        if rng.random() < 0.5:
            lines.append("(assert (= x%d (bvadd x%d %s)))" % (i + 1, i, hexc(c, w)))
            off += c
        else:
            lines.append("(assert (= x%d (bvsub x%d %s)))" % (i + 1, i, hexc(c, w)))
            off -= c
    # x_n = x0 + off (mod 2^w); reachable [lo+off, lo+rngw+off] (one interval
    # mod 2^w). sat: a point inside; unsat: the point just past the top.
    tgt = lo + off + (rng.randrange(rngw + 1) if sat else rngw + 1)
    lines.append("(assert (= x%d %s))" % (n, hexc(tgt, w)))
    return wrap(lines, names)


def g_slices(rng, n, w, sat):
    names = ["s%d" % i for i in range(n)]
    k = rng.randrange(8, w - 8)                    # rotate left by k each link
    lines = decl(names, w)
    for i in range(n - 1):
        # s_{i+1} = rotl(s_i, k) = s_i[w-k-1:0] ++ s_i[w-1:w-k]
        lines.append("(assert (= s%d (concat ((_ extract %d 0) s%d) ((_ extract %d %d) s%d))))"
                     % (i + 1, w - k - 1, i, w - 1, w - k, i))
    v0 = rng.getrandbits(w)
    lines.append("(assert (= ((_ extract %d 0) s0) %s))" % (w // 2 - 1, hexc(v0, w // 2)))
    rot = (k * (n - 1)) % w
    vn = ((v0 << rot) | (v0 >> (w - rot))) % (1 << w) if rot else v0
    # field of s_{n-1} at bits [w/2-1+rot : rot] (mod w) came from s0's low
    # half; check a 16-bit piece of it that does not wrap
    hi_rot = rot if rot + 16 <= w else 0
    piece = (vn >> hi_rot) & 0xFFFF
    if not sat:
        piece ^= 1 << rng.randrange(16)
    # only pin bits that come from the fixed half of s0: bits rot..rot+15 of
    # s_{n-1} are bits 0..15 of s0 when rot+16 <= w
    if hi_rot != rot:     # wrapped: fall back to pinning s_{n-1}'s bits from s0[0:16]
        rot2 = rot
        piece = 0
        for b in range(16):
            piece |= ((v0 >> b) & 1) << b
        hi_bits = [(rot2 + b) % w for b in range(16)]
        for b, pos in enumerate(hi_bits):
            bit = (piece >> b) & 1
            if not sat and b == 0:
                bit ^= 1
            lines.append("(assert (= ((_ extract %d %d) s%d) #b%d))" % (pos, pos, n - 1, bit))
    else:
        lines.append("(assert (= ((_ extract %d %d) s%d) %s))"
                     % (hi_rot + 15, hi_rot, n - 1, hexc(piece, 16)))
    return wrap(lines, names)


def g_mix(rng, n, w, sat):
    wn = ["w%d" % i for i in range(n)]
    nn = ["n%d" % i for i in range(n)]
    lo = rng.randrange(1 << 30)
    span = (n - 1) + (rng.randrange(4 * n) if sat else -1)
    lines = decl(wn, w) + decl(nn, 32)
    lines.append("(assert (distinct %s))" % " ".join(wn))
    top = rng.getrandbits(w - 34) << 32
    for i in range(n):
        lines.append("(assert (= n%d ((_ extract 31 0) w%d)))" % (i, i))
        lines.append("(assert (bvuge w%d %s))" % (i, hexc(top, w)))
        lines.append("(assert (bvule w%d %s))" % (i, hexc(top + (1 << 32) - 1, w)))
    for i in range(n - 1):
        lines.append("(assert (bvult n%d n%d))" % (i, i + 1))
    lines.append("(assert (bvuge n0 %s))" % hexc(lo, 32))
    lines.append("(assert (bvule n%d %s))" % (n - 1, hexc(lo + span, 32)))
    return wrap(lines, wn + nn)


def g_many(rng, n, w, sat):
    names = ["m%d" % i for i in range(n)]
    lines = decl(names, w)
    bad = -1 if sat else rng.randrange(n)
    for i in range(n):
        al = rng.randrange(3, 12)
        mask = (1 << al) - 1
        base = rng.getrandbits(w - 4) & ~mask
        if i == bad:      # (base, base + 2^al - 1]: no multiple of 2^al
            lo, hi = base + 1, base + mask
        else:
            lo, hi = base + 1, base + (mask + 1) * rng.randrange(2, 64)
        lines.append("(assert (= (bvand %s %s) %s))" % (names[i], hexc(mask, w), hexc(0, w)))
        lines.append("(assert (bvuge %s %s))" % (names[i], hexc(lo, w)))
        lines.append("(assert (bvule %s %s))" % (names[i], hexc(hi, w)))
    return wrap(lines, names)


FAMILIES = {
    "uniq": (g_uniq, [4, 8, 32]),
    "sorted": (g_sorted, [8, 32, 128]),
    "chain": (g_chain, [8, 32, 128]),
    "slices": (g_slices, [4, 16, 64]),
    "mix": (g_mix, [4, 16, 64]),
    "many": (g_many, [16, 64, 256]),
}
WIDTHS = [96, 128, 256]


def generate(seed, out, families=None, sizes=None, widths=None):
    out = Path(out)
    out.mkdir(parents=True, exist_ok=True)
    files = []
    for fam, (fn, fam_sizes) in FAMILIES.items():
        if families and fam not in families:
            continue
        for n in (sizes or fam_sizes):
            for w in (widths or WIDTHS):
                for sat in (True, False):
                    rng = random.Random("%d/%s/%d/%d/%d" % (seed, fam, n, w, sat))
                    txt = fn(rng, n, w, sat)
                    if txt is None:
                        continue
                    p = out / ("%s_n%03d_w%d_%s.smt2" % (fam, n, w, "sat" if sat else "unsat"))
                    p.write_text(txt)
                    files.append(p)
    return files


def check(files, z3, timeout):
    bad = 0
    for p in files:
        exp = "unsat" if p.stem.endswith("_unsat") else "sat"
        try:
            r = subprocess.run([z3, "-T:%d" % timeout, str(p)], capture_output=True,
                               text=True, timeout=timeout + 5)
            ans = (r.stdout.split() or ["none"])[0]
        except subprocess.TimeoutExpired:
            ans = "timeout"
        if ans != exp:
            bad += 1
            print("MISMATCH", p.name, "z3:", ans, flush=True)
    print("checked", len(files), "mismatches", bad)
    return bad


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--out", required=True)
    ap.add_argument("--families", default="", help="comma list (default all)")
    ap.add_argument("--sizes", default="",
                    help="comma list of N/L overriding every family's sizes (e.g. 256,1024)")
    ap.add_argument("--widths", default="", help="comma list of widths (default 96,128,256)")
    ap.add_argument("--check", default="", help="path to z3: check every answer")
    ap.add_argument("--check_timeout", type=int, default=60)
    a = ap.parse_args(argv)
    fams = [f for f in a.families.split(",") if f]
    sizes = [int(x) for x in a.sizes.split(",") if x]
    widths = [int(x) for x in a.widths.split(",") if x]
    files = generate(a.seed, a.out, fams, sizes, widths)
    print("wrote", len(files), "files to", a.out)
    if a.check:
        z3 = shutil.which(a.check) or a.check
        return 1 if check(files, z3, a.check_timeout) else 0
    return 0


if __name__ == "__main__":
    sys.exit(main())
