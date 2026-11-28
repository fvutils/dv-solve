"""More than 64 soft constraints in one problem.

The active set of soft constraints was a 64-bit mask: a problem with more
than 64 aliased soft 64 onto soft 0 (and so on), and an add that took the
context past 64 was refused (DVS_COMPILE_ADD_UNSUPPORTED). It is now a set
of 64-bit words (DVS_HAS_MANY_SOFTS).

Each problem has

    x in [0, 255]:  N_X soft constraints x == k, k = 0..N_X-1, the later
                    one of higher priority (a lower priority number), as
                    Verilator ranks them (IEEE 1800-2023 18.5.13): only the
                    last can hold, x == N_X-1
    y_j in [0, 255], j = 0..N_Y-1: one soft y_j == j + 1 each, all of which
                    hold
"""
import ctypes

from dv_solve.builder import SolveProblemBuilder
from dv_solve.ctx import SolveCtx
from dv_solve.problem import BIN_EQ

SOLVE_OK = 0
N_X = 100
N_Y = 80
X = 0
FIRST = 1000            # priority of the first x soft; each later one is one less


def _soft_active(ctx, i):
    lib = ctx._lib
    lib.dvs_solver_soft_active.restype = ctypes.c_int
    lib.dvs_solver_soft_active.argtypes = [ctypes.c_void_p, ctypes.c_uint32]
    return lib.dvs_solver_soft_active(ctx._ctx, i)


def _add_x_softs(b, ks):
    for k in ks:
        b.add_soft_constraint(
            b.expr_binary(BIN_EQ, b.expr_var(X), b.expr_const(k, width=8)), FIRST - k)


def _add_y_softs(b, js):
    for j in js:
        b.add_soft_constraint(
            b.expr_binary(BIN_EQ, b.expr_var(1 + j), b.expr_const(j + 1, width=8)), 0)


def _vars(b):
    for v in range(1 + N_Y):
        b.add_var(v, 8, False, 0, 255)


def _check(ctx):
    assert ctx.get_value(X) == N_X - 1
    for j in range(N_Y):
        assert ctx.get_value(1 + j) == j + 1, j


def test_many_softs_later_wins():
    b = SolveProblemBuilder()
    _vars(b)
    _add_x_softs(b, range(N_X))
    _add_y_softs(b, range(N_Y))
    buf, _ = b.finalize()
    ctx = SolveCtx(buf)
    try:
        for seed in range(1, 6):
            assert ctx.solve(seed=seed) == SOLVE_OK
            _check(ctx)
    finally:
        ctx.destroy()
        b.destroy()


def test_many_softs_past_word_boundaries_by_add():
    """An add takes the context from 40 soft constraints to 180."""
    b = SolveProblemBuilder()
    _vars(b)
    _add_x_softs(b, range(40))
    buf, _ = b.finalize()
    aux = SolveProblemBuilder()
    _vars(aux)
    _add_x_softs(aux, range(40, N_X))
    _add_y_softs(aux, range(N_Y))
    abuf, _ = aux.finalize()
    ctx = SolveCtx(buf)
    try:
        assert ctx.solve(seed=1) == SOLVE_OK
        assert ctx.get_value(X) == 39
        assert ctx.add_constraint(abuf) == 0
        for seed in range(1, 4):
            assert ctx.solve(seed=seed) == SOLVE_OK
            _check(ctx)
    finally:
        ctx.destroy()
        b.destroy()
        aux.destroy()


def test_many_softs_checkpoint_restores_the_active_set():
    """A solve in a scope relaxes softs in every word; the restore puts the
    active set back as it was at the checkpoint (all active, as compiled).

    A fresh context per seed: a second checkpoint scope on a context whose
    earlier solve relaxed softs answers UNSAT to the pinned solve, with 64
    soft constraints or fewer too (a separate issue)."""
    b = SolveProblemBuilder()
    _vars(b)
    _add_x_softs(b, range(N_X))
    _add_y_softs(b, range(N_Y))
    buf, _ = b.finalize()
    n = N_X + N_Y
    try:
        for seed in range(1, 4):
            ctx = SolveCtx(buf)
            try:
                cp = ctx.checkpoint()
                assert cp >= 0
                assert ctx.pin(1 + N_Y - 1, 7)          # y_last cannot be N_Y
                assert ctx.solve(seed=seed) == SOLVE_OK
                assert ctx.get_value(X) == N_X - 1
                assert ctx.get_value(1 + N_Y - 1) == 7
                for j in range(N_Y - 1):
                    assert ctx.get_value(1 + j) == j + 1, j
                ctx.restore(cp)
                assert all(_soft_active(ctx, i) == 1 for i in range(n))
                assert ctx.solve(seed=seed) == SOLVE_OK
                _check(ctx)
            finally:
                ctx.destroy()
    finally:
        b.destroy()
