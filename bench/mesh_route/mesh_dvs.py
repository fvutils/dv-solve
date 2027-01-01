#!/usr/bin/env python3
"""mesh_route straight on dv-solve, without pssc.

Reads an instance JSON written by gen_bench.py (mesh_route_bench_*/bench) and
builds the same problem with the dv-solve builder, in one of several
encodings, then solves and checks the paths.

Encodings
  pinite As pin, but each `arr[h]` is an ITE chain over the pinned elements
         (how a front end lowers a select the solver won't take natively).
  pin    What pssc 0.6.0 hands the solver: arc_src/arc_dst/arc_part, starts,
         ends and part are rand variables pinned by `x == c`; every
         `arc_src[hops[p][i]]` is an array select over them.
  const  The same constraints after a front end folds the pinned tables into
         constants: `arc_src[h] == c` becomes `h in {arcs out of c}`, the
         chain becomes `h_i in In(v) -> h_{i+1} in Out(v)` per port v.
  reach  One reach constraint per path (layers are ports, labels are hops)
         in the problem (EXPR_REACH), compiled to the dvs reach propagator:
         the regular/MDD-style global PRIOR_ART.md recommends. Nothing else
         on the hops: the reach graph already implies `const`'s clauses.
  reachfull  `const`'s clauses plus the reach constraints (redundant; the
         per-port chain clauses make it ~100x slower at 8-16 paths).
  reachctx  `const`'s clauses, but the reach propagators are added to the context
         after compile (`SolveCtx.add_reach`), not written in the problem.

Usage: mesh_dvs.py INST.json [--enc pin|pinite|const|reach|reachfull|reachctx] [--hints none|first|reach]
                   [--seed N] [--lcg] [--fair] [--time-ms N] [--no-soft]
"""
import argparse, json, sys, time
from collections import deque

from dv_solve.builder import SolveProblemBuilder
from dv_solve.ctx import SolveCtx, SOLVE_OK, SOLVE_UNSAT, SOLVE_TIMEOUT
from dv_solve.problem import BIN_EQ, BIN_NEQ, BIN_OR, BIN_AND

STATUS = {SOLVE_OK: "OK", SOLVE_UNSAT: "UNSAT", SOLVE_TIMEOUT: "GAVE_UP"}
NOPART = 255          # stands for partition -1 / port -1 (kept non-negative)


class Inst:
    def __init__(self, d):
        self.arcs = [tuple(a) for a in d["arcs"]]
        self.owner = [NOPART if o < 0 else o for o in d["owner"]]
        self.part = d["part"]
        self.kinds = d["kinds"]
        self.P = len(self.kinds)
        self.A = len(self.arcs)
        self.NONE = self.A
        self.len = d["args"]["len"]
        self.min_hops = d["args"]["min_hops"]
        self.groups = d["groups"]
        self.req = d["requests"]
        if not self.req:
            raise SystemExit("free endpoints (--free) not modelled yet")
        self.npaths = len(self.groups)
        self.usable = [a for a in range(self.A) if self.owner[a] == self.part]
        self.out = {v: [] for v in range(self.P)}
        self.inn = {v: [] for v in range(self.P)}
        for a in self.usable:
            s, t = self.arcs[a]
            self.out[s].append(a)
            self.inn[t].append(a)

    def min_len(self, p):
        """Fewest arcs path p can have: BFS distance, at least min_hops."""
        s, e, _ = self.req[p]
        dist = {s: 0}
        q = deque([s])
        while q:
            v = q.popleft()
            if v == e:
                break
            for a in self.out[v]:
                t = self.arcs[a][1]
                if t not in dist:
                    dist[t] = dist[v] + 1
                    q.append(t)
        return max(self.min_hops, dist.get(e, self.len))

    def slot_domains(self, p):
        """Arcs that can sit in each slot of path p: reachable from the start
        in i arcs and reaching the end in the slots left (the `reach` hint)."""
        s, e, _ = self.req[p]
        L = self.len
        fw = [set() for _ in range(L)]          # ports where slot i starts
        fw[0] = {s}
        for i in range(1, L):
            fw[i] = {self.arcs[a][1] for v in fw[i - 1] if v != e for a in self.out[v]}
        dom = []
        for i in range(L):
            # arc in slot i must reach e within L-1-i more arcs (incl. itself)
            dom.append(set())
        # backward distance to e
        dist = {e: 0}
        q = deque([e])
        while q:
            v = q.popleft()
            for a in self.inn[v]:
                u = self.arcs[a][0]
                if u not in dist:
                    dist[u] = dist[v] + 1
                    q.append(u)
        for i in range(L - 1):
            for v in fw[i]:
                if v == e:
                    continue
                for a in self.out[v]:
                    t = self.arcs[a][1]
                    if t in dist and i + 1 + dist[t] <= L - 1:
                        dom[i].add(a)
            if i >= self.min_hops or (i > 0 and e in fw[i]):
                dom[i].add(self.NONE)
        dom[L - 1] = {self.NONE}
        return [sorted(x) for x in dom]


def build(inst, enc, hints, soft, disj="pair", caps=None):
    b = SolveProblemBuilder()
    A, P, L, NONE = inst.A, inst.P, inst.len, inst.NONE
    nid = [0]

    def var(lo, hi, w=32):
        v = nid[0]
        nid[0] += 1
        b.add_var(v, width=w, is_signed=False, lo=lo, hi=hi)
        return v

    C = b.expr_const
    V = b.expr_var
    eq = lambda x, y: b.expr_binary(BIN_EQ, x, y)
    ne = lambda x, y: b.expr_binary(BIN_NEQ, x, y)
    lor = lambda x, y: b.expr_binary(BIN_OR, x, y)
    land = lambda x, y: b.expr_binary(BIN_AND, x, y)
    imp = lambda x, y: lor(b.expr_unary(1, x), y)          # UN_NOT
    def inset(x, vals):
        return b.expr_in_set(x, [C(v) for v in vals]) if vals else C(0)

    hops = [[var(0, NONE) for _ in range(L)] for _ in range(inst.npaths)]
    info = {"hops": hops, "n_cons": 0}

    def cons(e):
        b.add_constraint(e)
        info["n_cons"] += 1

    if enc in ("pin", "pinite"):
        # Pinned rand tables, as pssc lowers them. Element NONE is the 'no arc'.
        src0 = nid[0]
        for a in range(A + 1):
            var(0, 1 << 16)
        dst0 = nid[0]
        for a in range(A + 1):
            var(0, 1 << 16)
        prt0 = nid[0]
        for a in range(A + 1):
            var(0, 1 << 16)
        for a in range(A):
            cons(eq(V(src0 + a), C(inst.arcs[a][0])))
            cons(eq(V(dst0 + a), C(inst.arcs[a][1])))
            cons(eq(V(prt0 + a), C(inst.owner[a])))
        for base in (src0, dst0, prt0):
            cons(eq(V(base + A), C(NOPART)))
        part = var(0, 1 << 16); cons(eq(V(part), C(inst.part)))
        starts = [var(0, P - 1) for _ in range(inst.npaths)]
        ends = [var(0, P - 1) for _ in range(inst.npaths)]
        for p, (s, e, _) in enumerate(inst.req):
            cons(eq(V(starts[p]), C(s)))
            cons(eq(V(ends[p]), C(e)))

        def sel(base, h):
            if enc == "pinite":       # arr[h] as an ITE chain over the elements
                e = V(base + A)
                for a in range(A - 1, -1, -1):
                    e = b.expr_ite(eq(V(h), C(a)), V(base + a), e)
                return e
            r = var(0, 1 << 16)
            cons(b.expr_array_select(base, A + 1, V(r), V(h)))
            return V(r)

        for p in range(inst.npaths):
            H = hops[p]
            src = [sel(src0, h) for h in H]
            dst = [sel(dst0, h) for h in H]
            prt = [sel(prt0, h) for h in H]
            cons(eq(src[0], V(starts[p])))
            cons(eq(V(H[L - 1]), C(NONE)))
            for i, h in enumerate(H):
                cons(imp(ne(V(h), C(NONE)), eq(prt[i], V(part))))
                if i < inst.min_hops - 1:
                    cons(ne(dst[i], V(ends[p])))
            for i in range(L - 1):
                h, h1 = H[i], H[i + 1]
                cons(imp(eq(V(h), C(NONE)), eq(V(h1), C(NONE))))
                cons(imp(eq(dst[i], V(ends[p])), eq(V(h1), C(NONE))))
                cons(imp(land(ne(V(h), C(NONE)), ne(dst[i], V(ends[p]))),
                         eq(src[i + 1], dst[i])))
    elif enc == "reach":
        # Reach alone: the reach graph already forces the first arc out of s,
        # usable arcs only, chaining, and NONE only (and forever) once at e.
        pass
    else:
        # Constant-folded: the tables are data, so every table lookup becomes
        # a set membership on the hop variable.
        for p, (s, e, _) in enumerate(inst.req):
            H = hops[p]
            cons(inset(V(H[0]), inst.out[s]))
            cons(eq(V(H[L - 1]), C(NONE)))
            for i, h in enumerate(H):
                cons(inset(V(h), inst.usable + [NONE]))
                if i < inst.min_hops - 1:
                    cons(b.expr_unary(1, inset(V(h), inst.inn[e])) if inst.inn[e] else C(1))
            for i in range(L - 1):
                h, h1 = H[i], H[i + 1]
                cons(imp(eq(V(h), C(NONE)), eq(V(h1), C(NONE))))
                if inst.inn[e]:
                    cons(imp(inset(V(h), inst.inn[e]), eq(V(h1), C(NONE))))
                for v in range(P):
                    if v == e or not inst.inn[v]:
                        continue
                    cons(imp(inset(V(h), inst.inn[v]), inset(V(h1), inst.out[v])))
    if enc in ("reach", "reachfull", "reachctx"):
        info["ports"] = []
        for p, (s, e, _) in enumerate(inst.req):
            X = [var(0, P - 1) for _ in range(L + 1)]
            cons(eq(V(X[0]), C(s)))
            cons(eq(V(X[L]), C(e)))
            info["ports"].append(X)
            if enc in ("reach", "reachfull"):
                states, edges = reach_graph(inst, e)
                cons(b.expr_reach([[V(x)] for x in X], [V(h) for h in hops[p]],
                                  states, edges))

    # Hints, as gen_bench.py --hints writes them (redundant domains).
    if hints != "none":
        for p in range(inst.npaths):
            doms = inst.slot_domains(p)
            for i, h in enumerate(hops[p]):
                if hints == "first" and i > 0:
                    break
                cons(inset(V(h), doms[i]))

    # At least min_hops arcs; past that prefer short paths.
    for p in range(inst.npaths):
        for i, h in enumerate(hops[p]):
            if i < inst.min_hops:
                cons(ne(V(h), C(NONE)))
            elif caps is not None and caps[p] is not None and i >= caps[p]:
                cons(eq(V(h), C(NONE)))          # --short tight: length <= cap
            elif soft and i != L - 1:
                b.add_soft_constraint(eq(V(h), C(NONE)))

    if disj == "arc":
        # No arc shared by paths in different groups (per arc): each arc that
        # two groups could use gets an owner var (0 = free, k+1 = group k);
        # a hop on the arc pins its owner to the path's group. Only arcs in
        # the slot's reachable domain (inst.slot_domains) can be taken.
        gids = {g: k + 1 for k, g in enumerate(sorted(set(inst.groups), key=str))}
        doms = [inst.slot_domains(p) for p in range(inst.npaths)]
        users = {}
        for p in range(inst.npaths):
            for d in doms[p]:
                for a in d:
                    if a != NONE:
                        users.setdefault(a, set()).add(gids[inst.groups[p]])
        owner = {a: var(0, len(gids)) for a, gs in users.items() if len(gs) > 1}
        for p in range(inst.npaths):
            g = gids[inst.groups[p]]
            for i, h in enumerate(hops[p]):
                for a in sorted(doms[p][i]):
                    if a in owner:
                        cons(imp(eq(V(h), C(a)), eq(V(owner[a]), C(g))))
    else:
        # No arc shared by paths in different groups (pairwise over slots).
        for p in range(inst.npaths):
            for q in range(p + 1, inst.npaths):
                if inst.groups[p] == inst.groups[q]:
                    continue
                for hp in hops[p]:
                    for hq in hops[q]:
                        cons(lor(eq(V(hp), C(NONE)), ne(V(hp), V(hq))))
    info["n_vars"] = nid[0]
    return b, info


def reach_graph(inst, e):
    """States (one per port) and edges (from, arc, to) of a path ending at e:
    usable arcs not leaving e, then e loops on NONE."""
    states = [(v,) for v in range(inst.P)]
    edges = [(inst.arcs[a][0], a, inst.arcs[a][1]) for a in inst.usable
             if inst.arcs[a][0] != e]
    edges.append((e, inst.NONE, e))
    return states, edges


def add_reach(ctx, inst, info):
    for p, (s, e, _) in enumerate(inst.req):
        states, edges = reach_graph(inst, e)
        rc = ctx.add_reach([[x] for x in info["ports"][p]], info["hops"][p], states, edges)
        if rc != 0:
            return rc
    return 0


def check(inst, paths):
    bad = []
    for p, hs in enumerate(paths):
        s, e, _ = inst.req[p]
        arcs = [inst.arcs[h] for h in hs]
        if not arcs or arcs[0][0] != s or arcs[-1][1] != e:
            bad.append(f"path {p}: wrong endpoints")
        if len(hs) < inst.min_hops:
            bad.append(f"path {p}: too short")
        for k in range(1, len(arcs)):
            if arcs[k - 1][1] != arcs[k][0]:
                bad.append(f"path {p}: broken chain at {k}")
        if any(inst.owner[h] != inst.part for h in hs):
            bad.append(f"path {p}: arc outside partition")
    for p in range(len(paths)):
        for q in range(p + 1, len(paths)):
            if inst.groups[p] != inst.groups[q] and set(paths[p]) & set(paths[q]):
                bad.append(f"paths {p},{q} share an arc")
    return bad


def main(argv=None):
    ap = argparse.ArgumentParser()
    ap.add_argument("inst")
    ap.add_argument("--enc", default="pin", choices=["pin", "pinite", "const", "reach", "reachfull", "reachctx"])
    ap.add_argument("--hints", default="none", choices=["none", "first", "reach"])
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--lcg", action="store_true")
    ap.add_argument("--fair", action="store_true")
    ap.add_argument("--no-soft", action="store_true")
    ap.add_argument("--time-ms", type=int, default=30000)
    ap.add_argument("--max-restarts", type=int, default=0)
    ap.add_argument("--disj", default="pair", choices=["pair", "arc"])
    ap.add_argument("--short", default="soft", choices=["soft", "tight"])
    ap.add_argument("--tight-ms", type=int, default=5000)
    ap.add_argument("--routes", action="store_true", help="add the chosen routes to the JSON")
    a = ap.parse_args(argv)

    inst = Inst(json.load(open(a.inst)))
    t0 = time.perf_counter()
    tsum = {"build": 0.0, "compile": 0.0, "solve": 0.0, "n": 0}

    def solve_once(soft, caps, time_ms):
        """Build, compile and solve once; returns (status, paths, err)."""
        ta = time.perf_counter()
        b, info = build(inst, a.enc, a.hints, soft, a.disj, caps)
        problem, _ = b.finalize()
        tb = time.perf_counter()
        status, paths, err = None, None, ""
        try:
            with SolveCtx(problem) as ctx:
                tc = time.perf_counter()
                if a.enc == "reachctx":
                    rc = add_reach(ctx, inst, info)
                    if rc != 0:
                        err = f"add_reach rc={rc}"
                if not err:
                    st = ctx.solve(seed=a.seed, use_lcg=a.lcg, fair_pick=a.fair,
                                   time_limit_ms=time_ms, max_restarts=a.max_restarts)
                    status = STATUS.get(st, str(st))
                    if st == SOLVE_OK:
                        paths = [[ctx.get_value(h) for h in H if ctx.get_value(h) != inst.NONE]
                                 for H in info["hops"]]
                td = time.perf_counter()
        except Exception as ex:            # compile failures surface here
            err = f"{type(ex).__name__}: {ex}"
            tc = td = time.perf_counter()
        tsum["build"] += tb - ta
        tsum["compile"] += tc - tb
        tsum["solve"] += td - tc
        tsum["n"] += 1
        return status, paths, err, info

    if a.short == "soft":
        status, paths, err, info = solve_once(not a.no_soft, None, a.time_ms)
    else:
        # tight: hard constraints only, then per path cap its length (hard
        # h_i == NONE past the cap): first at its BFS lower bound, then one
        # below its current length, while the problem stays SAT.
        caps = [None] * inst.npaths
        status, paths, err, info = solve_once(False, caps, a.time_ms)
        def tighten(p, c):
            nonlocal caps, paths
            trial = list(caps)
            trial[p] = c
            _, paths2, _, _ = solve_once(False, trial, a.tight_ms)
            if paths2:
                caps, paths = trial, paths2
            return bool(paths2)

        if paths:
            # All at their lower bound at once: one solve when it fits.
            lbs = [inst.min_len(p) for p in range(inst.npaths)]
            _, paths2, _, _ = solve_once(False, lbs, a.tight_ms)
            if paths2:
                caps, paths = lbs, paths2
        for p in range(inst.npaths if paths else 0):
            if caps[p] is not None:
                continue
            lb = inst.min_len(p)
            if len(paths[p]) > lb and not tighten(p, lb):
                while len(paths[p]) - 1 > lb and tighten(p, len(paths[p]) - 1):
                    pass
            caps[p] = len(paths[p])
    bad = check(inst, paths) if paths else []
    res = {
        "inst": a.inst.rsplit("/", 1)[-1].removesuffix(".json"),
        "enc": a.enc, "hints": a.hints, "lcg": a.lcg, "fair": a.fair, "seed": a.seed,
        "ports": inst.P, "arcs": inst.A, "paths": inst.npaths,
        "vars": info["n_vars"], "cons": info["n_cons"],
        "status": status or "ERROR", "err": err,
        "build_s": round(tsum["build"], 3), "compile_s": round(tsum["compile"], 3),
        "solve_s": round(tsum["solve"], 3), "solves": tsum["n"], "short": a.short,
        "lengths": [len(x) for x in paths] if paths else None,
        "witness": [len(w) for w in json.load(open(a.inst))["witness"]],
        "check": "OK" if paths and not bad else ("; ".join(bad) if bad else "-"),
    }
    if a.routes:
        res["routes"] = paths
    print(json.dumps(res))
    return 0 if res["status"] == "OK" and res["check"] == "OK" else 1


if __name__ == "__main__":
    sys.exit(main())
