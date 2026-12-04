"""The inference tree of guarded_tree.py, grown by demands (G1d, Stage A).

W transforms ``o == i + c`` (c = 1..W) and a source ``o == 0``; the
scenario needs ``R == (d-1) * W``, so at least d-1 transforms and a source.
guarded_tree.py lays out all ~(W+1)^d instances; here they are templates,
and each solve grows only the demands its grow literals name.

    PYTHONPATH=src python bench/arrange_tree.py W d [seeds] [--path] [--share]

--path grows by path (G1d), not by level; --share needs it.
"""
import sys
import time

from dv_solve.arrange import SOLVE_DEEPER, SOLVE_LIMIT, Arrangement
from dv_solve.ctx import SOLVE_OK, SolveCtx
from dv_solve.problem import BIN_ADD, BIN_EQ, SolveProblem

WIDTH = 16


def _transform(c):
    sp = SolveProblem()
    sp.add_var(0, WIDTH, False, 0, (1 << WIDTH) - 1)      # i
    sp.add_var(1, WIDTH, False, 0, (1 << WIDTH) - 1)      # o
    sp.add_constraint(sp.expr_binary(BIN_EQ, sp.expr_var(1),
                                     sp.expr_binary(BIN_ADD, sp.expr_var(0), sp.expr_const(c))))
    return sp


def _source():
    sp = SolveProblem()
    sp.add_var(0, WIDTH, False, 0, (1 << WIDTH) - 1)
    sp.add_constraint(sp.expr_binary(BIN_EQ, sp.expr_var(0), sp.expr_const(0)))
    return sp


def _once(W, d, seed, share, limit, growth):
    root = SolveProblem()
    root.add_var(0, WIDTH, False, 0, (1 << WIDTH) - 1)
    root.add_constraint(root.expr_binary(BIN_EQ, root.expr_var(0),
                                         root.expr_const((d - 1) * W)))
    with SolveCtx(root) as ctx:
        a = Arrangement(ctx, share=share, limit=limit, growth=growth)
        ts = [a.template(_transform(c), outputs={"o": [1]}, inputs={"i": [0]})
              for c in range(1, W + 1)]
        s = a.template(_source(), outputs={"o": [0]})
        serving = [(t, "o") for t in ts] + [(s, "o")]
        for t in ts:
            a.candidates(t, "i", serving)
        a.demand([0], extends=serving)
        rc = a.solve(seed=seed, fair_pick=True)
        return rc, a.rounds, len(a.instances), len(a.present()), ctx.n_vars


def run(W, d, seed, share, limit=100000, growth="levels"):
    """Levels first; a chain past their ``max_levels`` by path, afresh."""
    t0 = time.perf_counter()
    rc, rounds, n, present, nv = _once(W, d, seed, share, limit, growth)
    if rc == SOLVE_DEEPER:
        growth = "levels+path"
        rc, r2, n, present, nv = _once(W, d, seed, share, limit, "path")
        rounds += r2
    return rc, time.perf_counter() - t0, rounds, n, present, nv, growth


def main(argv):
    share = "--share" in argv
    growth = "path" if "--path" in argv or share else "levels"
    args = [x for x in argv if not x.startswith("--")]
    W, d = int(args[0]), int(args[1])
    seeds = int(args[2]) if len(args) > 2 else 3
    for seed in range(1, seeds + 1):
        rc, dt, rounds, n, present, nv, how = run(W, d, seed, share, growth=growth)
        print(f"W={W} d={d} seed={seed} growth={how} share={share} rc={rc} {dt * 1e3:.1f} ms "
              f"rounds={rounds} instances={n} present={present} vars={nv}")


if __name__ == "__main__":
    main(sys.argv[1:])
