"""Python wrapper for the C SolveProblemBuilder API.

Growable alternative to SolveProblem that never overflows.  Same API
surface (add_var, expr_const, expr_binary, ...) but backed by the C
builder which uses linked blocks and produces exact-sized buffers.

Usage::

    b = SolveProblemBuilder()
    b.add_var(0, width=8, is_signed=False, lo=0, hi=255)
    b.add_var(1, width=8, is_signed=False, lo=0, hi=255)
    b.add_constraint(b.expr_binary(BIN_LTE, b.expr_var(0), b.expr_var(1)))
    problem_bytes, size = b.finalize()
    # problem_bytes is a ctypes buffer containing a valid SolveProblem
"""
from __future__ import annotations

import ctypes
from typing import Optional, Sequence, Tuple

from .lib import _load_lib
from .problem import EXPR_NULL


class SolveProblemBuilder:
    """Growable problem builder backed by the C ``SolveProblemBuilder``.

    Unlike ``SolveProblem``, this never returns ``EXPR_NULL`` due to
    buffer overflow.  Allocation failure (malloc OOM) raises RuntimeError.
    """

    def __init__(self, block_size: int = 4096, lib=None) -> None:
        """Create an empty problem builder.

        Args:
            block_size: Size of the internal allocation blocks, in bytes.
            lib: Native library handle. Leave as ``None`` to load it
                automatically.

        Raises:
            RuntimeError: The native library could not be found.
        """
        if lib is None:
            lib = _load_lib()
        if lib is None:
            raise RuntimeError(
                "libdv_solve.so not found -- native solver unavailable"
            )
        self._lib = lib
        self._b = lib.dvs_builder_create(block_size, None)
        if self._b is None:
            raise RuntimeError("dvs_builder_create returned NULL")
        self._finalized_bufs: list = []  # prevent GC of finalized buffers

    def reset(self) -> None:
        """Discard everything added so far and start a new problem."""
        self._lib.dvs_builder_reset(self._b)

    def destroy(self) -> None:
        """Free the builder's native memory.

        Called automatically when the builder is garbage-collected.
        """
        if self._b is not None:
            self._lib.dvs_builder_destroy(self._b)
            self._b = None

    def __del__(self) -> None:
        if hasattr(self, "_b"):
            self.destroy()

    @property
    def virtual_used(self) -> int:
        """Bytes allocated in the virtual address space so far."""
        return self._lib.dvs_builder_virtual_used(self._b)

    # ------------------------------------------------------------------ #
    # Finalize                                                             #
    # ------------------------------------------------------------------ #

    def finalize(self) -> Tuple[ctypes.Array, int]:
        """Pack the problem into a buffer that :class:`~dv_solve.ctx.SolveCtx` compiles.

        The builder is unchanged, so it can be finalized again after more
        variables or constraints are added.

        Returns:
            ``(buffer, size)``: the problem buffer and its size in bytes.
        """
        size = ctypes.c_size_t(0)
        sp_ptr = self._lib.dvs_builder_finalize(self._b, ctypes.byref(size))
        if sp_ptr is None or sp_ptr == 0:
            raise RuntimeError("dvs_builder_finalize returned NULL")

        sz = size.value
        # Copy the C-allocated buffer into a ctypes-managed array so Python
        # owns the memory and it stays alive as long as needed.
        buf = (ctypes.c_uint8 * sz)()
        ctypes.memmove(buf, sp_ptr, sz)
        # Free the C-allocated buffer
        self._lib.dvs_builder_free_problem(self._b, sp_ptr, sz)
        return buf, sz

    def finalize_bytes(self) -> bytes:
        """Like :meth:`finalize`, but return the problem as ``bytes``."""
        buf, sz = self.finalize()
        return bytes(buf)

    # ------------------------------------------------------------------ #
    # Variable / constraint builders                                       #
    # ------------------------------------------------------------------ #

    def add_var(
        self,
        var_id: int,
        width: int,
        is_signed: bool,
        lo: int,
        hi: int,
    ) -> int:
        """Declare a variable.

        Args:
            var_id: The variable's id, which expressions and
                :meth:`SolveCtx.get_value` use to refer to it. A problem with
                n variables uses the ids 0 to n-1, each declared once.
            width: Width in bits, 1 to :func:`dv_solve.lib.max_width`.
                Over 64 bits, declare it with no range (``lo`` 0, or
                ``-2**63`` when signed, and ``hi`` ``2**63 - 1``); see
                :class:`dv_solve.ctx.CompileUnsupportedError` for what
                :class:`~dv_solve.ctx.SolveCtx` solves at such widths, and
                read its value with
                :meth:`~dv_solve.ctx.SolveCtx.get_value_wide`.
            is_signed: Whether the variable holds signed values.
            lo: Smallest value the variable may take.
            hi: Largest value the variable may take.

        Returns:
            A reference to the declaration (rarely needed; use
            :meth:`expr_var` to refer to the variable in expressions).
        """
        ref = self._lib.dvs_builder_add_var(
            self._b,
            ctypes.c_uint32(var_id),
            ctypes.c_uint32(width),
            ctypes.c_uint8(1 if is_signed else 0),
            ctypes.c_int64(lo),
            ctypes.c_int64(hi),
        )
        if ref == EXPR_NULL:
            if not 1 <= width <= self._lib.dvs_max_width():
                raise ValueError("variable %d: width %d is outside 1..%d bits" % (
                    var_id, width, self._lib.dvs_max_width()))
            raise RuntimeError("dvs_builder_add_var returned EXPR_NULL (malloc failure)")
        return ref

    def add_constraint(self, root: int) -> int:
        """Require an expression to hold.

        Args:
            root: A Boolean-valued expression, such as a comparison.
        """
        ref = self._lib.dvs_builder_add_constraint(
            self._b, ctypes.c_uint32(root)
        )
        if ref == EXPR_NULL:
            raise RuntimeError("dvs_builder_add_constraint returned EXPR_NULL")
        return ref

    def add_source(self, var_ids: Sequence[int]) -> int:
        """Add a source group."""
        arr = (ctypes.c_uint32 * len(var_ids))(*var_ids)
        ref = self._lib.dvs_builder_add_source(
            self._b, ctypes.c_uint32(len(var_ids)), arr
        )
        if ref == EXPR_NULL:
            raise RuntimeError("dvs_builder_add_source returned EXPR_NULL")
        return ref


    def add_all_different(self, var_ids: Sequence[int]) -> int:
        """Require the given variables to take pairwise different values.

        Any number of variables, each at most 32 bits wide; a wider one
        raises :class:`~dv_solve.ctx.CompileUnsupportedError` when compiled.

        Args:
            var_ids: Variable ids (not expressions).
        """
        arr = (ctypes.c_uint32 * len(var_ids))(*var_ids)
        ref = self._lib.dvs_builder_add_all_different(
            self._b, ctypes.c_uint32(len(var_ids)), arr
        )
        if ref == EXPR_NULL:
            raise RuntimeError("dvs_builder_add_all_different returned EXPR_NULL")
        return ref
    # ------------------------------------------------------------------ #
    # Expression builders                                                  #
    # ------------------------------------------------------------------ #

    def expr_const(self, value: int, is_signed: bool = False,
                   width: int = 0) -> int:
        """A constant.

        Args:
            value: The value. Must fit in a signed 64-bit integer.
            is_signed: Set for a negative constant.
        """
        if width:
            return self._lib.dvs_builder_expr_const_sized(
                self._b, ctypes.c_int64(value),
                ctypes.c_uint8(1 if is_signed else 0), ctypes.c_uint32(width),
            )
        return self._lib.dvs_builder_expr_const(
            self._b, ctypes.c_int64(value),
            ctypes.c_uint8(1 if is_signed else 0),
        )

    def expr_const_wide(self, value: int, width: int,
                        is_signed: bool = False) -> int:
        """A ``width``-bit constant of any width up to ``lib.max_width()``, as
        one node.

        ``value`` is a Python int; its low ``width`` bits are the constant's
        bit pattern (a negative value is taken in two's complement). Read as
        signed when ``is_signed``.
        """
        n = (width + 63) // 64
        u = value & ((1 << (n * 64)) - 1)
        # One conversion, not a shift per limb (quadratic in the width).
        limbs = (ctypes.c_uint64 * n).from_buffer_copy(u.to_bytes(n * 8, "little"))
        return self._lib.dvs_builder_expr_const_wide(
            self._b, ctypes.c_uint32(n), limbs, ctypes.c_uint32(width),
            ctypes.c_uint8(1 if is_signed else 0),
        )

    def expr_var(self, var_id: int) -> int:
        """The value of variable ``var_id``."""
        return self._lib.dvs_builder_expr_var(
            self._b, ctypes.c_uint32(var_id)
        )

    def expr_binary(self, op: int, lhs: int, rhs: int) -> int:
        """A binary operation.

        Args:
            op: One of the ``BIN_*`` constants in :mod:`dv_solve.problem`.
            lhs: Left operand expression.
            rhs: Right operand expression.
        """
        return self._lib.dvs_builder_expr_binary(
            self._b,
            ctypes.c_uint32(op),
            ctypes.c_uint32(lhs),
            ctypes.c_uint32(rhs),
        )

    def expr_unary(self, op: int, operand: int) -> int:
        """A unary operation.

        Args:
            op: One of the ``UN_*`` constants in :mod:`dv_solve.problem`.
            operand: Operand expression.
        """
        return self._lib.dvs_builder_expr_unary(
            self._b, ctypes.c_uint32(op), ctypes.c_uint32(operand)
        )

    def expr_ite(self, cond: int, then_e: int, else_e: int) -> int:
        """If-then-else: ``then_e`` when ``cond`` holds, otherwise ``else_e``.

        With Boolean ``then_e`` and ``else_e`` this expresses an implication
        with an alternative, such as SystemVerilog's ``if (...) ... else ...``
        inside a constraint.
        """
        return self._lib.dvs_builder_expr_ite(
            self._b,
            ctypes.c_uint32(cond),
            ctypes.c_uint32(then_e),
            ctypes.c_uint32(else_e),
        )

    def expr_in_range(self, value: int, lo: int, hi: int) -> int:
        """True when ``lo <= value <= hi``.

        Args:
            value: Expression to test.
            lo: Lower bound expression (inclusive).
            hi: Upper bound expression (inclusive).
        """
        return self._lib.dvs_builder_expr_in_range(
            self._b,
            ctypes.c_uint32(value),
            ctypes.c_uint32(lo),
            ctypes.c_uint32(hi),
        )

    def expr_in_set(self, value: int, elems: Sequence[int]) -> int:
        """True when ``value`` equals one of ``elems``.

        Args:
            value: Expression to test.
            elems: Candidate expressions, typically constants.
        """
        arr = (ctypes.c_uint32 * len(elems))(*elems)
        return self._lib.dvs_builder_expr_in_set(
            self._b,
            ctypes.c_uint32(value),
            ctypes.c_uint32(len(elems)),
            arr,
        )

    def expr_in_ranges(self, value: int, ranges) -> int:
        """True when ``value`` lies in any of several inclusive ranges.

        Args:
            value: Expression to test.
            ranges: Sequence of ``(lo, hi)`` pairs of expressions.
        """
        n = len(ranges)
        los = (ctypes.c_uint32 * n)(*[r[0] for r in ranges])
        his = (ctypes.c_uint32 * n)(*[r[1] for r in ranges])
        return self._lib.dvs_builder_expr_in_ranges(
            self._b,
            ctypes.c_uint32(value),
            ctypes.c_uint32(n),
            los,
            his,
        )

    def expr_extend(
        self,
        operand: int,
        from_bits: int,
        to_bits: int,
        sign_extend: bool = False,
    ) -> int:
        """Widen ``operand`` from ``from_bits`` to ``to_bits`` bits.

        Args:
            operand: Expression to widen.
            from_bits: Width of ``operand``.
            to_bits: Width of the result.
            sign_extend: Replicate the sign bit instead of filling with zeros.
        """
        return self._lib.dvs_builder_expr_extend(
            self._b,
            ctypes.c_uint32(operand),
            ctypes.c_uint32(from_bits),
            ctypes.c_uint32(to_bits),
            ctypes.c_uint8(1 if sign_extend else 0),
        )

    def expr_cast(self, operand: int, to_bits: int, to_signed: bool = False) -> int:
        """A cast of ``operand`` to a ``to_bits``-bit integer, signed when
        ``to_signed``: SystemVerilog's ``T'(operand)``.

        When ``to_bits`` is wider than the operand, the operand is evaluated
        at ``to_bits`` (an assignment-like context), so a cast to 64 bits of
        the product of two 32-bit variables does not wrap at 32 bits. The
        value is then truncated to ``to_bits``, or extended by the operand's
        own signedness, and read as signed or unsigned.
        """
        return self._lib.dvs_builder_expr_cast(
            self._b, ctypes.c_uint32(operand), ctypes.c_uint32(to_bits),
            ctypes.c_uint8(1 if to_signed else 0),
        )

    def expr_extract(self, operand: int, hi_bit: int, lo_bit: int) -> int:
        """Bits ``hi_bit`` down to ``lo_bit`` of ``operand`` (inclusive)."""
        return self._lib.dvs_builder_expr_extract(
            self._b,
            ctypes.c_uint32(operand),
            ctypes.c_uint32(hi_bit),
            ctypes.c_uint32(lo_bit),
        )

    def expr_concat(self, hi: int, lo: int, lo_width: int) -> int:
        """Concatenation: ``hi`` in the upper bits, ``lo`` in the lower ``lo_width`` bits."""
        return self._lib.dvs_builder_expr_concat(
            self._b,
            ctypes.c_uint32(hi),
            ctypes.c_uint32(lo),
            ctypes.c_uint32(lo_width),
        )

    def expr_array_select(self, base_var_id: int, n_elems: int,
                          result: int, index: int) -> int:
        """Build an array-select expression: result = base[index]."""
        return self._lib.dvs_builder_expr_array_select(
            self._b,
            ctypes.c_uint32(base_var_id),
            ctypes.c_uint32(n_elems),
            ctypes.c_uint32(result),
            ctypes.c_uint32(index),
        )

    def expr_sum(self, result: int, var_refs: list) -> int:
        """Constraint: ``result`` equals the sum of ``var_refs``.

        Pass the returned expression to :meth:`add_constraint`.

        Args:
            result: Expression for the total, typically a variable.
            var_refs: Expressions to add up.
        """
        n = len(var_refs)
        arr_t = ctypes.c_uint32 * n
        arr = arr_t(*var_refs)
        return self._lib.dvs_builder_expr_sum(
            self._b, ctypes.c_uint32(result),
            ctypes.c_uint32(n), ctypes.cast(arr, ctypes.c_void_p),
        )

    def expr_reach(self, layers: Sequence[Sequence[int]], labels: Sequence[int],
                   states: Sequence[Sequence[int]],
                   edges: Sequence[Tuple[int, int, int]]) -> int:
        """Constraint: the layers are a walk over a labelled graph.

        Each step ``k`` takes an edge ``(frm, label, to)``: layer ``k`` equals
        ``states[frm]``, ``labels[k]`` equals ``label`` and layer ``k+1``
        equals ``states[to]``. Pass the result to :meth:`add_constraint`.

        Args:
            layers: L >= 2 layers, each a list of F variable references.
            labels: L-1 variable references, one per step.
            states: the states, each a list of F integers.
            edges: ``(from_state, label, to_state)`` triples.
        """
        L = len(layers)
        F = len(layers[0]) if L else 0
        if any(len(l) != F for l in layers) or any(len(s) != F for s in states):
            raise ValueError("every layer and state needs the same number of fields")
        if len(labels) != max(L - 1, 0):
            raise ValueError("expr_reach needs one label per step (len(layers) - 1)")
        refs = (ctypes.c_uint32 * (L * F))(*[r for l in layers for r in l])
        labs = (ctypes.c_uint32 * len(labels))(*labels)
        st = (ctypes.c_int64 * (len(states) * F))(*[v for s in states for v in s])
        E = len(edges)
        fr = (ctypes.c_uint32 * E)(*[e[0] for e in edges])
        lb = (ctypes.c_int64 * E)(*[e[1] for e in edges])
        to = (ctypes.c_uint32 * E)(*[e[2] for e in edges])
        vp = lambda a: ctypes.cast(a, ctypes.c_void_p)
        return self._lib.dvs_builder_expr_reach(
            self._b, L, F, vp(refs), vp(labs), len(states), vp(st), E,
            vp(fr), vp(lb), vp(to))

    def expr_countones(self, result: int, operand: int) -> int:
        """Constraint: ``result`` equals the number of 1 bits in ``operand``.

        Pass the returned expression to :meth:`add_constraint`.
        """
        return self._lib.dvs_builder_expr_countones(
            self._b, ctypes.c_uint32(result), ctypes.c_uint32(operand),
        )

    def expr_clog2(self, result: int, operand: int) -> int:
        """Constraint: ``result`` equals the ceiling of log2 of ``operand``.

        Pass the returned expression to :meth:`add_constraint`.
        """
        return self._lib.dvs_builder_expr_clog2(
            self._b, ctypes.c_uint32(result), ctypes.c_uint32(operand),
        )

    def add_soft_constraint(self, root: int, priority: int = 0) -> int:
        """Add a constraint that may be dropped if it conflicts with others.

        Hard constraints always hold. Soft constraints are kept when they can
        be; when they conflict, the ones with the highest ``priority`` number
        are dropped first.

        Args:
            root: A Boolean-valued expression.
            priority: 0 is the most important.
        """
        ref = self._lib.dvs_builder_add_soft_constraint(
            self._b, ctypes.c_uint32(root), ctypes.c_uint32(priority)
        )
        if ref == EXPR_NULL:
            raise RuntimeError("dvs_builder_add_soft_constraint returned EXPR_NULL")
        return ref

    def set_var_order(self, var_id: int, stage: int) -> None:
        """Put a variable in a solve-order stage, like SystemVerilog's
        ``solve ... before``.

        Stage 1's variables are chosen first, then stage 2's, and so on;
        variables left in stage 0 (the default) come last. Each stage is
        chosen among the values that leave the constraints satisfiable, and
        in a seeded ``fair_pick`` solve the last stage is uniform over the
        solutions that remain.

        Args:
            var_id: A declared variable.
            stage: 0 to 65535.
        """
        if not 0 <= stage <= 65535:
            raise ValueError("solve-order stage must be 0..65535, got %d" % stage)
        if self._lib.dvs_builder_set_var_order(
                self._b, ctypes.c_uint32(var_id), ctypes.c_uint16(stage)) != 0:
            raise ValueError("set_var_order: variable %d is not declared" % var_id)

    def set_var_kind(self, var_id: int, kind: int) -> None:
        """Set what a variable is to the solve: ``VAR_RAND`` (the default),
        ``VAR_AUX``, ``VAR_RANDC`` or ``VAR_STATE`` (see ``dvs_var_kind_t``).

        Args:
            var_id: A declared variable.
            kind: One of the ``VAR_*`` constants in ``dv_solve.problem``.
        """
        if self._lib.dvs_builder_set_var_kind(
                self._b, ctypes.c_uint32(var_id), ctypes.c_int(kind)) != 0:
            raise ValueError("set_var_kind: variable %d is not declared, or "
                             "kind %d is not valid" % (var_id, kind))

    def add_array(self, array_id: int, elem_width: int, elem_signed: bool,
                  kind: int) -> None:
        """Declare array *array_id*: its size is given per call
        (:class:`dv_solve.handle.SolveHandle`). *kind* is ``VAR_RAND`` (the
        elements are solved) or ``VAR_STATE`` (they are read)."""
        if self._lib.dvs_builder_add_array(
                self._b, ctypes.c_uint32(array_id), ctypes.c_uint32(elem_width),
                ctypes.c_uint8(1 if elem_signed else 0), ctypes.c_int(kind)) != 0:
            raise ValueError("add_array: width %d or kind %d is not valid"
                             % (elem_width, kind))

    def expr_array_size(self, array_id: int) -> int:
        """The size of array *array_id*: a 32-bit signed int."""
        return self._lib.dvs_builder_expr_array_size(self._b, ctypes.c_uint32(array_id))

    def expr_loop_index(self, level: int) -> int:
        """The index bound at *level* by the enclosing foreach or reduce."""
        return self._lib.dvs_builder_expr_loop_index(self._b, ctypes.c_uint32(level))

    def expr_elem(self, array_id: int, index: int) -> int:
        """Element *index* of array *array_id*; 0 when out of range."""
        return self._lib.dvs_builder_expr_elem(
            self._b, ctypes.c_uint32(array_id), ctypes.c_uint32(index))

    def expr_reduce(self, op: int, array_id: int, level: int, body: int) -> int:
        """*body* (indexed by :meth:`expr_loop_index` at *level*) folded with
        *op* (BIN_ADD, MUL, BAND, BOR or BXOR) over array *array_id*."""
        return self._lib.dvs_builder_expr_reduce(
            self._b, ctypes.c_int(op), ctypes.c_uint32(array_id),
            ctypes.c_uint32(level), ctypes.c_uint32(body))

    def foreach_begin(self, array_id: int, level: int) -> None:
        """Open a foreach over *array_id*: constraints added until
        :meth:`foreach_end` hold once per element."""
        if self._lib.dvs_builder_foreach_begin(
                self._b, ctypes.c_uint32(array_id), ctypes.c_uint32(level)) != 0:
            raise ValueError("foreach_begin: level %d is out of range or bound" % level)

    def foreach_end(self) -> None:
        """Close the innermost open foreach."""
        if self._lib.dvs_builder_foreach_end(self._b) != 0:
            raise ValueError("foreach_end: no foreach is open")

    def set_array_order(self, array_id: int, stage: int) -> None:
        """Put every element of array *array_id* in solve-order stage
        *stage* (0 to 65535), as :meth:`set_var_order`."""
        if not 0 <= stage <= 65535:
            raise ValueError("solve-order stage must be 0..65535, got %d" % stage)
        if self._lib.dvs_builder_set_array_order(
                self._b, ctypes.c_uint32(array_id), ctypes.c_uint16(stage)) != 0:
            raise ValueError("set_array_order: array %d is not declared" % array_id)

    def add_before(self, lhs: int, rhs: int) -> None:
        """``solve lhs before rhs``, at top level or in the open foreach (per
        element). Each end is an :meth:`expr_var` or :meth:`expr_elem`
        expression, or :func:`array_member` of an array (all its elements).
        The stages are computed when the problem is expanded for the call's
        sizes; a cycle among the actual variables fails that call with
        ``RANDOMIZE_ORDER_CYCLE``."""
        if self._lib.dvs_builder_add_before(
                self._b, ctypes.c_uint32(lhs), ctypes.c_uint32(rhs)) != 0:
            raise ValueError("add_before: an end is not a variable, an element "
                             "or a whole array")

    def add_dist(self, var_id: int, entries) -> int:
        """Give a variable a weighted distribution, like SystemVerilog's ``dist``.

        Args:
            var_id: The variable.
            entries: Sequence of dicts with keys ``lo``, ``hi`` and
                ``weight``, and optionally ``is_per_value``. The range
                ``lo``..``hi`` is chosen in proportion to ``weight``. With
                ``is_per_value`` true (the default, SystemVerilog ``:=``) every
                value in the range has that weight; false (``:/``) spreads the
                weight across the range.
        """
        from .problem import DistEntry
        arr = (DistEntry * len(entries))()
        for i, e in enumerate(entries):
            arr[i].lo = e["lo"]
            arr[i].hi = e["hi"]
            arr[i].weight = e["weight"]
            arr[i].is_per_value = 1 if e.get("is_per_value", True) else 0
        ref = self._lib.dvs_builder_add_dist(
            self._b,
            ctypes.c_uint32(var_id),
            ctypes.c_uint32(len(entries)),
            arr,
        )
        if ref == EXPR_NULL:
            raise RuntimeError("dvs_builder_add_dist returned EXPR_NULL")
        return ref

    @staticmethod
    def _dist_entries_ex(entries):
        from .problem import DistEntryEx
        arr = (DistEntryEx * max(1, len(entries)))()
        for i, e in enumerate(entries):
            arr[i].lo = e["lo"]
            arr[i].hi = e.get("hi", e["lo"])
            arr[i].weight = e["weight"]
            arr[i].is_per_value = 1 if e.get("is_per_value", True) else 0
        return arr

    def add_dist_ex(self, var_id: int, entries, guard: int = EXPR_NULL) -> int:
        """A distribution evaluated on each call (``dvs_builder_add_dist_ex``):
        like :meth:`add_dist`, but ``lo``, ``hi`` (default ``lo``) and
        ``weight`` of each entry are expressions, and it holds only when
        ``guard`` (an expression; EXPR_NULL: always) is nonzero. They may read
        STATE variables, and RAND variables solved in an earlier solve-order
        stage than ``var_id`` (or in none: then they are solved first)."""
        ref = self._lib.dvs_builder_add_dist_ex(
            self._b, ctypes.c_uint32(var_id), ctypes.c_uint32(guard),
            ctypes.c_uint32(len(entries)), self._dist_entries_ex(entries))
        if ref == EXPR_NULL:
            raise RuntimeError("dvs_builder_add_dist_ex returned EXPR_NULL")
        return ref

    def add_dist_elem_ex(self, array_id: int, index: int, entries,
                         guard: int = EXPR_NULL) -> int:
        """:meth:`add_dist_ex` on element ``index`` (an expression) of
        ``array_id``, in a foreach body (``dvs_builder_add_dist_elem_ex``)."""
        ref = self._lib.dvs_builder_add_dist_elem_ex(
            self._b, ctypes.c_uint32(array_id), ctypes.c_uint32(index),
            ctypes.c_uint32(guard), ctypes.c_uint32(len(entries)),
            self._dist_entries_ex(entries))
        if ref == EXPR_NULL:
            raise RuntimeError("dvs_builder_add_dist_elem_ex returned EXPR_NULL")
        return ref

    def set_explicit(self) -> None:
        """Mark the problem EXPLICIT (``dvs_builder_set_explicit``): every
        operator's operands already have its width and signedness, as a
        Verilator-written problem's do."""
        self._lib.dvs_builder_set_explicit(self._b)

    def set_soft_iter(self) -> None:
        """Give each instance of a soft constraint in a foreach a priority of
        its own, in iteration order, later iterations preferred
        (``dvs_builder_set_soft_iter``, IEEE 1800-2023 18.5.13.1)."""
        self._lib.dvs_builder_set_soft_iter(self._b)

    def expr_sv_cast(self, operand: int, from_bits: int, to_bits: int,
                     sign_extend: bool = False, dst_signed: bool = False) -> int:
        """The conversion of an EXPLICIT problem (``dvs_builder_expr_sv_cast``):
        the low ``from_bits`` bits of ``operand``, extended to ``to_bits`` (by
        sign when ``sign_extend``), read signed when ``dst_signed``."""
        return self._lib.dvs_builder_expr_sv_cast(
            self._b, ctypes.c_uint32(operand), ctypes.c_uint32(from_bits),
            ctypes.c_uint32(to_bits), ctypes.c_uint8(1 if sign_extend else 0),
            ctypes.c_uint8(1 if dst_signed else 0))

    def validate(self) -> Tuple[bool, str]:
        """``dvs_problem_validate`` of the finalized problem: ``(ok, why)``."""
        buf, _ = self.finalize()
        why = ctypes.create_string_buffer(512)
        rc = self._lib.dvs_problem_validate(buf, why, len(why))
        return rc == 0, why.value.decode()


def array_member(array_id: int) -> int:
    """All the elements of array *array_id*, as an end of
    :meth:`SolveProblemBuilder.add_before` (``DVS_ARRAY_MEMBER``)."""
    return 0x80000000 | array_id
