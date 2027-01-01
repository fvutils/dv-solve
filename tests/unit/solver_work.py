"""The solver's own work counts, for tests that a solve stays cheap.

Such a test must not read a clock: the time depends on the machine and its
load. The counts do not: the same seed gives the same count everywhere.
"""
from __future__ import annotations

import ctypes


def _count(lib, fn, ctx):
    f = getattr(lib, fn)
    f.restype, f.argtypes = ctypes.c_uint64, [ctypes.c_void_p]
    return f(ctx)


def raw_work(lib, ctx):
    """Work units so far of the C context `ctx` (dvs_ctx_work in
    src/c/dvs_ctx.h: about one propagator firing each, 1300 a conflict)."""
    return _count(lib, "dvs_ctx_work_count", ctx)


def work(ctx):
    """raw_work of a SolveCtx. A reset zeroes the conflicts' part, so take a
    difference between two calls with no reset between them."""
    return raw_work(ctx._lib, ctx._ctx)


def conflicts(ctx):
    """Conflicts of a SolveCtx's searches since its last reset."""
    return _count(ctx._lib, "dvs_ctx_conflict_count", ctx._ctx)


def guard_visits(ctx):
    """Guard entries looked at by wakes and guard index builds so far."""
    return _count(ctx._lib, "dvs_ctx_guard_visits", ctx._ctx)
