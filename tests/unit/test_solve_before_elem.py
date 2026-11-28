"""`solve before` as edges of the problem (dvs_builder_add_before): per element
in a foreach, with the stages computed when the problem is expanded for the
call's sizes (image format 7, 16-bit stages)."""
import ctypes

import pytest

from dv_solve.builder import SolveProblemBuilder, array_member
from dv_solve.handle import (RANDOMIZE_OK, RANDOMIZE_ORDER_CYCLE, RANDOMIZE_TOO_LARGE,
                             SolveHandle, _ArrayRef, _Ref)
from dv_solve.lib import _load_lib
from dv_solve.problem import (BIN_ADD, BIN_DIV, BIN_EQ, BIN_LTE, BIN_MUL, BIN_OR,
                              VAR_RAND)

SEEDS = range(60)


def _c(b, v):
    return b.expr_const(v, True, 32)


def _pair_elems(b, arr, level=0):
    """The elements (i/2)*2 and (i/2)*2 + 1 of `arr` at loop index `level`."""
    even = b.expr_binary(BIN_MUL, b.expr_binary(BIN_DIV, b.expr_loop_index(level), _c(b, 2)),
                         _c(b, 2))
    odd = b.expr_binary(BIN_ADD, even, _c(b, 1))
    return b.expr_elem(arr, even), b.expr_elem(arr, odd)


def _pairs_problem(even_first=True, ordered=True):
    """t_constraint_foreach class E: foreach (a[i]) { solve a[e] before a[o];
    a[e] == 0 || a[o] == 0 }, e = (i/2)*2, o = e + 1, 8-bit elements.

    Solved together, half the solutions have a[e] == 0; with a[e] first it is
    0 once in 256 draws, with a[o] first almost always."""
    b = SolveProblemBuilder()
    b.add_array(0, 8, False, VAR_RAND)
    b.foreach_begin(0, 0)
    e, o = _pair_elems(b, 0)
    b.add_constraint(b.expr_binary(BIN_OR, b.expr_binary(BIN_EQ, e, b.expr_const(0, False, 8)),
                                   b.expr_binary(BIN_EQ, o, b.expr_const(0, False, 8))))
    if ordered:
        b.add_before(e, o) if even_first else b.add_before(o, e)
    b.foreach_end()
    return SolveHandle(b.finalize_bytes(), vars=[], arrays=[(8, False)])


def _even_zeros(h, n=10):
    zeros = 0
    for seed in SEEDS:
        rc, _, elems = h.randomize(seed, arrays=[[0] * n])
        assert rc == RANDOMIZE_OK
        a = elems[0]
        for k in range(0, n, 2):
            assert a[k] == 0 or a[k + 1] == 0
            zeros += a[k] == 0
    return zeros


def test_pairs_of_one_array_are_not_a_cycle():
    # Before format 7 this was 'a before a': a false cycle.
    total = len(SEEDS) * 5
    assert _even_zeros(_pairs_problem(True)) < total // 20
    assert _even_zeros(_pairs_problem(False)) > total * 9 // 10
    unordered = _even_zeros(_pairs_problem(ordered=False))
    assert total // 4 < unordered < total * 3 // 4


def test_odd_size_drops_the_out_of_range_end():
    # Size 9: the last instance's a[9] is out of range, its edge dropped.
    h = _pairs_problem(True)
    for seed in range(5):
        rc, _, elems = h.randomize(seed, arrays=[[0] * 9])
        assert rc == RANDOMIZE_OK and len(elems[0]) == 9


def _chain_problem(cycle_back=None):
    """foreach (a[i]) { solve a[i] before a[i+1]; a[i] <= a[i+1] }; with
    `cycle_back` = k, also `solve a[k] before a[0]` at top level."""
    b = SolveProblemBuilder()
    b.add_array(0, 16, False, VAR_RAND)
    b.foreach_begin(0, 0)
    cur = b.expr_elem(0, b.expr_loop_index(0))
    nxt = b.expr_elem(0, b.expr_binary(BIN_ADD, b.expr_loop_index(0), _c(b, 1)))
    # a[i+1] out of range reads 0: guard the constraint with i + 1 < size
    last = b.expr_binary(BIN_EQ, b.expr_binary(BIN_ADD, b.expr_loop_index(0), _c(b, 1)),
                         b.expr_array_size(0))
    b.add_constraint(b.expr_binary(BIN_OR, last, b.expr_binary(BIN_LTE, cur, nxt)))
    b.add_before(cur, nxt)
    b.foreach_end()
    if cycle_back is not None:
        b.add_before(b.expr_elem(0, _c(b, cycle_back)), b.expr_elem(0, _c(b, 0)))
    return SolveHandle(b.finalize_bytes(), vars=[], arrays=[(16, False)])


def test_a_chain_over_300_elements_takes_300_stages():
    # Over the 255 stages of format 6.
    h = _chain_problem()
    rc, _, elems = h.randomize(7, arrays=[[0] * 300])
    assert rc == RANDOMIZE_OK
    assert elems[0] == sorted(elems[0])


def test_a_cycle_only_at_some_sizes_fails_that_call():
    # a[2] before a[0], with the chain: a cycle once a[2] exists.
    h = _chain_problem(cycle_back=2)
    rc, _, _ = h.randomize(1, arrays=[[0] * 2])
    assert rc == RANDOMIZE_OK
    rc, _, _ = h.randomize(1, arrays=[[0] * 3])
    assert rc == RANDOMIZE_ORDER_CYCLE
    rc, _, elems = h.randomize(2, arrays=[[0] * 2])
    assert rc == RANDOMIZE_OK and elems[0][0] <= elems[0][1]


def test_more_than_65535_stages_is_too_large():
    h = _chain_problem()
    rc, _, _ = h.randomize(1, arrays=[[0] * 65536])
    assert rc == RANDOMIZE_TOO_LARGE


def test_a_whole_array_before_itself_is_a_cycle_when_not_empty():
    b = SolveProblemBuilder()
    b.add_array(0, 8, False, VAR_RAND)
    b.add_before(array_member(0), array_member(0))
    h = SolveHandle(b.finalize_bytes(), vars=[], arrays=[(8, False)])
    assert h.randomize(1, arrays=[[]])[0] == RANDOMIZE_OK
    assert h.randomize(1, arrays=[[0, 0]])[0] == RANDOMIZE_ORDER_CYCLE


def _xy_problem(explicit_y=None, x_before_y=False):
    """x, y 8 bits, x == 0 || y == 0; optionally y in an explicit stage and
    `solve x before y`."""
    b = SolveProblemBuilder()
    b.add_var(0, width=8, is_signed=False, lo=0, hi=255)
    b.add_var(1, width=8, is_signed=False, lo=0, hi=255)
    b.add_constraint(b.expr_binary(
        BIN_OR, b.expr_binary(BIN_EQ, b.expr_var(0), b.expr_const(0, False, 8)),
        b.expr_binary(BIN_EQ, b.expr_var(1), b.expr_const(0, False, 8))))
    if explicit_y is not None:
        b.set_var_order(1, explicit_y)
    if x_before_y:
        b.add_before(b.expr_var(0), b.expr_var(1))
    return SolveHandle(b.finalize_bytes(), vars=[(8, False), (8, False)])


def _x_zeros(h):
    zeros = 0
    for seed in SEEDS:
        rc, vals, _ = h.randomize(seed)
        assert rc == RANDOMIZE_OK
        zeros += vals[0] == 0
    return zeros


def test_an_explicit_stage_is_a_lower_bound_of_the_edges():
    # y alone in stage 1: y first, so x is almost always 0.
    assert _x_zeros(_xy_problem(explicit_y=1)) > len(SEEDS) * 9 // 10
    # x before y moves y after x, whatever its explicit stage.
    assert _x_zeros(_xy_problem(explicit_y=1, x_before_y=True)) < len(SEEDS) // 10
    assert _x_zeros(_xy_problem(x_before_y=True)) < len(SEEDS) // 10


def test_a_cycle_between_scalars_is_refused_by_the_handle():
    b = SolveProblemBuilder()
    b.add_var(0, width=8, is_signed=False, lo=0, hi=255)
    b.add_var(1, width=8, is_signed=False, lo=0, hi=255)
    b.add_before(b.expr_var(0), b.expr_var(1))
    b.add_before(b.expr_var(1), b.expr_var(0))
    with pytest.raises(ValueError):
        SolveHandle(b.finalize_bytes(), vars=[(8, False), (8, False)])


def test_scalar_before_elements_with_an_explicit_first_stage():
    """t_constraint_foreach class G/H with a dist selector: s in stage 1
    (explicit), b before each a[i] (edges, lower bound 2 on a), and
    a[i] == 0 || b == 0. b is drawn before the elements: about half 1."""
    b = SolveProblemBuilder()
    b.add_var(0, width=1, is_signed=False, lo=0, hi=1)   # b
    b.add_var(1, width=4, is_signed=False, lo=0, hi=15)  # s
    b.set_var_order(1, 1)
    b.add_array(0, 8, False, VAR_RAND)
    b.set_array_order(0, 2)
    b.set_var_order(0, 2)
    b.foreach_begin(0, 0)
    el = b.expr_elem(0, b.expr_loop_index(0))
    b.add_constraint(b.expr_binary(
        BIN_OR, b.expr_binary(BIN_EQ, el, b.expr_const(0, False, 8)),
        b.expr_binary(BIN_EQ, b.expr_var(0), b.expr_const(0, False, 1))))
    b.add_before(b.expr_var(0), el)
    b.foreach_end()
    h = SolveHandle(b.finalize_bytes(), vars=[(1, False), (4, False)], arrays=[(8, False)])
    ones = 0
    for seed in SEEDS:
        rc, vals, elems = h.randomize(seed, arrays=[[0] * 6])
        assert rc == RANDOMIZE_OK
        ones += vals[0]
        if vals[0]:
            assert elems[0] == [0] * 6
    assert len(SEEDS) // 4 < ones < len(SEEDS) * 3 // 4


def test_a_bad_end_is_refused():
    b = SolveProblemBuilder()
    b.add_var(0, width=8, is_signed=False, lo=0, hi=255)
    with pytest.raises(ValueError):
        b.add_before(b.expr_var(0), b.expr_const(1, False, 8))


# ------------------------------------------------------------------ #
# Parts: the edges of each part, with its arrays renumbered          #
# ------------------------------------------------------------------ #

class _Slot(ctypes.Structure):
    pass


class _Part(ctypes.Structure):
    _fields_ = [("handle", ctypes.c_void_p), ("refs", ctypes.c_void_p),
                ("arrays", ctypes.c_void_p), ("slots", ctypes.c_void_p)]


_Slot._fields_ = [("state", ctypes.c_uint32), ("n_elems", ctypes.c_uint32),
                  ("child", ctypes.POINTER(_Part)), ("elems", ctypes.c_void_p)]

_SLOT_ACTIVE = 2


def test_parts_keep_each_part_s_element_edges():
    """A root with an array of its own (array 0) and an active slot to a
    child whose array (assembled as array 1) has the pairs of class E: the
    child's edges name its own array."""
    lib = _load_lib()
    lib.dvs_builder_set_n_slots.restype = None
    lib.dvs_builder_set_n_slots.argtypes = [ctypes.c_void_p, ctypes.c_uint32]
    lib.dvs_randomize_parts.restype = ctypes.c_int
    lib.dvs_randomize_parts.argtypes = [ctypes.POINTER(_Part), ctypes.c_uint64]

    child_b = SolveProblemBuilder()
    child_b.add_array(0, 8, False, VAR_RAND)
    child_b.foreach_begin(0, 0)
    e, o = _pair_elems(child_b, 0)
    child_b.add_constraint(child_b.expr_binary(
        BIN_OR, child_b.expr_binary(BIN_EQ, e, child_b.expr_const(0, False, 8)),
        child_b.expr_binary(BIN_EQ, o, child_b.expr_const(0, False, 8))))
    child_b.add_before(e, o)
    child_b.foreach_end()
    child_buf = child_b.finalize_bytes()

    root_b = SolveProblemBuilder()
    lib.dvs_builder_set_n_slots(root_b._b, 1)
    root_b.add_array(0, 8, False, VAR_RAND)
    root_b.foreach_begin(0, 0)
    e, o = _pair_elems(root_b, 0)
    # the reverse order: odd first, so the even element is almost always 0
    root_b.add_constraint(root_b.expr_binary(
        BIN_OR, root_b.expr_binary(BIN_EQ, e, root_b.expr_const(0, False, 8)),
        root_b.expr_binary(BIN_EQ, o, root_b.expr_const(0, False, 8))))
    root_b.add_before(o, e)
    root_b.foreach_end()
    root_buf = root_b.finalize_bytes()

    bufs = [ctypes.create_string_buffer(x, len(x)) for x in (root_buf, child_buf)]
    hs = [lib.dvs_handle_new(bf, len(bf)) for bf in bufs]
    assert all(hs)
    n = 10
    data = [(ctypes.c_uint8 * n)() for _ in range(2)]
    arefs = [(_ArrayRef * 1)() for _ in range(2)]
    for k in range(2):
        arefs[k][0].data = ctypes.cast(data[k], ctypes.c_void_p)
        arefs[k][0].n_elems = n
    refs = (_Ref * 1)()
    child = _Part(hs[1], ctypes.cast(refs, ctypes.c_void_p),
                  ctypes.cast(arefs[1], ctypes.c_void_p), None)
    slots = (_Slot * 1)()
    slots[0].state = _SLOT_ACTIVE
    slots[0].child = ctypes.pointer(child)
    root = _Part(hs[0], ctypes.cast(refs, ctypes.c_void_p),
                 ctypes.cast(arefs[0], ctypes.c_void_p), ctypes.cast(slots, ctypes.c_void_p))
    zeros = [0, 0]
    try:
        for seed in SEEDS:
            assert lib.dvs_randomize_parts(ctypes.byref(root), seed) == RANDOMIZE_OK
            for k in range(2):
                for i in range(0, n, 2):
                    assert data[k][i] == 0 or data[k][i + 1] == 0
                    zeros[k] += data[k][i] == 0
    finally:
        for h in hs:
            lib.dvs_handle_free(h)
    total = len(SEEDS) * n // 2
    assert zeros[0] > total * 9 // 10   # root: odd first
    assert zeros[1] < total // 20       # child: even first
