"""Unit tests for the Variable model and dvs_solver_compile (Phase 4).

Tests:
- dvs_solver_create: basic lifecycle
- dvs_solver_compile with 0 variables: no-op
- Tier-0 (≤32-bit) variable: correct lo/hi via var_lo32/var_hi32
- Tier-0 signed variable: negative bounds stored correctly
- Tier-1 (33–64-bit) variable: correct lo/hi via var_lo64/var_hi64
- Tier-2 (>64-bit) variable: created, correct flags
- var_lo64 on tier-0 widens correctly (signed & unsigned)
- Static pool grows after compile
- Multiple variables with different tiers in one problem
- dvs_solver_get_var returns correct Variable fields (width, flags)
"""
from __future__ import annotations

import ctypes
import pytest

# ------------------------------------------------------------------ #
# ctypes mirrors                                                       #
# ------------------------------------------------------------------ #

# Variable flags
VAR_SIGNED = 0x01
VAR_RANDC  = 0x02
VAR_STATE  = 0x04
VAR_TIER1  = 0x08
VAR_TIER2  = 0x10

# Mirrors DVS_COMPILE_UNSUPPORTED_WIDTH in dvs_ctx.h.
DVS_COMPILE_UNSUPPORTED_WIDTH = -3

EXPR_NULL = 0xFFFFFFFF

# BinOp (needed to build a SolveProblem for compile tests)
BIN_LT = 12


class Variable(ctypes.Structure):
    _fields_ = [
        ("lo",           ctypes.c_int32),
        ("hi",           ctypes.c_int32),
        ("holes_offset", ctypes.c_uint32),
        ("width",        ctypes.c_uint16),
        ("flags",        ctypes.c_uint8),
        ("_pad",         ctypes.c_uint8),
    ]


# ------------------------------------------------------------------ #
# Library setup                                                       #
# ------------------------------------------------------------------ #

_SP_BUF_SIZE  = 65536   # problem buffer
_CTX_BUF_SIZE = 131072  # context static pool (128 KiB)


def _setup(lib: ctypes.CDLL):
    # SolveProblem builders (already tested in test_problem.py)
    lib.solve_problem_init.restype  = ctypes.c_void_p
    lib.solve_problem_init.argtypes = [ctypes.c_void_p, ctypes.c_size_t]

    lib.problem_add_var.restype  = ctypes.c_uint32
    lib.problem_add_var.argtypes = [ctypes.c_void_p, ctypes.c_uint32,
                                    ctypes.c_uint32, ctypes.c_uint8,
                                    ctypes.c_int64, ctypes.c_int64]
    # SolveCtx
    lib.dvs_solver_create.restype  = ctypes.c_void_p
    lib.dvs_solver_create.argtypes = [ctypes.c_void_p, ctypes.c_size_t,
                                  ctypes.c_void_p]

    lib.dvs_solver_destroy.restype  = None
    lib.dvs_solver_destroy.argtypes = [ctypes.c_void_p]

    lib.dvs_solver_compile.restype  = ctypes.c_int
    lib.dvs_solver_compile.argtypes = [ctypes.c_void_p, ctypes.c_void_p]

    lib.dvs_solver_get_var.restype  = ctypes.c_void_p
    lib.dvs_solver_get_var.argtypes = [ctypes.c_void_p, ctypes.c_uint32]

    lib.dvs_var_lo32.restype  = ctypes.c_int32
    lib.dvs_var_lo32.argtypes = [ctypes.c_void_p, ctypes.c_uint32]

    lib.dvs_var_hi32.restype  = ctypes.c_int32
    lib.dvs_var_hi32.argtypes = [ctypes.c_void_p, ctypes.c_uint32]

    lib.dvs_var_lo64.restype  = ctypes.c_int64
    lib.dvs_var_lo64.argtypes = [ctypes.c_void_p, ctypes.c_uint32]

    lib.dvs_var_hi64.restype  = ctypes.c_int64
    lib.dvs_var_hi64.argtypes = [ctypes.c_void_p, ctypes.c_uint32]

    lib.dvs_ctx_pool_used.restype  = ctypes.c_uint32
    lib.dvs_ctx_pool_used.argtypes = [ctypes.c_void_p]


# ------------------------------------------------------------------ #
# Helpers                                                             #
# ------------------------------------------------------------------ #

def _make_sp(lib):
    buf = (ctypes.c_uint8 * _SP_BUF_SIZE)()
    sp = lib.solve_problem_init(buf, _SP_BUF_SIZE)
    assert sp is not None
    return sp, buf


def _make_ctx(lib, block_alloc=None):
    buf = (ctypes.c_uint8 * _CTX_BUF_SIZE)()
    ctx = lib.dvs_solver_create(buf, _CTX_BUF_SIZE, block_alloc)
    assert ctx is not None
    return ctx, buf


def _var(lib, ctx, var_id):
    ptr = lib.dvs_solver_get_var(ctx, var_id)
    assert ptr is not None
    return Variable.from_address(ptr)


# ------------------------------------------------------------------ #
# Tests                                                               #
# ------------------------------------------------------------------ #

class TestVariable:
    @pytest.fixture(autouse=True)
    def setup_lib(self, libdvs):
        _setup(libdvs)
        self.lib = libdvs

    # -- lifecycle -------------------------------------------------- #

    def test_solver_create_returns_non_null(self):
        ctx, buf = _make_ctx(self.lib)
        self.lib.dvs_solver_destroy(ctx)

    def test_solver_create_too_small(self):
        tiny = (ctypes.c_uint8 * 32)()
        ctx = self.lib.dvs_solver_create(tiny, 32, None)
        assert ctx is None

    # -- zero-variable compile -------------------------------------- #

    def test_compile_zero_vars(self):
        sp, sp_buf = _make_sp(self.lib)
        ctx, ctx_buf = _make_ctx(self.lib)
        rc = self.lib.dvs_solver_compile(ctx, sp)
        assert rc == 0
        self.lib.dvs_solver_destroy(ctx)

    # -- tier-0: unsigned 8-bit ------------------------------------ #

    def test_tier0_unsigned_8bit(self):
        sp, sp_buf = _make_sp(self.lib)
        self.lib.problem_add_var(sp, 0, 8, 0, 0, 255)  # u8 [0, 255]
        ctx, ctx_buf = _make_ctx(self.lib)
        assert self.lib.dvs_solver_compile(ctx, sp) == 0

        v = _var(self.lib, ctx, 0)
        assert v.width == 8
        assert not (v.flags & VAR_TIER1)
        assert not (v.flags & VAR_TIER2)
        assert not (v.flags & VAR_SIGNED)

        assert self.lib.dvs_var_lo32(ctx, 0) == 0
        assert self.lib.dvs_var_hi32(ctx, 0) == 255
        self.lib.dvs_solver_destroy(ctx)

    # -- tier-0: signed 32-bit ------------------------------------- #

    def test_tier0_signed_32bit(self):
        sp, sp_buf = _make_sp(self.lib)
        self.lib.problem_add_var(sp, 0, 32, 1, -2**31, 2**31 - 1)
        ctx, ctx_buf = _make_ctx(self.lib)
        assert self.lib.dvs_solver_compile(ctx, sp) == 0

        v = _var(self.lib, ctx, 0)
        assert v.width == 32
        assert v.flags & VAR_SIGNED
        assert not (v.flags & VAR_TIER1)

        assert self.lib.dvs_var_lo32(ctx, 0) == -(2**31)
        assert self.lib.dvs_var_hi32(ctx, 0) == 2**31 - 1
        self.lib.dvs_solver_destroy(ctx)

    # -- tier-0: negative bounds ----------------------------------- #

    def test_tier0_negative_bounds(self):
        sp, sp_buf = _make_sp(self.lib)
        self.lib.problem_add_var(sp, 0, 16, 1, -100, 100)  # s16 [-100, 100]
        ctx, ctx_buf = _make_ctx(self.lib)
        assert self.lib.dvs_solver_compile(ctx, sp) == 0

        assert self.lib.dvs_var_lo32(ctx, 0) == -100
        assert self.lib.dvs_var_hi32(ctx, 0) ==  100
        self.lib.dvs_solver_destroy(ctx)

    # -- tier-0: var_lo64 widens correctly  ------------------------ #

    def test_unsigned_32_lo64(self):
        """var_lo64 on an unsigned 32-bit var (promoted to tier-1)."""
        sp, sp_buf = _make_sp(self.lib)
        self.lib.problem_add_var(sp, 0, 32, 0, 0, 2**32 - 1)
        ctx, ctx_buf = _make_ctx(self.lib)
        assert self.lib.dvs_solver_compile(ctx, sp) == 0

        # lo is 0 → zero-extended should still be 0
        assert self.lib.dvs_var_lo64(ctx, 0) == 0
        self.lib.dvs_solver_destroy(ctx)

    def test_tier0_lo64_signed_widening(self):
        """var_lo64 on a signed tier-0 var should sign-extend."""
        sp, sp_buf = _make_sp(self.lib)
        self.lib.problem_add_var(sp, 0, 8, 1, -128, 127)
        ctx, ctx_buf = _make_ctx(self.lib)
        assert self.lib.dvs_solver_compile(ctx, sp) == 0

        assert self.lib.dvs_var_lo64(ctx, 0) == -128
        assert self.lib.dvs_var_hi64(ctx, 0) ==  127
        self.lib.dvs_solver_destroy(ctx)

    # -- tier-1: 64-bit -------------------------------------------- #

    def test_tier1_unsigned_64bit(self):
        """64-bit unsigned variable: bounds in WideBounds64."""
        sp, sp_buf = _make_sp(self.lib)
        lo = 0
        hi = 2**63 - 1   # max positive int64_t (stored as signed int64)
        self.lib.problem_add_var(sp, 0, 64, 0, lo, hi)
        ctx, ctx_buf = _make_ctx(self.lib)
        assert self.lib.dvs_solver_compile(ctx, sp) == 0

        v = _var(self.lib, ctx, 0)
        assert v.width == 64
        assert v.flags & VAR_TIER1
        assert not (v.flags & VAR_TIER2)
        assert v.holes_offset != 0

        assert self.lib.dvs_var_lo64(ctx, 0) == lo
        assert self.lib.dvs_var_hi64(ctx, 0) == hi
        self.lib.dvs_solver_destroy(ctx)

    def test_tier1_signed_64bit(self):
        sp, sp_buf = _make_sp(self.lib)
        lo = -(2**63)
        hi = 2**63 - 1
        self.lib.problem_add_var(sp, 0, 64, 1, lo, hi)
        ctx, ctx_buf = _make_ctx(self.lib)
        assert self.lib.dvs_solver_compile(ctx, sp) == 0

        v = _var(self.lib, ctx, 0)
        assert v.flags & VAR_TIER1
        assert v.flags & VAR_SIGNED

        assert self.lib.dvs_var_lo64(ctx, 0) == lo
        assert self.lib.dvs_var_hi64(ctx, 0) == hi
        self.lib.dvs_solver_destroy(ctx)

    def test_tier1_33bit_boundary(self):
        """33-bit variable is the smallest tier-1."""
        sp, sp_buf = _make_sp(self.lib)
        self.lib.problem_add_var(sp, 0, 33, 0, 0, 2**33 - 1)
        ctx, ctx_buf = _make_ctx(self.lib)
        assert self.lib.dvs_solver_compile(ctx, sp) == 0

        v = _var(self.lib, ctx, 0)
        assert v.width == 33
        assert v.flags & VAR_TIER1
        self.lib.dvs_solver_destroy(ctx)

    # -- tier-2: > 64-bit ------------------------------------------ #

    def test_tier2_declined(self):
        """A variable wider than 64 bits makes dvs_solver_compile DECLINE.

        This asserted that a 128-bit variable compiles to a tier-2 Variable.
        Tier-2 storage does exist -- _init_tier2 allocates the limb arrays --
        but nothing else in the propagator engine can use it: trail_record_lb
        and trail_record_ub refuse tier-2 outright, and the int64 bound
        accessors read the WideBoundsN limb-count header as the lower bound. So
        a 65-bit variable with no constraints at all had the domain [2, 0] and
        the solve reported UNSAT.

        Checking the flags said nothing about any of that, because the flags
        were the one part that was right. Compile now returns
        DVS_COMPILE_UNSUPPORTED_WIDTH, so a caller escalates to the bit-blaster
        (which handles these widths) instead of receiving a false UNSAT or, if
        the accessors alone had been fixed, an unenforced constraint.
        """
        sp, sp_buf = _make_sp(self.lib)
        self.lib.problem_add_var(sp, 0, 128, 0, 0, 1000)
        ctx, ctx_buf = _make_ctx(self.lib)
        assert self.lib.dvs_solver_compile(ctx, sp) == DVS_COMPILE_UNSUPPORTED_WIDTH
        self.lib.dvs_solver_destroy(ctx)

    def test_tier1_64bit_still_accepted(self):
        """The boundary: 64 bits is tier-1 and fully supported."""
        sp, sp_buf = _make_sp(self.lib)
        self.lib.problem_add_var(sp, 0, 64, 0, 0, 2**63 - 1)
        ctx, ctx_buf = _make_ctx(self.lib)
        assert self.lib.dvs_solver_compile(ctx, sp) == 0
        v = _var(self.lib, ctx, 0)
        assert v.flags & VAR_TIER1
        assert not (v.flags & VAR_TIER2)
        self.lib.dvs_solver_destroy(ctx)

    def test_tier2_declined_even_alongside_supported_vars(self):
        """One unsupported variable declines the whole problem.

        The decline is not per-variable: the search would run over a context in
        which that variable cannot be bounded, so there is no partial answer
        worth returning."""
        sp, sp_buf = _make_sp(self.lib)
        self.lib.problem_add_var(sp, 0,   8, 0, 0, 255)
        self.lib.problem_add_var(sp, 1, 128, 0, 0, 1000)
        ctx, ctx_buf = _make_ctx(self.lib)
        assert self.lib.dvs_solver_compile(ctx, sp) == DVS_COMPILE_UNSUPPORTED_WIDTH
        self.lib.dvs_solver_destroy(ctx)

    # -- multiple variables of mixed tiers ------------------------- #

    def test_mixed_tiers(self):
        sp, sp_buf = _make_sp(self.lib)
        self.lib.problem_add_var(sp, 0,   8, 0,       0,     255)  # tier-0
        self.lib.problem_add_var(sp, 1,  32, 1, -2**31,  2**31-1)  # tier-0
        self.lib.problem_add_var(sp, 2,  64, 0,       0, 2**63-1)  # tier-1

        ctx, ctx_buf = _make_ctx(self.lib)
        assert self.lib.dvs_solver_compile(ctx, sp) == 0

        v0 = _var(self.lib, ctx, 0)
        v1 = _var(self.lib, ctx, 1)
        v2 = _var(self.lib, ctx, 2)

        assert not (v0.flags & (VAR_TIER1 | VAR_TIER2))
        assert not (v1.flags & (VAR_TIER1 | VAR_TIER2))
        assert v2.flags & VAR_TIER1

        assert self.lib.dvs_var_lo32(ctx, 0) == 0
        assert self.lib.dvs_var_hi32(ctx, 0) == 255
        assert self.lib.dvs_var_lo32(ctx, 1) == -(2**31)
        assert self.lib.dvs_var_lo64(ctx, 2) == 0
        assert self.lib.dvs_var_hi64(ctx, 2) == 2**63 - 1
        self.lib.dvs_solver_destroy(ctx)

    # -- static pool usage ----------------------------------------- #

    def test_pool_used_grows_after_compile(self):
        """Compiling a non-empty problem should consume static pool bytes."""
        sp, sp_buf = _make_sp(self.lib)
        self.lib.problem_add_var(sp, 0, 8, 0, 0, 255)
        ctx, ctx_buf = _make_ctx(self.lib)

        used_before = self.lib.dvs_ctx_pool_used(ctx)
        assert self.lib.dvs_solver_compile(ctx, sp) == 0
        used_after = self.lib.dvs_ctx_pool_used(ctx)

        assert used_after > used_before, (
            f"Pool should have grown: {used_before} → {used_after}"
        )
        self.lib.dvs_solver_destroy(ctx)

    def test_pool_used_larger_for_tier1(self):
        """Tier-1 variables need extra pool space for WideBounds64."""
        sp0, buf0 = _make_sp(self.lib)
        sp1, buf1 = _make_sp(self.lib)
        self.lib.problem_add_var(sp0, 0, 32, 1, 0, 100)  # tier-0 (signed)
        self.lib.problem_add_var(sp1, 0, 64, 0, 0, 100)  # tier-1

        ctx0, cbuf0 = _make_ctx(self.lib)
        ctx1, cbuf1 = _make_ctx(self.lib)
        assert self.lib.dvs_solver_compile(ctx0, sp0) == 0
        assert self.lib.dvs_solver_compile(ctx1, sp1) == 0

        used0 = self.lib.dvs_ctx_pool_used(ctx0)
        used1 = self.lib.dvs_ctx_pool_used(ctx1)

        assert used1 > used0, (
            f"Tier-1 should use more pool than tier-0: {used0} vs {used1}"
        )
        self.lib.dvs_solver_destroy(ctx0)
        self.lib.dvs_solver_destroy(ctx1)

    # -- wide (65..128-bit) values read back (item 4.3b) ------------ #

    def test_wide_100bit_value_read_back(self):
        """An unconstrained 100-bit variable (declared with the full-range
        sentinel hi == INT64_MAX) compiles, solves, and its whole value is
        read with dvs_solver_get_value_wide; dvs_solver_get_value gives its
        low 64 bits."""
        c = ctypes

        class SolveOpts(c.Structure):
            _fields_ = [("seed", c.c_uint64), ("max_conflicts", c.c_uint32),
                        ("max_restarts", c.c_uint32), ("use_phase_save", c.c_uint8),
                        ("_pad", c.c_uint8 * 3), ("max_shave_iters", c.c_uint32),
                        ("time_limit_ms", c.c_uint32)]

        lib = self.lib
        lib.dvs_block_alloc_create.restype = c.c_void_p
        lib.dvs_block_alloc_create.argtypes = [c.c_void_p, c.c_size_t]
        lib.dvs_block_alloc_destroy.restype = None
        lib.dvs_block_alloc_destroy.argtypes = [c.c_void_p]
        lib.dvs_solver_solve.restype = c.c_int
        lib.dvs_solver_solve.argtypes = [c.c_void_p, c.c_void_p]
        lib.dvs_solver_get_value.restype = c.c_int64
        lib.dvs_solver_get_value.argtypes = [c.c_void_p, c.c_uint32]
        lib.dvs_solver_get_value_wide.restype = c.c_int
        lib.dvs_solver_get_value_wide.argtypes = [c.c_void_p, c.c_uint32,
                                                  c.POINTER(c.c_uint64), c.c_uint32]
        top_seen = set()
        for seed in range(1, 21):
            sp, sp_buf = _make_sp(lib)
            lib.problem_add_var(sp, 0, 100, 0, 0, 2**63 - 1)
            lib.problem_add_var(sp, 1, 8, 0, 0, 255)
            ba = lib.dvs_block_alloc_create(None, _CTX_BUF_SIZE)
            ctx, ctx_buf = _make_ctx(lib, ba)
            assert lib.dvs_solver_compile(ctx, sp) == 0
            assert lib.dvs_solver_solve(ctx, c.byref(SolveOpts(seed=seed))) == 0
            limbs = (c.c_uint64 * 3)(7, 7, 7)
            assert lib.dvs_solver_get_value_wide(ctx, 0, limbs, 3) == 0
            val = limbs[0] | (limbs[1] << 64)
            assert limbs[2] == 0 and val < 2**100
            assert lib.dvs_solver_get_value(ctx, 0) & (2**64 - 1) == limbs[0]
            top_seen.add(limbs[1] >> 32)
            n8 = (c.c_uint64 * 2)(7, 7)
            assert lib.dvs_solver_get_value_wide(ctx, 1, n8, 2) == 0
            assert n8[0] == lib.dvs_solver_get_value(ctx, 1) and n8[1] == 0
            lib.dvs_solver_destroy(ctx)
            lib.dvs_block_alloc_destroy(ba)
        assert len(top_seen) > 3, top_seen   # the top word is randomized too

    def test_wide_100bit_compare_with_constant(self):
        """A 100-bit variable limited by `x > 2**70 && x < 2**70 + 10` (two
        constraints, wide constants) is solved by CDCL inside that window."""
        from dv_solve.builder import SolveProblemBuilder
        from dv_solve.ctx import SolveCtx, SOLVE_OK
        from dv_solve.problem import BIN_GT, BIN_LT
        c = ctypes
        bld = SolveProblemBuilder()
        try:
            bld.add_var(0, 100, False, 0, 2**63 - 1)
            x = bld.expr_var(0)
            bld.add_constraint(bld.expr_binary(BIN_GT, x, bld.expr_const_wide(2**70, 100)))
            bld.add_constraint(bld.expr_binary(BIN_LT, x, bld.expr_const_wide(2**70 + 10, 100)))
            buf, _sz = bld.finalize()
        finally:
            bld.destroy()
        ctx = SolveCtx(buf, engine="cdcl")
        lib = ctx._lib
        lib.dvs_solver_get_value_wide.restype = c.c_int
        lib.dvs_solver_get_value_wide.argtypes = [c.c_void_p, c.c_uint32,
                                                  c.POINTER(c.c_uint64), c.c_uint32]
        seen = set()
        for seed in range(1, 31):
            assert ctx.solve(seed=seed) == SOLVE_OK
            limbs = (c.c_uint64 * 2)()
            assert lib.dvs_solver_get_value_wide(ctx._ctx, 0, limbs, 2) == 0
            val = limbs[0] | (limbs[1] << 64)
            assert 2**70 < val < 2**70 + 10, hex(val)
            seen.add(val)
        assert len(seen) > 3, seen

    def test_wide_100bit_not_equal_constant(self):
        """A 100-bit variable in `2**70 <= x <= 2**70 + 3` with `x != 2**70 + 1`
        never takes the excluded value, and takes the other three."""
        from dv_solve.builder import SolveProblemBuilder
        from dv_solve.ctx import SolveCtx, SOLVE_OK
        from dv_solve.problem import BIN_GTE, BIN_LTE, BIN_NEQ
        c = ctypes
        bld = SolveProblemBuilder()
        try:
            bld.add_var(0, 100, False, 0, 2**63 - 1)
            x = bld.expr_var(0)
            bld.add_constraint(bld.expr_binary(BIN_GTE, x, bld.expr_const_wide(2**70, 100)))
            bld.add_constraint(bld.expr_binary(BIN_LTE, x, bld.expr_const_wide(2**70 + 3, 100)))
            bld.add_constraint(bld.expr_binary(BIN_NEQ, x, bld.expr_const_wide(2**70 + 1, 100)))
            buf, _sz = bld.finalize()
        finally:
            bld.destroy()
        ctx = SolveCtx(buf, engine="cdcl")
        lib = ctx._lib
        lib.dvs_solver_get_value_wide.restype = c.c_int
        lib.dvs_solver_get_value_wide.argtypes = [c.c_void_p, c.c_uint32,
                                                  c.POINTER(c.c_uint64), c.c_uint32]
        seen = set()
        for seed in range(1, 61):
            assert ctx.solve(seed=seed) == SOLVE_OK
            limbs = (c.c_uint64 * 2)()
            assert lib.dvs_solver_get_value_wide(ctx._ctx, 0, limbs, 2) == 0
            val = limbs[0] | (limbs[1] << 64)
            assert 2**70 <= val <= 2**70 + 3 and val != 2**70 + 1, hex(val)
            seen.add(val)
        assert seen == {2**70, 2**70 + 2, 2**70 + 3}, seen
