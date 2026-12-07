"""The C arrangement (dvs_arrange.c) draws what the Python one draws: the
same scenario, built in two fresh contexts, gives the same answer, the
same number of context variables and the same value for each."""

import functools
import random

import pytest

from dv_solve._carrange import CArrangement
from dv_solve.arrange import TABLE_MIN, Arrangement, value
from dv_solve.ctx import SOLVE_OK, SOLVE_UNSAT, SolveCtx
from dv_solve.problem import SolveProblem

from .test_arrange import (M, ORACLE_MS, PAIR_DEPTH, W, _dom, _draw, _draw_p, _draw_w, _oracle,
                           _oracle_p, _oracle_w, _ranged_p, _ranged_w, _root, _root_p, _root_w,
                           _src, _step, _step_by)


def _chain(kinds, feeds, serve):
    def build(cls, ctx):
        a = cls(ctx, limit=400)
        for k in kinds:
            if k[0] == "src":
                a.template(_src(k[1], k[2]), outputs={"out": [0]})
            else:
                a.template(_step(k[1], k[2]), outputs={"out": [1]}, inputs={"in": [0]})
        for i, js in feeds.items():
            a.candidates(i, "in", [(j, "out") for j in js])
        a.demand([0], extends=[(j, "out") for j in serve])
        return a
    return build


def _offer_serves(cls, ctx):
    a = cls(ctx, limit=50)
    s = a.template(_src(0, 2), outputs={"out": [0]})
    a.demand([0], extends=[(s, "out")], offers=[[value(9)]])
    return a


def _two_sources(cls, ctx):
    a = cls(ctx, limit=50)
    t0 = a.template(_src(0, 3), outputs={"out": [0]})
    t1 = a.template(_src(1, 5), outputs={"out": [0]})
    a.demand([0], extends=[(t0, "out"), (t1, "out")])
    return a


def _template_offers(n):
    def build(cls, ctx):
        a = cls(ctx, limit=50)
        s = a.template(_src(0, 0), outputs={"out": [0]})
        p = a.template(_step(2, 15), outputs={"out": [1]}, inputs={"in": [0]})
        a.candidates(p, "in", [(s, "out")])
        a.offer(p, "in", [[value(v)] for v in range(20, 20 + n)] + [[value(7)]])
        a.demand([0], extends=[(p, "out")])
        return a
    return build


def _fixed_root(cls, ctx):
    a = cls(ctx, limit=50)
    s = a.template(_src(0, 0), outputs={"out": [0]})
    p = a.template(_step(1, 15), outputs={"out": [1]}, inputs={"in": [0]})
    a.candidates(p, "in", [(p, "out"), (s, "out")])
    assert a.fix(0, 3)
    a.demand([0], extends=[(p, "out"), (s, "out")])
    return a


def _fixed_template(cls, ctx):
    a = cls(ctx, limit=50)
    s = a.template(_src(0, 0), outputs={"out": [0]})
    p = a.template(_step_by(15), outputs={"out": [1]}, inputs={"in": [0]}, fixed={2: 3})
    a.candidates(p, "in", [(p, "out"), (s, "out")])
    a.demand([0], extends=[(p, "out")])
    return a


def _ranged_chain(kinds, feeds, serve):
    """:func:`_chain` with every port leaf's declared range, as
    test_arrange's ``_ranged``, so both keep reach hulls."""
    full = (0, (1 << W) - 1)

    def build(cls, ctx):
        a = cls(ctx, limit=400)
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
    return build


def _free_root():
    sp = SolveProblem()
    sp.add_var(0, W, False, 0, (1 << W) - 1)
    return sp


def _plan(a):
    """Who served each demand, and each instance's template, base and input
    demands: what a caller walks to build its plan from the solution."""
    if isinstance(a, CArrangement):
        return ([a.supplier_of(d) for d in range(a.n_demands)],
                [a.instance(i) for i in range(a.n_instances)])
    sup = []
    for d in range(len(a.demands)):
        s = a.supplier_of(d)
        sup.append(None if s is None else "offer" if isinstance(s, tuple) else ("inst", s.index))
    return sup, [(x.tid, x.base, list(x.inputs.values())) for x in a.instances]


def _run(cls, root, build, kw, growth="path", **ctor):
    with SolveCtx(root()) as ctx:
        # the knobs win over what the build passes (_chain asks limit=400)
        a = build(lambda c, **k: cls(c, **{**k, "growth": growth, **ctor}), ctx)
        rc = a.solve(**kw)
        n = ctx.n_vars
        vals = [a.get_value(v) for v in range(n)] if rc == SOLVE_OK else None
        ur = a.unsat_reach
        stats = (None if ur is None else tuple(ur[:2]), a.skipped, a.pruned_from,
                 _plan(a) if rc == SOLVE_OK else None)
        if isinstance(a, CArrangement):
            a.close()
        return rc, n, vals, stats


def _same(root, build, kw, growth="path", **ctor):
    py = _run(Arrangement, root, build, kw, growth, **ctor)
    c = _run(CArrangement, root, build, kw, growth, **ctor)
    assert c == py, (kw, ctor, py, c)
    return py[:3]


SEEDS = [1, 2, 7, 23]
FIXED = [("offer", lambda: _root(9), _offer_serves),
         ("two_sources", lambda: _root(1), _two_sources),
         ("template_offer", lambda: _root(9), _template_offers(0)),
         ("table", lambda: _root(9), _template_offers(TABLE_MIN + 4)),
         ("fixed_root", _free_root, _fixed_root),
         ("fixed_template", lambda: _root(9), _fixed_template)]


@pytest.mark.parametrize("name,root,build", FIXED, ids=[f[0] for f in FIXED])
@pytest.mark.parametrize("fair", [False, True])
def test_path_cases_draw_the_same(name, root, build, fair):
    for seed in SEEDS:
        _same(root, build, {"seed": seed, "fair_pick": fair})


def test_random_chains_draw_the_same():
    ok = 0
    for case in range(60):
        rng = random.Random(case)
        kinds, feeds, serve = _draw(rng)
        reach = set().union(*(_oracle(kinds, feeds)[j] for j in serve))
        target = rng.choice(sorted(reach)) if reach and rng.random() < 0.7 \
            else rng.randint(0, (1 << W) - 1)
        rc, _, _ = _same(lambda: _root(target), _chain(kinds, feeds, serve),
                         {"seed": case, "fair_pick": bool(case & 1)})
        ok += rc == SOLVE_OK
    assert ok > 20


GROWTH = ["path", "levels"]


@pytest.mark.parametrize("growth", GROWTH)
@pytest.mark.parametrize("name,root,build", FIXED, ids=[f[0] for f in FIXED])
def test_cases_draw_the_same_by_growth(name, root, build, growth):
    for seed in SEEDS:
        _same(root, build, {"seed": seed, "fair_pick": True}, growth)


def test_random_chains_draw_the_same_by_levels():
    for case in range(60):
        rng = random.Random(case)
        kinds, feeds, serve = _draw(rng)
        reach = set().union(*(_oracle(kinds, feeds)[j] for j in serve))
        target = rng.choice(sorted(reach)) if reach and rng.random() < 0.7 \
            else rng.randint(0, (1 << W) - 1)
        _same(lambda: _root(target), _chain(kinds, feeds, serve),
              {"seed": case, "fair_pick": bool(case & 1)}, "levels")


LEVEL_KNOBS = [{"max_levels": 4}, {"max_levels": 1}, {"limit": 0}, {"limit": 3},
               {"limit": 6, "max_levels": 2}, {"short_restarts": 0},
               {"short_restarts": 3}]


@pytest.mark.parametrize("ctor", LEVEL_KNOBS, ids=lambda c: "-".join(
    f"{k}{v}" for k, v in c.items()))
@pytest.mark.parametrize("growth", GROWTH)
def test_random_chains_draw_the_same_with_caps(ctor, growth):
    if growth == "path" and "max_levels" in ctor:
        pytest.skip("max_levels is for level growth")
    rcs = set()
    for case in range(60):
        rng = random.Random(case)
        kinds, feeds, serve = _draw(rng)
        reach = set().union(*(_oracle(kinds, feeds)[j] for j in serve))
        target = rng.choice(sorted(reach)) if reach and rng.random() < 0.7 \
            else rng.randint(0, (1 << W) - 1)
        kw = {"seed": case, "fair_pick": bool(case & 1)}
        if case % 3 == 2:
            kw["max_restarts"] = 2
        rc, _, _ = _same(lambda: _root(target), _chain(kinds, feeds, serve),
                         kw, growth, **ctor)
        rcs.add(rc)
    assert rcs - {SOLVE_UNSAT}


@pytest.mark.parametrize("growth", GROWTH)
def test_random_ranged_chains_draw_the_same(growth):
    rcs, skipped = set(), 0
    for case in range(60):
        rng = random.Random(case)
        kinds, feeds, serve = _draw(rng)
        reach = set().union(*(_oracle(kinds, feeds)[j] for j in serve))
        target = rng.choice(sorted(reach)) if reach and rng.random() < 0.7 \
            else rng.randint(0, (1 << W) - 1)
        py = _run(Arrangement, lambda: _root(target), _ranged_chain(kinds, feeds, serve),
                  {"seed": case, "fair_pick": bool(case & 1)}, growth)
        c = _run(CArrangement, lambda: _root(target), _ranged_chain(kinds, feeds, serve),
                 {"seed": case, "fair_pick": bool(case & 1)}, growth)
        assert c == py, (case, kinds, feeds, serve, target, py, c)
        rcs.add(py[0])
        skipped += py[3][1] > 0
    assert rcs == {SOLVE_OK, SOLVE_UNSAT}


def test_ranged_gap_targets_unprune_the_same():
    """A target inside the hull but outside the reach set: the pruned
    levels fail to close and are rewound, in both."""
    n = 0
    for case in range(200):
        rng = random.Random(case)
        kinds, feeds, serve = _draw(rng)
        reach = set().union(*(_oracle(kinds, feeds)[j] for j in serve))
        gaps = [t for t in range(min(reach), max(reach)) if t not in reach] if reach else []
        if not gaps:
            continue
        target = rng.choice(gaps)
        # a restart budget, not the 10 s clock: case 33's solves run out of
        # it, and a clock makes the answer (and the time) the machine's
        args = (lambda: _root(target), _ranged_chain(kinds, feeds, serve),
                {"seed": case, "fair_pick": bool(case & 1), "max_restarts": 2,
                 "time_limit_ms": ORACLE_MS}, "levels")
        py = _run(Arrangement, *args)
        assert _run(CArrangement, *args) == py, (case, py)
        assert py[3][1] > 0 and py[3][2] is None, py[3]
        n += 1
        if n == 12:
            break
    assert n == 12


def test_wide_kinds_draw_the_same():
    """test_arrange's wide kinds (signed, loose hulls), ranged, by levels."""
    for case in range(300):
        rng = random.Random(10_000 + case)
        kinds, feeds, serve, signed = _draw_w(rng)
        reach = set().union(*(_oracle_w(kinds, feeds, signed)[j] for j in serve))
        target = rng.choice(sorted(reach)) if reach and rng.random() < 0.7 \
            else rng.randint(*_dom(signed))
        lim = 100 if target in reach else 48
        _same(lambda: _root_w(target, signed), lambda cls, ctx: _ranged_w(
            ctx, kinds, feeds, serve, signed, limit=lim, cls=cls), {"seed": case}, "levels")


def test_pairs_draw_the_same():
    """test_arrange's two coupled leaves, ranged, by levels."""
    for case in range(60):
        rng = random.Random(20_000 + case)
        kinds, feeds, serve = _draw_p(rng)
        near = set().union(*(_oracle_p(kinds, feeds, PAIR_DEPTH)[j] for j in serve))
        target = rng.choice(sorted(near)) if near and rng.random() < 0.7 \
            else (rng.randint(0, M), rng.randint(0, M))
        lim = 100 if target in near else 24
        _same(lambda: _root_p(target), lambda cls, ctx: _ranged_p(
            ctx, kinds, feeds, serve, limit=lim, cls=cls), {"seed": case}, "levels")
