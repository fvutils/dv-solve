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

import pytest

from dv_solve.arrange import SOLVE_DEEPER, SOLVE_LIMIT, Arrangement, value
from dv_solve.ctx import SOLVE_OK, SOLVE_UNSAT, SolveCtx
from dv_solve.problem import BIN_ADD, BIN_EQ, BIN_GTE, BIN_LTE, SolveProblem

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
    leaves, and producers before consumers."""
    g = ctx.get_value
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
        rc = a.solve(seed=case)
        if rc == SOLVE_DEEPER:
            # longer than the levels: by path, in a context of its own
            assert levels == 4
            ctx.destroy()
            ctx = SolveCtx(_root(target))
            a = _build(ctx, kinds, feeds, serve, target, share, limit=400, growth="path")
            rc = a.solve(seed=case)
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
