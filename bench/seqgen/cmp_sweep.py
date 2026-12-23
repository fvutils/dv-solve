#!/usr/bin/env python3
"""Compare two seqgen sweeps run by run: cmp_sweep.py OLD.jsonl NEW.jsonl.
Flags a run whose solve_s moved by more than 1.5x + 10 ms, or whose status changed."""
import json, sys
def load(p):
    d = {}
    for l in open(p):
        r = json.loads(l)
        d[(r['q'], r['len'], r['dead'], r['prob'], r['style'], r['inst_seed'])] = r
    return d
o, n = load(sys.argv[1]), load(sys.argv[2])
print("| q | len | dead | prob | style | iseed | old | new | flag |")
print("|---|---|---|---|---|---|---|---|---|")
for k in sorted(set(o) | set(n), key=str):
    a, b = o.get(k, {}), n.get(k, {})
    ta, tb = a.get('solve_s'), b.get('solve_s')
    f = ''
    if ta is not None and tb is not None:
        if tb > 1.5 * ta + 0.01: f = 'SLOWER'
        elif ta > 1.5 * tb + 0.01: f = 'faster'
    if a.get('status') != b.get('status'): f += ' STATUS'
    if b.get('check') not in (None, 'OK', '-'): f += ' CHECK:' + str(b.get('check'))
    s = lambda r, t: f"{r.get('status', '-')} {t if t is not None else ''}".strip()
    print("| " + " | ".join(map(str, k)) + f" | {s(a, ta)} | {s(b, tb)} | {f} |")
