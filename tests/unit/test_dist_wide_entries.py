"""A dist entry CDCL cannot evaluate is not dropped (dvs_compile.c, _dist_eval).

A problem whose variables fit 64 bits stays on CDCL, where a bound or weight
over 64 bits was cut to its low 64 bits: a bound of 2^79 read as 0, and a
weight of 2^63 as negative, so the entry was never drawn.
"""
from __future__ import annotations

import pytest

from dv_solve.builder import SolveProblemBuilder
from dv_solve.handle import RANDOMIZE_OK, SolveHandle
from dv_solve.problem import (BIN_ADD, BIN_AND, BIN_EQ, BIN_GTE, BIN_LTE, BIN_MUL, BIN_OR,
                              VAR_STATE)

N = 300


def _c(b, v, w):
    if w <= 64:
        return b.expr_const(v - (1 << 64) if v >> 63 else v, False, w)
    return b.expr_const_wide(v, w)


def _problem():
    """x, 8 bits, and s, 8 bits of STATE."""
    b = SolveProblemBuilder()
    b.add_var(0, 8, False, 0, 255)
    b.add_var(1, 8, False, 0, 255)
    b.set_var_kind(1, VAR_STATE)
    return b


def _share(b, pred, state=1):
    h = SolveHandle(b.finalize_bytes(), vars=[(8, False), (8, False)])
    n = 0
    for seed in range(1, N + 1):
        rc, v = h.randomize(seed, state={1: state})[:2]
        assert rc == RANDOMIZE_OK
        n += pred(v[0])
    return n / N


def _x_in(b, *ranges):
    root = None
    for lo, hi in ranges:
        r = b.expr_binary(BIN_AND, b.expr_binary(BIN_GTE, b.expr_var(0), _c(b, lo, 8)),
                          b.expr_binary(BIN_LTE, b.expr_var(0), _c(b, hi, 8)))
        root = r if root is None else b.expr_binary(BIN_OR, root, r)
    b.add_constraint(root)


@pytest.mark.parametrize("hi", [1 << 79, (1 << 64) + 3, 250])
def test_bound_over_64_bits(hi):
    b = _problem()
    _x_in(b, (3, 3), (7, 255))
    b.add_dist_ex(0, [{"lo": _c(b, 3, 80), "weight": b.expr_var(1), "is_per_value": False},
                      {"lo": _c(b, 7, 80), "hi": _c(b, hi, 80),
                       "weight": b.expr_var(1), "is_per_value": False}])
    assert abs(_share(b, lambda x: x == 3) - 0.5) < 0.12


@pytest.mark.parametrize("width, shift", [(64, 63), (80, 70)])
def test_weight_past_int64(width, shift):
    """s * 2^shift against 1: all but never the second."""
    b = _problem()
    _x_in(b, (3, 4))
    big = b.expr_binary(BIN_MUL, b.expr_extend(b.expr_var(1), 8, width, False),
                        _c(b, 1 << shift, width))
    b.add_dist_ex(0, [{"lo": _c(b, 3, 8), "weight": big, "is_per_value": False},
                      {"lo": _c(b, 4, 8), "weight": _c(b, 1, 8),
                       "is_per_value": False}])
    assert _share(b, lambda x: x == 3) > 0.99


def test_guard_over_64_bits():
    b = _problem()
    _x_in(b, (3, 4))
    s = b.expr_extend(b.expr_var(1), 8, 200, False)
    guard = b.expr_binary(BIN_EQ, b.expr_binary(BIN_ADD, s, _c(b, 1 << 150, 200)),
                          _c(b, (1 << 150) + 1, 200))
    b.add_dist_ex(0, [{"lo": _c(b, 3, 8), "weight": _c(b, 1, 8),
                       "is_per_value": False}], guard=guard)
    assert _share(b, lambda x: x == 3) == 1
    assert 0.3 < _share(b, lambda x: x == 3, state=2) < 0.7
