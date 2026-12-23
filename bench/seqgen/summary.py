#!/usr/bin/env python3
"""Summarise a seqgen sweep: per (q,len,dead,prob,style), status counts and solve/build times."""
import json, sys, collections
rows = collections.OrderedDict()
for f in sys.argv[1:]:
    for l in open(f):
        d = json.loads(l)
        k = (d.get("q"), d.get("len"), d.get("dead"), d["prob"], d["style"])
        rows.setdefault(k, []).append(d)
print("%-5s %-4s %-4s %-7s %-5s %-14s %-8s %-8s %-7s" % ("q", "len", "dead", "prob", "style", "status", "solve_max", "build_max", "ncons"))
for k, ds in rows.items():
    st = collections.Counter(d["status"] + ("" if d.get("check") in ("OK", "-", None) else "!BAD") for d in ds)
    sv = max((d.get("solve_s") or 0) for d in ds); bd = max((d.get("build_s") or 0) for d in ds)
    print("%-5s %-4s %-4s %-7s %-5s %-14s %-8.2f %-8.2f %-7s" % (k + (",".join("%s:%d" % x for x in sorted(st.items())), sv, bd, ds[0].get("ncons"))))
