"""A pre-expanded inference tree as nested guarded groups (G1a experiment).

Each instance is a group: an output leaf `o`, and for a transform, an input
leaf `i` with `o == i + c_t` and a demand that one of its candidate
children supply `i`. A source has `o == 0` and no input. The scenario needs
`R == V`; with c_t = 1..W, V = (d-1) * W is reachable only by a chain of d-1
max-type transforms ending in a source, so the search must find one path of
depth d in a tree of ~(W+1)^d groups. The children's presence variables are
members of the parent's group, so a subtree under an absent instance is
fixed absent by propagation alone.

    PYTHONPATH=src python bench/guarded_tree.py W d [seeds]
"""
import sys
import time

from dv_solve.ctx import SOLVE_OK, SolveCtx
from dv_solve.problem import BIN_ADD, BIN_EQ, BIN_GTE, SolveProblem

WIDTH = 16


def build(W, d):
    sp = SolveProblem()
    sp.add_var(0, WIDTH, False, 0, (1 << WIDTH) - 1)          # R
    V = (d - 1) * W                                    # d-1 max transforms, then a source
    sp.add_constraint(sp.expr_binary(BIN_EQ, sp.expr_var(0), sp.expr_const(V)))
    for k in range(W + 1):                                     # root's candidates
        sp.add_var(1 + k, 1, False, 0, 1)
    sp.add_constraint(_at_least_one(sp, list(range(1, W + 2))))
    ctx = SolveCtx(sp)
    n_groups = 0
    # (presence var, the input leaf it serves, depth)
    work = [(1 + k, 0, 1, k) for k in range(W + 1)]
    chain_out = {}
    while work:
        e, serves, depth, kind = work.pop()
        base = ctx.n_vars
        g = SolveProblem()
        o = base
        g.add_var(o, WIDTH, False, 0, (1 << WIDTH) - 1)
        g.add_constraint(g.expr_binary(BIN_EQ, g.expr_var(o), g.expr_var(serves)))
        kids = []
        if kind == W or depth == d:                            # a source
            g.add_constraint(g.expr_binary(BIN_EQ, g.expr_var(o), g.expr_const(0)))
        else:                                                  # transform c = kind + 1
            i = base + 1
            g.add_var(i, WIDTH, False, 0, (1 << WIDTH) - 1)
            g.add_constraint(g.expr_binary(
                BIN_EQ, g.expr_var(o),
                g.expr_binary(BIN_ADD, g.expr_var(i), g.expr_const(kind + 1))))
            kids = [base + 2 + k for k in range(W + 1)]
            for kv in kids:
                g.add_var(kv, 1, False, 0, 1)
            g.add_constraint(_at_least_one(g, kids))
        rc = ctx.add_constraint(g, guard=e)
        assert rc == 0, (rc, n_groups, ctx.n_vars)
        n_groups += 1
        chain_out[e] = (o, kind)
        for k, kv in enumerate(kids):
            work.append((kv, base + 1, depth + 1, k))
    return ctx, n_groups, V, chain_out


def _at_least_one(sp, ids):
    acc = sp.expr_var(ids[0])
    for v in ids[1:]:
        acc = sp.expr_binary(BIN_ADD, acc, sp.expr_var(v))
    return sp.expr_binary(BIN_GTE, acc, sp.expr_const(1))


def main():
    W, d = int(sys.argv[1]), int(sys.argv[2])
    seeds = int(sys.argv[3]) if len(sys.argv) > 3 else 5
    t0 = time.perf_counter()
    ctx, n_groups, V, chain = build(W, d)
    t1 = time.perf_counter()
    print(f"W={W} d={d}: {n_groups} groups, {ctx.n_vars} vars, build {t1 - t0:.2f}s")
    for lcg in (False, True):
        for s in range(1, seeds + 1):
            ctx.reset()
            t = time.perf_counter()
            rc = ctx.solve(seed=s, fair_pick=True, use_lcg=lcg, time_limit_ms=20000)
            dt = time.perf_counter() - t
            if rc != SOLVE_OK:
                print(f"  lcg={lcg} seed={s}: rc={rc} after {dt:.2f}s")
                continue
            present = [e for e in chain if ctx.get_value(e) == 1]
            assert ctx.get_value(0) == V
            print(f"  lcg={lcg} seed={s}: {dt * 1000:.1f} ms, {len(present)} present")
    ctx.destroy()


if __name__ == "__main__":
    main()
