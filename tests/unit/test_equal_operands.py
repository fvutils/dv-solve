"""Equal expressions compile once (dvs_compile.c, _node_first).

A constraint cannot name a subexpression, so `x * y >= lo; x * y <= hi` holds
two nodes for one product. Compiled apart, neither saw the other's bound, and
the search ran out of its budget. test_shared_operands.py covers one node used
many times; here every use builds its own.
"""
from __future__ import annotations

import ctypes
import itertools
import random

from dv_solve.builder import SolveProblemBuilder
from dv_solve.ctx import CompileUnsatError, SolveCtx
from dv_solve.handle import RANDOMIZE_OK, SolveHandle
from dv_solve.problem import (BIN_ADD, BIN_AND, BIN_BAND, BIN_BXOR, BIN_EQ, BIN_GTE, BIN_LT,
                              BIN_LTE, BIN_MOD, BIN_MUL, BIN_OR, BIN_RSHIFT, BIN_SUB, UN_NOT)


def _c(b, v, w):
    return b.expr_const(v, False, w)


def test_copies_of_a_product_solve_as_one():
    """x[27:0] * y[29:0] mod 2^31 in a range of 5: with the product written
    twice, the same values as with one node, and on CDCL."""
    lo, hi = 604353760, 604353764

    def draws(copies):
        b = SolveProblemBuilder()
        for i in range(2):
            b.add_var(i, 31, False, 0, (1 << 31) - 1)
        b.add_var(2, 4, False, 0, 15)

        def prod():
            return b.expr_binary(BIN_MUL, *(b.expr_extend(
                b.expr_extract(b.expr_var(i), k - 1, 0), k, 31, False) for i, k in ((1, 28), (0, 30))))

        p = prod()
        b.add_constraint(b.expr_binary(BIN_GTE, p, _c(b, lo, 31)))
        b.add_constraint(b.expr_binary(BIN_LTE, prod() if copies else p, _c(b, hi, 31)))
        b.add_soft_constraint(b.expr_binary(BIN_EQ, b.expr_var(2), _c(b, 5, 4)), 1)   # a handle keeps CDCL
        h = SolveHandle(b.finalize_bytes(), vars=[(31, False), (31, False), (4, False)])
        got = [h.randomize(seed)[:2] for seed in range(1, 6)]
        assert h._lib.dvs_handle_engine(ctypes.c_void_p(h._h)) == 1   # DVS_ENGINE_CDCL: it did not give up
        return got

    got = draws(True)
    assert got == draws(False)
    for rc, v in got:
        assert rc == RANDOMIZE_OK
        assert lo <= (v[1] & ((1 << 28) - 1)) * (v[0] & ((1 << 30) - 1)) & ((1 << 31) - 1) <= hi


_OPS = {BIN_ADD: lambda x, y: x + y, BIN_SUB: lambda x, y: x - y, BIN_MUL: lambda x, y: x * y,
        BIN_BAND: lambda x, y: x & y, BIN_BXOR: lambda x, y: x ^ y, BIN_MOD: lambda x, y: x % y,
        BIN_RSHIFT: lambda x, y: x >> y}
_CMP = {BIN_GTE: lambda x, y: x >= y, BIN_LTE: lambda x, y: x <= y, BIN_EQ: lambda x, y: x == y,
        BIN_LT: lambda x, y: x < y}
_W, _N, _M = 3, 3, 7


def _val(rng, depth):
    """A 3-bit value: (build, evaluate). Each build makes new nodes."""
    if depth == 0 or rng.random() < 0.2:
        i = rng.randrange(_N)
        return (lambda b: b.expr_var(i)), (lambda e: e[i])
    r = rng.random()
    f, ev = _val(rng, depth - 1)
    if r < 0.15:
        c, ec = _truth(rng, depth - 1)
        g, eg = _val(rng, depth - 1)
        return (lambda b: b.expr_ite(c(b), f(b), g(b))), (lambda e: ev(e) if ec(e) else eg(e))
    if r < 0.3:
        hi = rng.randrange(_W)
        lo = rng.randint(0, hi)
        k = hi - lo + 1
        return ((lambda b: b.expr_extend(b.expr_extract(f(b), hi, lo), k, _W, False)) if k < _W else f,
                lambda e: ev(e) >> lo & ((1 << k) - 1))
    op = rng.choice(list(_OPS))
    if op in (BIN_MOD, BIN_RSHIFT):
        k = rng.randint(1, 5)
        return (lambda b: b.expr_binary(op, f(b), _c(b, k, _W))), (lambda e: _OPS[op](ev(e), k))
    g, eg = _val(rng, depth - 1)
    return (lambda b: b.expr_binary(op, f(b), g(b))), (lambda e: _OPS[op](ev(e), eg(e)) & _M)


def _truth(rng, depth):
    f, ev = _val(rng, depth)
    op, k = rng.choice(list(_CMP)), rng.randrange(8)
    return (lambda b: b.expr_binary(op, f(b), _c(b, k, _W))), (lambda e: _CMP[op](ev(e), k))


def test_copies_in_every_position_against_brute_force():
    """A few expressions, each written again in hard, guarded, negated, ite
    and soft positions."""
    rng = random.Random(3)
    for case in range(600):
        vals = [_val(rng, 2) for _ in range(2)]
        b = SolveProblemBuilder()
        for i in range(_N):
            b.add_var(i, _W, False, 0, _M)
        hard = []
        for _ in range(rng.randint(2, 4)):
            (f, ev), (g, eg) = rng.choice(vals), rng.choice(vals)
            o1, o2, k1, k2 = rng.choice(list(_CMP)), rng.choice(list(_CMP)), rng.randrange(8), rng.randrange(8)

            def t1(b, f=f, o1=o1, k1=k1):
                return b.expr_binary(o1, f(b), _c(b, k1, _W))

            def t2(b, g=g, o2=o2, k2=k2):
                return b.expr_binary(o2, g(b), _c(b, k2, _W))

            def e1(e, ev=ev, o1=o1, k1=k1):
                return _CMP[o1](ev(e), k1)

            def e2(e, eg=eg, o2=o2, k2=k2):
                return _CMP[o2](eg(e), k2)

            kind = rng.choice(["hard", "or", "implies", "and_or", "ite", "soft"])
            if kind == "hard":
                root, fn = t1(b), e1
            elif kind == "or":
                root, fn = b.expr_binary(BIN_OR, t1(b), t2(b)), (lambda e, p=e1, q=e2: p(e) or q(e))
            elif kind == "implies":
                root = b.expr_binary(BIN_OR, b.expr_unary(UN_NOT, t1(b)), t2(b))
                fn = (lambda e, p=e1, q=e2: not p(e) or q(e))
            elif kind == "and_or":
                root = b.expr_binary(BIN_OR, b.expr_binary(BIN_AND, t1(b), t2(b)),
                                     b.expr_unary(UN_NOT, t1(b)))
                fn = (lambda e, p=e1, q=e2: (p(e) and q(e)) or not p(e))
            elif kind == "ite":
                root = b.expr_binary(BIN_LTE, b.expr_ite(t1(b), g(b), f(b)), _c(b, 5, _W))
                fn = (lambda e, p=e1, x=eg, y=ev: (x(e) if p(e) else y(e)) <= 5)
            else:
                b.add_soft_constraint(t1(b), 1)
                continue
            b.add_constraint(root)
            hard.append(fn)
        sols = {e for e in itertools.product(range(8), repeat=_N) if all(fn(e) for fn in hard)}
        try:
            ctx = SolveCtx(b.finalize()[0])
        except CompileUnsatError:
            assert not sols, case
            continue
        for seed in range(1, 4):
            rc = ctx.solve(seed=seed)
            assert rc == (0 if sols else 1), (case, len(sols))
            if rc == 0:
                assert tuple(ctx.get_value(i) for i in range(_N)) in sols, case
