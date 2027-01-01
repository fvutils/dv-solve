"""Demands and growth (dv_solve.arrange; scenario-shapes design 4.3, steps
G1c and G1d, Stage A).

The harness draws small template sets at random: sources (an output in a
range) and steps (an output that is the input plus a constant, below a
cap). Its oracle is independent of the solver: a fixpoint over the values
each template's output can take in some finite tree of instances. A root
demand ``r == target`` is satisfiable exactly when the target is in the
set of a template that may serve it. The arrangement must agree on every
case, and every solution it gives is checked by evaluation.
"""
import random
import sys

import pytest

from dv_solve.arrange import SOLVE_DEEPER, SOLVE_LIMIT, Arrangement, value
from dv_solve.ctx import SOLVE_OK, SOLVE_TIMEOUT, SOLVE_UNSAT, SolveCtx
from dv_solve.problem import (BIN_ADD, BIN_BAND, BIN_BOR, BIN_BXOR, BIN_EQ, BIN_GTE, BIN_LSHIFT,
                               BIN_LTE, BIN_MUL, BIN_OR, SolveProblem)

W = 4      # bits per value: 0..15


def _src(lo, hi):
    sp = SolveProblem()
    sp.add_var(0, W, False, 0, (1 << W) - 1)
    sp.add_constraint(sp.expr_binary(BIN_GTE, sp.expr_var(0), sp.expr_const(lo)))
    sp.add_constraint(sp.expr_binary(BIN_LTE, sp.expr_var(0), sp.expr_const(hi)))
    return sp


def _step(c, cap):
    sp = SolveProblem()
    sp.add_var(0, W, False, 0, (1 << W) - 1)      # in
    sp.add_var(1, W, False, 0, (1 << W) - 1)      # out
    sp.add_constraint(sp.expr_binary(BIN_EQ, sp.expr_var(1),
                                     sp.expr_binary(BIN_ADD, sp.expr_var(0), sp.expr_const(c))))
    sp.add_constraint(sp.expr_binary(BIN_LTE, sp.expr_var(1), sp.expr_const(cap)))
    return sp


def _draw(rng):
    """Templates as ("src", lo, hi) or ("step", c, cap), each step fed by a
    random non-empty subset of all templates."""
    kinds = []
    for _ in range(rng.randint(1, 2)):
        lo = rng.randint(0, 6)
        kinds.append(("src", lo, rng.randint(lo, lo + 2)))
    for _ in range(rng.randint(1, 3)):
        kinds.append(("step", rng.randint(1, 4), rng.randint(5, 15)))
    feeds = {i: sorted(rng.sample(range(len(kinds)), rng.randint(1, len(kinds))))
             for i, k in enumerate(kinds) if k[0] == "step"}
    serve = sorted(rng.sample(range(len(kinds)), rng.randint(1, len(kinds))))
    return kinds, feeds, serve


def _oracle(kinds, feeds):
    """out[i]: the values template i's output takes in some finite tree."""
    out = [set() for _ in kinds]
    changed = True
    while changed:
        changed = False
        for i, k in enumerate(kinds):
            if k[0] == "src":
                new = set(range(k[1], k[2] + 1))
            else:
                ins = set().union(*(out[j] for j in feeds[i]))
                new = {v + k[1] for v in ins if v + k[1] <= k[2]}
            if not new <= out[i]:
                out[i] |= new
                changed = True
    return out


def _min_depth(kinds, feeds, serve, target, most=64):
    """The fewest instances on a chain that gives *target*, or None."""
    out = [set() for _ in kinds]
    for k in range(1, most + 1):
        prev, out = out, []
        for i, kd in enumerate(kinds):
            if kd[0] == "src":
                out.append(set(range(kd[1], kd[2] + 1)))
            else:
                ins = set().union(*(prev[j] for j in feeds[i]))
                out.append({v + kd[1] for v in ins if v + kd[1] <= kd[2]})
        if any(target in out[j] for j in serve):
            return k
    return None


def _build(ctx, kinds, feeds, serve, target, share, limit, growth="levels", levels=4):
    kw = {"max_levels": levels} if growth == "levels" else {}
    a = Arrangement(ctx, share=share, limit=limit, growth=growth, **kw)
    for k in kinds:
        if k[0] == "src":
            a.template(_src(k[1], k[2]), outputs={"out": [0]})
        else:
            a.template(_step(k[1], k[2]), outputs={"out": [1]}, inputs={"in": [0]})
    for i, js in feeds.items():
        a.candidates(i, "in", [(j, "out") for j in js])
    a.demand([0], extends=[(j, "out") for j in serve])
    return a


def _root(target):
    sp = SolveProblem()
    sp.add_var(0, W, False, 0, (1 << W) - 1)
    sp.add_constraint(sp.expr_binary(BIN_EQ, sp.expr_var(0), sp.expr_const(target)))
    return sp


def _check(ctx, a, kinds, target):
    """Evaluate the solution: every present instance's constraints, every
    present demand served exactly once by a present supplier with equal
    leaves, and producers before consumers. Values are the arrangement's:
    a solve's bounds are taken back after it, and the context's are gone."""
    g = a.get_value
    assert g(0) == target
    for x in a.present():
        k = kinds[x.tid]
        if k[0] == "src":
            assert k[1] <= g(x.var(0)) <= k[2]
        else:
            assert g(x.var(1)) == g(x.var(0)) + k[1] <= k[2]
    for d in a.demands:
        owner_present = d.owner is None or g(a.instances[d.owner].presence) == 1
        chosen = [a.bindings[b] for b in d.bindings if g(a.bindings[b].lit) == 1]
        if not owner_present:
            assert not chosen
            continue
        assert len(chosen) == 1, f"demand {d.index}: {len(chosen)} suppliers"
        sup = a.instances[chosen[0].supplier]
        assert g(sup.presence) == 1
        out = a.templates[sup.tid].outputs["out"]
        assert [g(v) for v in d.leaves] == [g(sup.var(i)) for i in out]
        if a.share and d.owner is not None:
            assert g(sup.order) < g(a.instances[d.owner].order)


CASES = range(150)
# A solve whose answer the oracle checks exactly gets more than the 10 s
# wall-clock default: some UNSAT proofs take 3-5 s here, and on a slower CI
# runner they ran out (cases 90 and 315 on GitHub) as SOLVE_TIMEOUT.
ORACLE_MS = 120_000


@pytest.mark.parametrize("growth,share,levels", [
    ("levels", False, 64), ("levels", False, 4), ("path", False, None), ("path", True, None)])
def test_growth_agrees_with_the_oracle(growth, share, levels):
    stats = {"sat": 0, "unsat": 0, "deep": 0}
    for case in CASES:
        rng = random.Random(case)
        kinds, feeds, serve = _draw(rng)
        reach = set().union(*(_oracle(kinds, feeds)[j] for j in serve))
        target = rng.choice(sorted(reach)) if reach and rng.random() < 0.7 \
            else rng.randint(0, (1 << W) - 1)
        ctx = SolveCtx(_root(target))
        a = _build(ctx, kinds, feeds, serve, target, share, limit=400, growth=growth,
                   levels=levels)
        rc = a.solve(seed=case, time_limit_ms=ORACLE_MS)
        if rc == SOLVE_DEEPER:
            # longer than the levels: by path, in a context of its own
            assert levels == 4
            ctx.destroy()
            ctx = SolveCtx(_root(target))
            a = _build(ctx, kinds, feeds, serve, target, share, limit=400, growth="path")
            rc = a.solve(seed=case, time_limit_ms=ORACLE_MS)
        with ctx:
            if target in reach:
                assert rc == SOLVE_OK, (case, kinds, feeds, serve, target)
                _check(ctx, a, kinds, target)
                if levels == 64:
                    # the shortest chain there is (scenario-shapes 9, Q8)
                    assert len(a.present()) == _min_depth(kinds, feeds, serve, target), case
                stats["sat"] += 1
                stats["deep"] += len(a.present()) >= 3
            else:
                assert rc == SOLVE_UNSAT, (case, kinds, feeds, serve, target, rc)
                stats["unsat"] += 1
    # the cases reach both answers, and chains of several instances
    assert stats["sat"] > 50 and stats["unsat"] > 20 and stats["deep"] > 10, stats


def test_growth_is_needed():
    """Calibration: with no room to grow, the cases needing instances fail."""
    limited = 0
    for case in CASES:
        rng = random.Random(case)
        kinds, feeds, serve = _draw(rng)
        reach = set().union(*(_oracle(kinds, feeds)[j] for j in serve))
        if not reach:
            continue
        target = sorted(reach)[-1]
        with SolveCtx(_root(target)) as ctx:
            a = _build(ctx, kinds, feeds, serve, target, False, limit=0)
            limited += a.solve(seed=case) == SOLVE_LIMIT
    assert limited > 50


def test_growth_is_by_the_chain_not_the_tree():
    """A counter: target t needs a source and t - 2 steps. Each round grows
    the one open demand, so instances stay linear in t (two templates per
    demand), where the pre-expanded tree is 2^t."""
    for t in (4, 8, 14):
        with SolveCtx(_root(t)) as ctx:
            a = Arrangement(ctx, share=False, limit=1000, growth="path")
            s = a.template(_src(0, 2), outputs={"out": [0]})
            p = a.template(_step(1, 15), outputs={"out": [1]}, inputs={"in": [0]})
            a.candidates(p, "in", [(p, "out"), (s, "out")])
            a.demand([0], extends=[(p, "out"), (s, "out")])
            assert a.solve(seed=t) == SOLVE_OK
            assert len(a.present()) >= t - 1
            assert len(a.instances) <= 2 * t


def test_level_growth_stops_at_its_levels():
    """A chain longer than ``max_levels`` is SOLVE_DEEPER, not grown on:
    the caller grows it by path. Within them, it is the shortest."""
    def counter(t, levels):
        ctx = SolveCtx(_root(t))
        a = Arrangement(ctx, limit=1000, max_levels=levels)
        s = a.template(_src(0, 2), outputs={"out": [0]})
        p = a.template(_step(1, 15), outputs={"out": [1]}, inputs={"in": [0]})
        q = a.template(_step(3, 15), outputs={"out": [1]}, inputs={"in": [0]})
        for x in (p, q):
            a.candidates(x, "in", [(p, "out"), (q, "out"), (s, "out")])
        a.demand([0], extends=[(p, "out"), (q, "out"), (s, "out")])
        return ctx, a, a.solve(seed=t)
    ctx, a, rc = counter(14, 4)
    with ctx:
        assert rc == SOLVE_DEEPER and a.built == 4
    for t in (5, 8, 11):
        ctx, a, rc = counter(t, 8)
        with ctx:
            # steps of 3 from a source of at most 2: ceil((t - 2) / 3) + 1
            assert rc == SOLVE_OK and len(a.present()) == -(-(t - 2) // 3) + 1


def test_an_offer_serves_before_growth():
    """A demand an offered object can serve grows nothing."""
    with SolveCtx(_root(9)) as ctx:
        a = Arrangement(ctx, limit=50)
        s = a.template(_src(0, 2), outputs={"out": [0]})
        d = a.demand([0], extends=[(s, "out")], offers=[[value(9)]])
        assert a.solve(seed=1) == SOLVE_OK
        assert a.instances == [] and a.supplier_of(d) == ("offer", 0)


def test_which_template_serves_varies_with_the_seed():
    """LRM 18.2: the inferred type is chosen at random among those that fit."""
    chosen = set()
    for seed in range(1, 41):
        with SolveCtx(_root(1)) as ctx:
            a = Arrangement(ctx, limit=50)
            t0 = a.template(_src(0, 3), outputs={"out": [0]})
            t1 = a.template(_src(1, 5), outputs={"out": [0]})
            d = a.demand([0], extends=[(t0, "out"), (t1, "out")])
            assert a.solve(seed=seed, fair_pick=True) == SOLVE_OK
            chosen.add(a.supplier_of(d).tid)
    assert chosen == {0, 1}


def test_a_template_offer_serves_a_grown_demand():
    """An object a pool holds already serves a grown instance's input
    (``Arrangement.offer``): the step reads it, and no source is grown."""
    with SolveCtx(_root(9)) as ctx:
        a = Arrangement(ctx, limit=50)
        s = a.template(_src(0, 0), outputs={"out": [0]})
        p = a.template(_step(2, 15), outputs={"out": [1]}, inputs={"in": [0]})
        a.candidates(p, "in", [(s, "out")])
        a.offer(p, "in", [[value(7)]])
        d = a.demand([0], extends=[(p, "out")])
        assert a.solve(seed=1) == SOLVE_OK
        x = a.supplier_of(d)
        assert x.tid == p and ctx.get_value(x.var(0)) == 7
        assert a.supplier_of(x.inputs["in"]) == ("offer", 0)
        assert [i.tid for i in a.present()] == [p]


def test_many_template_offers_bind_as_one_table():
    """A pool of TABLE_MIN or more objects is one binding, not one each;
    the offer that serves is still named by its index."""
    from dv_solve.arrange import TABLE_MIN
    offers = [[value(v)] for v in range(20, 20 + TABLE_MIN + 4)] + [[value(7)]]
    with SolveCtx(_root(9)) as ctx:
        a = Arrangement(ctx, limit=50)
        s = a.template(_src(0, 0), outputs={"out": [0]})
        p = a.template(_step(2, 15), outputs={"out": [1]}, inputs={"in": [0]})
        a.candidates(p, "in", [(s, "out")])
        a.offer(p, "in", offers)
        d = a.demand([0], extends=[(p, "out")])
        assert a.solve(seed=1) == SOLVE_OK
        x = a.supplier_of(d)
        assert a.supplier_of(x.inputs["in"]) == ("offer", len(offers) - 1)
        assert len(a.demands[x.inputs["in"]].bindings) < 4      # the table, and s


def test_a_fixed_variable_holds_across_growth():
    """``Arrangement.fix`` is a constraint, not a pin: ``reset`` before each
    round keeps it. Fixing the root to an unreachable value is unsat at once."""
    sp = SolveProblem()
    sp.add_var(0, W, False, 0, (1 << W) - 1)
    with SolveCtx(sp) as ctx:
        a = Arrangement(ctx, limit=50)
        s = a.template(_src(0, 0), outputs={"out": [0]})
        p = a.template(_step(1, 15), outputs={"out": [1]}, inputs={"in": [0]})
        a.candidates(p, "in", [(p, "out"), (s, "out")])
        assert a.fix(0, 3)
        a.demand([0], extends=[(p, "out"), (s, "out")])
        assert a.solve(seed=2) == SOLVE_OK
        assert ctx.get_value(0) == 3 and len(a.present()) == 4
        assert not a.fix(0, 4)


def _step_by(cap):
    """A step whose increment is its var 2: out (1) == in (0) + var 2."""
    sp = SolveProblem()
    for v in range(3):
        sp.add_var(v, W, False, 0, cap)
    sp.add_constraint(sp.expr_binary(BIN_EQ, sp.expr_var(1), sp.expr_binary(
        BIN_ADD, sp.expr_var(0), sp.expr_var(2))))
    return sp


@pytest.mark.parametrize("growth", ["levels", "path"])
def test_a_template_fixed_value_holds_in_every_instance(growth):
    """``template(fixed=)``: a constant known only when arranging (bc's
    component attribute) holds in every instance, so one template blob
    serves every context. With the step's increment fixed to 3, reaching 9
    from a source of 0 takes three steps; free, it could take one."""
    with SolveCtx(_root(9)) as ctx:
        a = Arrangement(ctx, limit=50, growth=growth)
        s = a.template(_src(0, 0), outputs={"out": [0]})
        p = a.template(_step_by(15), outputs={"out": [1]}, inputs={"in": [0]},
                       fixed={2: 3})
        a.candidates(p, "in", [(p, "out"), (s, "out")])
        a.demand([0], extends=[(p, "out")])
        assert a.solve(seed=1) == SOLVE_OK
        steps = [x for x in a.present() if x.tid == p]
        assert len(steps) == 3
        assert all(ctx.get_value(x.var(2)) == 3 for x in steps)


def test_a_fixed_template_var_out_of_range_is_refused():
    with SolveCtx(_root(9)) as ctx:
        a = Arrangement(ctx, limit=50)
        with pytest.raises(ValueError):
            a.template(_src(0, 0), outputs={"out": [0]}, fixed={5: 1})


def _ranged(ctx, kinds, feeds, serve, target, limit=400):
    """:func:`_build`, every port leaf with its declared range, so the
    arrangement keeps reach hulls (the module's "Reach")."""
    a = Arrangement(ctx, limit=limit)
    full = (0, (1 << W) - 1)
    for k in kinds:
        if k[0] == "src":
            a.template(_src(k[1], k[2]), outputs={"out": [0]}, ranges={0: full})
        else:
            a.template(_step(k[1], k[2]), outputs={"out": [1]}, inputs={"in": [0]},
                       ranges={0: full, 1: full})
    for i, js in feeds.items():
        a.candidates(i, "in", [(j, "out") for j in js])
    a.demand([0], extends=[(j, "out") for j in serve], ranges={0: full})
    return a


def test_reach_agrees_with_the_oracle_and_refuses_without_a_solve():
    """With ranges, the answers are the oracle's still, the chains the
    shortest, and a target outside every template's reach is refused
    from the hulls alone: no solve, and ``unsat_reach`` names the leaf.
    A hull is an interval, so a target in a gap of a non-convex reach set
    still takes the solver."""
    stats = {"sat": 0, "by_hull": 0, "by_solve": 0}
    for case in CASES:
        rng = random.Random(case)
        kinds, feeds, serve = _draw(rng)
        reach = set().union(*(_oracle(kinds, feeds)[j] for j in serve))
        target = rng.choice(sorted(reach)) if reach and rng.random() < 0.7 \
            else rng.randint(0, (1 << W) - 1)
        with SolveCtx(_root(target)) as ctx:
            a = _ranged(ctx, kinds, feeds, serve, target)
            rc = a.solve(seed=case, time_limit_ms=ORACLE_MS)
            if target in reach:
                assert rc == SOLVE_OK, (case, kinds, feeds, serve, target)
                _check(ctx, a, kinds, target)
                assert len(a.present()) == _min_depth(kinds, feeds, serve, target), case
                stats["sat"] += 1
            else:
                assert rc == SOLVE_UNSAT, (case, kinds, feeds, serve, target, rc)
                if a.unsat_reach is not None:
                    d, j, want, by_tid = a.unsat_reach
                    assert a.rounds == 0 and d == 0
                    if j is None:       # no producer of it can ever be present
                        assert want is None and set(by_tid.values()) == {None}
                    else:
                        assert (j, want) == (0, (target, target))
                        hull = [iv for iv in by_tid.values() if iv is not None]
                        assert not any(lo <= target <= hi for lo, hi in hull)
                    stats["by_hull"] += 1
                else:
                    stats["by_solve"] += 1
    assert stats["sat"] > 50 and stats["by_hull"] > 10, stats


def test_reach_closes_a_long_chain_by_propagation():
    """W = 8 transforms (``o == i + c``, c = 1..8) and a source at 0: a
    target of 400 needs 50 transforms. Every depth below 50 is built
    without a solve (its hull excludes 400), and at depth 50 the bound on
    each served demand makes the only chain, all T8, a walk for the
    solver: a handful of solves in all. The old search wandered past a
    thousand instances here (examples/inference/07_wide_pipeline.pss)."""
    width, full = 16, (0, (1 << 16) - 1)

    def tr(c):
        sp = SolveProblem()
        sp.add_var(0, width, False, 0, full[1])
        sp.add_var(1, width, False, 0, full[1])
        sp.add_constraint(sp.expr_binary(BIN_EQ, sp.expr_var(1), sp.expr_binary(
            BIN_ADD, sp.expr_var(0), sp.expr_const(c))))
        return sp

    src = SolveProblem()
    src.add_var(0, width, False, 0, full[1])
    src.add_constraint(src.expr_binary(BIN_EQ, src.expr_var(0), src.expr_const(0)))
    root = SolveProblem()
    root.add_var(0, width, False, 0, full[1])
    root.add_constraint(root.expr_binary(BIN_EQ, root.expr_var(0), root.expr_const(400)))
    with SolveCtx(root) as ctx:
        a = Arrangement(ctx, limit=1024)
        s = a.template(src, outputs={"out": [0]}, ranges={0: full})
        ts = [a.template(tr(c), outputs={"out": [1]}, inputs={"in": [0]},
                         ranges={0: full, 1: full}) for c in range(1, 9)]
        cands = [(s, "out")] + [(t, "out") for t in ts]
        for t in ts:
            a.candidates(t, "in", cands)
        a.demand([0], extends=cands, ranges={0: full})
        assert a.solve(seed=1) == SOLVE_OK
        assert a.built == 51 and a.skipped == 51 and a.rounds <= 3    # depths 0..50 skipped
        present = a.present()
        assert len(present) == 51 and sum(x.tid == ts[-1] for x in present) == 50
        # pruned by reach both ways: one instance per level stood for the
        # nine the full levels would have held
        assert len(a.instances) == 51 and a.pruned_from == 51 * 9


def test_pruned_levels_that_cannot_close_fall_back_to_full_growth():
    """A source worth 0 or 10 and a transform of +1: a demand for 5 is
    inside the source's hull [0, 10], so the first depth the hulls allow is
    1, built pruned to the source alone. It cannot close (5 is in the gap),
    so the pruned level comes down and growth proceeds in full: the chain
    is the source and five transforms, as without pruning."""
    src = SolveProblem()
    src.add_var(0, W, False, 0, 15)
    src.add_constraint(src.expr_binary(BIN_OR, src.expr_binary(BIN_EQ, src.expr_var(0), src.expr_const(0)),
                                       src.expr_binary(BIN_EQ, src.expr_var(0), src.expr_const(10))))
    full = (0, 15)
    with SolveCtx(_root(5)) as ctx:
        a = Arrangement(ctx, limit=100)
        s = a.template(src, outputs={"out": [0]}, ranges={0: full})
        t = a.template(_step(1, 15), outputs={"out": [1]}, inputs={"in": [0]},
                       ranges={0: full, 1: full})
        a.candidates(t, "in", [(s, "out"), (t, "out")])
        a.demand([0], extends=[(s, "out"), (t, "out")], ranges={0: full})
        assert a.solve(seed=1) == SOLVE_OK
        assert a.pruned_from is None and a.built == 6
        present = a.present()
        assert len(present) == 6 and sum(x.tid == t for x in present) == 5
        _check(ctx, a, [("src", 0, 10), ("step", 1, 15)], 5)


def test_reach_refuses_a_value_no_producer_makes():
    """A source with ``o > 0`` and a transform that keeps its input: a
    demand for 0 is out of reach at every depth. The hulls reach their
    fixpoint at depth 2 and the answer comes with no solve at all, where
    growth alone ran to the instance limit."""
    width, full = 16, (0, (1 << 16) - 1)
    src = SolveProblem()
    src.add_var(0, width, False, 0, full[1])
    src.add_constraint(src.expr_binary(BIN_GTE, src.expr_var(0), src.expr_const(1)))
    keep = SolveProblem()
    keep.add_var(0, width, False, 0, full[1])
    keep.add_var(1, width, False, 0, full[1])
    keep.add_constraint(keep.expr_binary(BIN_EQ, keep.expr_var(1), keep.expr_var(0)))
    root = SolveProblem()
    root.add_var(0, width, False, 0, full[1])
    root.add_constraint(root.expr_binary(BIN_EQ, root.expr_var(0), root.expr_const(0)))
    with SolveCtx(root) as ctx:
        a = Arrangement(ctx, limit=400)
        s = a.template(src, outputs={"out": [0]}, ranges={0: full})
        k = a.template(keep, outputs={"out": [1]}, inputs={"in": [0]}, ranges={0: full, 1: full})
        a.candidates(k, "in", [(s, "out"), (k, "out")])
        a.demand([0], extends=[(s, "out"), (k, "out")], ranges={0: full})
        assert a.solve(seed=1) == SOLVE_UNSAT
        assert a.rounds == 0 and a.fixpoint == 2
        d, j, want, by_tid = a.unsat_reach
        assert (d, j, want) == (0, 0, (0, 0))
        assert by_tid == {s: (1, full[1]), k: (1, full[1])}
        assert a.values == {} and len(a.instances) <= 2 * a.built


def test_a_full_context_is_the_limit(monkeypatch):
    """When the engine can hold no more (``CapacityError`` from an
    instance), growth stops with ``SOLVE_LIMIT`` and ``full`` set, never
    an exception: bc reports it as the size it reached."""
    from dv_solve.ctx import CapacityError
    with SolveCtx(_root(9)) as ctx:
        a = Arrangement(ctx, limit=400)
        s = a.template(_src(0, 0), outputs={"out": [0]})
        t = a.template(_step(1, 15), outputs={"out": [1]}, inputs={"in": [0]})
        a.candidates(t, "in", [(s, "out"), (t, "out")])
        a.demand([0], extends=[(s, "out"), (t, "out")])
        real, made = ctx.instantiate, [0]

        def instantiate(tid):
            made[0] += 1
            if made[0] > 6:
                raise CapacityError("instantiate: the context is full")
            return real(tid)

        monkeypatch.setattr(ctx, "instantiate", instantiate)
        assert a.solve(seed=1) == SOLVE_LIMIT
        assert a.full and len(a.instances) == 6


@pytest.mark.parametrize("growth", ["levels", "path"])
def test_a_demand_nothing_can_serve_is_unsat_at_solve(growth):
    """A demand with no supplier and no template to grow is unsat when it is
    added; ``solve`` reports it, rather than ``demand`` raising (a producer
    every one of whose locks is held left bc's arrangement nothing)."""
    with SolveCtx(_root(9)) as ctx:
        a = Arrangement(ctx, limit=50, growth=growth)
        a.demand([0])
        assert a.unsat
        assert a.solve(seed=1) == SOLVE_UNSAT


# Wide kinds (inference stress plan 1a): transforms whose reach set is not
# an interval. Each kind's image over the W-bit domain is exact, and
# test_each_kind_has_its_oracle_image holds the solver to it.
#
# Loose hulls: ``wrap`` (the reach wraps, so the hull is the whole domain),
# ``slice`` (half the output is free), ``or`` with a low mask and ``either``
# leave the hull covering values the reach set misses; ``mul`` and ``shl``
# give sparse sets with gaps inside the hull. On those, a refusal comes
# from the solver, not the hulls, and the shortest chain is the depth
# order's doing, not pruning's.
KINDS = ("wrap", "mul", "shl", "and", "or", "slice", "either")
SW = W + 1     # a signed leaf's width: i + c never wraps in it
M = (1 << W) - 1


def _dom(signed):
    return (-(1 << (W - 1)), (1 << (W - 1)) - 1) if signed else (0, M)


def _img(k, v, signed=False):
    """Template *k*'s outputs for input *v*."""
    t, lo, hi = k[0], *_dom(signed)
    if t == "step":
        return {v + k[1]} if lo <= v + k[1] <= hi and v + k[1] <= k[2] else set()
    if t == "wrap":
        return {(v + k[1]) & M}
    if t == "mul":
        return {(v * k[1]) & M}
    if t == "shl":
        return {(v << k[1]) & M}
    if t == "and":
        return {v & k[1]}
    if t == "or":
        return {v | k[1]}
    if t == "slice":
        h = W // 2
        return {(v >> h) | (x << h) for x in range(1 << (W - h))}
    if t == "either":
        return {x for x in (v + k[1], v + k[2]) if x <= k[3]}
    raise ValueError(t)


def _oracle_w(kinds, feeds, signed=False):
    """:func:`_oracle` over any kind."""
    out = [set() for _ in kinds]
    changed = True
    while changed:
        changed = False
        for i, k in enumerate(kinds):
            if k[0] == "src":
                new = set(range(k[1], k[2] + 1))
            else:
                new = set().union(*(_img(k, v, signed) for j in feeds[i] for v in out[j]))
            if not new <= out[i]:
                out[i] |= new
                changed = True
    return out


def _min_depth_w(kinds, feeds, serve, target, signed=False, most=64):
    """:func:`_min_depth` over any kind."""
    out = [set() for _ in kinds]
    for d in range(1, most + 1):
        prev, out = out, []
        for i, k in enumerate(kinds):
            if k[0] == "src":
                out.append(set(range(k[1], k[2] + 1)))
            else:
                out.append(set().union(*(_img(k, v, signed) for j in feeds[i] for v in prev[j])))
        if any(target in out[j] for j in serve):
            return d
    return None


def _tmpl(k, signed=False):
    """Template *k* as a problem: var 0 the input (or a source's output),
    var 1 the output."""
    lo, hi = _dom(signed)
    w = SW if signed else W
    sp = SolveProblem()
    c = lambda x: sp.expr_const(x, signed)
    sp.add_var(0, w, signed, lo, hi)
    i = sp.expr_var(0)
    if k[0] == "src":
        sp.add_constraint(sp.expr_binary(BIN_GTE, i, c(k[1])))
        sp.add_constraint(sp.expr_binary(BIN_LTE, i, c(k[2])))
        return sp
    sp.add_var(1, w, signed, lo, hi)
    o = sp.expr_var(1)
    eq = lambda e: sp.add_constraint(sp.expr_binary(BIN_EQ, o, e))
    t = k[0]
    if t == "step":
        eq(sp.expr_binary(BIN_ADD, i, c(k[1])))
        sp.add_constraint(sp.expr_binary(BIN_LTE, o, c(k[2])))
    elif t in ("wrap", "mul", "shl"):
        op = {"wrap": BIN_ADD, "mul": BIN_MUL, "shl": BIN_LSHIFT}[t]
        eq(sp.expr_cast(sp.expr_binary(op, i, c(k[1])), W))
    elif t in ("and", "or"):
        eq(sp.expr_binary(BIN_BAND if t == "and" else BIN_BOR, i, c(k[1])))
    elif t == "slice":
        h = W // 2
        sp.add_constraint(sp.expr_binary(BIN_EQ, sp.expr_extract(o, h - 1, 0),
                                         sp.expr_extract(i, W - 1, h)))
    elif t == "either":
        sp.add_constraint(sp.expr_binary(
            BIN_OR, sp.expr_binary(BIN_EQ, o, sp.expr_binary(BIN_ADD, i, c(k[1]))),
            sp.expr_binary(BIN_EQ, o, sp.expr_binary(BIN_ADD, i, c(k[2])))))
        sp.add_constraint(sp.expr_binary(BIN_LTE, o, c(k[3])))
    else:
        raise ValueError(t)
    return sp


def _draw_kind(rng, t):
    if t == "wrap":
        return ("wrap", rng.randint(1, M))
    if t == "mul":
        return ("mul", rng.choice([2, 3, 5, 6, 7]))
    if t == "shl":
        return ("shl", rng.randint(1, 2))
    if t in ("and", "or"):
        return (t, rng.randint(1, M - 1))
    if t == "slice":
        return ("slice",)
    a = rng.randint(1, 5)
    return ("either", a, a + rng.randint(1, 6), rng.randint(6, M))


def _draw_w(rng):
    """Like :func:`_draw`, transforms of any kind; one case in six is
    signed, with sources and steps (some stepping down) only."""
    signed = rng.random() < 1 / 6
    lo, hi = _dom(signed)
    kinds = []
    for _ in range(rng.randint(1, 2)):
        s = rng.randint(lo, hi - 2)
        kinds.append(("src", s, rng.randint(s, s + 2)))
    for _ in range(rng.randint(1, 3)):
        if signed:
            kinds.append(("step", rng.choice([-3, -2, -1, 1, 2]), rng.randint(lo + 4, hi)))
        else:
            kinds.append(_draw_kind(rng, rng.choice(KINDS)))
    feeds = {i: sorted(rng.sample(range(len(kinds)), rng.randint(1, len(kinds))))
             for i, k in enumerate(kinds) if k[0] != "src"}
    serve = sorted(rng.sample(range(len(kinds)), rng.randint(1, len(kinds))))
    return kinds, feeds, serve, signed


def _ranged_w(ctx, kinds, feeds, serve, signed, limit=400, cls=Arrangement):
    """:func:`_ranged` over any kind."""
    a = cls(ctx, limit=limit)
    full = _dom(signed)
    for k in kinds:
        if k[0] == "src":
            a.template(_tmpl(k, signed), outputs={"out": [0]}, ranges={0: full})
        else:
            a.template(_tmpl(k, signed), outputs={"out": [1]}, inputs={"in": [0]},
                       ranges={0: full, 1: full})
    for i, js in feeds.items():
        a.candidates(i, "in", [(j, "out") for j in js])
    a.demand([0], extends=[(j, "out") for j in serve], ranges={0: full})
    return a


def _root_w(target, signed):
    sp = SolveProblem()
    sp.add_var(0, SW if signed else W, signed, *_dom(signed))
    sp.add_constraint(sp.expr_binary(BIN_EQ, sp.expr_var(0), sp.expr_const(target, signed)))
    return sp


def _check_w(a, kinds, target, signed):
    """:func:`_check`'s instance and supply checks, over any kind."""
    g = a.get_value
    assert g(0) == target
    for x in a.present():
        k = kinds[x.tid]
        if k[0] == "src":
            assert k[1] <= g(x.var(0)) <= k[2]
        else:
            assert g(x.var(1)) in _img(k, g(x.var(0)), signed), (k, g(x.var(0)), g(x.var(1)))
    for d in a.demands:
        if d.owner is not None and g(a.instances[d.owner].presence) != 1:
            continue
        chosen = [a.bindings[b] for b in d.bindings if g(a.bindings[b].lit) == 1]
        assert len(chosen) == 1
        sup = a.instances[chosen[0].supplier]
        out = a.templates[sup.tid].outputs["out"]
        assert [g(v) for v in d.leaves] == [g(sup.var(i)) for i in out]


@pytest.mark.parametrize("k", [("wrap", 7), ("mul", 3), ("mul", 6), ("shl", 1), ("shl", 2),
                               ("and", 6), ("or", 9), ("slice",), ("either", 2, 5, 12),
                               ("step", 3, 13)])
def test_each_kind_has_its_oracle_image(k):
    """The solver's solutions of each kind's template are exactly the
    oracle's (input, output) pairs, so the fuzzer below tests the planner,
    not a disagreement over what a constraint means."""
    lo, hi = _dom(False)
    want = {(v, o) for v in range(lo, hi + 1) for o in _img(k, v)}
    with SolveCtx(_tmpl(k)) as ctx:
        assert set(ctx.enumerate([0, 1])) == want


def test_a_signed_step_has_its_oracle_image():
    lo, hi = _dom(True)
    for k in [("step", -3, 7), ("step", 2, 5)]:
        want = {(v, o) for v in range(lo, hi + 1) for o in _img(k, v, True)}
        with SolveCtx(_tmpl(k, True)) as ctx:
            assert set(ctx.enumerate([0, 1])) == want, k


WIDE_CASES = range(1000)


def test_wide_kinds_agree_with_the_oracle():
    """:func:`test_reach_agrees_with_the_oracle_and_refuses_without_a_solve`
    over every kind (see KINDS for the ones whose hull is loose). A target
    in reach is always found (a wrong refusal is the failure nothing else
    catches), and its chain is the shortest unless a level's short solve
    ran out of budget (``short_timeouts``; the level growth docstring),
    which is rare. A target out of reach is refused from the hulls where
    they exclude it; where they are loose it is unsat, or the growth runs
    to its limit or the solver out of budget: never a solution. Every
    growth to a reachable target stays under 100 instances; an unreachable
    one gets 48, as running to the limit is what costs there."""
    stats = {"sat": 0, "longer": 0, "by_hull": 0, "by_solve": 0, "gave_up": 0,
             "signed": 0, "pruned": 0}
    for case in WIDE_CASES:
        rng = random.Random(10_000 + case)
        kinds, feeds, serve, signed = _draw_w(rng)
        reach = set().union(*(_oracle_w(kinds, feeds, signed)[j] for j in serve))
        target = rng.choice(sorted(reach)) if reach and rng.random() < 0.7 \
            else rng.randint(*_dom(signed))
        why = (case, kinds, feeds, serve, target, signed)
        with SolveCtx(_root_w(target, signed)) as ctx:
            a = _ranged_w(ctx, kinds, feeds, serve, signed, limit=100 if target in reach else 48)
            rc = a.solve(seed=case)
            stats["signed"] += signed
            if a.pruned_from is not None:
                assert a.pruned_from >= len(a.instances), why
                stats["pruned"] += 1
            if target in reach:
                assert rc == SOLVE_OK, why + (rc,)
                assert a.unsat_reach is None, why
                _check_w(a, kinds, target, signed)
                n, want = len(a.present()), _min_depth_w(kinds, feeds, serve, target, signed)
                assert n == want or n > want and a.short_timeouts, why + (n, want)
                stats["sat"] += 1
                stats["longer"] += n > want
            elif a.unsat_reach is not None:
                assert rc == SOLVE_UNSAT, why + (rc,)
                stats["by_hull"] += 1
            else:
                assert rc in (SOLVE_UNSAT, SOLVE_LIMIT, SOLVE_TIMEOUT), why + (rc,)
                stats["by_solve" if rc == SOLVE_UNSAT else "gave_up"] += 1
    assert stats["sat"] > 700 and stats["longer"] < 10 and stats["by_hull"] > 100 \
        and stats["by_solve"] > 15 and stats["signed"] > 100, stats


# Pairs: templates whose values are two leaves (a, b), with constraints that
# couple them. ``psrc`` is a box; ``pdiag`` a source on a diagonal
# (b == a + d); ``swap`` exchanges the leaves and adds to one; ``sum`` keeps
# a + b and nothing else, so its image is a wrapped diagonal; ``pmul``
# scales one leaf (a sparse set); ``bump`` steps one leaf below a cap. A
# pair's hull is a box, so every coupled kind leaves it loose.
PKINDS = ("swap", "sum", "pmul", "bump")


def _img_p(k, v):
    """Pair template *k*'s outputs for input pair *v*."""
    t, (a, b) = k[0], v
    if t == "swap":
        return {(b, (a + k[1]) & M)}
    if t == "sum":
        return {(x, (a + b - x) & M) for x in range(M + 1)}
    if t == "pmul":
        return {((a * k[1]) & M, b)}
    if t == "bump":
        return {(a, b + k[1])} if b + k[1] <= k[2] else set()
    raise ValueError(t)


def _src_p(k):
    if k[0] == "psrc":
        return {(a, b) for a in range(k[1], k[2] + 1) for b in range(k[3], k[4] + 1)}
    return {(a, (a + k[2]) & M) for a in range(k[1], min(k[1] + 2, M) + 1)}


def _oracle_p(kinds, feeds, most=None):
    """:func:`_oracle_w` over pairs; with *most*, the sets after that many
    levels (the depth oracle)."""
    out = [set() for _ in kinds]
    for _ in range(most or 1 << 30):
        new = [_src_p(k) if k[0] in ("psrc", "pdiag") else
               set().union(*(_img_p(k, v) for j in feeds[i] for v in out[j]))
               for i, k in enumerate(kinds)]
        if most is None:
            new = [n | o for n, o in zip(new, out)]
            if new == out:
                return out
        out = new
    return out


def _min_depth_p(kinds, feeds, serve, target, most=64):
    out = [set() for _ in kinds]
    for d in range(1, most + 1):
        out = [_src_p(k) if k[0] in ("psrc", "pdiag") else
               set().union(*(_img_p(k, v) for j in feeds[i] for v in out[j]))
               for i, k in enumerate(kinds)]
        if any(target in out[j] for j in serve):
            return d
    return None


def _tmpl_p(k):
    """Pair template *k*: vars 0 and 1 the input (or a source's output),
    vars 2 and 3 the output."""
    sp = SolveProblem()
    c = sp.expr_const
    for v in range(2 if k[0] in ("psrc", "pdiag") else 4):
        sp.add_var(v, W, False, 0, M)
    a, b = sp.expr_var(0), sp.expr_var(1)
    con = sp.add_constraint
    eq = lambda x, y: con(sp.expr_binary(BIN_EQ, x, y))
    add = lambda x, y: sp.expr_binary(BIN_ADD, x, y)
    t = k[0]
    if t == "psrc":
        for v, lo, hi in ((a, k[1], k[2]), (b, k[3], k[4])):
            con(sp.expr_binary(BIN_GTE, v, c(lo)))
            con(sp.expr_binary(BIN_LTE, v, c(hi)))
        return sp
    if t == "pdiag":
        con(sp.expr_binary(BIN_GTE, a, c(k[1])))
        con(sp.expr_binary(BIN_LTE, a, c(k[1] + 2)))
        eq(b, sp.expr_cast(add(a, c(k[2])), W))
        return sp
    oa, ob = sp.expr_var(2), sp.expr_var(3)
    if t == "swap":
        eq(oa, b)
        eq(ob, sp.expr_cast(add(a, c(k[1])), W))
    elif t == "sum":
        eq(sp.expr_cast(add(oa, ob), W), sp.expr_cast(add(a, b), W))
    elif t == "pmul":
        eq(oa, sp.expr_cast(sp.expr_binary(BIN_MUL, a, c(k[1])), W))
        eq(ob, b)
    elif t == "bump":
        eq(oa, a)
        eq(ob, add(b, c(k[1])))
        con(sp.expr_binary(BIN_LTE, ob, c(k[2])))
    else:
        raise ValueError(t)
    return sp


def _draw_p(rng):
    kinds = []
    for _ in range(rng.randint(1, 2)):
        if rng.random() < 0.5:
            a, b = rng.randint(0, M - 2), rng.randint(0, M - 2)
            kinds.append(("psrc", a, rng.randint(a, a + 2), b, rng.randint(b, b + 2)))
        else:
            kinds.append(("pdiag", rng.randint(0, M - 2), rng.randint(0, M)))
    for _ in range(rng.randint(1, 3)):
        t = rng.choice(PKINDS)
        kinds.append((t,) if t == "sum" else
                     ("swap", rng.randint(0, M)) if t == "swap" else
                     ("pmul", rng.choice([2, 3, 4, 5, 6])) if t == "pmul" else
                     ("bump", rng.randint(1, 3), rng.randint(6, M)))
    feeds = {i: sorted(rng.sample(range(len(kinds)), rng.randint(1, len(kinds))))
             for i, k in enumerate(kinds) if k[0] not in ("psrc", "pdiag")}
    serve = sorted(rng.sample(range(len(kinds)), rng.randint(1, len(kinds))))
    return kinds, feeds, serve


def _ranged_p(ctx, kinds, feeds, serve, limit=400, cls=Arrangement):
    a = cls(ctx, limit=limit)
    full = (0, M)
    for k in kinds:
        if k[0] in ("psrc", "pdiag"):
            a.template(_tmpl_p(k), outputs={"out": [0, 1]}, ranges={0: full, 1: full})
        else:
            a.template(_tmpl_p(k), outputs={"out": [2, 3]}, inputs={"in": [0, 1]},
                       ranges={v: full for v in range(4)})
    for i, js in feeds.items():
        a.candidates(i, "in", [(j, "out") for j in js])
    a.demand([0, 1], extends=[(j, "out") for j in serve], ranges={0: full, 1: full})
    return a


def _root_p(target):
    sp = SolveProblem()
    for v, t in enumerate(target):
        sp.add_var(v, W, False, 0, M)
        sp.add_constraint(sp.expr_binary(BIN_EQ, sp.expr_var(v), sp.expr_const(t)))
    return sp


def _check_p(a, kinds, target):
    g = a.get_value
    assert (g(0), g(1)) == target
    for x in a.present():
        k = kinds[x.tid]
        pair = lambda i: (g(x.var(i)), g(x.var(i + 1)))
        if k[0] in ("psrc", "pdiag"):
            assert pair(0) in _src_p(k), (k, pair(0))
        else:
            assert pair(2) in _img_p(k, pair(0)), (k, pair(0), pair(2))
    for d in a.demands:
        if d.owner is not None and g(a.instances[d.owner].presence) != 1:
            continue
        chosen = [a.bindings[b] for b in d.bindings if g(a.bindings[b].lit) == 1]
        assert len(chosen) == 1
        sup = a.instances[chosen[0].supplier]
        out = a.templates[sup.tid].outputs["out"]
        assert [g(v) for v in d.leaves] == [g(sup.var(i)) for i in out]


@pytest.mark.parametrize("k", [("psrc", 1, 3, 4, 5), ("pdiag", 14, 5), ("swap", 7), ("sum",),
                               ("pmul", 4), ("pmul", 3), ("bump", 2, 9)])
def test_each_pair_kind_has_its_oracle_image(k):
    pairs = [(a, b) for a in range(M + 1) for b in range(M + 1)]
    with SolveCtx(_tmpl_p(k)) as ctx:
        if k[0] in ("psrc", "pdiag"):
            assert set(ctx.enumerate([0, 1])) == _src_p(k)
        else:
            want = {v + o for v in pairs for o in _img_p(k, v)}
            assert set(ctx.enumerate([0, 1, 2, 3])) == want


def test_a_pair_reachable_only_off_its_hull_box_is_found():
    """A source a in 1..3, b == a + 1, scaled by 4 then swapped: the reach
    set is {(a + 1, 4a)}, three points in a 3 x 9 box. A point on it is
    found at depth three; a point in the box off it is never a solution."""
    kinds = [("pdiag", 1, 1), ("pmul", 4), ("swap", 0)]
    feeds = {1: [0], 2: [1]}
    reach = _oracle_p(kinds, feeds)[2]
    assert reach == {(2, 4), (3, 8), (4, 12)}
    for target, ok in [((3, 8), True), ((3, 4), False), ((2, 12), False)]:
        with SolveCtx(_root_p(target)) as ctx:
            a = _ranged_p(ctx, kinds, feeds, [2], limit=100 if ok else 48)
            rc = a.solve(seed=1)
            if ok:
                assert rc == SOLVE_OK
                _check_p(a, kinds, target)
                assert len(a.present()) == 3
            else:
                assert rc in (SOLVE_UNSAT, SOLVE_LIMIT, SOLVE_TIMEOUT), (target, rc)


PAIR_CASES = range(400)
PAIR_DEPTH = 8


def test_pair_kinds_agree_with_the_oracle():
    """:func:`test_wide_kinds_agree_with_the_oracle` over two coupled leaves.
    A pair's level solves run out of budget far more often than a single
    leaf's, so longer chains are common, and a chain deeper than
    ``PAIR_DEPTH`` may not be found within the limit: such a target is
    only drawn by chance, and must then not be refused as unsat. An
    unreachable target gets 24: off a ``sum`` diagonal the hull is the whole
    box, so growth runs to the limit, and at 48 that costs minutes."""
    stats = {"sat": 0, "longer": 0, "by_hull": 0, "by_solve": 0, "gave_up": 0, "off_box": 0,
             "deep": 0}
    for case in PAIR_CASES:
        rng = random.Random(20_000 + case)
        kinds, feeds, serve = _draw_p(rng)
        reach = set().union(*(_oracle_p(kinds, feeds)[j] for j in serve))
        near = set().union(*(_oracle_p(kinds, feeds, PAIR_DEPTH)[j] for j in serve))
        target = rng.choice(sorted(near)) if near and rng.random() < 0.7 \
            else (rng.randint(0, M), rng.randint(0, M))
        why = (case, kinds, feeds, serve, target)
        with SolveCtx(_root_p(target)) as ctx:
            a = _ranged_p(ctx, kinds, feeds, serve, limit=100 if target in near else 24)
            rc = a.solve(seed=case)
            if target in near:
                assert rc == SOLVE_OK, why + (rc,)
                assert a.unsat_reach is None, why
                _check_p(a, kinds, target)
                n, want = len(a.present()), _min_depth_p(kinds, feeds, serve, target)
                assert n == want or n > want and a.short_timeouts, why + (n, want)
                stats["sat"] += 1
                stats["longer"] += n > want
                xs, ys = {p[0] for p in reach}, {p[1] for p in reach}
                stats["off_box"] += len(reach) < len(xs) * len(ys)
            elif target in reach:
                assert rc != SOLVE_UNSAT and a.unsat_reach is None, why + (rc,)
                if rc == SOLVE_OK:
                    _check_p(a, kinds, target)
                stats["deep"] += 1
            elif a.unsat_reach is not None:
                assert rc == SOLVE_UNSAT, why + (rc,)
                stats["by_hull"] += 1
            else:
                assert rc in (SOLVE_UNSAT, SOLVE_LIMIT, SOLVE_TIMEOUT), why + (rc,)
                stats["by_solve" if rc == SOLVE_UNSAT else "gave_up"] += 1
    print(stats)
    assert stats["sat"] > 250 and stats["longer"] < 40 and stats["off_box"] > 150 \
        and stats["by_hull"] > 40, stats


# Trees: producers with two inputs, ``l`` and ``r``, so growth builds a tree
# rather than a chain. ``add2`` and ``mul2`` wrap, ``cap2`` adds below a cap
# (an interval), ``and2``, ``or2`` and ``xor2`` are bitwise (sparse).
TKINDS = ("add2", "mul2", "cap2", "and2", "or2", "xor2")


def _img_t(k, x, y):
    t = k[0]
    if t == "add2":
        return {(x + y) & M}
    if t == "mul2":
        return {(x * y) & M}
    if t == "cap2":
        return {x + y} if x + y <= k[1] else set()
    return {{"and2": x & y, "or2": x | y, "xor2": x ^ y}[t]}


def _oracle_t(kinds, feeds, most=None):
    """:func:`_oracle_p` over two-input kinds; feeds[i] is (l feeds, r
    feeds). With *most*, the values within that many levels."""
    out = [set() for _ in kinds]
    for _ in range(most or 1 << 30):
        new = [set(range(k[1], k[2] + 1)) if k[0] == "src" else
               {o for jl in feeds[i][0] for x in out[jl]
                for jr in feeds[i][1] for y in out[jr] for o in _img_t(k, x, y)}
               for i, k in enumerate(kinds)]
        if new == out:
            return out
        out = new
    return out


def _min_size_t(kinds, feeds, serve, target):
    """The fewest instances in a tree whose root, of a template in *serve*,
    makes *target* (Bellman-Ford over (template, value))."""
    INF = 1 << 30
    size = [{} for _ in kinds]
    for i, k in enumerate(kinds):
        if k[0] == "src":
            size[i] = {v: 1 for v in range(k[1], k[2] + 1)}
    changed = True
    while changed:
        changed = False
        for i, k in enumerate(kinds):
            if k[0] == "src":
                continue
            for jl in feeds[i][0]:
                for x, sx in list(size[jl].items()):
                    for jr in feeds[i][1]:
                        for y, sy in list(size[jr].items()):
                            for o in _img_t(k, x, y):
                                if 1 + sx + sy < size[i].get(o, INF):
                                    size[i][o] = 1 + sx + sy
                                    changed = True
    return min(size[j].get(target, INF) for j in serve)


def _tmpl_t(k):
    """Two-input template *k*: vars 0 and 1 the inputs, var 2 the output (a
    source is :func:`_src`)."""
    if k[0] == "src":
        return _src(k[1], k[2])
    sp = SolveProblem()
    for v in range(3):
        sp.add_var(v, W, False, 0, M)
    x, y, o = (sp.expr_var(v) for v in range(3))
    t = k[0]
    if t in ("add2", "mul2"):
        e = sp.expr_cast(sp.expr_binary(BIN_ADD if t == "add2" else BIN_MUL, x, y), W)
    elif t == "cap2":
        # x + y alone is W bits wide and wraps; a constant widens it
        e = sp.expr_binary(BIN_ADD, sp.expr_binary(BIN_ADD, x, sp.expr_const(0)), y)
        sp.add_constraint(sp.expr_binary(BIN_LTE, o, sp.expr_const(k[1])))
    else:
        e = sp.expr_binary({"and2": BIN_BAND, "or2": BIN_BOR, "xor2": BIN_BXOR}[t], x, y)
    sp.add_constraint(sp.expr_binary(BIN_EQ, o, e))
    return sp


def _draw_t(rng):
    kinds = []
    for _ in range(rng.randint(1, 2)):
        s = rng.randint(0, M - 2)
        kinds.append(("src", s, rng.randint(s, s + 2)))
    for _ in range(rng.randint(1, 2)):
        t = rng.choice(TKINDS)
        kinds.append(("cap2", rng.randint(4, M)) if t == "cap2" else (t,))
    pick = lambda: sorted(rng.sample(range(len(kinds)), rng.randint(1, len(kinds))))
    feeds = {i: (pick(), pick()) for i, k in enumerate(kinds) if k[0] != "src"}
    serve = sorted(rng.sample(range(len(kinds)), rng.randint(1, len(kinds))))
    return kinds, feeds, serve


def _ranged_t(ctx, kinds, feeds, serve, limit):
    a = Arrangement(ctx, limit=limit)
    full = (0, M)
    for k in kinds:
        if k[0] == "src":
            a.template(_tmpl_t(k), outputs={"out": [0]}, ranges={0: full})
        else:
            a.template(_tmpl_t(k), outputs={"out": [2]}, inputs={"l": [0], "r": [1]},
                       ranges={v: full for v in range(3)})
    for i, (ls, rs) in feeds.items():
        a.candidates(i, "l", [(j, "out") for j in ls])
        a.candidates(i, "r", [(j, "out") for j in rs])
    a.demand([0], extends=[(j, "out") for j in serve], ranges={0: full})
    return a


def _check_t(a, kinds, target):
    g = a.get_value
    assert g(0) == target
    for x in a.present():
        k = kinds[x.tid]
        if k[0] == "src":
            assert k[1] <= g(x.var(0)) <= k[2]
        else:
            assert g(x.var(2)) in _img_t(k, g(x.var(0)), g(x.var(1))), \
                (k, g(x.var(0)), g(x.var(1)), g(x.var(2)))
    for d in a.demands:
        if d.owner is not None and g(a.instances[d.owner].presence) != 1:
            continue
        chosen = [a.bindings[b] for b in d.bindings if g(a.bindings[b].lit) == 1]
        assert len(chosen) == 1
        sup = a.instances[chosen[0].supplier]
        out = a.templates[sup.tid].outputs["out"]
        assert [g(v) for v in d.leaves] == [g(sup.var(i)) for i in out]


@pytest.mark.parametrize("k", [("add2",), ("mul2",), ("cap2", 9), ("and2",), ("or2",),
                               ("xor2",)])
def test_each_tree_kind_has_its_oracle_image(k):
    want = {(x, y, o) for x in range(M + 1) for y in range(M + 1) for o in _img_t(k, x, y)}
    with SolveCtx(_tmpl_t(k)) as ctx:
        assert set(ctx.enumerate([0, 1, 2])) == want


def test_a_tree_is_grown_where_a_chain_cannot_reach():
    """Sources 1 and 4 and a capped adder: 9 needs both sources' outputs and
    an inner adder (4 + 1 = 5, 5 + 4 = 9), five instances in all; 2, which
    no sum of 1s and 4s below the cap misses, is never a solution. 6 == 6 & 6
    needs two copies of one template at one level."""
    kinds = [("src", 1, 1), ("src", 4, 4), ("cap2", 12)]
    feeds = {2: ([0, 1, 2], [0, 1, 2])}
    assert _oracle_t(kinds, feeds)[2] == set(range(2, 13))
    with SolveCtx(_root_w(9, False)) as ctx:
        a = _ranged_t(ctx, kinds, feeds, [2], limit=100)
        assert a.solve(seed=1) == SOLVE_OK
        _check_t(a, kinds, 9)
        assert len(a.present()) >= _min_size_t(kinds, feeds, [2], 9) == 5
    kinds = [("src", 4, 4), ("src", 6, 6), ("and2",)]
    feeds = {2: ([0, 1, 2], [0, 1, 2])}
    assert _oracle_t(kinds, feeds)[2] == {4, 6}
    for target, ok in [(4, True), (6, True), (5, False)]:
        with SolveCtx(_root_w(target, False)) as ctx:
            a = _ranged_t(ctx, kinds, feeds, [2], limit=100 if ok else 24)
            rc = a.solve(seed=1)
            assert (rc == SOLVE_OK) == ok, (target, rc)


TREE_CASES = range(400)
TREE_PARTS = 8          # each well inside the Windows job's 300 s a test
TREE_SLOW = 204         # minutes on its own; the other 399 take seconds
TREE_DEPTH = 4


@pytest.mark.parametrize("part", range(TREE_PARTS))
def test_tree_kinds_agree_with_the_oracle(part):
    """:func:`test_pair_kinds_agree_with_the_oracle` over two-input
    producers. A target within ``TREE_DEPTH`` levels is always found, and
    every solution checks; its size against the smallest tree is counted,
    not held (level growth bounds depth, not size)."""
    cases = [c for c in TREE_CASES if c % TREE_PARTS == part and c != TREE_SLOW]
    stats = _check_tree_cases(cases)
    print(stats)
    assert stats["sat"] > 0.6 * len(cases), stats


@pytest.mark.skipif(sys.platform == "win32", reason="over the 300 s a test gets there")
def test_the_slow_tree_case_agrees_with_the_oracle():
    _check_tree_cases([TREE_SLOW])


def _check_tree_cases(cases):
    stats = {"sat": 0, "bigger": 0, "by_hull": 0, "by_solve": 0, "gave_up": 0, "deep": 0}
    for case in cases:
        rng = random.Random(30_000 + case)
        kinds, feeds, serve = _draw_t(rng)
        reach = set().union(*(_oracle_t(kinds, feeds)[j] for j in serve))
        near = set().union(*(_oracle_t(kinds, feeds, TREE_DEPTH)[j] for j in serve))
        target = rng.choice(sorted(near)) if near and rng.random() < 0.7 else rng.randint(0, M)
        why = (case, kinds, feeds, serve, target)
        with SolveCtx(_root_w(target, False)) as ctx:
            # 200: a level holds a copy per sibling input, so a depth-4
            # tree of 9 (case 315) is found only past 100 instances
            a = _ranged_t(ctx, kinds, feeds, serve, limit=200 if target in near else 24)
            rc = a.solve(seed=case, time_limit_ms=ORACLE_MS)
            if target in near:
                assert rc == SOLVE_OK, why + (rc,)
                _check_t(a, kinds, target)
                stats["sat"] += 1
                stats["bigger"] += len(a.present()) > _min_size_t(kinds, feeds, serve, target)
            elif target in reach:
                assert rc != SOLVE_UNSAT and a.unsat_reach is None, why + (rc,)
                if rc == SOLVE_OK:
                    _check_t(a, kinds, target)
                stats["deep"] += 1
            elif a.unsat_reach is not None:
                assert rc == SOLVE_UNSAT, why + (rc,)
                stats["by_hull"] += 1
            else:
                assert rc in (SOLVE_UNSAT, SOLVE_LIMIT, SOLVE_TIMEOUT), why + (rc,)
                stats["by_solve" if rc == SOLVE_UNSAT else "gave_up"] += 1
    return stats
