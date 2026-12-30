"""Lookups into a pinned table (array select, or an ITE chain over `h == i`)
compile as a constant-table reach (dvs_compile.c `_select_table`,
`_ite_table`): any size, same answers as the plain encodings."""
from __future__ import annotations

import pytest

from dv_solve.builder import SolveProblemBuilder
from dv_solve.ctx import SolveCtx
from dv_solve.problem import BIN_EQ, BIN_GT, BIN_GTE, BIN_LT, BIN_LTE, BIN_NEQ

N = 100                                   # > 64: past the old select cap
TABLE = [(7 * i + 3) % 41 for i in range(N)]


def _build(form, extra=None, n=N, table=TABLE):
    """Vars 0..n-1 the table (pinned), n the index h, n+1 the result r."""
    b = SolveProblemBuilder()
    V, C = b.expr_var, b.expr_const
    for i in range(n):
        b.add_var(i, 8, False, 0, 255)
    b.add_var(n, 8, False, 0, n - 1)
    b.add_var(n + 1, 8, False, 0, 255)
    for i, t in enumerate(table):
        b.add_constraint(b.expr_binary(BIN_EQ, V(i), C(t)))
    if form == "select":
        b.add_constraint(b.expr_array_select(0, n, V(n + 1), V(n)))
    else:
        e = V(n - 1)
        for i in range(n - 2, -1, -1):
            e = b.expr_ite(b.expr_binary(BIN_EQ, V(n), C(i)), V(i), e)
        b.add_constraint(b.expr_binary(BIN_EQ, V(n + 1), e))
    if extra:
        extra(b, V, C)
    return b.finalize()


@pytest.mark.parametrize("form", ["select", "ite"])
def test_lookup_models_are_table_rows(form):
    buf, _ = _build(form)
    ctx = SolveCtx(buf)
    seen = set()
    for seed in range(40):
        assert ctx.solve(seed=seed) == 0
        h, r = ctx.get_value(N), ctx.get_value(N + 1)
        assert 0 <= h < N and r == TABLE[h]
        seen.add(h)
    assert len(seen) > 10      # the index is free, not stuck on one row


@pytest.mark.parametrize("form", ["select", "ite"])
def test_lookup_result_fixes_index(form):
    # TABLE value 3 sits only at rows i with 7i == 0 mod 41: i in {0, 41, 82}.
    rows = {i for i, t in enumerate(TABLE) if t == 3}
    buf, _ = _build(form, lambda b, V, C: b.add_constraint(
        b.expr_binary(BIN_EQ, V(N + 1), C(3))))
    ctx = SolveCtx(buf)
    got = set()
    for seed in range(30):
        assert ctx.solve(seed=seed) == 0
        got.add(ctx.get_value(N))
    assert got <= rows and got


@pytest.mark.parametrize("form", ["select", "ite"])
def test_lookup_value_missing_from_table_is_unsat(form):
    assert 41 not in TABLE
    buf, _ = _build(form, lambda b, V, C: b.add_constraint(
        b.expr_binary(BIN_EQ, V(N + 1), C(41))))
    assert SolveCtx(buf).solve(seed=1) != 0


@pytest.mark.parametrize("form", ["select", "ite"])
def test_lookup_excluded_rows(form):
    # r != every value but TABLE[57]'s: only rows holding that value remain.
    want = TABLE[57]

    def extra(b, V, C):
        for v in set(TABLE) - {want}:
            b.add_constraint(b.expr_binary(BIN_NEQ, V(N + 1), C(v)))
    buf, _ = _build(form, extra)
    ctx = SolveCtx(buf)
    for seed in range(10):
        assert ctx.solve(seed=seed) == 0
        assert TABLE[ctx.get_value(N)] == want and ctx.get_value(N + 1) == want


def test_ite_default_arm_covers_other_index_values():
    # ite over keys 0..9 only; h ranges 0..19, so h >= 10 reads the default.
    n = 10
    b = SolveProblemBuilder()
    V, C = b.expr_var, b.expr_const
    for i in range(n):
        b.add_var(i, 8, False, 0, 255)
        b.add_constraint(b.expr_binary(BIN_EQ, V(i), C(i + 100)))
    b.add_var(n, 8, False, 0, 19)
    b.add_var(n + 1, 8, False, 0, 255)
    e = C(7)
    for i in range(n - 1, -1, -1):
        e = b.expr_ite(b.expr_binary(BIN_EQ, V(n), C(i)), V(i), e)
    b.add_constraint(b.expr_binary(BIN_EQ, V(n + 1), e))
    buf, _ = b.finalize()
    ctx = SolveCtx(buf)
    hs = set()
    for seed in range(40):
        assert ctx.solve(seed=seed) == 0
        h, r = ctx.get_value(n), ctx.get_value(n + 1)
        assert r == (h + 100 if h < n else 7)
        hs.add(h >= n)
    assert hs == {False, True}


# ---- 3b: a chain of lookups across hops gets a redundant reach ----------
# A 2x2 mesh routed as mesh_route's `--enc pin|pinite` writes it: pinned arc
# tables src/dst/prt, hop vars h_0..h_{L-1}, NONE = A pads the tail.
# `_table_chains` adds an automaton reach over the hops; it is redundant, so
# every original solution walks it: from START the arcs leaving s, from a
# node v != e the arcs leaving v (src[h1] == dst[h] when h != NONE and
# dst[h] != e), after e or NONE only NONE. The model sets must not change.
import itertools
import os
import subprocess
import sys

ARCS = [(0, 1), (1, 0), (1, 3), (3, 1), (3, 2), (2, 3), (2, 0), (0, 2), (1, 2)]
OWNER = [0, 0, 0, 0, 0, 0, 0, 0, 1]      # arc 8 belongs to another partition
CH_L, CH_S, CH_E, CH_PART = 4, 0, 3, 0


def _chain_problem(form, start=CH_S, end=CH_E, w=32, base=0):
    """`base` is added to every node id and owner (not to the hops)."""
    A, L, NONE = len(ARCS), CH_L, len(ARCS)
    b = SolveProblemBuilder()
    V = b.expr_var
    C = lambda x: b.expr_const(x, width=w)
    N = lambda x: C(base + x)
    nid = [0]

    def var(lo, hi):
        v = nid[0]; nid[0] += 1
        b.add_var(v, w, False, lo, hi)
        return v
    eq = lambda x, y: b.expr_binary(BIN_EQ, x, y)
    ne = lambda x, y: b.expr_binary(BIN_NEQ, x, y)
    lor = lambda x, y: b.expr_binary(17, x, y)          # BIN_OR
    land = lambda x, y: b.expr_binary(16, x, y)         # BIN_AND
    imp = lambda x, y: lor(b.expr_unary(1, x), y)
    H = [var(0, NONE) for _ in range(L)]
    src0 = nid[0]; [var(base, base + 99) for _ in range(A + 1)]
    dst0 = nid[0]; [var(base, base + 99) for _ in range(A + 1)]
    prt0 = nid[0]; [var(base, base + 99) for _ in range(A + 1)]
    for a, (s, d) in enumerate(ARCS):
        b.add_constraint(eq(V(src0 + a), N(s)))
        b.add_constraint(eq(V(dst0 + a), N(d)))
        b.add_constraint(eq(V(prt0 + a), N(OWNER[a])))
    for tab in (src0, dst0, prt0):
        b.add_constraint(eq(V(tab + A), N(99)))
    part, sv, ev = var(base, base + 99), var(base, base + 9), var(base, base + 9)
    for x, c in ((part, CH_PART), (sv, start), (ev, end)):
        b.add_constraint(eq(V(x), N(c)))

    def sel(tab, h):
        if form == "pinite":
            e = V(tab + A)
            for a in range(A - 1, -1, -1):
                e = b.expr_ite(eq(V(h), C(a)), V(tab + a), e)
            return e
        r = var(base, base + 99)
        b.add_constraint(b.expr_array_select(tab, A + 1, V(r), V(h)))
        return V(r)
    src = [sel(src0, h) for h in H]
    dst = [sel(dst0, h) for h in H]
    prt = [sel(prt0, h) for h in H]
    b.add_constraint(eq(src[0], V(sv)))
    b.add_constraint(eq(V(H[L - 1]), C(NONE)))
    b.add_constraint(ne(V(H[0]), C(NONE)))
    for i, h in enumerate(H):
        b.add_constraint(imp(ne(V(h), C(NONE)), eq(prt[i], V(part))))
    for i in range(L - 1):
        h, h1 = H[i], H[i + 1]
        b.add_constraint(imp(eq(V(h), C(NONE)), eq(V(h1), C(NONE))))
        b.add_constraint(imp(eq(dst[i], V(ev)), eq(V(h1), C(NONE))))
        b.add_constraint(imp(land(ne(V(h), C(NONE)), ne(dst[i], V(ev))),
                             eq(src[i + 1], dst[i])))
    return b.finalize()[0], H


def _chain_models(form, start=CH_S, end=CH_E):
    buf, H = _chain_problem(form, start, end)
    return sorted(SolveCtx(buf).enumerate(H))


def _chain_brute(start=CH_S, end=CH_E):
    A, NONE = len(ARCS), len(ARCS)
    S = [s for s, _ in ARCS] + [99]
    D = [d for _, d in ARCS] + [99]
    P = OWNER + [99]
    out = []
    for hs in itertools.product(range(A + 1), repeat=CH_L):
        ok = S[hs[0]] == start and hs[-1] == NONE and hs[0] != NONE
        ok = ok and all(h == NONE or P[h] == CH_PART for h in hs)
        for h, h1 in zip(hs, hs[1:]):
            ok = ok and (h != NONE or h1 == NONE) and (D[h] != end or h1 == NONE)
            ok = ok and (h == NONE or D[h] == end or S[h1] == D[h])
        if ok:
            out.append(hs)
    return sorted(out)


def _chain_models_sub(form, on, start=CH_S, end=CH_E):
    """Models in a fresh process: DVS_TABLE_REACH is read once per process."""
    env = dict(os.environ, DVS_TABLE_REACH="1" if on else "0", DV_LOG="1")
    env["PYTHONPATH"] = os.pathsep.join(
        [os.path.dirname(os.path.abspath(__file__)), env.get("PYTHONPATH", "")])
    code = ("import test_table_reach as t; "
            "print(t._chain_models(%r, %d, %d))" % (form, start, end))
    p = subprocess.run([sys.executable, "-c", code], env=env,
                       capture_output=True, text=True, timeout=120)
    assert p.returncode == 0, p.stderr
    posted = "table-chain reach: 1 posted" in p.stderr
    return eval(p.stdout.strip().splitlines()[-1]), posted


@pytest.mark.parametrize("form", ["pin", "pinite"])
@pytest.mark.parametrize("start,end", [(0, 3), (0, 1), (2, 2)])
def test_chain_reach_keeps_models(form, start, end):
    want = [tuple(x) for x in _chain_brute(start, end)]
    on, posted = _chain_models_sub(form, True, start, end)
    off, posted_off = _chain_models_sub(form, False, start, end)
    assert posted and not posted_off
    assert [tuple(x) for x in on] == want
    assert [tuple(x) for x in off] == want
    if start != end:
        assert want                       # a non-trivial case


@pytest.mark.parametrize("form", ["pin", "pinite"])
@pytest.mark.parametrize("w,base,posts", [
    (33, 0, True), (48, (1 << 32) - 2, True), (63, 0, True),
    (63, (1 << 62) - 2, False), (64, 0, False), (64, (1 << 62) - 2, False)])
def test_wide_chain_reach_keeps_models(form, w, base, posts, monkeypatch, capfd):
    # Node ids of 33 to 64 bits, some on both sides of a word boundary. The
    # pass need not take the widest ones; the models are the same either way.
    monkeypatch.setenv("DV_LOG", "1")
    want = _chain_brute()
    for off in (False, True):
        if off:
            monkeypatch.setenv("DVS_TC_OFF", "1")
        else:
            monkeypatch.delenv("DVS_TC_OFF", raising=False)
        capfd.readouterr()
        buf, H = _chain_problem(form, w=w, base=base)
        got = sorted(tuple(x) for x in SolveCtx(buf).enumerate(H))
        posted = "table-chain reach: 1 posted" in capfd.readouterr().err
        if off:
            assert not posted
        elif posts:
            assert posted
        assert got == want


# ---- ITE lookups whose index is limited by a constraint, not its domain ----

ARMS = [4, 0, 2, 9, 4, 7]                 # row 6 and up: the default, 99


def _bounded(w, bounds, fix=None, n_look=1, signed=False):
    """h (var 0) is `w` bits wide; `bounds` are (op, const) or (const, op) on
    it, added before the lookups. Vars 1..n_look = the lookups."""
    b = SolveProblemBuilder()
    V, C = b.expr_var, b.expr_const
    lo, hi = (-(1 << (w - 1)), (1 << (w - 1)) - 1) if signed else (0, (1 << w) - 1)
    b.add_var(0, w, signed, lo, hi)
    for j in range(n_look):
        b.add_var(1 + j, 8, False, 0, 255)
    for x, y in bounds:
        b.add_constraint(b.expr_binary(x, V(0), C(y)) if isinstance(x, _Op)
                         else b.expr_binary(y, C(x), V(0)))
    for j in range(n_look):
        e = C(99)
        for i in range(len(ARMS) - 1, -1, -1):
            e = b.expr_ite(b.expr_binary(BIN_EQ, V(0), C(i)), C(ARMS[i] + j), e)
        b.add_constraint(b.expr_binary(BIN_EQ, V(1 + j), e))
    if fix is not None:
        b.add_constraint(b.expr_binary(BIN_EQ, V(1), C(fix)))
    return b.finalize()[0]


class _Op(int):
    pass


LTE, LT, GTE, GT = map(_Op, (BIN_LTE, BIN_LT, BIN_GTE, BIN_GT))


def _want(h):
    return ARMS[h] if 0 <= h < len(ARMS) else 99


@pytest.mark.parametrize("w", [12, 16, 32, 48])
@pytest.mark.parametrize("bounds,rows", [
    ([(LTE, 6)], range(0, 7)),
    ([(LT, 6), (GT, 1)], range(2, 6)),
    ([(6, BIN_GTE), (2, BIN_LTE)], range(2, 7)),     # 6 >= h, 2 <= h
    ([(7, BIN_GT), (GTE, 3)], range(3, 7)),
])
def test_index_bounded_by_a_constraint(w, bounds, rows):
    ctx = SolveCtx(_bounded(w, bounds))
    seen = set()
    for seed in range(60):
        assert ctx.solve(seed=seed) == 0
        h = ctx.get_value(0)
        assert h in rows and ctx.get_value(1) == _want(h)
        seen.add(h)
    assert seen == set(rows)
    hs = {h for h in rows if _want(h) == 4}
    ctx = SolveCtx(_bounded(w, bounds, fix=4))
    if not hs:
        assert ctx.solve(seed=1) != 0
        return
    for seed in range(10):
        assert ctx.solve(seed=seed) == 0 and ctx.get_value(0) in hs


@pytest.mark.parametrize("w", [12, 16, 32])
@pytest.mark.parametrize("signed", [False, True])
def test_index_without_bounds(w, signed):
    for fix in (None, 9, 99):
        ctx = SolveCtx(_bounded(w, [], fix=fix, signed=signed))
        for seed in range(20):
            assert ctx.solve(seed=seed) == 0
            r = ctx.get_value(1)
            h = ctx.get_value(0)
            assert r == _want(h) and fix in (None, r)


def test_contradicting_bounds_are_unsat():
    with pytest.raises(Exception, match="(?i)unsat|empty"):
        ctx = SolveCtx(_bounded(16, [(LTE, 6), (GTE, 9)]))
        assert ctx.solve(seed=1) != 0
        raise RuntimeError("unsat at solve")
