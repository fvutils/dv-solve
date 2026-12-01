"""``dvs_solver_enumerate``: every distinct projection of the solutions
(growing-problems design 4.3: a writer's transition relation, its input
pinned and its outputs projected)."""
import itertools
import random

import pytest

from dv_solve.builder import SolveProblemBuilder
from dv_solve.ctx import SolveCtx
from dv_solve.problem import BIN_ADD, BIN_EQ, BIN_LT, BIN_NEQ, BIN_OR


def _ctx(n, w, cons):
    b = SolveProblemBuilder()
    for v in range(n):
        b.add_var(v, w, False, 0, (1 << w) - 1)
    for c in cons:
        b.add_constraint(c(b))
    buf, _ = b.finalize()
    return b, SolveCtx(buf)


def test_all_pairs():
    b, ctx = _ctx(2, 2, [lambda b: b.expr_binary(BIN_LT, b.expr_var(0), b.expr_var(1))])
    try:
        got = sorted(ctx.enumerate([0, 1]))
        assert got == [(x, y) for x in range(4) for y in range(4) if x < y]
        # a projection lists each value once
        assert sorted(ctx.enumerate([0])) == [(0,), (1,), (2,)]
        # the context is as it was
        assert ctx.solve(seed=3) == 0
    finally:
        ctx.destroy()
        b.destroy()


def test_under_a_pin_and_too_many():
    b, ctx = _ctx(3, 3, [lambda b: b.expr_binary(
        BIN_EQ, b.expr_var(2), b.expr_binary(BIN_ADD, b.expr_var(0), b.expr_var(1)))])
    try:
        cp = ctx.checkpoint()
        assert ctx.pin(0, 3)
        got = sorted(ctx.enumerate([1, 2]))
        assert got == sorted((y, (3 + y) % 8) for y in range(8))   # 3-bit sum
        ctx.restore(cp)
        with pytest.raises(RuntimeError, match="-3"):
            ctx.enumerate([0, 1, 2], max_sols=3)
    finally:
        ctx.destroy()
        b.destroy()


def test_a_projected_alias():
    # `v1 == v0` makes v1 an alias of v0, never assigned itself: the clause
    # that forbids a row must watch v0, or the same row comes back until the
    # propagator table is full
    b, ctx = _ctx(3, 3, [
        lambda b: b.expr_binary(BIN_EQ, b.expr_var(1), b.expr_var(0)),
        lambda b: b.expr_binary(BIN_LT, b.expr_var(2), b.expr_const(2))])
    try:
        cp = ctx.checkpoint()
        assert ctx.pin(0, 3)
        assert ctx.enumerate([1], max_sols=8) == [(3,)]
        assert sorted(ctx.enumerate([1, 2], max_sols=8)) == [(3, 0), (3, 1)]
        ctx.restore(cp)
        assert sorted(ctx.enumerate([0, 1], max_sols=16)) == [(x, x) for x in range(8)]
    finally:
        ctx.destroy()
        b.destroy()


@pytest.mark.parametrize("seed", range(30))
def test_random_problems_agree_with_brute_force(seed):
    rng = random.Random(seed)
    n, w = rng.randint(2, 4), 2
    cons = []
    for _ in range(rng.randint(1, 4)):
        a, c = rng.sample(range(n), 2)
        op = rng.choice((BIN_LT, BIN_NEQ, BIN_EQ))
        k = rng.randrange(4)
        cons.append((op, a, c, k))
    def holds(xs):
        return all((xs[a] < xs[c] if op == BIN_LT else xs[a] != xs[c] if op == BIN_NEQ
                    else xs[a] == (xs[c] + k) % 4) for op, a, c, k in cons)
    def mk(op, a, c, k):
        if op == BIN_EQ:
            return lambda b: b.expr_binary(BIN_OR,
                b.expr_binary(BIN_EQ, b.expr_var(a), b.expr_binary(BIN_ADD, b.expr_var(c), b.expr_const(k))),
                b.expr_binary(BIN_EQ, b.expr_binary(BIN_ADD, b.expr_var(a), b.expr_const(4)),
                              b.expr_binary(BIN_ADD, b.expr_var(c), b.expr_const(k))))
        return lambda b: b.expr_binary(op, b.expr_var(a), b.expr_var(c))
    proj = sorted(rng.sample(range(n), rng.randint(1, n)))
    want = sorted({tuple(xs[i] for i in proj)
                   for xs in itertools.product(range(4), repeat=n) if holds(xs)})
    b = SolveProblemBuilder()
    for v in range(n):
        b.add_var(v, 4, False, 0, 3)
    for c in cons:
        b.add_constraint(mk(*c)(b))
    buf, _ = b.finalize()
    try:
        ctx = SolveCtx(buf)
    except Exception:
        assert not want
        b.destroy()
        return
    try:
        assert sorted(ctx.enumerate(proj)) == want
    finally:
        ctx.destroy()
        b.destroy()
