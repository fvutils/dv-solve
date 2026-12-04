"""Guarded adds and groups (dvs_solver_add_constraint_guarded; scenario-shapes
design 4.1, step G1a).

An add guarded by a 0/1 variable `e` holds its constraints only while `e` is
1; a constraint that cannot hold makes `e` 0, not the problem unsat. The
variables the add declares are a group whose presence is `e`: they are
decided only once `e` is 1, and fixed to their lower bounds when it is 0,
so an absent group is never searched. A presence the search decides is
tried 0 first: a group nothing requires ends absent.
"""
import shutil

import pytest

from dv_solve.ctx import SOLVE_OK, SOLVE_UNSAT, SolveCtx
from dv_solve.problem import BIN_ADD, BIN_EQ, BIN_GT, BIN_GTE, BIN_LT, SolveProblem

ADD_UNSUPPORTED = -7
BAD_VAR = -4
SEEDS = range(1, 41)


def _base(n_presence=1, extra=()):
    """Presence variables 0..n-1, then `extra` (width, lo, hi) variables."""
    sp = SolveProblem()
    for i in range(n_presence):
        sp.add_var(i, 1, False, 0, 1)
    for k, (w, lo, hi) in enumerate(extra):
        sp.add_var(n_presence + k, w, False, lo, hi)
    return sp


def _group(base_id, constraints, width=8, n=2, lo=0, hi=255):
    """A problem declaring vars base_id.. base_id+n-1, with `constraints`
    built by a function of (sp, [var exprs])."""
    sp = SolveProblem()
    for i in range(n):
        sp.add_var(base_id + i, width, False, lo, hi)
    vs = [sp.expr_var(base_id + i) for i in range(n)]
    for root in constraints(sp, vs):
        sp.add_constraint(root)
    return sp


def _k(sp, v):
    return sp.expr_const(v)


def _x_gt_y_plus_10(sp, v):
    return [sp.expr_binary(BIN_GT, v[0], sp.expr_binary(BIN_ADD, v[1], _k(sp, 10))),
            sp.expr_binary(BIN_LT, v[1], _k(sp, 50))]


def _solve_all(ctx, lcg=False):
    out = []
    for s in SEEDS:
        ctx.reset()
        assert ctx.solve(seed=s, fair_pick=True, use_lcg=lcg) == SOLVE_OK
        out.append(s)
    return out


@pytest.mark.parametrize("lcg", [False, True])
def test_present_group_holds_its_constraints_and_varies(lcg):
    sp = _base()
    sp.add_constraint(sp.expr_binary(BIN_EQ, sp.expr_var(0), _k(sp, 1)))
    with SolveCtx(sp) as ctx:
        assert ctx.add_constraint(_group(ctx.n_vars, _x_gt_y_plus_10), guard=0) == 0
        xs = set()
        for s in SEEDS:
            ctx.reset()
            assert ctx.solve(seed=s, fair_pick=True, use_lcg=lcg) == SOLVE_OK
            x, y = ctx.get_value(1), ctx.get_value(2)
            assert ctx.get_value(0) == 1
            assert x > y + 10 and y < 50
            xs.add(x)
        assert len(xs) > 10            # members are real decisions when present


@pytest.mark.parametrize("lcg", [False, True])
def test_group_nothing_requires_ends_absent(lcg):
    with SolveCtx(_base()) as ctx:
        assert ctx.add_constraint(_group(ctx.n_vars, _x_gt_y_plus_10, lo=3), guard=0) == 0
        for s in SEEDS:
            ctx.reset()
            assert ctx.solve(seed=s, fair_pick=True, use_lcg=lcg) == SOLVE_OK
            # absent: members at their lower bounds, constraints not in force
            assert (ctx.get_value(0), ctx.get_value(1), ctx.get_value(2)) == (0, 3, 3)


def test_absent_when_pinned_off():
    with SolveCtx(_base()) as ctx:
        assert ctx.add_constraint(_group(ctx.n_vars, _x_gt_y_plus_10), guard=0) == 0
        cp = ctx.checkpoint()
        assert ctx.pin(0, 0)
        assert ctx.solve(seed=5, fair_pick=True) == SOLVE_OK
        assert (ctx.get_value(1), ctx.get_value(2)) == (0, 0)
        ctx.restore(cp)


def test_infeasible_group_is_absent_not_unsat():
    def never(sp, v):
        return [sp.expr_binary(BIN_LT, v[0], _k(sp, 5)),
                sp.expr_binary(BIN_GT, v[0], _k(sp, 9))]
    with SolveCtx(_base()) as ctx:
        assert ctx.add_constraint(_group(ctx.n_vars, never), guard=0) == 0
        assert ctx.solve(seed=1) == SOLVE_OK
        assert ctx.get_value(0) == 0
        cp = ctx.checkpoint()
        assert not ctx.pin(0, 1) or ctx.solve(seed=1) == SOLVE_UNSAT
        ctx.restore(cp)


@pytest.mark.parametrize("lcg", [False, True])
def test_requirement_chooses_the_group_that_can_serve(lcg):
    # Two candidate groups; the base needs at least one present. Group 1
    # cannot hold, so group 2 must be the one, on every seed.
    def never(sp, v):
        return [sp.expr_binary(BIN_LT, v[0], v[1]), sp.expr_binary(BIN_GT, v[0], v[1])]
    sp = _base(n_presence=2)
    sp.add_constraint(sp.expr_binary(
        BIN_GTE, sp.expr_binary(BIN_ADD, sp.expr_var(0), sp.expr_var(1)), _k(sp, 1)))
    with SolveCtx(sp) as ctx:
        a = ctx.n_vars
        assert ctx.add_constraint(_group(a, never), guard=0) == 0
        b = ctx.n_vars
        assert ctx.add_constraint(_group(b, _x_gt_y_plus_10), guard=1) == 0
        for s in SEEDS:
            ctx.reset()
            assert ctx.solve(seed=s, fair_pick=True, use_lcg=lcg) == SOLVE_OK
            assert (ctx.get_value(0), ctx.get_value(1)) == (0, 1)
            assert (ctx.get_value(a), ctx.get_value(a + 1)) == (0, 0)
            assert ctx.get_value(b) > ctx.get_value(b + 1) + 10


def test_both_groups_can_serve_and_both_are_chosen():
    # Exactly one of two feasible groups: the seed decides which.
    sp = _base(n_presence=2)
    sp.add_constraint(sp.expr_binary(
        BIN_EQ, sp.expr_binary(BIN_ADD, sp.expr_var(0), sp.expr_var(1)), _k(sp, 1)))
    with SolveCtx(sp) as ctx:
        g0 = ctx.n_vars
        assert ctx.add_constraint(_group(g0, _x_gt_y_plus_10), guard=0) == 0
        g1 = ctx.n_vars
        assert ctx.add_constraint(_group(g1, _x_gt_y_plus_10), guard=1) == 0
        picked = set()
        for s in SEEDS:
            ctx.reset()
            assert ctx.solve(seed=s, fair_pick=True) == SOLVE_OK
            e0, e1 = ctx.get_value(0), ctx.get_value(1)
            assert e0 + e1 == 1
            picked.add(e1)
            a = g0 if e0 else g1
            assert ctx.get_value(a) > ctx.get_value(a + 1) + 10
            off = g1 if e0 else g0
            assert (ctx.get_value(off), ctx.get_value(off + 1)) == (0, 0)
        assert picked == {0, 1}


def test_shared_base_var_is_constrained_only_when_present():
    # A base var `p` that the group reads: `p == x` holds only when present.
    sp = _base(extra=[(8, 0, 255)])
    with SolveCtx(sp) as ctx:
        g = SolveProblem()
        g.add_var(2, 8, False, 0, 255)
        g.add_constraint(g.expr_binary(BIN_EQ, g.expr_var(1), g.expr_var(2)))
        g.add_constraint(g.expr_binary(BIN_LT, g.expr_var(2), _k(g, 4)))
        assert ctx.add_constraint(g, guard=0) == 0
        ps = set()
        for s in SEEDS:
            ctx.reset()
            assert ctx.solve(seed=s, fair_pick=True) == SOLVE_OK
            assert ctx.get_value(0) == 0
            ps.add(ctx.get_value(1))
        assert any(p >= 4 for p in ps)   # not held by the absent group
        cp = ctx.checkpoint()
        assert ctx.pin(0, 1)
        for s in SEEDS:
            assert ctx.solve(seed=s, fair_pick=True) == SOLVE_OK
            assert ctx.get_value(1) == ctx.get_value(2) < 4
        ctx.restore(cp)


def test_guarded_add_refuses_softs_dists_alldiff():
    with SolveCtx(_base(extra=[(4, 0, 15), (4, 0, 15)])) as ctx:
        soft = SolveProblem()
        soft.add_soft_constraint(soft.expr_binary(BIN_EQ, soft.expr_var(1), _k(soft, 3)), 0)
        assert ctx.add_constraint(soft, guard=0) == ADD_UNSUPPORTED
        dist = SolveProblem()
        dist.add_dist(1, [{"lo": 2, "hi": 2, "weight": 1, "is_per_value": 1}])
        assert ctx.add_constraint(dist, guard=0) == ADD_UNSUPPORTED
        ad = SolveProblem()
        ad.add_all_different([1, 2])
        assert ctx.add_constraint(ad, guard=0) == ADD_UNSUPPORTED
        assert ctx.solve(seed=1) == SOLVE_OK


def test_guard_must_be_a_0_1_variable():
    with SolveCtx(_base(extra=[(8, 0, 255)])) as ctx:
        assert ctx.add_constraint(_group(ctx.n_vars, _x_gt_y_plus_10), guard=1) == BAD_VAR
        assert ctx.add_constraint(_group(ctx.n_vars, _x_gt_y_plus_10), guard=99) == BAD_VAR


def test_restore_forgets_the_group():
    # An unguarded add at ids a restored guarded add had used is no group.
    with SolveCtx(_base()) as ctx:
        cp = ctx.checkpoint()
        assert ctx.add_constraint(_group(ctx.n_vars, _x_gt_y_plus_10), guard=0) == 0
        ctx.restore(cp)
        assert ctx.add_constraint(_group(ctx.n_vars, _x_gt_y_plus_10)) == 0
        for s in SEEDS:
            ctx.reset()
            assert ctx.solve(seed=s, fair_pick=True) == SOLVE_OK
            assert ctx.get_value(1) > ctx.get_value(2) + 10


def test_oracle_agrees(tmp_path):
    if not shutil.which("z3"):
        pytest.skip("z3 not on PATH")
    from dv_solve.oracle import Oracle
    with Oracle(out_dir=str(tmp_path / "orc"), raise_on_fail=True):
        sp = _base(n_presence=2)
        sp.add_constraint(sp.expr_binary(
            BIN_EQ, sp.expr_binary(BIN_ADD, sp.expr_var(0), sp.expr_var(1)), _k(sp, 1)))
        with SolveCtx(sp) as ctx:
            assert ctx.add_constraint(_group(ctx.n_vars, _x_gt_y_plus_10, lo=1), guard=0) == 0
            assert ctx.add_constraint(_group(ctx.n_vars, _x_gt_y_plus_10, lo=2), guard=1) == 0
            for s in range(1, 9):
                ctx.reset()
                assert ctx.solve(seed=s, fair_pick=True) == SOLVE_OK
