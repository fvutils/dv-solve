"""Templates and instances (dvs_solver_add_template, dvs_solver_instantiate;
scenario-shapes design 4.2, step G1b).

A template is a problem over its own variables 0..n-1. An instance is a new
presence variable ``e`` and the template's variables at ``e+1..``, its
constraints holding while ``e`` is 1: a group, as a guarded add makes.
"""
import pytest

from dv_solve.ctx import SOLVE_OK, SolveCtx
from dv_solve.problem import BIN_ADD, BIN_EQ, BIN_GT, BIN_LT, SolveProblem

SEEDS = range(1, 31)


def _tmpl():
    """x > y + 10, y < 50, over two 8-bit variables."""
    sp = SolveProblem()
    sp.add_var(0, 8, False, 0, 255)
    sp.add_var(1, 8, False, 0, 255)
    x, y = sp.expr_var(0), sp.expr_var(1)
    sp.add_constraint(sp.expr_binary(BIN_GT, x, sp.expr_binary(BIN_ADD, y, sp.expr_const(10))))
    sp.add_constraint(sp.expr_binary(BIN_LT, y, sp.expr_const(50)))
    return sp


def _root(n=1):
    sp = SolveProblem()
    for i in range(n):
        sp.add_var(i, 1, False, 0, 1)
    return sp


def _require(ctx, var, value, guard=None):
    """var == value; a member of a group only under its presence (G1a)."""
    sp = SolveProblem()
    sp.add_constraint(sp.expr_binary(BIN_EQ, sp.expr_var(var), sp.expr_const(value)))
    assert ctx.add_constraint(sp, guard=guard) == 0


@pytest.mark.parametrize("lcg", [False, True])
def test_an_instance_holds_the_templates_constraints_on_its_own_variables(lcg):
    with SolveCtx(_root()) as ctx:
        t = ctx.add_template(_tmpl())
        assert t == 0 and ctx.template_n_vars(t) == 2
        insts = [ctx.instantiate(t) for _ in range(3)]
        assert all(b == e + 1 for e, b in insts)
        assert insts[0][0] == 1 and insts[0][0] < insts[1][0] < insts[2][0]
        _require(ctx, insts[1][0], 1)
        xs = set()
        for s in SEEDS:
            ctx.reset()
            assert ctx.solve(seed=s, fair_pick=True, use_lcg=lcg) == SOLVE_OK
            assert [ctx.get_value(e) for e, _ in insts] == [0, 1, 0]
            b = insts[1][1]
            x, y = ctx.get_value(b), ctx.get_value(b + 1)
            assert x > y + 10 and y < 50
            xs.add(x)
            for e, b in (insts[0], insts[2]):        # absent: at the lower bound
                assert ctx.get_value(b) == 0 and ctx.get_value(b + 1) == 0
        assert len(xs) > 10


@pytest.mark.parametrize("lcg", [False, True])
def test_an_instance_that_cannot_hold_is_absent_not_unsat(lcg):
    with SolveCtx(_root()) as ctx:
        t = ctx.add_template(_tmpl())
        e, b = ctx.instantiate(t)
        _require(ctx, b + 1, 60, guard=e)           # y == 60 contradicts y < 50
        assert ctx.solve(seed=1, use_lcg=lcg) == SOLVE_OK
        assert ctx.get_value(e) == 0
        sp = SolveProblem()                         # requiring it is unsat at once
        sp.add_constraint(sp.expr_binary(BIN_EQ, sp.expr_var(e), sp.expr_const(1)))
        assert ctx.add_constraint(sp) == -2


def test_a_restore_removes_instances_and_keeps_templates():
    with SolveCtx(_root()) as ctx:
        t = ctx.add_template(_tmpl())
        n0 = ctx.n_vars
        cp = ctx.checkpoint()
        first = ctx.instantiate(t)
        ctx.instantiate(t)
        assert ctx.n_vars > n0 + 6
        ctx.restore(cp)
        assert ctx.n_vars == n0
        e, b = ctx.instantiate(t)                   # the same ids again
        assert (e, b) == first == (n0, n0 + 1)
        _require(ctx, e, 1)
        assert ctx.solve(seed=3) == SOLVE_OK
        assert ctx.get_value(b) > ctx.get_value(b + 1) + 10


def test_templates_refuse_what_instances_cannot_hold():
    with SolveCtx(_root()) as ctx:
        sp = SolveProblem()
        sp.add_var(0, 8, False, 0, 255)
        sp.add_var(2, 8, False, 0, 255)             # not 0..n-1
        assert ctx.add_template(sp) == -4
        with pytest.raises(RuntimeError):
            ctx.instantiate(7)
