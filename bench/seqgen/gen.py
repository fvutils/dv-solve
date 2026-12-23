#!/usr/bin/env python3
"""Sequence-over-a-table problems other than mesh routing, on dv-solve.

Each problem is a walk x[0..L] through a fixed, seeded transition structure
with dead ends, so a solver that looks one step ahead thrashes and one that
sees the whole walk (reach) does not. Each is written in the styles a front
end would naturally emit; no style writes a reach constraint itself.

Problems (--prob)
  hdr     Header stack: t[k] in 0..Q-1, END = Q-1 absorbs. t[0] = 0, t[k+1]
          must be in Next(t[k]); the last layer before END must be type T;
          at least D real layers.
            impl  `t[k]==A -> t[k+1] in Next(A)` for every A
            case  one ITE chain per step: ite(t[k]==0, t[k+1] in Next(0),
                  ite(t[k]==1, ...)) (a case statement lowered)
  fsm     Protocol FSM: state s[k], command c[k]; s[k+1] == delta(s[k], c[k])
          on legal (state, command) pairs only; s[L] == G.
            impl  `s[k]==A -> c[k] in Legal(A)` and
                  `(s[k]==A && c[k]==C) -> s[k+1]==delta(A,C)`
            ite   s[k+1] == ite(s[k]==A, ite(c[k]==C, d, ...), ...) with
                  illegal pairs mapped to a BAD value s[k+1] can't take
  desc    Descriptor chain: p[k] in 0..N-1 slots, each slot has a pinned
          kind; kind(p[k+1]) in Follow(kind(p[k])); p[0] given; kind(p[L])
          == TERM; all p distinct.
            sel   kind[] is N rand vars pinned by `kind[i] == c`; lookups
                  are array selects (what pssc emits)
            ite   lookups are ITE chains over the pinned kind[] vars
            impl  `kind` folded by hand: `p[k] in Slots(A) -> p[k+1] in
                  Slots(Follow(A))`
  roster  Shift roster: d[k] in {OFF, DAY, EVE, NIGHT}; NIGHT is not
          followed by DAY or EVE; at most R nights in any R+1 days (a
          window, not a step); exactly W days off; d[0] given.
            impl  pairwise rules as implications, window as a sum

Usage: gen.py --prob P --style S [--q N] [--len L] [--inst-seed N] [--seed N]
              [--lcg] [--fair] [--time-ms N] [--dump FILE.dvs]
Prints one JSON line: status, times, check.
"""
import argparse, json, random, sys, time

from dv_solve.builder import SolveProblemBuilder
from dv_solve.ctx import SolveCtx, SOLVE_OK, SOLVE_UNSAT, SOLVE_TIMEOUT
from dv_solve.problem import BIN_EQ, BIN_NEQ, BIN_OR, BIN_AND, BIN_ADD

STATUS = {SOLVE_OK: "OK", SOLVE_UNSAT: "UNSAT", SOLVE_TIMEOUT: "GAVE_UP"}


class B:
    """Thin expression helpers over SolveProblemBuilder."""

    def __init__(self):
        self.b = SolveProblemBuilder()
        self.n = 0
        self.ncons = 0

    def var(self, lo, hi, w=16):
        v = self.n
        self.n += 1
        self.b.add_var(v, width=w, is_signed=False, lo=lo, hi=hi)
        return v

    def C(self, v): return self.b.expr_const(v)
    def V(self, v): return self.b.expr_var(v)
    def eq(self, x, y): return self.b.expr_binary(BIN_EQ, x, y)
    def ne(self, x, y): return self.b.expr_binary(BIN_NEQ, x, y)
    def lor(self, x, y): return self.b.expr_binary(BIN_OR, x, y)
    def land(self, x, y): return self.b.expr_binary(BIN_AND, x, y)
    def lnot(self, x): return self.b.expr_unary(1, x)
    def imp(self, x, y): return self.lor(self.lnot(x), y)
    def ite(self, c, t, e): return self.b.expr_ite(c, t, e)

    def inset(self, x, vals):
        vals = sorted(set(vals))
        return self.b.expr_in_set(x, [self.C(v) for v in vals]) if vals else self.C(0)

    def cons(self, e):
        self.ncons += 1
        self.b.add_constraint(e)


# ---------------------------------------------------------------- tables --

def dead_end_graph(rng, Q, deg, dead_frac, sink):
    """Next(A) for A in 0..Q-1: `deg` random successors, some states dead
    (their only successor is `sink`, which the problem forbids early)."""
    nxt = {}
    for a in range(Q):
        if a == sink:
            nxt[a] = [sink]
        elif rng.random() < dead_frac:
            nxt[a] = [sink]
        else:
            nxt[a] = rng.sample([x for x in range(Q) if x != sink], deg)
    return nxt


def count_walks(nxt, Q, start, L, ok_end):
    """Number of walks x0=start..xL with ok_end(xL) (for reporting)."""
    cur = {start: 1}
    for _ in range(L):
        n2 = {}
        for a, c in cur.items():
            for b in nxt[a]:
                n2[b] = n2.get(b, 0) + c
        cur = n2
    return sum(c for a, c in cur.items() if ok_end(a))


# --------------------------------------------------------------- problems --

def build_hdr(a, rng, X):
    Q, L = a.q, a.len
    END = Q - 1
    # Plant a path 0 -> ... -> T of length D..L-1, then build a dead-end graph.
    while True:
        nxt = dead_end_graph(rng, Q, a.deg, a.dead, END)
        T = rng.randrange(1, END)
        nxt[T] = sorted(set(nxt[T]) | {END})
        D = max(2, L * 3 // 4)
        # every non-dead type may also end the stack, except it must be T
        cur = {0}
        reach_T = False
        for k in range(1, L):
            cur = {y for x in cur for y in nxt[x] if y != END}
            if k >= D and T in cur:
                reach_T = True
        if reach_T:
            break
        rng = random.Random(rng.random())
    t = [X.var(0, END) for _ in range(L + 1)]
    X.cons(X.eq(X.V(t[0]), X.C(0)))
    X.cons(X.eq(X.V(t[L]), X.C(END)))
    for k in range(D):
        X.cons(X.ne(X.V(t[k]), X.C(END)))
    for k in range(L):
        tk, t1 = X.V(t[k]), X.V(t[k + 1])
        if a.style == "impl":
            for A in range(Q):
                X.cons(X.imp(X.eq(tk, X.C(A)), X.inset(t1, nxt[A])))
        elif a.style == "case":
            e = X.inset(t1, nxt[Q - 1])
            for A in range(Q - 2, -1, -1):
                e = X.ite(X.eq(tk, X.C(A)), X.inset(t1, nxt[A]), e)
            X.cons(e)
        else:
            raise SystemExit("hdr: style impl|case")
        # the last real layer is T
        X.cons(X.imp(X.land(X.ne(tk, X.C(END)), X.eq(t1, X.C(END))),
                     X.eq(tk, X.C(T))))
    spec = dict(Q=Q, L=L, T=T, D=D, END=END, nxt=nxt)

    def check(val):
        s = [val[v] for v in t]
        if s[0] != 0 or s[L] != END:
            return "ends"
        for k in range(L):
            if s[k + 1] not in nxt[s[k]]:
                return "step %d" % k
            if s[k] != END and s[k + 1] == END and s[k] != T:
                return "last"
        if any(x == END for x in s[:D]):
            return "depth"
        return "OK"
    return t, check, spec


def build_fsm(a, rng, X):
    Q, NC, L = a.q, a.nc, a.len
    BAD = Q
    while True:
        legal = {}
        delta = {}
        for s in range(Q):
            if rng.random() < a.dead:
                cs = []                       # a dead state: no command legal
            else:
                cs = rng.sample(range(NC), max(1, int(NC * a.legal)))
            legal[s] = cs
            for c in cs:
                delta[(s, c)] = rng.randrange(Q)
        nxt = {s: sorted({delta[(s, c)] for c in legal[s]}) for s in range(Q)}
        G = rng.randrange(Q)
        if count_walks(nxt, Q, 0, L, lambda x: x == G):
            break
    s = [X.var(0, Q - 1) for _ in range(L + 1)]
    c = [X.var(0, NC - 1) for _ in range(L)]
    X.cons(X.eq(X.V(s[0]), X.C(0)))
    X.cons(X.eq(X.V(s[L]), X.C(G)))
    for k in range(L):
        sk, ck, s1 = X.V(s[k]), X.V(c[k]), X.V(s[k + 1])
        if a.style == "impl":
            for A in range(Q):
                X.cons(X.imp(X.eq(sk, X.C(A)), X.inset(ck, legal[A])))
                for Cc in legal[A]:
                    X.cons(X.imp(X.land(X.eq(sk, X.C(A)), X.eq(ck, X.C(Cc))),
                                 X.eq(s1, X.C(delta[(A, Cc)]))))
        elif a.style == "ite":
            e = X.C(BAD)
            for A in range(Q - 1, -1, -1):
                inner = X.C(BAD)
                for Cc in range(NC - 1, -1, -1):
                    d = delta.get((A, Cc), BAD)
                    inner = X.ite(X.eq(ck, X.C(Cc)), X.C(d), inner)
                e = X.ite(X.eq(sk, X.C(A)), inner, e)
            X.cons(X.eq(s1, e))
        else:
            raise SystemExit("fsm: style impl|ite")
    spec = dict(Q=Q, NC=NC, L=L, G=G)

    def check(val):
        S = [val[v] for v in s]
        Cm = [val[v] for v in c]
        if S[0] != 0 or S[L] != G:
            return "ends"
        for k in range(L):
            if Cm[k] not in legal[S[k]] or delta[(S[k], Cm[k])] != S[k + 1]:
                return "step %d" % k
        return "OK"
    return s + c, check, spec


def build_desc(a, rng, X):
    N, K, L = a.q, a.nk, a.len
    TERM = K - 1
    while True:
        kind = [rng.randrange(K - 1) for _ in range(N)]
        for i in rng.sample(range(1, N), max(1, N // (2 * K))):
            kind[i] = TERM
        kind[0] = 0
        follow = {A: rng.sample(range(K - 1), max(1, int((K - 1) * a.legal)))
                  for A in range(K - 1)}
        for A in rng.sample(range(K - 1), max(1, (K - 1) // 3)):
            follow[A] = sorted(set(follow[A]) | {TERM})
        follow[TERM] = []
        slots = {A: [i for i in range(N) if kind[i] == A] for A in range(K)}
        nxt = {i: [j for j in range(N) if j != i and kind[j] in follow[kind[i]]]
               for i in range(N)}
        # feasible at the kind level (distinctness is not checked here)
        if count_walks({A: follow[A] for A in range(K)}, K, 0, L,
                       lambda x: x == TERM):
            break
    p = [X.var(0, N - 1) for _ in range(L + 1)]
    X.cons(X.eq(X.V(p[0]), X.C(0)))
    if a.style in ("sel", "ite"):
        kb = X.n
        for i in range(N):
            X.var(0, K - 1)
        for i in range(N):
            X.cons(X.eq(X.V(kb + i), X.C(kind[i])))

        def look(h):
            if a.style == "sel":
                r = X.var(0, K - 1)
                X.cons(X.b.expr_array_select(kb, N, X.V(r), X.V(h)))
                return X.V(r)
            e = X.V(kb + N - 1)
            for i in range(N - 2, -1, -1):
                e = X.ite(X.eq(X.V(h), X.C(i)), X.V(kb + i), e)
            return e
        kv = [look(h) for h in p]
        for k in range(L):
            for A in range(K):
                X.cons(X.imp(X.eq(kv[k], X.C(A)), X.inset(kv[k + 1], follow[A])))
        X.cons(X.eq(kv[L], X.C(TERM)))
    elif a.style == "impl":
        for k in range(L):
            for A in range(K):
                if not slots[A]:
                    continue
                tgt = [j for B in follow[A] for j in slots[B]]
                X.cons(X.imp(X.inset(X.V(p[k]), slots[A]),
                             X.inset(X.V(p[k + 1]), tgt)))
        X.cons(X.inset(X.V(p[L]), slots[TERM]))
    else:
        raise SystemExit("desc: style sel|ite|impl")
    X.b.add_all_different(p)
    spec = dict(N=N, K=K, L=L)

    def check(val):
        P = [val[v] for v in p]
        if P[0] != 0 or kind[P[L]] != TERM or len(set(P)) != len(P):
            return "ends/distinct"
        for k in range(L):
            if kind[P[k + 1]] not in follow[kind[P[k]]]:
                return "step %d" % k
        return "OK"
    return p, check, spec


def build_roster(a, rng, X):
    L, R = a.len, a.runmax
    OFF, DAY, EVE, NIGHT = 0, 1, 2, 3
    W = a.off if a.off >= 0 else L // 4
    d = [X.var(0, 3, w=8) for _ in range(L)]
    X.cons(X.eq(X.V(d[0]), X.C(DAY)))
    for k in range(L - 1):
        X.cons(X.imp(X.eq(X.V(d[k]), X.C(NIGHT)), X.inset(X.V(d[k + 1]), [OFF, NIGHT])))
        X.cons(X.imp(X.eq(X.V(d[k]), X.C(EVE)), X.ne(X.V(d[k + 1]), X.C(DAY))))
    # windows: at most R nights in any R+1 consecutive days
    for k in range(L - R):
        e = X.C(0)
        for j in range(k, k + R + 1):
            e = X.b.expr_binary(BIN_ADD, e, X.ite(X.eq(X.V(d[j]), X.C(NIGHT)), X.C(1), X.C(0)))
        X.cons(X.b.expr_binary(13, e, X.C(R)))       # BIN_LTE
    e = X.C(0)
    for j in range(L):
        e = X.b.expr_binary(BIN_ADD, e, X.ite(X.eq(X.V(d[j]), X.C(OFF)), X.C(1), X.C(0)))
    X.cons(X.eq(e, X.C(W)))
    # ... and work at least 2 nights in a row whenever nights are worked
    for k in range(1, L - 1):
        X.cons(X.imp(X.land(X.ne(X.V(d[k - 1]), X.C(NIGHT)), X.eq(X.V(d[k]), X.C(NIGHT))),
                     X.eq(X.V(d[k + 1]), X.C(NIGHT))))
    spec = dict(L=L, R=R, W=W)

    def check(val):
        s = [val[v] for v in d]
        if s[0] != DAY or s.count(OFF) != W:
            return "start/off"
        for k in range(L - 1):
            if s[k] == NIGHT and s[k + 1] not in (OFF, NIGHT):
                return "night"
            if s[k] == EVE and s[k + 1] == DAY:
                return "eve"
        for k in range(L - R):
            if sum(1 for j in range(k, k + R + 1) if s[j] == NIGHT) > R:
                return "window"
        for k in range(1, L - 1):
            if s[k - 1] != NIGHT and s[k] == NIGHT and s[k + 1] != NIGHT:
                return "run"
        return "OK"
    return d, check, spec


BUILD = dict(hdr=build_hdr, fsm=build_fsm, desc=build_desc, roster=build_roster)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--prob", required=True, choices=sorted(BUILD))
    ap.add_argument("--style", required=True)
    ap.add_argument("--q", type=int, default=60, help="states / types / slots")
    ap.add_argument("--nc", type=int, default=6, help="fsm commands")
    ap.add_argument("--nk", type=int, default=10, help="desc kinds")
    ap.add_argument("--deg", type=int, default=3)
    ap.add_argument("--dead", type=float, default=0.4)
    ap.add_argument("--legal", type=float, default=0.4)
    ap.add_argument("--runmax", type=int, default=3)
    ap.add_argument("--off", type=int, default=-1)
    ap.add_argument("--len", type=int, default=12)
    ap.add_argument("--inst-seed", type=int, default=1)
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--lcg", action="store_true")
    ap.add_argument("--fair", action="store_true")
    ap.add_argument("--time-ms", type=int, default=20000)
    ap.add_argument("--nsol", type=int, default=1, help="solves (seeds seed..)")
    ap.add_argument("--dump", help="write the problem text form here")
    a = ap.parse_args()

    rng = random.Random(a.inst_seed)
    X = B()
    t0 = time.perf_counter()
    out_vars, check, spec = BUILD[a.prob](a, rng, X)
    problem, _ = X.b.finalize()
    tb = time.perf_counter()
    if a.dump:
        from dv_solve import analysis
        open(a.dump, "w").write(analysis.problem_text(problem)
                                if hasattr(analysis, "problem_text") else "")
    res = dict(prob=a.prob, style=a.style, q=a.q, len=a.len, inst_seed=a.inst_seed,
               seed=a.seed, lcg=a.lcg, fair=a.fair, ncons=X.ncons, nvars=X.n,
               build_s=round(tb - t0, 3))
    sts, times, checks = [], [], []
    with SolveCtx(problem) as ctx:
        for i in range(a.nsol):
            ts = time.perf_counter()
            st = ctx.solve(seed=a.seed + i, use_lcg=a.lcg, fair_pick=a.fair,
                           time_limit_ms=a.time_ms)
            te = time.perf_counter()
            sts.append(STATUS.get(st, str(st)))
            times.append(round(te - ts, 4))
            if st == SOLVE_OK:
                val = {v: ctx.get_value(v) for v in out_vars}
                checks.append(check(val))
            else:
                checks.append("-")
    res.update(status=sts[0] if len(set(sts)) == 1 else sts,
               solve_s=times[0] if a.nsol == 1 else times,
               check=checks[0] if len(set(checks)) == 1 else checks)
    print(json.dumps(res))


if __name__ == "__main__":
    main()
