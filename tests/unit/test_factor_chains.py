"""Corner cases of the general table-chain pass (dvs_compile.c `_factor_chains`,
`_fc_chains`, `_fc_post`, `_fc_tab`): chains of small table-like constraints
get a redundant reach. Every problem is solved with the pass on and off
(`DVS_FC_OFF=1`); status must agree and every model must satisfy the
constraints, checked here in Python. `DV_LOG=1` summary lines
("factors: ... chains P (S steps, ...)") tell whether a chain was posted."""
from __future__ import annotations

import random
import re

import pytest

from dv_solve.builder import SolveProblemBuilder
from dv_solve.ctx import SolveCtx
from dv_solve.handle import RANDOMIZE_OK, SolveHandle
from dv_solve.problem import (BIN_ADD, BIN_AND, BIN_EQ, BIN_GTE, BIN_LT, BIN_LTE,
                              BIN_NEQ, BIN_OR, VAR_STATE)

SEEDS = range(1, 9)


class P:
    """A problem plus Python predicates over the model (dict var -> value)."""

    def __init__(self):
        self.b = SolveProblemBuilder()
        self.n = 0
        self.preds = []

    def var(self, lo, hi, w=16):
        v = self.n
        self.n += 1
        self.b.add_var(v, w, False, lo, hi)
        return v

    def V(self, v): return self.b.expr_var(v)
    def C(self, c): return self.b.expr_const(c)
    def eq(self, x, y): return self.b.expr_binary(BIN_EQ, x, y)
    def ne(self, x, y): return self.b.expr_binary(BIN_NEQ, x, y)
    def lor(self, x, y): return self.b.expr_binary(BIN_OR, x, y)
    def imp(self, x, y): return self.lor(self.b.expr_unary(1, x), y)

    def inset(self, x, vals):
        vals = sorted(set(vals))
        return self.b.expr_in_set(x, [self.C(v) for v in vals]) if vals else self.C(0)

    def cons(self, e, pred):
        self.b.add_constraint(e)
        self.preds.append(pred)

    def step(self, x, y, nxt):
        """`x == A -> y in nxt[A]` for every A (the impl style)."""
        for A, ys in enumerate(nxt):
            self.b.add_constraint(self.imp(self.eq(self.V(x), self.C(A)), self.inset(self.V(y), ys)))
        self.preds.append(lambda m, x=x, y=y: m[y] in nxt[m[x]])

    def pin(self, x, c):
        self.cons(self.eq(self.V(x), self.C(c)), lambda m: m[x] == c)


def _graph(q, deg, seed):
    rng = random.Random(seed)
    return [sorted(rng.sample(range(q), deg)) for _ in range(q)]


def _chain(q=8, L=6, deg=3, seed=1, end=None):
    """t0 == 0, t[k] -> t[k+1] by a random graph, optional end set."""
    p = P()
    nxt = _graph(q, deg, seed)
    t = [p.var(0, q - 1) for _ in range(L + 1)]
    p.pin(t[0], 0)
    for k in range(L):
        p.step(t[k], t[k + 1], nxt)
    if end is not None:
        p.cons(p.inset(p.V(t[L]), end), lambda m: m[t[L]] in end)
    return p, t, nxt


def _reach_set(nxt, L, start=0):
    cur = {start}
    for _ in range(L):
        cur = {y for x in cur for y in nxt[x]}
    return cur


def _run(p, monkeypatch, capfd, fc, seeds=SEEDS, softs=False):
    """Solve over seeds; return (statuses, models, (chains, steps) or None)."""
    if fc:
        monkeypatch.delenv("DVS_FC_OFF", raising=False)
    else:
        monkeypatch.setenv("DVS_FC_OFF", "1")
    monkeypatch.setenv("DV_LOG", "1")
    capfd.readouterr()
    ctx = SolveCtx(p.b.finalize()[0])
    sts, models = [], []
    for s in seeds:
        st = ctx.solve(seed=s)
        sts.append(st)
        if st == 0:
            m = {v: ctx.get_value(v) for v in range(p.n)}
            assert ctx.validate_model() == 0, (fc, s, m)
            for i, pr in enumerate(p.preds):
                assert pr(m), (fc, s, i, m)
            models.append(m)
    monkeypatch.delenv("DV_LOG")
    err = capfd.readouterr().err
    g = re.search(r"factors: .* chains (\d+) \((\d+) steps", err)
    return sts, models, (int(g.group(1)), int(g.group(2))) if g else None


def _both(p, monkeypatch, capfd, **kw):
    on = _run(p, monkeypatch, capfd, True, **kw)
    off = _run(p, monkeypatch, capfd, False, **kw)
    assert [s == 0 for s in on[0]] == [s == 0 for s in off[0]]
    assert off[2] is None                       # the switch really turns it off
    return on, off


def test_plain_chain_posts_and_models_are_walks(monkeypatch, capfd):
    p, t, nxt = _chain()
    on, _ = _both(p, monkeypatch, capfd)
    assert all(s == 0 for s in on[0])
    assert on[2] and on[2][0] >= 1 and on[2][1] >= 4
    assert len({tuple(m[v] for v in t) for m in on[1]}) > 1   # not one fixed walk


def test_end_set_reachable_and_unreachable(monkeypatch, capfd):
    nxt = _graph(8, 2, 8)
    r = _reach_set(nxt, 6)
    miss = sorted(set(range(8)) - r)
    assert miss and r
    p, t, _ = _chain(deg=2, seed=8, end=sorted(r)[:1])
    on, _ = _both(p, monkeypatch, capfd)
    assert all(s == 0 for s in on[0])
    p, t, _ = _chain(deg=2, seed=8, end=miss)
    on, _ = _both(p, monkeypatch, capfd)
    assert all(s != 0 for s in on[0])


def test_cycle_is_not_posted_and_still_solves(monkeypatch, capfd):
    # t0 -> t1 -> ... -> t6 -> t0: every link var has degree 2.
    p = P()
    q, L = 6, 6
    nxt = [[(a + 1) % q, (a + 2) % q] for a in range(q)]
    t = [p.var(0, q - 1) for _ in range(L)]
    for k in range(L):
        p.step(t[k], t[(k + 1) % L], nxt)
    p.pin(p.var(0, 3), 1)            # a pin elsewhere, so the pass runs
    on, _ = _both(p, monkeypatch, capfd)
    assert all(s == 0 for s in on[0])
    assert on[2] is None or on[2][0] == 0


def test_cycle_without_closing_walk_is_unsat(monkeypatch, capfd):
    # steps of +1 mod 5 around a 3-cycle never close
    p = P()
    nxt = [[(a + 1) % 5] for a in range(5)]
    t = [p.var(0, 4) for _ in range(3)]
    for k in range(3):
        p.step(t[k], t[(k + 1) % 3], nxt)
    p.pin(p.var(0, 3), 1)
    on, _ = _both(p, monkeypatch, capfd)
    assert all(s != 0 for s in on[0])


def test_tree_branch_at_a_degree_three_var(monkeypatch, capfd):
    # main chain t0..t6, and a branch u1..u4 hanging from t3
    p, t, nxt = _chain(q=8, L=6, deg=3, seed=2)
    u = [t[3]] + [p.var(0, 7) for _ in range(4)]
    for k in range(4):
        p.step(u[k], u[k + 1], nxt)
    end = sorted(_reach_set(nxt, 7))[:2]
    p.cons(p.inset(p.V(u[4]), end), lambda m: m[u[4]] in end)
    on, _ = _both(p, monkeypatch, capfd)
    assert all(s == 0 for s in on[0])
    assert on[2] and on[2][0] >= 2           # split at the branch var


def test_empty_relation_stays_unsat(monkeypatch, capfd):
    # one middle step admits no pair over the domains: y == x + 8, both in 0..7
    p, t, nxt = _chain(q=8, L=6)
    p.cons(p.eq(p.V(t[4]), p.b.expr_binary(BIN_ADD, p.V(t[3]), p.C(8))),
           lambda m: m[t[4]] == m[t[3]] + 8)
    on, _ = _both(p, monkeypatch, capfd, seeds=range(1, 4))
    assert all(s != 0 for s in on[0])


def test_empty_step_graph_is_unsat(monkeypatch, capfd):
    # every step's successors are empty except a few: no walk of length 6
    nxt = [[1], [2], [3], [], [], [], [], []]
    p = P()
    t = [p.var(0, 7) for _ in range(7)]
    p.pin(t[0], 0)
    for k in range(6):
        p.step(t[k], t[k + 1], nxt)
    on, _ = _both(p, monkeypatch, capfd, seeds=range(1, 4))
    assert all(s != 0 for s in on[0])


def test_huge_domains_are_declined_but_solve(monkeypatch, capfd):
    # 0..60000 domains, y in {x+1, x+3}: far over the tuple cap
    p = P()
    t = [p.var(0, 60000) for _ in range(6)]
    p.pin(t[0], 5)
    for k in range(5):
        x, y = t[k], t[k + 1]
        e = p.lor(p.eq(p.V(y), p.b.expr_binary(BIN_ADD, p.V(x), p.C(1))),
                  p.eq(p.V(y), p.b.expr_binary(BIN_ADD, p.V(x), p.C(3))))
        p.cons(e, lambda m, x=x, y=y: m[y] - m[x] in (1, 3))
    on, _ = _both(p, monkeypatch, capfd, seeds=range(1, 4))
    assert all(s == 0 for s in on[0])
    assert on[2] is None or on[2][0] == 0


def test_soft_on_chain_end(monkeypatch, capfd):
    p, t, nxt = _chain(q=8, L=6, deg=3, seed=3)
    r = sorted(_reach_set(nxt, 6))
    want = r[-1]
    p.b.add_soft_constraint(p.eq(p.V(t[-1]), p.C(want)))
    bad = sorted(set(range(8)) - set(r))
    if bad:           # a soft that cannot hold must not make it UNSAT
        p.b.add_soft_constraint(p.eq(p.V(t[-1]), p.C(bad[0])), priority=1)
    on, off = _both(p, monkeypatch, capfd)
    assert all(s == 0 for s in on[0])
    for m in on[1] + off[1]:
        assert m[t[-1]] == want


def test_chain_with_a_skip_edge(monkeypatch, capfd):
    # an extra table t3 -> t5 over the chain. Its vars have degree 3, so the
    # pre-pass does not tabulate it and the chain is posted whole; the reach
    # is only redundant, so the models must still honour the skip edge.
    p, t, nxt = _chain(q=8, L=8, deg=3, seed=4)
    p.step(t[3], t[5], _graph(8, 4, 9))
    on, _ = _both(p, monkeypatch, capfd)
    assert all(s == 0 for s in on[0])
    assert on[2] and on[2][0] >= 1


def test_skip_edge_contradicting_the_chain_is_unsat(monkeypatch, capfd):
    # t5 must lie outside every two-step successor of t3: no solution
    _, _, nxt = _chain(q=8, L=8, deg=3, seed=4)
    away = [sorted(set(range(8)) - _reach_set(nxt, 2, a)) for a in range(8)]
    p, t, _ = _chain(q=8, L=8, deg=3, seed=4)
    p.step(t[3], t[5], away)
    on, _ = _both(p, monkeypatch, capfd, seeds=range(1, 4))
    assert all(s != 0 for s in on[0])


def test_dense_side_constraint_on_a_posted_chain(monkeypatch, capfd):
    # `t3 != t5` is not a table: the chain is still posted, and both hold
    p, t, nxt = _chain(q=8, L=8, deg=3, seed=4)
    p.cons(p.ne(p.V(t[3]), p.V(t[5])), lambda m: m[t[3]] != m[t[5]])
    p.cons(p.ne(p.V(t[2]), p.V(t[6])), lambda m: m[t[2]] != m[t[6]])
    on, _ = _both(p, monkeypatch, capfd)
    assert all(s == 0 for s in on[0])
    assert on[2] and on[2][0] >= 1


def test_state_var_in_step_tables():
    # step k: s == 1 frees the step, else t[k] -> t[k+1] by the graph.
    # Solved through SolveHandle, where s is a STATE var read each call.
    import os
    nxt = [[1], [2], [3], [4], [5], [6], [7], [0]]
    L = 6

    def build():
        p = P()
        s = p.var(0, 1)
        p.b.set_var_kind(s, VAR_STATE)
        t = [p.var(0, 7) for _ in range(L + 1)]
        p.pin(t[0], 0)
        for k in range(L):
            for A, ys in enumerate(nxt):
                p.b.add_constraint(p.lor(p.eq(p.V(s), p.C(1)), p.imp(
                    p.eq(p.V(t[k]), p.C(A)), p.inset(p.V(t[k + 1]), ys))))
        p.cons(p.ne(p.V(t[L]), p.C(L)), lambda m: True)
        return p, t

    for off in (False, True):
        if off:
            os.environ["DVS_FC_OFF"] = "1"
        try:
            p, t = build()
            h = SolveHandle(p.b.finalize_bytes(), vars=[(16, False)] * p.n)
            for seed in range(1, 6):
                rc, v, _ = h.randomize(seed, state={0: 0})
                assert rc != RANDOMIZE_OK          # forced walk ends at 6
                rc, v, _ = h.randomize(seed, state={0: 1})
                assert rc == RANDOMIZE_OK and v[t[0]] == 0 and v[t[L]] != L
        finally:
            os.environ.pop("DVS_FC_OFF", None)


def _labelled(q, nl, L, seed, end):
    """t0 == 0; label c[k] legal for t[k]; t[k+1] == delta[t[k]][c[k]]."""
    rng = random.Random(seed)
    legal = [sorted(rng.sample(range(nl), rng.randint(1, nl))) for _ in range(q)]
    delta = [[rng.randrange(q) for _ in range(nl)] for _ in range(q)]
    p = P()
    t = [p.var(0, q - 1) for _ in range(L + 1)]
    c = [p.var(0, nl - 1) for _ in range(L)]
    p.pin(t[0], 0)
    land = lambda x, y: p.b.expr_binary(BIN_AND, x, y)
    for k in range(L):
        x, y, l = t[k], t[k + 1], c[k]
        for A in range(q):
            p.b.add_constraint(p.imp(p.eq(p.V(x), p.C(A)), p.inset(p.V(l), legal[A])))
            for B in legal[A]:
                p.b.add_constraint(p.imp(land(p.eq(p.V(x), p.C(A)), p.eq(p.V(l), p.C(B))),
                                         p.eq(p.V(y), p.C(delta[A][B]))))
        p.preds.append(lambda m, x=x, y=y, l=l: m[l] in legal[m[x]]
                       and m[y] == delta[m[x]][m[l]])
    p.cons(p.inset(p.V(t[L]), end), lambda m: m[t[L]] in end)
    return p


@pytest.mark.parametrize("form", ["binary", "labelled"])
def test_random_chains_agree_with_pass_off(form, monkeypatch, capfd):
    posted = unsat = 0
    for seed in range(12):
        rng = random.Random(100 + seed)
        q, L = rng.randint(3, 9), rng.randint(2, 9)
        end = sorted(rng.sample(range(q), rng.randint(1, 2)))
        if form == "binary":
            p, _, _ = _chain(q=q, L=L, deg=rng.randint(1, 3), seed=seed, end=end)
        else:
            p = _labelled(q, rng.randint(2, 4), L, seed, end)
        on, _ = _both(p, monkeypatch, capfd, seeds=range(1, 4))
        posted += bool(on[2] and on[2][0])
        unsat += on[0][0] != 0
    assert posted >= 6 and 0 < unsat < 12


@pytest.mark.parametrize("wrap", ["ite", "ite0", "not", "and"])
def test_wrapped_comparisons_are_not_factors(wrap, monkeypatch, capfd):
    """`a < b` spelled through boolean wrappers (Verilator asserts
    `ite(a < b, 1, 0) == 1`) is still a plain comparison: its propagator is
    exact, and a 256-state relation per step made each randomize of
    `a0 < a1 < ... < a9` 40 times slower."""
    p = P()
    a = [p.var(0, 255, 8) for _ in range(6)]
    b = p.b
    for x, y in zip(a, a[1:]):
        lt = b.expr_binary(BIN_LT, p.V(x), p.V(y))
        ge = b.expr_binary(BIN_GTE, p.V(x), p.V(y))
        e = {"ite": lambda: p.eq(b.expr_ite(lt, p.C(1), p.C(0)), p.C(1)),
             "ite0": lambda: p.ne(p.C(1), b.expr_ite(ge, p.C(1), p.C(0))),
             "not": lambda: b.expr_unary(1, ge),
             "and": lambda: p.eq(p.C(1), b.expr_ite(
                 b.expr_binary(BIN_AND, lt, p.ne(p.V(x), p.V(y))), p.C(1), p.C(0)))}[wrap]()
        p.cons(e, lambda m, x=x, y=y: m[x] < m[y])
    on, _ = _both(p, monkeypatch, capfd)
    assert all(s == 0 for s in on[0])
    assert on[2] is None                        # nothing tabulated


def test_wrapped_table_steps_still_chain(monkeypatch, capfd):
    """The same wrapper around a real step table hides nothing."""
    q, nxt = 8, _graph(8, 3, 1)
    p = P()
    t = [p.var(0, q - 1) for _ in range(7)]
    p.pin(t[0], 0)
    for x, y in zip(t, t[1:]):
        for s in range(q):
            e = p.imp(p.eq(p.V(x), p.C(s)), p.inset(p.V(y), nxt[s]))
            p.cons(p.eq(p.b.expr_ite(e, p.C(1), p.C(0)), p.C(1)),
                   lambda m, x=x, y=y, s=s: m[x] != s or m[y] in nxt[s])
    on, _ = _both(p, monkeypatch, capfd)
    assert all(s == 0 for s in on[0])
    assert on[2] and on[2][0] >= 1 and on[2][1] >= 4


def test_unlike_conditions_over_helper_bits_tabulate_nothing(monkeypatch, capfd):
    """`col == 0 -> v < 50; col == 2 -> v > 200` as Verilator writes it: one
    helper bit per comparison. The factors form a cycle of small tables, but
    no two of them follow each other as steps of one relation, so no chain
    can post and tabulating them only doubled a small randomize."""
    p = P()
    col, v = p.var(0, 5, 3), p.var(0, 255, 8)
    b = p.b
    bits = [p.var(0, 1, 1) for _ in range(4)]
    conds = [p.eq(p.V(col), p.C(0)), b.expr_binary(BIN_LT, p.V(v), p.C(50)),
             p.eq(p.V(col), p.C(2)), b.expr_binary(BIN_LT, p.C(200), p.V(v))]
    for x, e in zip(bits, conds):
        b.add_constraint(p.eq(p.V(x), b.expr_ite(e, p.C(1), p.C(0))))
    for i in (0, 2):
        b.add_constraint(p.imp(p.eq(p.V(bits[i]), p.C(1)), p.eq(p.V(bits[i + 1]), p.C(1))))
    p.preds.append(lambda m: (m[col] != 0 or m[v] < 50) and (m[col] != 2 or m[v] > 200))
    on, _ = _both(p, monkeypatch, capfd)
    assert all(s == 0 for s in on[0])
    assert on[2] is None                        # nothing tabulated


@pytest.mark.parametrize("hi,posted", [(15, True), (255, False), (1023, False)])
def test_small_formula_over_wide_vars_is_not_tabulated(hi, posted, monkeypatch, capfd):
    """`x <= c || y < d` is a handful of nodes: over 8-bit vars its table is
    50000 pairs and made a solve 7 times slower (10-bit: up to 50 times), for
    comparisons that propagate well as written. Small domains still chain."""
    p = P()
    a = [p.var(0, hi, 10) for _ in range(7)]
    c, d = hi // 3, hi // 4
    for x, y in zip(a, a[1:]):
        p.cons(p.b.expr_binary(BIN_OR, p.b.expr_binary(BIN_LTE, p.V(x), p.C(c)),
                               p.b.expr_binary(BIN_LT, p.V(y), p.C(d))),
               lambda m, x=x, y=y: m[x] <= c or m[y] < d)
    on, _ = _both(p, monkeypatch, capfd)
    assert all(s == 0 for s in on[0])
    assert (on[2][0] >= 1) == posted


@pytest.mark.parametrize("deg,posted", [(3, True), (60, True), (170, False)])
def test_loose_wide_relation_is_declined_from_a_sample(deg, posted, monkeypatch, capfd):
    """A step that allows over half of a large box (260 x 260) prunes little,
    and its table costs more than the solve: a sample of the box declines it.
    Sparser steps over the same box still chain."""
    p, _, _ = _chain(q=260, L=4, deg=deg)
    on, _ = _both(p, monkeypatch, capfd, seeds=range(1, 4))
    assert all(s == 0 for s in on[0])
    assert (on[2][0] >= 1) == posted


@pytest.mark.parametrize("seed", range(4))
@pytest.mark.parametrize("lo,w,signed", [(0, 16, False), (0, 5, False), (0, 16, True),
                                         (-8, 16, True)])
def test_step_tables_match_brute_force(lo, w, signed, seed, monkeypatch, capfd):
    """The tabulation tries only the values the guards and sets name
    (`_fc_vals`); DVS_FC_CHECK compares each table with the whole product.
    A chain over negative values is never posted, so it gets no table."""
    rng = random.Random(seed)
    q, L = 24, 6
    p = P()
    xs = [p.n + k for k in range(L + 1)]
    for v in xs:
        p.b.add_var(v, w, signed, lo, lo + q - 1)
    p.n += L + 1
    vals = range(lo, lo + q)
    shape = [rng.randrange(5) for _ in vals]
    sets = [rng.sample(vals, rng.randrange(1, 4)) for _ in vals]
    p.b.add_constraint(p.eq(p.V(xs[0]), p.C(rng.choice(vals))))
    for x, y in zip(xs, xs[1:]):
        for a, form, s in zip(vals, shape, sets):
            X, Y = p.V(x), p.V(y)
            if form == 0:
                e = p.imp(p.eq(X, p.C(a)), p.inset(Y, s))
            elif form == 1:       # disjunction of comparisons, constant first
                e = p.C(0)
                for c in s:
                    e = p.lor(p.eq(p.C(c), Y), e)
                e = p.lor(p.ne(X, p.C(a)), e)
            elif form == 2:       # negated conjunction
                e = p.b.expr_unary(1, p.b.expr_binary(
                    BIN_AND, p.eq(X, p.C(a)), p.b.expr_unary(1, p.inset(Y, s))))
            elif form == 3:       # boolean wrapper
                e = p.eq(p.b.expr_ite(p.eq(X, p.C(a)), p.C(0), p.C(1)), p.C(0))
                e = p.lor(p.b.expr_unary(1, e), p.inset(Y, s))
            else:                 # a range: no value list
                e = p.imp(p.eq(X, p.C(a)), p.b.expr_binary(BIN_GTE, Y, p.C(s[0])))
            p.b.add_constraint(e)
    monkeypatch.setenv("DVS_FC_CHECK", "1")
    monkeypatch.setenv("DV_LOG", "1")
    capfd.readouterr()
    SolveCtx(p.b.finalize()[0]).solve(seed=1)
    err = capfd.readouterr().err
    assert ("factor-check: ok" in err) == (lo >= 0), err
    assert "MISMATCH" not in err, err


def _small_steps(doms, step, monkeypatch, capfd, widths=None):
    """x_k over range(doms[k]), `x_k == a -> x_k+1 in step(k, a)`: the log of a
    compile that brute-forces its tables, after checking a few models."""
    p = P()
    xs = list(range(len(doms)))
    for v, d in enumerate(doms):
        p.b.add_var(v, widths[v] if widths else 48, False, 0, d - 1)
    p.n = len(doms)
    for k in xs[1:]:
        for a in range(max(doms)):
            p.b.add_constraint(p.imp(p.eq(p.V(k - 1), p.C(a)), p.inset(p.V(k), step(k, a))))
    monkeypatch.setenv("DVS_FC_CHECK", "1")
    monkeypatch.setenv("DV_LOG", "1")
    capfd.readouterr()
    with SolveCtx(p.b.finalize()[0]) as ctx:
        for seed in range(1, 5):
            assert ctx.solve(seed=seed) == 0
            m = [ctx.get_value(v) for v in xs]
            assert all(m[k] in step(k, m[k - 1]) for k in xs[1:])
            ctx.reset()
    err = capfd.readouterr().err
    assert "MISMATCH" not in err, err
    return err


def test_steps_with_overlapping_domains_are_one_chain(monkeypatch, capfd):
    """Neighbouring steps of 3 x 2 and 2 x 3 values do not hold each other;
    the 3 x 3 step before them holds both, so all four are one run."""
    err = _small_steps([2, 3, 3, 2, 3], lambda k, a: [a, (a + 1) % 3], monkeypatch, capfd)
    assert "factor chain: 4 steps" in err, err
    assert "factor-check: ok" in err, err


def test_unlike_steps_are_not_tabulated(monkeypatch, capfd):
    """Steps that all differ cannot form a chain: no table is built."""
    err = _small_steps([6] * 5, lambda k, a: [a, (a + k) % 6], monkeypatch, capfd)
    assert "[dvs] factor" not in err, err
