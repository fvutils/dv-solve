"""Which constraint forms dv-solve refuses, by form x width x context.

    DVS_SOLVER_PATH=<dir with libdv_solve.so> python docs/refusal_probe.py [-v] [widths...]

Every problem is built once with SolveProblemBuilder and solved through the
public handle path (validate + dvs_randomize), and the plain ones through
SolveCtx (the CDCL engine alone) too. Each problem is satisfiable by
construction, and each answer is checked against a Python evaluation, so:

  ok       solved, answers right          REFUSED  validate() said no
  ERROR    validate() ok, solve failed    UNSAT    wrong: it has a solution
  WRONG    an answer breaks a constraint  TIMEOUT  over LIMIT seconds
  incompl  SolveCtx: constraint left out  unsupp   SolveCtx: compile refused
"""
import collections
import multiprocessing as mp
import os
import sys

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "src"))
from dv_solve import problem as P  # noqa: E402
from dv_solve.builder import SolveProblemBuilder  # noqa: E402

LIMIT = 10
A, B, C, S = 0, 1, 2, 3          # a, b, c: W bits; s: 8 bits (3 when randc)

BIN = {"+": P.BIN_ADD, "-": P.BIN_SUB, "*": P.BIN_MUL, "/": P.BIN_DIV, "%": P.BIN_MOD,
       "&": P.BIN_BAND, "|": P.BIN_BOR, "^": P.BIN_BXOR, "<<": P.BIN_LSHIFT,
       ">>": P.BIN_RSHIFT, "==": P.BIN_EQ, "!=": P.BIN_NEQ, "<": P.BIN_LT,
       "<=": P.BIN_LTE, ">": P.BIN_GT, ">=": P.BIN_GTE, "&&": P.BIN_AND, "||": P.BIN_OR,
       "s<": P.BIN_SLT, "s/": P.BIN_SDIV, "s%": P.BIN_SREM, "smod": P.BIN_SMOD,
       "u<": P.BIN_ULT, "u/": P.BIN_UDIV}
CMP = {"==", "!=", "<", "<=", ">", ">=", "&&", "||", "s<", "u<"}
UN = {"~": P.UN_INVERT, "neg": P.UN_NEG, "!": P.UN_NOT}


def V(i): return ("v", i)
def K(x, w=None): return ("k", x, w)


def width(e, W, sw):
    k = e[0]
    if k == "v": return sw if e[1] == S else W
    if k == "k": return e[2] or W
    if k in CMP or k in ("!", "in", "inr"): return 1
    if k in ("<<", ">>"): return width(e[1], W, sw)
    if k in BIN: return max(width(e[1], W, sw), width(e[2], W, sw))
    if k in ("~", "neg"): return width(e[1], W, sw)
    if k == "?": return max(width(e[2], W, sw), width(e[3], W, sw))
    if k == "ext": return e[2] - e[3] + 1
    if k == "cat": return width(e[1], W, sw) + width(e[2], W, sw)
    if k in ("zx", "sx"): return e[2]
    raise KeyError(k)


def sgn(x, w): return x - (1 << w) if x >> (w - 1) else x


def signed(e):
    """Does e read as signed (variables and constants here are unsigned)? The
    S-form arithmetic operators give a signed result, and a plain < of two
    signed operands compares signed, as in SystemVerilog."""
    k = e[0]
    if k in ("s/", "s%", "smod"): return True
    if k in ("~", "neg", "<<", ">>", "zx", "sx"): return signed(e[1])
    if k in ("+", "-", "*", "/", "%", "&", "|", "^"): return signed(e[1]) and signed(e[2])
    if k == "?": return signed(e[2]) and signed(e[3])
    return False


def ev(e, m, W, sw):
    k = e[0]
    r = lambda x: ev(x, m, W, sw)
    wd = width(e, W, sw)
    msk = (1 << wd) - 1
    if k == "v": return m[e[1]]
    if k == "k": return e[1] & msk
    if k == "&&": return int(bool(r(e[1])) and bool(r(e[2])))
    if k == "||": return int(bool(r(e[1])) or bool(r(e[2])))
    if k == "!": return int(not r(e[1]))
    if k == "~": return ~r(e[1]) & msk
    if k == "neg": return -r(e[1]) & msk
    if k == "?": return r(e[2]) if r(e[1]) else r(e[3])
    if k == "ext": return (r(e[1]) >> e[3]) & msk
    if k == "cat": return r(e[1]) << width(e[2], W, sw) | r(e[2])
    if k == "zx": return r(e[1])
    if k == "sx": return sgn(r(e[1]), width(e[1], W, sw)) & msk
    if k == "in": return int(r(e[1]) in [r(x) for x in e[2]])
    if k == "inr": return int(r(e[2]) <= r(e[1]) <= r(e[3]))
    x, y = r(e[1]), r(e[2])
    ow = max(width(e[1], W, sw), width(e[2], W, sw))
    if k in ("s<", "s/", "s%", "smod"):
        sx, sy = sgn(x, ow), sgn(y, ow)
        if k == "s<": return int(sx < sy)
        if sy == 0: return None
        q = abs(sx) // abs(sy) * (1 if (sx < 0) == (sy < 0) else -1)
        return {"s/": q, "s%": sx - q * sy, "smod": sx % sy}[k] & msk
    if k in ("/", "%", "u/") and y == 0: return None
    if k in ("<", "<=", ">", ">=") and signed(e[1]) and signed(e[2]):
        x, y = sgn(x, ow), sgn(y, ow)
    return {"+": lambda: x + y, "-": lambda: x - y, "*": lambda: x * y, "/": lambda: x // y,
            "u/": lambda: x // y, "%": lambda: x % y, "&": lambda: x & y, "|": lambda: x | y,
            "^": lambda: x ^ y, "<<": lambda: x << y if y < wd else 0,
            ">>": lambda: x >> y, "==": lambda: int(x == y), "!=": lambda: int(x != y),
            "<": lambda: int(x < y), "u<": lambda: int(x < y), "<=": lambda: int(x <= y),
            ">": lambda: int(x > y), ">=": lambda: int(x >= y)}[k]() & msk


def bld(b, e, W, sw):
    k = e[0]
    r = lambda x: bld(b, x, W, sw)
    if k == "v": return b.expr_var(e[1])
    if k == "k":
        w = e[2] or W
        x = e[1] & ((1 << w) - 1)
        return b.expr_const_wide(x, w) if w > 64 else b.expr_const(x, False, w)
    if k in BIN: return b.expr_binary(BIN[k], r(e[1]), r(e[2]))
    if k in UN: return b.expr_unary(UN[k], r(e[1]))
    if k == "?": return b.expr_ite(r(e[1]), r(e[2]), r(e[3]))
    if k == "ext": return b.expr_extract(r(e[1]), e[2], e[3])
    if k == "cat": return b.expr_concat(r(e[1]), r(e[2]), width(e[2], W, sw))
    if k in ("zx", "sx"):
        return b.expr_extend(r(e[1]), width(e[1], W, sw), e[2], k == "sx")
    if k == "in": return b.expr_in_set(r(e[1]), [r(x) for x in e[2]])
    if k == "inr": return b.expr_in_range(r(e[1]), r(e[2]), r(e[3]))
    raise KeyError(k)


def forms(W):
    a, b, c, s = V(A), V(B), V(C), V(S)
    hi = 1 << (W - 1)
    sw = lambda e, w=8: ("ext", e, w - 1, 0)
    f = collections.OrderedDict()
    f["a > K"] = (">", a, K(hi + 5))
    f["a == b"] = ("==", a, b)
    f["a < b"] = ("<", a, b)
    f["a == b + c"] = ("==", a, ("+", b, c))
    f["a == b + K"] = ("==", a, ("+", b, K(7)))
    f["a < b + c"] = ("<", a, ("+", b, c))
    f["a + b == K"] = ("==", ("+", a, b), K(hi + 3))
    f["a == b & c"] = ("==", a, ("&", b, c))
    f["a & K == K2"] = ("==", ("&", a, K(0xF0)), K(0x30))
    f["a & (a-1) == 0"] = ("==", ("&", a, ("-", a, K(1))), K(0))
    f["a ^ b == c"] = ("==", ("^", a, b), c)
    f["a == ~b"] = ("==", a, ("~", b))
    f["a == -b"] = ("==", a, ("neg", b))
    f["a * 3 == b"] = ("==", ("*", a, K(3)), b)
    f["a * b == K"] = ("==", ("*", a, b), K(15))
    f["a / 7 == b"] = ("==", ("/", a, K(7)), b)
    f["a % 8 == 0"] = ("==", ("%", a, K(8)), K(0))
    f["a % 7 == 3"] = ("==", ("%", a, K(7)), K(3))
    f["a << 3 == b"] = ("==", ("<<", a, K(3)), b)
    f["a >> 3 == b"] = ("==", (">>", a, K(3)), b)
    f["a >> s == b"] = ("==", (">>", a, s), b)
    f["b == 1 << s"] = ("==", b, ("<<", K(1), s))
    f["a[7:0] == s"] = ("==", sw(a), ("zx", s, 8))
    f["a[top] == 1"] = ("==", ("ext", a, W - 1, W - 1), K(1, 1))
    f["a[mid slice]==K"] = ("==", ("ext", a, W // 2 + 3, W // 2 - 4), K(0xA5, 8))
    f["a == zext(s)"] = ("==", a, ("zx", s, W))
    f["a == sext(s)"] = ("==", a, ("sx", s, W))
    f["a == {b[h],c[l]}"] = ("==", a, ("cat", ("ext", b, W - 1, W // 2), ("ext", c, W // 2 - 1, 0)))
    f["a inside {K..}"] = ("in", a, [K(3), K(hi + 1), K(hi + 9)])
    f["a inside {b,c}"] = ("in", a, [b, c])
    f["a inside [K:K]"] = ("inr", a, K(100), K(hi + 100))
    f["a inside [b:c]"] = ("inr", a, b, c)
    f["s>3 -> a==b"] = ("||", ("!", (">", s, K(3, 8))), ("==", a, b))
    f["s>3 -> a<K"] = ("||", ("!", (">", s, K(3, 8))), ("<", a, K(100)))
    f["a==K || b==K"] = ("||", ("==", a, K(9)), ("==", b, K(hi)))
    f["a == s>3 ? b : c"] = ("==", a, ("?", (">", s, K(3, 8)), b, c))
    f["!(a == b)"] = ("!", ("==", a, b))
    f["(a<b) == (b<c)"] = ("==", ("<", a, b), ("<", b, c))
    f["a u< b"] = ("u<", a, b)
    f["a u/ 7 == b"] = ("==", ("u/", a, K(7)), b)
    f["a s< b"] = ("s<", a, b)
    f["a s/ 7 == b"] = ("==", ("s/", a, K(7)), b)
    f["a srem 7 == b"] = ("==", ("s%", a, K(7)), b)
    f["a smod 7 == b"] = ("==", ("smod", a, K(7)), b)
    f["alldiff(a,b,c)"] = "alldiff"
    f["a in 0..1000 (decl)"] = "decl"
    return f


CTXS = ["plain", "soft", "softw", "dist", "distw", "randc", "state", "order"]


def make(form, W, ctx):
    """(builder, vars, state, check, soft check)"""
    b = SolveProblemBuilder()
    sw = 3 if ctx == "randc" else 8
    full = (1 << min(W, 63)) - 1
    checks = []
    for i in (A, B, C):
        lo, hi = (0, 1000) if form == "decl" and i == A else (0, full)
        if W == 64 and hi == full: hi = -1      # bounds are bit patterns at 64 bits
        b.add_var(i, W, False, lo, hi)
    b.add_var(S, sw, False, 0, (1 << sw) - 1)
    if form == "alldiff":
        b.add_all_different([A, B, C]); checks.append(lambda m: len({m[A], m[B], m[C]}) == 3)
    elif form == "decl":
        checks.append(lambda m: m[A] <= 1000)
    else:
        b.add_constraint(bld(b, form, W, sw)); checks.append(lambda m: ev(form, m, W, sw))
    state = {}
    if ctx == "soft":
        b.add_soft_constraint(b.expr_binary(P.BIN_LT, b.expr_var(S), b.expr_const(6, False, sw)), 1)
    elif ctx == "softw":
        e = ("==", V(C), K(5))
        b.add_soft_constraint(bld(b, e, W, sw), 1)
    elif ctx == "dist":
        b.add_dist(S, [dict(lo=1, hi=1, weight=1), dict(lo=5, hi=7, weight=3)])
    elif ctx == "distw":
        b.add_dist(C, [dict(lo=1, hi=1, weight=1), dict(lo=5, hi=7, weight=3)])
    elif ctx == "randc":
        b.set_var_kind(S, P.VAR_RANDC)
    elif ctx == "state":
        b.set_var_kind(C, P.VAR_STATE); state = {C: 3}; checks.append(lambda m: m[C] == 3)
    elif ctx == "order":
        b.set_var_order(S, 1); b.set_var_order(A, 2)
    return b, [(W, False)] * 3 + [(sw, False)], state, checks


def run_handle(form, W, ctx):
    from dv_solve.handle import SolveHandle
    b, vs, st, checks = make(form, W, ctx)
    ok, why = b.validate()
    try:
        h = SolveHandle(b.finalize_bytes(), vars=vs)
    except ValueError as e:
        return "REFUSED", why or str(e)
    if not ok: return "REFUSED", why
    for seed in range(1, 5):
        rc, m, _ = h.randomize(seed * 7919, state=st)
        if rc: return {1: "UNSAT"}.get(rc, "ERROR"), "rc=%d" % rc
        if not all(c(m) for c in checks): return "WRONG", str(m)
    return "ok", ""


def run_ctx(form, W, ctx):
    from dv_solve import ctx as X
    b, vs, st, checks = make(form, W, ctx)
    buf = b.finalize()[0]
    try:
        c = X.SolveCtx(buf, engine="cdcl")
    except X.CompileUnsupportedError as e: return "unsupp", str(e)[:200]
    except X.CompileIncompleteError as e: return "incompl", str(e)[:200]
    except X.CompileUnsatError: return "UNSAT", "at compile"
    try:
        rc = c.solve(seed=7)
        if rc != X.SOLVE_OK: return {X.SOLVE_UNSAT: "UNSAT"}.get(rc, "ERROR"), "rc=%s" % rc
        m = {i: c.get_value_wide(i, w, False) for i, (w, _) in enumerate(vs)}
        return ("ok", "") if all(k(m) for k in checks) else ("WRONG", str(m))
    finally:
        c.destroy()


def guarded(fn, *a):
    def go(q):
        try: q.send(fn(*a))
        except Exception as e: q.send(("EXC", "%s: %s" % (type(e).__name__, e)))
    r, w = mp.Pipe(False)
    p = mp.get_context("fork").Process(target=go, args=(w,))
    p.start()
    w.close()
    try: out = r.recv() if r.poll(LIMIT) else ("TIMEOUT", "")
    except EOFError: out = ("CRASH", "")
    if p.is_alive() and out[0] == "TIMEOUT": p.kill()
    p.join()
    return out


def one(job):
    c, name, W = job
    form = forms(W)[name]
    return guarded(run_ctx, form, W, "plain") if c == "cdcl" else guarded(run_handle, form, W, c)


def main():
    from concurrent.futures import ThreadPoolExecutor
    args = sys.argv[1:]
    verbose = "-v" in args
    widths = [int(x) for x in args if x.isdigit()] or [16, 64, 65, 128, 200]
    from dv_solve.lib import _load_lib
    _load_lib()
    whys = collections.Counter()
    tot = collections.Counter()
    cols = ["cdcl"] + CTXS
    jobs = [(c, name, W) for W in widths for name in forms(W) for c in cols]
    # Each case is a process of its own; at most 8 at once.
    with ThreadPoolExecutor(min(8, os.cpu_count() or 1)) as ex:
        res = dict(zip(jobs, ex.map(one, jobs)))
    for W in widths:
        print("\n## W=%d\n%-22s" % (W, "form") + "".join("%-9s" % c for c in cols))
        for name in forms(W):
            for c in cols:
                r, why = res[c, name, W]
                tot[c == "cdcl", r] += 1
                if r != "ok": whys[c, W, r, why[:150]] += 1
            print("%-22s" % name + "".join("%-9s" % res[c, name, W][0] for c in cols))
    print("\ntotals:", {("cdcl " if k[0] else "handle ") + k[1]: v for k, v in sorted(tot.items())})
    if verbose:
        for k, n in whys.most_common(): print(n, k)


if __name__ == "__main__":
    main()
