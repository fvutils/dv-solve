"""Fixed cost per small solve: a cone of N 16-bit vars with a chain of
x[i] < x[i+1] and a sum bound; cycle = checkpoint, pin x0, solve, read, restore."""
import sys, time
from dv_solve.ctx import SolveCtx, SOLVE_OK
from dv_solve.problem import SolveProblem, BIN_LT, BIN_ADD, BIN_LTE

def build(n):
    sp = SolveProblem()
    for i in range(n):
        sp.add_var(i, 16, False, 0, 65535)
    for i in range(n - 1):
        sp.add_constraint(sp.expr_binary(BIN_LT, sp.expr_var(i), sp.expr_var(i + 1)))
    acc = sp.expr_var(0)
    for i in range(1, n):
        acc = sp.expr_binary(BIN_ADD, acc, sp.expr_var(i))
    sp.add_constraint(sp.expr_binary(BIN_LTE, sp.expr_var(n-1), sp.expr_const(4000)))
    return sp

for n in (4, 16, 64):
    for lcg in (False, True):
        ctx = SolveCtx(build(n))
        K = 2000
        t = time.perf_counter()
        for k in range(K):
            cp = ctx.checkpoint()
            ctx.pin(0, k % 100)
            assert ctx.solve(seed=k + 1, fair_pick=True, use_lcg=lcg) == SOLVE_OK
            v = [ctx.get_value(i) for i in range(n)]
            ctx.restore(cp)
        dt = (time.perf_counter() - t) / K
        t = time.perf_counter()
        for k in range(K):
            ctx.reset()
            assert ctx.solve(seed=k + 1, fair_pick=True, use_lcg=lcg) == SOLVE_OK
        dt2 = (time.perf_counter() - t) / K
        # compile cost
        t = time.perf_counter()
        for k in range(200):
            SolveCtx(build(n)).destroy()
        dc = (time.perf_counter() - t) / 200
        print(f"n={n:3d} lcg={lcg!s:5}: cycle {dt*1e6:7.1f} us, reset+solve {dt2*1e6:7.1f} us, build+compile {dc*1e6:7.1f} us")
        ctx.destroy()
