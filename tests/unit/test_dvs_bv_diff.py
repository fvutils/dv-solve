"""Randomized differential test of the dvs_bv wide-arithmetic kernels.

Drives tests/c/dvs_bv_driver.c (built as ``dvs_bv_driver`` linked to
dv_solve, and ``dvs_bv_driver_noint128`` on the portable word loops) with a
seeded batch of cases and compares every result with Python integers.

The drivers are looked up in ``$DVS_BV_DRIVER_DIR`` if set, else in
``build/`` and ``build-dev/`` at the repo root; missing drivers skip.
"""
import os
import random
import subprocess
from pathlib import Path

import pytest

_ROOT = Path(__file__).resolve().parents[2]
WIDTHS = (1, 2, 7, 63, 64, 65, 127, 128, 129, 200, 1024)
N_PER_WIDTH = 400
SEED = int(os.environ.get("DVS_BV_DIFF_SEED", "20261213"))


def _driver(name):
    dirs = []
    if os.environ.get("DVS_BV_DRIVER_DIR"):
        dirs.append(Path(os.environ["DVS_BV_DRIVER_DIR"]))
    dirs += [_ROOT / "build", _ROOT / "build-dev"]
    for d in dirs:
        p = d / name
        if p.is_file() and os.access(p, os.X_OK):
            return p
    return None


# ---- Python reference (SMT-LIB semantics) -------------------------------

def _m(w):
    return (1 << w) - 1


def _s(x, w):
    return x - (1 << w) if x >> (w - 1) else x


def _udiv(a, b, w):
    return _m(w) if b == 0 else a // b


def _urem(a, b, w):
    return a if b == 0 else a % b


def _sdiv(a, b, w):
    sa, sb = _s(a, w), _s(b, w)
    if sb == 0:
        return 1 if sa < 0 else _m(w)          # bvsdiv by 0: -1 or 1 per sign
    q = abs(sa) // abs(sb)
    return (-q if (sa < 0) != (sb < 0) else q) & _m(w)


def _srem(a, b, w):
    sa, sb = _s(a, w), _s(b, w)
    if sb == 0:
        return a
    r = abs(sa) % abs(sb)
    return (-r if sa < 0 else r) & _m(w)


def _smod(a, b, w):
    sa, sb = _s(a, w), _s(b, w)
    if sb == 0:
        return a
    r = abs(sa) % abs(sb)
    if r == 0:
        return 0
    if sa >= 0 and sb > 0:
        return r
    if sa < 0 and sb > 0:
        return (sb - r) & _m(w)
    if sa >= 0 and sb < 0:
        return (sb + r) & _m(w)
    return (-r) & _m(w)


def _cmp(x, y):
    return (x > y) - (x < y)


BINOPS = {
    "add": lambda a, b, w: (a + b) & _m(w),
    "sub": lambda a, b, w: (a - b) & _m(w),
    "mul": lambda a, b, w: (a * b) & _m(w),
    "udiv": _udiv, "urem": _urem,
    "sdiv": _sdiv, "srem": _srem, "smod": _smod,
    "and": lambda a, b, w: a & b,
    "or": lambda a, b, w: a | b,
    "xor": lambda a, b, w: a ^ b,
}
CMPS = {
    "eq": lambda a, b, w: int(a == b),
    "ucmp": lambda a, b, w: _cmp(a, b),
    "scmp": lambda a, b, w: _cmp(_s(a, w), _s(b, w)),
}
UNOPS = {
    "not": lambda a, w: a ^ _m(w),
    "neg": lambda a, w: (-a) & _m(w),
    "hex": lambda a, w: a,
}
SHIFTS = {
    "shl": lambda a, s, w: (a << s) & _m(w) if s < w else 0,
    "lshr": lambda a, s, w: a >> s if s < w else 0,
    "ashr": lambda a, s, w: (_s(a, w) >> min(s, w)) & _m(w),
}


def _hex(x, w):
    return format(x, "0%dx" % ((w + 3) // 4))


def _value(rng, w):
    """Random value biased to edge cases and to short/sparse operands."""
    k = rng.randrange(10)
    edges = [0, 1, _m(w), 1 << (w - 1), _m(w - 1) if w > 1 else 0,
             (1 << (w - 1)) + 1 if w > 1 else 1, 2 & _m(w)]
    if k < 3:
        return rng.choice(edges)
    if k < 5:                                   # short operand (one word)
        return rng.getrandbits(min(w, rng.randint(1, 64)))
    if k == 5:                                  # negative small
        return (-rng.randint(1, 1000)) & _m(w)
    if k == 6:                                  # sparse
        v = 0
        for _ in range(rng.randint(1, 4)):
            v |= 1 << rng.randrange(w)
        return v
    return rng.getrandbits(w)


def _cases():
    """List of (input line, expected output) pairs."""
    rng = random.Random(SEED)
    out = []
    for w in WIDTHS:
        for _ in range(N_PER_WIDTH):
            a, b = _value(rng, w), _value(rng, w)
            if rng.randrange(4) == 0:           # make division exact-ish
                b = _value(rng, max(1, w // 2)) if w > 1 else b
            for op, f in BINOPS.items():
                out.append(("%s %d %s %s" % (op, w, _hex(a, w), _hex(b, w)),
                            _hex(f(a, b, w), w)))
            for op, f in CMPS.items():
                bb = a if rng.randrange(8) == 0 else b
                out.append(("%s %d %s %s" % (op, w, _hex(a, w), _hex(bb, w)),
                            str(f(a, bb, w))))
            for op, f in UNOPS.items():
                out.append(("%s %d %s" % (op, w, _hex(a, w)), _hex(f(a, w), w)))
            s = rng.choice([0, 1, w - 1, w, w + 1, 64, 63, 65,
                            rng.randrange(w + 2), rng.randrange(1 << 20)])
            for op, f in SHIFTS.items():
                out.append(("%s %d %s %d" % (op, w, _hex(a, w), s),
                            _hex(f(a, s, w), w)))
            bw = rng.choice([w, 1, 64, 65, 200])
            bv = _value(rng, bw)
            out.append(("shamt %d %d %s" % (bw, w, _hex(bv, bw)),
                        str(min(bv, w))))
            lo = rng.randrange(w)
            hi = rng.randrange(lo, w)
            ew = hi - lo + 1
            out.append(("extract %d %d %d %s" % (w, hi, lo, _hex(a, w)),
                        _hex((a >> lo) & _m(ew), ew)))
            lw = rng.choice(WIDTHS)
            lv = _value(rng, lw)
            out.append(("concat %d %d %s %s" % (w, lw, _hex(a, w), _hex(lv, lw)),
                        _hex((a << lw) | lv, w + lw)))
            rw = w + rng.choice([0, 1, 63, 64, 65, 300])
            out.append(("zext %d %d %s" % (w, rw, _hex(a, w)), _hex(a, rw)))
            out.append(("sext %d %d %s" % (w, rw, _hex(a, w)),
                        _hex(_s(a, w) & _m(rw), rw)))
    return out


@pytest.mark.parametrize("name", ["dvs_bv_driver", "dvs_bv_driver_noint128"])
def test_dvs_bv_matches_python(name):
    exe = _driver(name)
    if exe is None:
        pytest.skip("%s not built" % name)
    cases = _cases()
    inp = "".join(c[0] + "\n" for c in cases)
    res = subprocess.run([str(exe)], input=inp, capture_output=True,
                         text=True, timeout=300, check=True)
    got = res.stdout.splitlines()
    assert len(got) == len(cases)
    bad = [(c, e, g) for (c, e), g in zip(cases, got) if e != g]
    msg = "\n".join("%s\n  want %s\n  got  %s" % b for b in bad[:10])
    assert not bad, "%d of %d mismatches (seed %d):\n%s" % (
        len(bad), len(cases), SEED, msg)
