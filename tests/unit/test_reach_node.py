"""The reach node (EXPR_REACH) in a problem: built, checked, written as
text and read back. Solving it is tests/unit/test_reach.py (context API)."""
from __future__ import annotations

import ctypes
import random
import sys

import pytest

from dv_solve.builder import SolveProblemBuilder
from dv_solve.lib import _load_lib
from dv_solve.ctx import CompileIncompleteError, SOLVE_TIMEOUT, SOLVE_UNSAT, SolveCtx
from dv_solve.problem import BIN_ADD, BIN_EQ, EXPR_NULL

_lib = _load_lib()
_lib.dvs_problem_write_text.restype = ctypes.c_int
_lib.dvs_problem_write_text.argtypes = [
    ctypes.c_void_p, ctypes.c_size_t, ctypes.c_void_p, ctypes.c_char_p,
    ctypes.c_size_t, ctypes.POINTER(ctypes.c_size_t), ctypes.c_char_p, ctypes.c_size_t]
_lib.dvs_problem_parse_text.restype = ctypes.c_void_p
_lib.dvs_problem_parse_text.argtypes = [
    ctypes.c_void_p, ctypes.c_char_p, ctypes.c_size_t,
    ctypes.POINTER(ctypes.c_size_t), ctypes.c_void_p, ctypes.c_char_p, ctypes.c_size_t]

# A 2x2 grid; a state is (x, y); labels 0..3 are E, W, N, S.
STATES = [(0, 0), (1, 0), (0, 1), (1, 1)]
EDGES = [(0, 0, 1), (1, 1, 0), (2, 0, 3), (3, 1, 2),
         (0, 2, 2), (2, 3, 0), (1, 2, 3), (3, 3, 1)]


# dv_solve.oracle.problem_smt2 writes through the C library's FILE: POSIX only
_POSIX_EXPORT = pytest.mark.skipif(sys.platform == "win32", reason="problem_smt2 is POSIX only")


def _build(L=3, edges=EDGES, label_ref=None, pins=(), soft=False):
    b = SolveProblemBuilder()
    vid = 0
    layers = []
    for _ in range(L):
        row = []
        for _ in range(2):
            b.add_var(vid, 4, False, 0, 15)
            row.append(b.expr_var(vid))
            vid += 1
        layers.append(row)
    labels = []
    for _ in range(L - 1):
        b.add_var(vid, 2, False, 0, 3)
        labels.append(b.expr_var(vid))
        vid += 1
    if label_ref is not None:
        labels[0] = label_ref(b, labels[0])
    r = b.expr_reach(layers, labels, STATES, edges)
    assert r != EXPR_NULL
    b.reach_ref = r
    if soft:
        b.add_soft_constraint(r)
    else:
        b.add_constraint(r)
    for vid, val in pins:   # layer k field f is variable 2k+f
        b.add_constraint(b.expr_binary(BIN_EQ, b.expr_var(vid), b.expr_const(val)))
    return b, b.finalize()


def _validate(buf):
    why = ctypes.create_string_buffer(512)
    rc = _lib.dvs_problem_validate(ctypes.cast(buf, ctypes.c_void_p), why, len(why))
    return rc, why.value.decode()


def _text(buf, size):
    n = ctypes.c_size_t(0)
    why = ctypes.create_string_buffer(512)
    p = ctypes.cast(buf, ctypes.c_void_p)
    assert _lib.dvs_problem_write_text(p, size, None, None, 0, ctypes.byref(n),
                                       why, len(why)) == 0, why.value
    out = ctypes.create_string_buffer(n.value + 1)
    assert _lib.dvs_problem_write_text(p, size, None, out, len(out), ctypes.byref(n),
                                       why, len(why)) == 0, why.value
    return out.value.decode()


def _parse(text):
    b = SolveProblemBuilder()
    size = ctypes.c_size_t(0)
    why = ctypes.create_string_buffer(512)
    data = text.encode()
    p = _lib.dvs_problem_parse_text(b._b, data, len(data), ctypes.byref(size), None,
                                    why, len(why))
    return b, p, size.value, why.value.decode()


def test_reach_builds_and_validates():
    _, (buf, size) = _build()
    assert _validate(buf) == (0, "")


def test_reach_text_round_trip():
    _, (buf, size) = _build()
    t1 = _text(buf, size)
    assert "(reach 3 2 [" in t1
    assert "[ 0 0 1 0 0 1 1 1 ]" in t1
    assert "[ 0 0 1 1 1 0 2 0 3" in t1
    b2, p2, size2, why = _parse(t1)
    assert p2, why
    t2 = _text(ctypes.cast(p2, ctypes.POINTER(ctypes.c_uint8)), size2)
    assert t2 == t1
    rc, why = _validate(ctypes.cast(p2, ctypes.POINTER(ctypes.c_uint8)))
    assert rc == 0, why


def test_reach_text_negative_values_round_trip():
    global STATES
    saved = STATES
    STATES = [(-3, -(1 << 40)), (5, 1 << 40), (0, 0), (1, 1)]
    try:
        _, (buf, size) = _build()
        t1 = _text(buf, size)
        assert "-1099511627776" in t1
        b2, p2, size2, why = _parse(t1)
        assert p2, why
        assert _text(ctypes.cast(p2, ctypes.POINTER(ctypes.c_uint8)), size2) == t1
    finally:
        STATES = saved


@pytest.mark.parametrize("bad", ["(reach 1 2 [ v0 v1 ] [ 0 0 ] [ 0 0 0 ])",
                                 "(reach 2 2 [ ] [ 0 0 ] [ 0 0 0 ])",
                                 "(reach 2 1 [ v0 v1 v6 ] [ 0 1 2 ] [ ])",
                                 "(reach 2 2 [ v0 v1 v2 v3 v6 ] [ 0 1 2 ] [ 0 0 0 ])",
                                 "(reach 2 1 [ v0 v1 v6 ] [ 0 1 ] [ 0 0 ])"],
                         ids=["one-layer", "no-refs", "no-edges", "partial-state",
                              "partial-edge"])
def test_reach_text_refuses_bad_forms(bad):
    _, (buf, size) = _build()
    t = _text(buf, size)
    start = t.index("(hard ") + len("(hard ")
    end = t.index(")))", start) + 1
    _, p, _, why = _parse(t[:start] + bad + t[end:])
    assert not p and why


def test_reach_edge_to_missing_state_is_refused():
    _, (buf, size) = _build(edges=EDGES + [(0, 0, 7)])
    rc, why = _validate(buf)
    assert rc != 0 and "malformed" in why


def test_reach_non_variable_ref_is_refused():
    _, (buf, size) = _build(
        label_ref=lambda b, r: b.expr_binary(BIN_ADD, r, b.expr_const(0)))
    rc, why = _validate(buf)
    assert rc != 0 and "non-variable" in why


def test_reach_builder_refuses_one_layer():
    b = SolveProblemBuilder()
    b.add_var(0, 4, False, 0, 15)
    assert b.expr_reach([[b.expr_var(0)]], [], [(0,)], [(0, 0, 0)]) == EXPR_NULL


# ---- solving the node (compiled natively to the reach propagator) ----

def _walk(ctx, L):
    """The solution's states and labels; asserts each step is an edge."""
    xs = [(ctx.get_value(2 * k), ctx.get_value(2 * k + 1)) for k in range(L)]
    labs = [ctx.get_value(2 * L + k) for k in range(L - 1)]
    for k in range(L - 1):
        fr, to = STATES.index(xs[k]), STATES.index(xs[k + 1])
        assert (fr, labs[k], to) in EDGES, (xs, labs)
    return xs, labs


def test_reach_node_solves_to_walks():
    _, (buf, _) = _build(L=4)
    ctx = SolveCtx(buf)
    seen = set()
    for seed in range(12):
        assert ctx.solve(seed=seed) == 0
        xs, labs = _walk(ctx, 4)
        seen.add((tuple(xs), tuple(labs)))
    assert len(seen) > 1


@pytest.mark.parametrize("lcg", [False, True])
def test_reach_node_pinned_ends(lcg):
    # (0,0) to (1,1) takes two steps: two walks, E then N or N then E.
    _, (buf, _) = _build(L=3, pins=[(0, 0), (1, 0), (4, 1), (5, 1)])
    ctx = SolveCtx(buf)
    seen = set()
    for seed in range(16):
        assert ctx.solve(seed=seed, use_lcg=lcg) == 0
        seen.add(tuple(_walk(ctx, 3)[1]))
    assert seen == {(0, 2), (2, 0)}


def test_reach_node_unreachable_is_unsat():
    # (0,0) to (1,1) is not one step.
    _, (buf, _) = _build(L=2, pins=[(0, 0), (1, 0), (2, 1), (3, 1)])
    ctx = SolveCtx(buf)
    assert ctx.solve(seed=1) != 0


def test_reach_node_bitblast_engine():
    # The BV-SAT engine solves the node as its expansion (bb_reach).
    _, (buf, _) = _build(L=3, pins=[(0, 0), (1, 0), (4, 1), (5, 1)])
    ctx = SolveCtx(buf, engine="bitblast")
    seen = set()
    for seed in range(8):
        assert ctx.solve(seed=seed) == 0
        seen.add(tuple(_walk(ctx, 3)[1]))
    assert seen <= {(0, 2), (2, 0)} and seen
    _, (buf, _) = _build(L=2, pins=[(0, 0), (1, 0), (2, 1), (3, 1)])
    assert SolveCtx(buf, engine="bitblast").solve(seed=1) == 1


def test_a_large_reach_counts_as_work():
    """A firing over a large graph costs what thousands of small ones do, and
    the work limit has to see that. Counted as one unit each, this proof (some
    ten milliseconds) fitted in a limit of one, and larger solves ran several
    times past theirs. Every label is even and they sum to an odd number,
    which bounds cannot see, so the proof is a search."""
    rng = random.Random(1)
    N, L = 1000, 3
    b = SolveProblemBuilder()
    for v in range(L):
        b.add_var(v, 16, False, 0, N - 1)
    for v in range(L, 2 * L - 1):
        b.add_var(v, 16, False, 0, 1000)
    labels = [b.expr_var(v) for v in range(L, 2 * L - 1)]
    edges = [(s, 2 * rng.randint(0, 500), rng.randrange(N)) for s in range(N) for _ in range(5)]
    b.add_constraint(b.expr_reach([[b.expr_var(v)] for v in range(L)], labels,
                                  [(s,) for s in range(N)], edges))
    b.add_constraint(b.expr_binary(BIN_EQ, b.expr_binary(BIN_ADD, *labels), b.expr_const(901)))
    ctx = SolveCtx(b.finalize()[0])
    assert ctx.solve(seed=1, time_limit_ms=1) == SOLVE_TIMEOUT
    assert ctx.solve(seed=1, time_limit_ms=1000) == SOLVE_UNSAT


# ---- a soft reach (guard-gated reach propagator) ----

@pytest.mark.parametrize("lcg", [False, True])
def test_soft_reach_is_honoured_when_it_can_be(lcg):
    _, (buf, _) = _build(L=3, pins=[(0, 0), (1, 0), (4, 1), (5, 1)], soft=True)
    ctx = SolveCtx(buf)
    seen = set()
    for seed in range(16):
        assert ctx.solve(seed=seed, use_lcg=lcg) == 0
        seen.add(tuple(_walk(ctx, 3)[1]))
    assert seen == {(0, 2), (2, 0)}


@pytest.mark.parametrize("lcg", [False, True])
def test_soft_reach_is_dropped_against_hard_pins(lcg):
    # (0,0) to (1,1) is not one step: the soft walk gives way, the pins hold.
    _, (buf, _) = _build(L=2, pins=[(0, 0), (1, 0), (2, 1), (3, 1)], soft=True)
    ctx = SolveCtx(buf)
    for seed in range(4):
        assert ctx.solve(seed=seed, use_lcg=lcg) == 0
        assert [ctx.get_value(i) for i in range(4)] == [0, 0, 1, 1]


def test_soft_reach_bitblast_engine():
    # Honoured when it can be, dropped when it cannot, by the BV-SAT engine too.
    _, (buf, _) = _build(L=3, pins=[(0, 0), (1, 0), (4, 1), (5, 1)], soft=True)
    ctx = SolveCtx(buf, engine="bitblast")
    for seed in range(8):
        assert ctx.solve(seed=seed) == 0
        assert tuple(_walk(ctx, 3)[1]) in {(0, 2), (2, 0)}
    _, (buf, _) = _build(L=2, pins=[(0, 0), (1, 0), (2, 1), (3, 1)], soft=True)
    ctx = SolveCtx(buf, engine="bitblast")
    for seed in range(4):
        assert ctx.solve(seed=seed) == 0
        assert [ctx.get_value(i) for i in range(4)] == [0, 0, 1, 1]


# ---- model check and SMT-LIB export know the node ----

def _truth(ctx, buf, ref):
    _lib.dvs_expr_truth.restype = ctypes.c_int
    _lib.dvs_expr_truth.argtypes = [ctypes.c_void_p, ctypes.c_void_p, ctypes.c_uint32,
                                    ctypes.POINTER(ctypes.c_int)]
    v = ctypes.c_int(-1)
    rc = _lib.dvs_expr_truth(ctx._ctx, ctypes.cast(buf, ctypes.c_void_p), ref, ctypes.byref(v))
    return None if rc != 0 else v.value


def test_reach_model_check_evaluates_the_walk():
    b, (buf, _) = _build(L=3, pins=[(0, 0), (1, 0), (4, 1), (5, 1)])
    ctx = SolveCtx(buf)
    assert ctx.solve(seed=3) == 0
    assert _truth(ctx, buf, b.reach_ref) == 1
    assert ctx.validate_model() == 0
    # The dropped soft walk: the model is no walk, and the check says so.
    b, (buf, _) = _build(L=2, pins=[(0, 0), (1, 0), (2, 1), (3, 1)], soft=True)
    ctx = SolveCtx(buf)
    assert ctx.solve(seed=1) == 0
    assert _truth(ctx, buf, b.reach_ref) == 0


@_POSIX_EXPORT
def test_reach_smt2_export_is_the_expansion():
    import subprocess
    from dv_solve.oracle import problem_smt2
    from dv_solve._resolve import find_smt2_exe
    exe = find_smt2_exe()
    if exe is None:
        pytest.skip("no dv-solve-smt2")
    for L, pins, want in [(3, [(0, 0), (1, 0), (4, 1), (5, 1)], "sat"),
                          (2, [(0, 0), (1, 0), (2, 1), (3, 1)], "unsat")]:
        _, (buf, _) = _build(L=L, pins=pins)
        text = problem_smt2(buf)
        assert "(_ bv" in text and "false) true)" in text
        r = subprocess.run([exe], input=text, capture_output=True, text=True, timeout=60)
        assert r.stdout.split()[0] == want, (r.stdout, r.stderr)


# ---- layers of 63 bits and more ----

def _wide_reach(w, signed=False, soft=False, start=None):
    """One step 5 -> `big` (label 1) over w-bit layers; optionally x0 == start."""
    big = (1 << 61) + 5
    lo, hi = 0, (1 << min(w, 63)) - 1
    if signed and w <= 64:
        lo, hi = -(1 << (w - 1)), (1 << (w - 1)) - 1
    b = SolveProblemBuilder()
    for i in range(2):
        b.add_var(i, w, signed, lo, hi)
    b.add_var(2, 2, False, 0, 3)
    r = b.expr_reach([[b.expr_var(0)], [b.expr_var(1)]], [b.expr_var(2)],
                     [(5,), (big,)], [(0, 1, 1)])
    (b.add_soft_constraint if soft else b.add_constraint)(r)
    if start is not None:
        b.add_constraint(b.expr_binary(BIN_EQ, b.expr_var(0), b.expr_const(start)))
    return b, b.finalize()[0], [5, big, 1]


@pytest.mark.parametrize("engine", ["auto", "cdcl", "bitblast"])
@pytest.mark.parametrize("signed", [False, True])
def test_soft_reach_at_63_bits_holds(engine, signed):
    b, buf, want = _wide_reach(63, signed, soft=True)
    ctx = SolveCtx(buf, engine=engine)
    for lcg in (False, True):
        assert ctx.solve(seed=3, use_lcg=lcg) == 0
        assert [ctx.get_value(i) for i in range(3)] == want
    b, buf, want = _wide_reach(63, signed, soft=True, start=7)
    ctx = SolveCtx(buf, engine=engine)
    assert ctx.solve(seed=3) == 0
    assert ctx.get_value(0) == 7


@pytest.mark.parametrize("engine", ["auto", "cdcl", "bitblast"])
@pytest.mark.parametrize("signed", [False, True])
def test_soft_reach_at_64_bits_is_not_lost_silently(engine, signed):
    # The reach propagator stops at 63 bits. The soft either holds or the
    # problem is refused; it was once accepted and never enforced.
    b, buf, want = _wide_reach(64, signed, soft=True)
    try:
        ctx = SolveCtx(buf, engine=engine)
    except CompileIncompleteError:
        return
    assert ctx.solve(seed=3) == 0
    assert [ctx.get_value(i) for i in range(3)] == want


def _reach_text(w, signed, state):
    from dv_solve.oracle import problem_smt2
    b = SolveProblemBuilder()
    for i in range(2):
        b.add_var(i, w, signed, 0, (1 << 63) - 1)
    b.add_var(2, 2, False, 0, 3)
    b.add_constraint(b.expr_reach([[b.expr_var(0)], [b.expr_var(1)]], [b.expr_var(2)],
                                  [(state,)], [(0, 1, 0)]))
    buf, _ = b.finalize()
    return problem_smt2(buf)


@_POSIX_EXPORT
def test_reach_smt2_text_compares_wide_layers_at_full_width():
    # At 64 bits, v0 = 2^64 + 5 would pass for the state 5.
    text = _reach_text(65, False, 5)
    assert "(= v0 ((_ zero_extend 1) (_ bv5 64)))" in text
    assert "extract 63 0" not in text
    # A negative state of a signed layer is extended by its sign.
    text = _reach_text(100, True, -2)
    assert "(= v0 ((_ sign_extend 36) (_ bv%d 64)))" % (2**64 - 2) in text
    # Up to 64 bits the layer is the side that is extended.
    assert "(= v0 (_ bv5 64))" in _reach_text(64, False, 5)
    assert "(= ((_ zero_extend 16) v0) (_ bv5 64))" in _reach_text(48, False, 5)


@_POSIX_EXPORT
def test_reach_smt2_text_of_65_bits_has_the_right_answer():
    import subprocess
    from dv_solve._resolve import find_smt2_exe
    exe = find_smt2_exe()
    if exe is None:
        pytest.skip("no dv-solve-smt2")
    text = _reach_text(65, False, 5)
    assert text.count("(check-sat)") == 1
    for value, want in ((5, "sat"), (2**64 + 5, "unsat")):
        t = text.replace("(check-sat)", "(assert (= v0 (_ bv%d 65)))\n(check-sat)" % value)
        r = subprocess.run([exe], input=t, capture_output=True, text=True, timeout=60)
        assert r.stdout.split()[0] == want, (r.stdout, r.stderr)
