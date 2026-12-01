"""Power-state chains as raw dv-solve problems (growing-problems plan R4).

The pssc inference report's model: D domains, levels 0..MAXLVL, a child never
above its parent (d1 <= d0, dk <= d1 for k >= 2); one step moves one domain
one level. The chain is H steps of per-step constraints (the exact encoding,
design 4.1): a selector a_k in 0..2D (0 skip, 1+2d up, 2+2d down), each
choice's effect guarded by it, skips last. The target is every domain at TGT,
which is D*TGT steps from all-0.

Modes:
  steps   per-step constraints only (what a solver without the graph sees)
  reach   per-step constraints plus prop_reach over the explicit graph
  ladder  steps, but with horizons grown 4, 8, 16, ... from below, as an
          outer loop would (each failing horizon is a refutation)

    python bench/reach/power_chain.py --mode reach --domains 4 --tgt 5 --slack 0
"""
import argparse
import itertools
import time

from dv_solve.builder import SolveProblemBuilder
from dv_solve.ctx import SolveCtx
from dv_solve.problem import BIN_AND, BIN_EQ, BIN_LTE, BIN_NEQ, BIN_OR, BIN_ADD, BIN_SUB


def graph(D, maxlvl):
    def ok(s):
        return s[1] <= s[0] and all(s[k] <= s[1] for k in range(2, D)) if D > 1 else True
    states = [s for s in itertools.product(range(maxlvl + 1), repeat=D) if ok(s)]
    ix = {s: i for i, s in enumerate(states)}
    edges = [(i, 0, i) for i in range(len(states))]
    for i, s in enumerate(states):
        for d in range(D):
            for up, lab in ((1, 1 + 2 * d), (0, 2 + 2 * d)):
                t = list(s)
                t[d] += 1 if up else -1
                if tuple(t) in ix:
                    edges.append((i, lab, ix[tuple(t)]))
    return states, edges


def build(D, maxlvl, H, tgt):
    b = SolveProblemBuilder()
    vid = 0
    layers = []
    for k in range(H + 1):
        layers.append(list(range(vid, vid + D)))
        for _ in range(D):
            b.add_var(vid, 4, False, 0, 15)
            vid += 1
    labels = list(range(vid, vid + H))
    for _ in range(H):
        b.add_var(vid, 5, False, 0, 2 * D)
        vid += 1
    V, C = b.expr_var, b.expr_const
    E = lambda x, y: b.expr_binary(BIN_EQ, x, y)
    AND = lambda xs: xs[0] if len(xs) == 1 else b.expr_binary(BIN_AND, xs[0], AND(xs[1:]))
    IMP = lambda c, body: b.expr_binary(BIN_OR, b.expr_binary(BIN_NEQ, c[0], c[1]), body)
    for k, lay in enumerate(layers):
        b.add_constraint(b.expr_binary(BIN_LTE, V(lay[0]), C(maxlvl)))
        if D > 1:
            b.add_constraint(b.expr_binary(BIN_LTE, V(lay[1]), V(lay[0])))
        for d in range(2, D):
            b.add_constraint(b.expr_binary(BIN_LTE, V(lay[d]), V(lay[1])))
        if k == 0:
            for d in range(D):
                b.add_constraint(E(V(lay[d]), C(0)))
        if k == H:
            for d in range(D):
                b.add_constraint(E(V(lay[d]), C(tgt)))
    for k in range(1, H + 1):
        a, p, n = V(labels[k - 1]), layers[k - 1], layers[k]
        b.add_constraint(IMP((a, C(0)), AND([E(V(n[d]), V(p[d])) for d in range(D)])))
        for d in range(D):
            others = [E(V(n[j]), V(p[j])) for j in range(D) if j != d]
            up = E(V(n[d]), b.expr_binary(BIN_ADD, V(p[d]), C(1)))
            dn = E(b.expr_binary(BIN_ADD, V(n[d]), C(1)), V(p[d]))
            b.add_constraint(IMP((a, C(1 + 2 * d)), AND(others + [up])))
            b.add_constraint(IMP((a, C(2 + 2 * d)), AND(others + [dn])))
        if k < H:   # skips last
            b.add_constraint(IMP((a, C(0)), E(V(labels[k]), C(0))))
    buf, _ = b.finalize()
    return b, SolveCtx(buf), layers, labels


def run(D, maxlvl, H, tgt, use_reach, seed, restarts):
    t0 = time.perf_counter()
    b, ctx, layers, labels = build(D, maxlvl, H, tgt)
    if use_reach:
        states, edges = graph(D, maxlvl)
        rc = ctx.add_reach(layers, labels, states, edges)
        if rc == -2:
            ctx.destroy(); b.destroy()
            return "unsat(prop)", time.perf_counter() - t0
    rc = ctx.solve(seed=seed, use_lcg=True, max_restarts=restarts, fair_pick=True)
    ctx.destroy()
    b.destroy()
    return {0: "sat", 1: "unsat", 2: "timeout"}.get(rc, rc), time.perf_counter() - t0


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--mode", choices=("steps", "reach", "ladder"), default="reach")
    ap.add_argument("--domains", type=int, default=4)
    ap.add_argument("--maxlvl", type=int, default=5)
    ap.add_argument("--tgts", default="1,2,3,4,5")
    ap.add_argument("--slack", type=int, default=0, help="horizon = distance + slack")
    ap.add_argument("--seeds", type=int, default=3)
    ap.add_argument("--restarts", type=int, default=2000)
    a = ap.parse_args()
    for tgt in (int(x) for x in a.tgts.split(",")):
        dist = a.domains * tgt
        times, verdicts = [], set()
        for seed in range(a.seeds):
            if a.mode == "ladder":
                H, tot = 4, 0.0
                while True:
                    v, t = run(a.domains, a.maxlvl, H, tgt, False, seed, a.restarts)
                    tot += t
                    if v != "unsat":
                        break
                    H *= 2
                verdicts.add("%s@H=%d" % (v, H))
                times.append(tot)
            else:
                v, t = run(a.domains, a.maxlvl, dist + a.slack, tgt, a.mode == "reach",
                           seed, a.restarts)
                verdicts.add(v)
                times.append(t)
        times.sort()
        print("mode=%-6s D=%d depth=%-3d H=%-3s %-22s median %.3fs  max %.3fs" % (
            a.mode, a.domains, dist, "-" if a.mode == "ladder" else dist + a.slack,
            ",".join(sorted(verdicts)), times[len(times) // 2], times[-1]), flush=True)


if __name__ == "__main__":
    main()
