"""Expressions that name one operand several times.

The compiler gives such an operand one variable (dvs_compile.c, "Shared
operands") and the bit-blast engine evaluates it once (dvs_bbsolver.c,
bb_eval). Both are shortcuts: a problem must keep exactly the solutions it has
when every use is written out. The tests build random graphs of operators over
2- and 3-bit variables, whose nodes are used at several widths and
signednesses, in and out of conditions, soft constraints, guarded additions and
scopes, and compare the whole solution set with brute force. The reference
evaluates by the SystemVerilog rules, without any sharing of its own.
"""
from __future__ import annotations

import itertools
import os
import random
import subprocess
import sys

import pytest

from dv_solve import problem as P
from dv_solve.builder import SolveProblemBuilder
from dv_solve.ctx import (SOLVE_OK, SOLVE_TIMEOUT, SOLVE_UNSAT,
                          CompileIncompleteError, CompileUnsatError, SolveCtx)

# id -> (width, signed): two widths, both signednesses; G is a guard
VARS = {0: (2, False), 1: (3, False), 2: (3, True)}
G = 3


def _dom(v):
    w, sg = VARS[v]
    return range(-(1 << w - 1), 1 << w - 1) if sg else range(1 << w)


ALL = list(itertools.product(*(_dom(v) for v in VARS)))

CTX = {P.BIN_ADD: lambda x, y: x + y, P.BIN_SUB: lambda x, y: x - y,
       P.BIN_MUL: lambda x, y: x * y, P.BIN_BAND: lambda x, y: x & y,
       P.BIN_BOR: lambda x, y: x | y, P.BIN_BXOR: lambda x, y: x ^ y}
CMP = {P.BIN_EQ: lambda x, y: x == y, P.BIN_NEQ: lambda x, y: x != y,
       P.BIN_LT: lambda x, y: x < y, P.BIN_LTE: lambda x, y: x <= y,
       P.BIN_GT: lambda x, y: x > y, P.BIN_GTE: lambda x, y: x >= y}


def _num(bits, w, sg):
    bits &= (1 << w) - 1
    return bits - (1 << w) if sg and bits >> (w - 1) else bits


def _smod(x, y):
    return x % y if y else x               # Python's sign rule is SMOD's


class Node:
    """One operator of the graph; `w`, `sg`: its self-determined type."""

    def __init__(self, op, *a):
        self.op, self.a = op, a
        if op == "var":
            self.w, self.sg = VARS[a[0]]
        elif op == "const":
            self.w, self.sg = a[1], a[2]
        elif op in ("cmp", "and", "or", "not"):
            self.w, self.sg = 1, False
        elif op in ("bin", "ite"):
            self.w = max(a[1].w, a[2].w)
            self.sg = a[1].sg and a[2].sg
        elif op == "urem":
            self.w, self.sg = max(a[0].w, a[1].w), False
        elif op == "smod":
            self.w, self.sg = max(a[0].w, a[1].w), True
        elif op == "low":
            self.w, self.sg = 2, False
        elif op == "inv":
            self.w, self.sg = a[0].w, a[0].sg
        elif op == "cat":
            self.w, self.sg = a[0].w + a[1].w, False

    def at(self, m, w, sg):
        """The value under m, as a number, in a context of type (w, sg)."""
        op, a = self.op, self.a
        if op == "bin":
            return _num(CTX[a[0]](a[1].at(m, w, sg), a[2].at(m, w, sg)), w, sg)
        if op == "ite":
            return (a[1] if a[0].true(m) else a[2]).at(m, w, sg)
        if op == "inv":
            return _num(~a[0].at(m, w, sg), w, sg)
        if op == "var":
            x = m[a[0]]
        elif op == "const":
            x = a[0]
        elif op == "cmp":
            t = max(a[1].w, a[2].w), a[1].sg and a[2].sg
            x = int(CMP[a[0]](a[1].at(m, *t), a[2].at(m, *t)))
        elif op == "and":
            x = int(a[0].true(m) and a[1].true(m))
        elif op == "or":
            x = int(a[0].true(m) or a[1].true(m))
        elif op == "not":
            x = int(not a[0].true(m))
        elif op == "low":
            x = a[0].at(m, a[0].w, a[0].sg) & 3
        elif op == "cat":
            x = a[0].at(m, a[0].w, False) << a[1].w | a[1].at(m, a[1].w, False)
        else:                              # each operand at its own width
            s = op == "smod"
            p, q = (_num(e.at(m, e.w, e.sg), e.w, s) for e in a)
            x = _smod(p, q)
        # own type first, then the context's
        return _num(_num(x, self.w, self.sg), w, sg)

    def true(self, m):
        return self.at(m, self.w, self.sg) != 0

    def build(self, b, memo):
        """In builder b; memo makes one expression of each Node, so nodes are
        shared exactly where the graph shares them."""
        r = memo.get(id(self))
        if r is None:
            r = memo[id(self)] = self._build(
                b, [x.build(b, memo) if isinstance(x, Node) else x for x in self.a])
        return r

    def _build(self, b, a):
        op = self.op
        if op == "var":
            return b.expr_var(a[0])
        if op == "const":
            return b.expr_const(a[0], a[2], a[1])
        if op in ("cmp", "bin"):
            return b.expr_binary(*a)
        if op == "ite":
            return b.expr_ite(*a)
        if op == "not":
            return b.expr_unary(P.UN_NOT, a[0])
        if op == "low":
            return b.expr_extract(a[0], 1, 0)
        if op == "inv":
            return b.expr_unary(P.UN_INVERT, a[0])
        if op == "cat":
            return b.expr_concat(a[0], a[1], self.a[1].w)
        return b.expr_binary({"and": P.BIN_AND, "or": P.BIN_OR, "urem": P.BIN_UREM,
                              "smod": P.BIN_SMOD}[op], *a)


def _const(r):
    w, sg = r.choice(list(VARS.values()))
    return Node("const", _num(r.randrange(1 << w), w, sg), w, sg)


def _graph(r, n):
    """(values, conditions): n operators, each mostly over the latest ones, so
    that the graph is deep and its nodes are used again and again."""
    val, cond = [Node("var", v) for v in VARS], []

    def pick():
        if r.random() < 0.15:
            return _const(r)
        return r.choice(val[-3:] if r.random() < 0.7 else val)

    for _ in range(n):
        x, y, t = pick(), pick(), r.random()
        if t < 0.35 or not cond:
            cond.append(Node("cmp", r.choice(list(CMP)), x, y))
        if t < 0.40:
            val.append(Node("bin", r.choice(list(CTX)), x, y))
        elif t < 0.55:
            val.append(Node(r.choice(["urem", "smod"]), x, y))
        elif t < 0.75:
            val.append(Node("ite", r.choice(cond[-3:]), x, y))
        elif t < 0.80:
            if x.w >= 2:
                val.append(Node("low", x))
        elif t < 0.95:
            cond.append(Node(r.choice(["and", "or"]), r.choice(cond), r.choice(cond)))
        else:
            cond.append(Node("not", r.choice(cond)))
    return val, cond


def _relation(r, val, cond):
    t = r.random()
    if t < 0.4:                            # a definition: the compiler's CSE
        return Node("cmp", P.BIN_EQ, Node("var", r.choice(list(VARS))), r.choice(val[-4:]))
    if t < 0.7:
        return Node("cmp", r.choice(list(CMP)), r.choice(val[-4:]), r.choice(val))
    if t < 0.85:
        return Node("or", Node("not", r.choice(cond)), r.choice(cond[-3:]))
    return Node("or", r.choice(cond[-3:]),
                Node("cmp", r.choice(list(CMP)), r.choice(val[-3:]), r.choice(val)))


def _declare(b, guard=False):
    for v, (w, sg) in VARS.items():
        d = _dom(v)
        b.add_var(v, w, sg, d[0], d[-1])
    if guard:
        b.add_var(G, 1, False, 0, 1)


def _ctx(b, engine, want):
    """A context; None where the engine does not take the constraint, False
    where the compile itself finds that there is no solution."""
    p = b.finalize()[0]
    try:
        return SolveCtx(p, engine=engine, oracle=False)
    except CompileIncompleteError:
        return None
    except CompileUnsatError:
        assert not want
        return False


def _enum(c, ids=tuple(VARS)):
    got = c.enumerate(list(ids), max_sols=2 * len(ALL) + 1)
    assert len(got) == len(set(got))
    return set(got)


ENGINES = pytest.mark.parametrize("engine", ["cdcl", "bitblast", "auto"])


@ENGINES
@pytest.mark.parametrize("part", range(4))
def test_solutions(engine, part):
    """All constraints in one problem, then more in a scope and after it."""
    sat = skipped = gave_up = 0
    for case in range(60):
        r = random.Random(1000 * part + case)
        val, cond = _graph(r, r.randrange(3, 14))
        hard = [_relation(r, val, cond) for _ in range(r.randrange(1, 4))]
        b = SolveProblemBuilder()
        _declare(b)
        memo = {}
        for h in hard:
            b.add_constraint(h.build(b, memo))
        want = {m for m in ALL if all(h.true(m) for h in hard)}
        c = _ctx(b, engine, want)
        if not c:
            skipped += c is None
            continue
        for seed in range(1, 6):           # enumerate always uses cdcl
            rc = c.solve(seed=seed)
            if rc == SOLVE_TIMEOUT and not want:
                gave_up += seed == 1       # the restart limit: not a wrong answer
                break
            assert rc == (SOLVE_OK if want else SOLVE_UNSAT), case
            assert not want or tuple(c.get_value(v) for v in VARS) in want, case
        if not want:
            continue
        sat += 1
        c.reset()
        assert _enum(c) == want, case

        keep = []
        for scoped in (True, False):       # the same nodes, in a later add
            a, memo = SolveProblemBuilder(), {}
            more = [_relation(r, val, cond) for _ in range(2)]
            for h in more:
                a.add_constraint(h.build(a, memo))
            buf = a.finalize()[0]
            keep.append((a, buf))
            cp = c.checkpoint() if scoped else None
            rc = c.add_constraint(buf)
            now = {m for m in want if all(h.true(m) for h in more)}
            if rc > 0:                     # not taken: the context is spoiled
                skipped += 1
                break
            assert rc == 0 or (rc == -2 and not now), (case, scoped, rc)
            if rc == 0:
                assert _enum(c) == now, (case, scoped)
            if scoped:
                c.restore(cp)
                assert _enum(c) == want, case
    assert sat >= 20 and skipped <= 30 and gave_up <= 2, (sat, skipped, gave_up)


@ENGINES
@pytest.mark.parametrize("part", range(2))
def test_soft(engine, part):
    """Soft constraints over the nodes the hard ones use."""
    clashes = 0
    for case in range(60):
        r = random.Random(5000 + 1000 * part + case)
        val, cond = _graph(r, r.randrange(3, 12))
        hard = _relation(r, val, cond)
        soft = [_relation(r, val, cond) for _ in range(3)]
        b, memo = SolveProblemBuilder(), {}
        _declare(b)
        b.add_constraint(hard.build(b, memo))
        for i, s in enumerate(soft):
            b.add_soft_constraint(s.build(b, memo), i + 1)
        good = [m for m in ALL if hard.true(m)]
        c = _ctx(b, engine, good)
        if not c:
            continue
        ok = SOLVE_OK if good else SOLVE_UNSAT
        for s in soft:
            good = [m for m in good if s.true(m)] or good
        for seed in range(1, 4):
            assert c.solve(seed=seed) == ok, case
            if good:
                assert tuple(c.get_value(v) for v in VARS) in good, case
        clashes += bool(good) and not all(s.true(good[0]) for s in soft)
    assert clashes >= 10


@pytest.mark.parametrize("part", range(2))
def test_guarded(part):
    """The same nodes under a guard and outside it."""
    seen = 0
    for case in range(60):
        r = random.Random(9000 + 1000 * part + case)
        val, cond = _graph(r, r.randrange(3, 12))
        hard, under, after = (_relation(r, val, cond) for _ in range(3))
        b = SolveProblemBuilder()
        _declare(b, guard=True)
        b.add_constraint(hard.build(b, {}))
        want = {m + (g,) for m in ALL for g in (0, 1) if hard.true(m)}
        c = _ctx(b, "cdcl", want)
        if not c or not want:
            continue
        keep = []
        for h, guard in ((under, G), (after, None)):
            a = SolveProblemBuilder()
            a.add_constraint(h.build(a, {}))
            keep.append((a, a.finalize()[0]))
            rc = c.add_constraint(keep[-1][1], guard=guard)
            if rc > 0:
                break
            want = {m for m in want if (guard and not m[G]) or h.true(m)}
            assert rc == 0 or (rc == -2 and not want), (case, rc)
            if rc:
                break
            assert _enum(c, (*VARS, G)) == want, (case, guard)
            seen += 1
    assert seen >= 60


@ENGINES
def test_separate_copies(engine):
    """Two definitions over separately built nests, equal, or different in one
    constant or operator far down: only equal ones may be taken as one."""
    kinds = [lambda e, k: Node("urem", e, Node("bin", P.BIN_ADD, e, k)),
             lambda e, k: Node("bin", P.BIN_BXOR, e, Node("bin", P.BIN_MUL, e, k)),
             lambda e, k: Node("ite", Node("cmp", P.BIN_LT, e, k),
                               Node("bin", P.BIN_ADD, e, k), e)]
    differ = 0
    for case in range(120):
        r = random.Random(case)
        depth, sg = r.randrange(1, 9), r.random() < 0.5
        steps = [(r.randrange(3), r.randrange(1, 4)) for _ in range(depth)]
        other = list(steps)
        if case % 3:
            i = r.randrange(depth)
            k, q = steps[i]
            other[i] = (k, q % 3 + 1) if case % 3 == 1 else ((k + 1) % 3, q)

        def nest(steps):
            e = Node("var", 0)
            for k, q in steps:
                e = kinds[k](e, Node("const", q, 3, sg))
            return e
        e1, e2 = nest(steps), nest(other)
        rel = [Node("cmp", P.BIN_EQ, Node("var", 1), e1),
               Node("cmp", P.BIN_EQ, Node("var", 2), e2)]
        want = {m for m in ALL if all(h.true(m) for h in rel)}
        differ += any(e1.at(m, 3, False) != e2.at(m, 3, False) for m in ALL)
        b = SolveProblemBuilder()
        _declare(b)
        for h in rel:
            b.add_constraint(h.build(b, {}))
        c = _ctx(b, engine, want)
        assert c is not None, case
        if c is False:
            continue
        assert c.solve(seed=1) == (SOLVE_OK if want else SOLVE_UNSAT), case
        if want:
            c.reset()
            assert _enum(c) == want, case
    assert differ >= 40


def _wider(e):
    """Operators over e, all wider than 2 bits, e.g. (e + 1) % e: 4 % 3 is 1
    over 3 bits, and 0 % 3 at 2 bits."""
    def k(x):
        return Node("const", x, 3, e.sg)

    def ite(c, x, y):
        return Node("ite", Node("cmp", c, e, k(2)), x, y)
    inc, dec = Node("bin", P.BIN_ADD, e, k(1)), Node("bin", P.BIN_SUB, e, k(3))
    return {"urem": Node("urem", inc, e), "smod": Node("smod", inc, e),
            "ite": ite(P.BIN_LT, inc, e), "ite_nested": ite(P.BIN_LT, ite(P.BIN_EQ, dec, e), inc),
            "add": inc, "mul": Node("bin", P.BIN_MUL, e, inc), "inv": Node("inv", e),
            "cat": Node("cat", Node("low", e), e), "cat_low": Node("cat", e, Node("low", inc)),
            "urem_ite": Node("urem", ite(P.BIN_GT, dec, inc), k(3))}


@pytest.mark.parametrize("flip", [False, True])
@pytest.mark.parametrize("use", ["hard", "not", "cond", "guard", "soft"])
@pytest.mark.parametrize("op", list(_wider(Node("var", 1))))
def test_narrow_definition(op, use, flip):
    """v == e is compared at e's width where v is narrower, for a 2-bit v, and
    beside it a 3-bit one of either sign; e over an unsigned or a signed var."""
    for x, y in ((0, 1), (0, 2), (1, 2), (2, 1)):
        e, v = _wider(Node("var", y))[op], Node("var", x)
        h = Node("cmp", P.BIN_EQ, *((e, v) if flip else (v, e)))
        holds = {(m[x], m[y]) for m in ALL if h.true(m)}
        every = {(m[x], m[y]) for m in ALL}
        c0 = Node("cmp", P.BIN_GTE, Node("var", y), Node("const", 2, 3, VARS[y][1]))
        root = {"not": Node("not", h), "cond": Node("or", Node("not", c0), h)}.get(use, h)
        want = {(m[x], m[y]) for m in ALL if root.true(m)}
        for engine in ("cdcl", "bitblast"):
            b = SolveProblemBuilder()
            _declare(b, guard=True)
            r = root.build(b, {})
            if use == "soft":
                b.add_soft_constraint(r, 1)
            elif use == "guard":           # G -> h
                b.add_constraint(b.expr_binary(
                    P.BIN_OR, b.expr_unary(P.UN_NOT, b.expr_var(G)), r))
            else:
                b.add_constraint(r)
            c = _ctx(b, engine, holds)
            assert c, (x, y, engine)
            if engine == "cdcl" and use != "soft":
                got = _enum(c, (x, y, G))
                assert got == {(*p, g) for p in every for g in (0, 1)
                               if p in want or use == "guard" and not g}, (x, y)
            for seed in range(1, 9):
                c.reset()
                assert c.solve(seed=seed) == SOLVE_OK
                p = c.get_value(x), c.get_value(y)
                assert p in want or use == "guard" and not c.get_value(G), (x, y, engine)
        if use != "hard":
            continue
        for p in every:                    # bit-blast: each pair by itself
            b = SolveProblemBuilder()
            for i, (w, sg) in VARS.items():
                d = _dom(i)
                lo, hi = (p[i == y],) * 2 if i in (x, y) else (d[0], d[-1])
                b.add_var(i, w, sg, lo, hi)
            b.add_constraint(root.build(b, {}))
            c = _ctx(b, "bitblast", p in want)
            ok = c.solve(seed=1) if c else SOLVE_UNSAT
            assert ok == (SOLVE_OK if p in want else SOLVE_UNSAT), (x, y, p)


@pytest.mark.parametrize("path", ["build", "add", "template"])
@pytest.mark.parametrize("w,sg", [(3, False), (32, False), (40, False), (40, True), (64, False), (64, True)])
def test_large_constant_branch(w, sg, path):
    """v == (c ? K : y) with K outside int32, over a 40-bit y: K keeps its
    value (a 40-bit K = 2^35 + 3 was 3). In the problem, added later, and in
    a template."""
    top = 1 << w
    ys = (5, 6, 7)

    def declare(b):
        b.add_var(0, 1, False, 0, 1)
        b.add_var(1, 40, False, ys[0], ys[-1])
        hi = top // 2 - 1 if sg else top - 1
        b.add_var(2, w, sg, -top // 2 if sg else 0, hi if hi < 1 << 63 else -1)

    for k in (2**31, 2**32, 2**35 + 3, 2**39, 2**40 - 5):
        for sized, swap, flip in itertools.product((0, 40), (False, True), (False, True)):
            def constrain(b):
                c, y = b.expr_const(k, False, sized), b.expr_var(1)
                e = b.expr_ite(b.expr_var(0), *((y, c) if swap else (c, y)))
                v = b.expr_var(2)
                b.add_constraint(b.expr_binary(P.BIN_EQ, *((e, v) if flip else (v, e))))

            b, a = SolveProblemBuilder(), SolveProblemBuilder()
            declare(b)
            if path == "build":
                constrain(b)
            ctx, ids = SolveCtx(b.finalize()[0], engine="cdcl", oracle=False), [0, 1, 2]
            if path == "add":
                constrain(a)
                assert ctx.add_constraint(a.finalize()[0]) == 0
            elif path == "template":
                declare(a)
                constrain(a)
                present, base = ctx.instantiate(ctx.add_template(a.finalize()[0]))
                r = SolveProblemBuilder()
                r.add_constraint(r.expr_binary(P.BIN_EQ, r.expr_var(present), r.expr_const(1)))
                assert ctx.add_constraint(r.finalize()[0]) == 0
                ids = [base, base + 1, base + 2]
            # A sized K is compared as unsigned (y is), so a signed 40-bit v can
            # hold its bits; an unsized one is a plain integer, out of v's range.
            over = sg and k >= top // 2
            kv = k - top if over and sized else top if over else k
            want = {(c, y, x) for c in (0, 1) for y in ys
                    for x in [kv if c != swap else y] if x < top}
            assert set(ctx.enumerate(ids)) == want, (k, sized, swap, flip)


@pytest.mark.parametrize("engine", ["cdcl", "auto"])
@pytest.mark.parametrize("hi", ["var", "add", "const", "ext", "signed"])
@pytest.mark.parametrize("hw,lw,w", [(64, 8, 40), (64, 30, 32), (40, 30, 40), (50, 33, 64), (64, 8, 64)])
def test_wide_concat_definition(hw, lw, w, hi, engine):
    """x == {hi, lo} over 65 to 94 bits, with x narrower: the bits of hi that x
    has no room for are zero (an expression as hi lost them, so 2^63 + 0 as hi
    gave x = lo). Bounds on hi and lo cover both sides of x's range. A signed
    part enters as its bits."""
    sg = hi == "signed"

    def num(z, w):
        return z - (1 << w) if sg and z >> (w - 1) else z
    room = w - lw
    for first in (0, (1 << room) - 2, (1 << hw - 1) - (4 if sg else 1), (1 << hw) - 4):
        # hi's value runs over his; the variable y holds what makes it so
        his = range(first, first + 4)
        los = [z + (1 << lw - 1 if sg and first else 0) for z in range(3)]
        if hi == "ext":
            his = (0, 1)
        elif hi == "const":
            his = (first,)
        sub = 5 if hi == "add" else 0       # hi = y + 5 over hw bits
        ys = [(h - sub) % (1 << hw) for h in his]
        if ys != list(range(ys[0], ys[0] + len(ys))):
            continue                        # y's range would wrap
        for flip in (False, True):
            b = SolveProblemBuilder()
            b.add_var(0, 1 if hi == "ext" else hw, sg, *(
                num(z, hw) if sg else z - (1 << 64) if z >> 63 else z
                for z in (ys[0], ys[-1])))
            b.add_var(1, lw, sg, num(los[0], lw), num(los[-1], lw))
            b.add_var(2, w, False, 0, (1 << w) - 1 if w < 64 else -1)
            y = b.expr_var(0)
            h = {"var": lambda: y, "signed": lambda: y,
                 "add": lambda: b.expr_binary(P.BIN_ADD, y, b.expr_const(5, False, hw)),
                 "const": lambda: b.expr_const_wide(first, hw, False),
                 "ext": lambda: b.expr_extend(y, 1, hw, False)}[hi]()
            e, x = b.expr_concat(h, b.expr_var(1), lw), b.expr_var(2)
            b.add_constraint(b.expr_binary(P.BIN_EQ, *((e, x) if flip else (x, e))))
            want = {(hv << lw | lv, hv, lv) for hv in his for lv in los if hv >> room == 0}
            case = (first, flip)
            try:
                c = SolveCtx(b.finalize()[0], engine=engine, oracle=False)
            except CompileUnsatError:
                assert not want, case
                continue
            got = set()
            for seed in range(1, 13):
                c.reset()
                r = c.solve(seed=seed)
                assert r == (SOLVE_OK if want else SOLVE_UNSAT), case
                if want:
                    yv = c.get_value(0) % (1 << hw)
                    got.add((c.get_value(2) % (1 << w), (yv + sub) % (1 << hw),
                             c.get_value(1) % (1 << lw)))
            assert got <= want, case


DEEP = '''
import sys
from dv_solve import problem as P
from dv_solve.builder import SolveProblemBuilder
from dv_solve.ctx import SOLVE_OK, SolveCtx
shape, engine, depth = sys.argv[1], sys.argv[2], int(sys.argv[3])
b = SolveProblemBuilder()
sg = shape == "smod"
for i in range(3):
    b.add_var(i, 8, sg, -128 if sg else 0, 127 if sg else 255)
B, v, one = b.expr_binary, b.expr_var, b.expr_const(1, sg, 8)
def nest(leaf, op):
    e = v(leaf)
    for _ in range(depth):
        e = B(op, e, e if op == P.BIN_ADD else B(P.BIN_ADD, e, one))
    return e
if shape in ("urem", "smod"):
    op = P.BIN_UREM if shape == "urem" else P.BIN_SMOD
    b.add_constraint(B(P.BIN_EQ, v(1), nest(0, op)))
elif shape == "two":                # equal nests, built apart
    b.add_constraint(B(P.BIN_EQ, v(1), nest(0, P.BIN_ADD)))
    b.add_constraint(B(P.BIN_EQ, v(2), nest(0, P.BIN_ADD)))
else:                               # evaluated by the samplers
    b.add_constraint(B(P.BIN_LTE, nest(0, P.BIN_UREM), nest(2, P.BIN_UREM)))
c = SolveCtx(b.finalize()[0], engine=engine, oracle=False)
assert c.solve(seed=1) == SOLVE_OK
def ref(x):
    for _ in range(depth):
        y = (x + 1) & 255
        x = {"smod": lambda: x if x == -1 else x % (x + 1 if x < 127 else -128),
             "two": lambda: 2 * x & 255}.get(shape, lambda: x % y if y else x)()
    return x
x = [c.get_value(i) for i in range(3)]
if shape == "cmp": assert ref(x[0]) <= ref(x[2]), x
else: assert x[1] == ref(x[0]), x
if shape == "two": assert x[2] == x[1], x
'''


@ENGINES
@pytest.mark.parametrize("shape,depth", [("urem", 20), ("smod", 20), ("two", 30), ("cmp", 20)])
def test_deep(shape, depth, engine):
    """Depths at which one compile, or one evaluation, per use never ends. In
    a process of its own: a miss is stopped, not waited for."""
    limit = "import resource as r; r.setrlimit(r.RLIMIT_AS, (4 << 30, 4 << 30))\n" \
        if sys.platform == "linux" and "asan" not in os.environ.get("LD_PRELOAD", "") else ""
    # The child imports what this process does (src/ may be on sys.path through
    # conftest, not through PYTHONPATH).
    env = dict(os.environ, PYTHONPATH=os.pathsep.join(p for p in sys.path if p))
    subprocess.run([sys.executable, "-c", limit + DEEP, shape, engine, str(depth)],
                   check=True, timeout=20, env=env)
