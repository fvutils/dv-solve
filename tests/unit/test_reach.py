"""``dvs_solver_add_reach``: a chain of layers constrained to a path in an
explicit graph (docs/design/growing-problems-design.md 4.2).

The power-state model of pssc's inference report: four domains, levels
0..5, a child never above its parent; one step moves one domain one level.
Reaching all-2 from all-0 takes 8 steps, all-5 takes 20. With the graph,
"not in fewer steps" is propagation: no search.
"""
import itertools
import random

import pytest

from dv_solve.builder import SolveProblemBuilder
from dv_solve.ctx import SolveCtx
from dv_solve.problem import BIN_EQ

SOLVE_OK, SOLVE_UNSAT = 0, 1


def _power_graph():
    states = [s for s in itertools.product(range(6), repeat=4)
              if s[1] <= s[0] and s[2] <= s[1] and s[3] <= s[1]]
    ix = {s: i for i, s in enumerate(states)}
    edges = [(i, 0, i) for i in range(len(states))]          # skip
    for i, s in enumerate(states):
        for d in range(4):
            for up, lab in ((1, 1 + 2 * d), (0, 2 + 2 * d)):
                t = list(s)
                t[d] += 1 if up else -1
                if tuple(t) in ix:
                    edges.append((i, lab, ix[tuple(t)]))
    return states, edges


def _chain(H, F=4, width=3, lab_hi=8):
    """Variables for layers 0..H (F fields each), then H labels."""
    b = SolveProblemBuilder()
    layers = []
    vid = 0
    for k in range(H + 1):
        layers.append(list(range(vid, vid + F)))
        for _ in range(F):
            b.add_var(vid, width, False, 0, (1 << width) - 1)
            vid += 1
    labels = list(range(vid, vid + H))
    for _ in range(H):
        b.add_var(vid, 4, False, 0, lab_hi)
        vid += 1
    return b, layers, labels


def _eq(b, v, c):
    b.add_constraint(b.expr_binary(BIN_EQ, b.expr_var(v), b.expr_const(c)))


def _power_ctx(H, start, target):
    states, edges = _power_graph()
    b, layers, labels = _chain(H)
    for f in range(4):
        _eq(b, layers[0][f], start[f])
        _eq(b, layers[H][f], target[f])
    buf, _ = b.finalize()
    ctx = SolveCtx(buf)
    rc = ctx.add_reach(layers, labels, states, edges)
    return b, ctx, rc, layers, labels, states, edges


@pytest.mark.parametrize("H,target,ok", [
    (8, (2, 2, 2, 2), True),
    (7, (2, 2, 2, 2), False),
    (20, (5, 5, 5, 5), True),
    (19, (5, 5, 5, 5), False),
    (32, (5, 5, 5, 5), True),
])
def test_power_chain(H, target, ok):
    b, ctx, rc, layers, labels, states, edges = _power_ctx(H, (0, 0, 0, 0), target)
    try:
        if not ok:
            # too short: refuted by the add's own propagation
            assert rc == -2
            return
        assert rc == 0
        es = {(states[f], l, states[t]) for f, l, t in edges}
        for seed in range(8):
            cp = ctx.checkpoint()
            assert ctx.solve(seed=seed, use_lcg=True, fair_pick=True) == SOLVE_OK
            path = [tuple(ctx.get_value(v) for v in layer) for layer in layers]
            labs = [ctx.get_value(v) for v in labels]
            assert path[0] == (0, 0, 0, 0) and path[-1] == target
            for k in range(H):
                assert (path[k], labs[k], path[k + 1]) in es
            ctx.restore(cp)
    finally:
        ctx.destroy()
        b.destroy()


def _brute(L, F, dom, states, edges, fixed):
    """Is there a path whose layer fields satisfy `fixed` {(k, f): v}?"""
    adj = {}
    for f, l, t in edges:
        adj.setdefault(f, []).append(t)
    ok = lambda k, s: all(states[s][f] == v for (kk, f), v in fixed.items() if kk == k)
    cur = {s for s in range(len(states)) if ok(0, s)}
    for k in range(1, L):
        cur = {t for s in cur for t in adj.get(s, ()) if ok(k, t)}
    return bool(cur)


@pytest.mark.parametrize("seed", range(40))
def test_random_graphs_agree_with_brute_force(seed):
    """Random graph, random pins: the solver's verdict and its path match a
    direct search, with and without clause learning."""
    rng = random.Random(seed)
    L, F, width = rng.randint(2, 6), rng.randint(1, 2), 2
    dom = range(1 << width)
    states = list(itertools.product(dom, repeat=F))
    rng.shuffle(states)
    states = states[:rng.randint(2, len(states))]
    edges = [(rng.randrange(len(states)), rng.randint(0, 3), rng.randrange(len(states)))
             for _ in range(rng.randint(1, 3 * len(states)))]
    for trial in range(6):
        fixed = {}
        for _ in range(rng.randint(0, 3)):
            fixed[(rng.randrange(L), rng.randrange(F))] = rng.choice(list(dom))
        want = _brute(L, F, dom, states, edges, fixed)
        for lcg in (False, True):
            b, layers, labels = _chain(L - 1, F, width, lab_hi=3)
            for (k, f), v in fixed.items():
                _eq(b, layers[k][f], v)
            buf, _ = b.finalize()
            ctx = SolveCtx(buf)
            try:
                rc = ctx.add_reach(layers, labels, states, edges)
                if rc == -2:
                    assert not want, (seed, trial)
                    continue
                assert rc == 0
                got = ctx.solve(seed=trial, use_lcg=lcg)
                assert got == (SOLVE_OK if want else SOLVE_UNSAT), (seed, trial, lcg)
                if got == SOLVE_OK:
                    es = set(edges)
                    path = [tuple(ctx.get_value(v) for v in layer) for layer in layers]
                    ids = [states.index(p) for p in path]
                    labs = [ctx.get_value(v) for v in labels]
                    for k in range(L - 1):
                        assert any((ids_k, labs[k], t) in es
                                   for ids_k in [i for i, s in enumerate(states) if s == path[k]]
                                   for t in [i for i, s in enumerate(states) if s == path[k + 1]])
            finally:
                ctx.destroy()
                b.destroy()


def test_restore_removes_the_constraint():
    states, edges = _power_graph()
    b, layers, labels = _chain(3)
    for f in range(4):
        _eq(b, layers[0][f], 0)
    buf, _ = b.finalize()
    ctx = SolveCtx(buf)
    try:
        cp = ctx.checkpoint()
        assert ctx.add_reach(layers, labels, states, edges) == 0
        assert ctx.pin(layers[3][0], 3)
        assert ctx.solve(seed=0) == SOLVE_OK
        ctx.restore(cp)
        cp = ctx.checkpoint()
        assert ctx.pin(layers[3][0], 7)        # no reach: anything goes
        assert ctx.solve(seed=0) == SOLVE_OK
        ctx.restore(cp)
    finally:
        ctx.destroy()
        b.destroy()


def _paths(L, states, edges):
    adj = {}
    for f, l, t in edges:
        adj.setdefault(f, []).append((l, t))
    def walk(path, labs):
        if len(path) == L:
            yield path, labs
            return
        for l, t in adj.get(path[-1], ()):
            yield from walk(path + [t], labs + [l])
    for s in range(len(states)):
        yield from walk([s], [])


@pytest.mark.parametrize("seed", range(60))
def test_side_constraints_drive_learning(seed):
    """Random graph plus random binary constraints between chain variables
    that the propagator does not know: the search conflicts, and learning
    goes through the reach explainer. The verdict must match enumeration
    (and, in a DVS_STEP_CHECK build, every explanation is checked)."""
    from dv_solve.problem import BIN_NEQ, BIN_LT
    rng = random.Random(1000 + seed)
    L, F, width = rng.randint(3, 5), rng.randint(1, 2), 2
    dom = range(1 << width)
    states = list(itertools.product(dom, repeat=F))
    rng.shuffle(states)
    states = states[:rng.randint(3, len(states))]
    edges = sorted({(rng.randrange(len(states)), rng.randint(0, 3), rng.randrange(len(states)))
                    for _ in range(rng.randint(len(states), 3 * len(states)))})
    side = []
    for _ in range(rng.randint(2, 6)):
        a = (rng.randrange(L), rng.randrange(F))
        c = (rng.randrange(L), rng.randrange(F))
        if a != c:
            side.append((rng.choice((BIN_NEQ, BIN_LT)), a, c))
    def holds(path):
        val = lambda k, f: states[path[k]][f]
        return all((val(*a) != val(*c)) if op == BIN_NEQ else (val(*a) < val(*c))
                   for op, a, c in side)
    want = any(holds(p) for p, _ in _paths(L, states, edges))
    for lcg in (False, True):
        b, layers, labels = _chain(L - 1, F, width, lab_hi=3)
        for op, a, c in side:
            b.add_constraint(b.expr_binary(op, b.expr_var(layers[a[0]][a[1]]),
                                           b.expr_var(layers[c[0]][c[1]])))
        buf, _ = b.finalize()
        ctx = SolveCtx(buf)
        try:
            rc = ctx.add_reach(layers, labels, states, edges)
            if rc == -2:
                assert not want
                continue
            got = ctx.solve(seed=seed, use_lcg=lcg)
            assert got == (SOLVE_OK if want else SOLVE_UNSAT), (seed, lcg)
            if got == SOLVE_OK:
                path = [states.index(tuple(ctx.get_value(v) for v in layer)) for layer in layers]
                labs = [ctx.get_value(v) for v in labels]
                assert all((path[k], labs[k], path[k + 1]) in set(edges) for k in range(L - 1))
                assert holds(path)
        finally:
            ctx.destroy()
            b.destroy()


def _power_soft_ctx(H, target, soft_skips):
    """The power chain with a soft "label k is a skip" for each k given."""
    states, edges = _power_graph()
    b, layers, labels = _chain(H)
    for f in range(4):
        _eq(b, layers[0][f], 0)
        _eq(b, layers[H][f], target[f])
    for k in soft_skips:
        b.add_soft_constraint(b.expr_binary(BIN_EQ, b.expr_var(labels[k]), b.expr_const(0)))
    buf, _ = b.finalize()
    ctx = SolveCtx(buf)
    rc = ctx.add_reach(layers, labels, states, edges)
    return b, ctx, rc, layers, labels, states, edges


@pytest.mark.parametrize("lcg,fair", [(False, False), (True, False), (False, True), (True, True)])
@pytest.mark.parametrize("skips,all_hold", [
    (range(20, 24), True),     # 20 moves, then 4 skips: every soft holds
    (range(0, 24), False),     # all skips: some softs must be relaxed
])
def test_softs_relax_instead_of_refuting_the_add(lcg, fair, skips, all_hold):
    # Softs are assumed active while the add propagates: a conflict then
    # is not a refutation (rc=-2), the solve relaxes softs (B138).
    H, target = 24, (5, 5, 5, 5)
    b, ctx, rc, layers, labels, states, edges = _power_soft_ctx(H, target, skips)
    try:
        assert rc == 0
        es = {(states[f], l, states[t]) for f, l, t in edges}
        for seed in range(4):
            cp = ctx.checkpoint()
            assert ctx.solve(seed=seed, use_lcg=lcg, fair_pick=fair) == SOLVE_OK
            path = [tuple(ctx.get_value(v) for v in layer) for layer in layers]
            labs = [ctx.get_value(v) for v in labels]
            assert path[0] == (0, 0, 0, 0) and path[-1] == target
            for k in range(H):
                assert (path[k], labs[k], path[k + 1]) in es
            if all_hold:
                assert all(labs[k] == 0 for k in skips)
            ctx.restore(cp)
    finally:
        ctx.destroy()
        b.destroy()


def test_softs_do_not_hide_a_hard_refutation():
    # Too short whatever the softs: the add stands, the solve says UNSAT.
    b, ctx, rc, *_ = _power_soft_ctx(19, (5, 5, 5, 5), range(0, 19))
    try:
        assert rc == 0
        assert ctx.solve(seed=1, use_lcg=True) == SOLVE_UNSAT
    finally:
        ctx.destroy()
        b.destroy()
