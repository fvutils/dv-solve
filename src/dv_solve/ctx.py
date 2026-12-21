"""Python wrapper for the C SolveCtx (solver session) API.

Usage::

    sp = SolveProblem()
    # ... add vars / constraints ...
    with SolveCtx(sp) as ctx:
        result = ctx.solve(seed=42)
        if result == SOLVE_OK:
            x = ctx.get_value(0)
"""
from __future__ import annotations

import ctypes
import warnings
from typing import Optional

from .lib import _load_lib, _library_not_found_error

# ------------------------------------------------------------------ #
# dvs_result_t constants (must match dv_solve.h)                      #
# ------------------------------------------------------------------ #
SOLVE_OK      = 0
SOLVE_UNSAT   = 1
SOLVE_TIMEOUT = 2

MARK_NONE, MARK_ZERO, MARK_FIRST = 0, 1, 2
"""How a 0/1 variable is decided (:meth:`SolveCtx.set_mark`)."""

# dvs_solver_set_engine values (DVS_ENGINE_* in dv_solve.h)
ENGINES = {"auto": 0, "cdcl": 1, "bitblast": 2}


# ------------------------------------------------------------------ #
# SolveOpts ctypes struct. Must match dvs_solve_opts_t in dv_solve.h   #
# field for field (tests/unit/test_wide_watch.py checks it): the C     #
# side reads the whole struct, so a missing field is read from          #
# whatever memory follows.                                             #
# ------------------------------------------------------------------ #
class _SolveOpts(ctypes.Structure):
    _fields_ = [
        ("seed",           ctypes.c_uint64),
        ("max_conflicts",  ctypes.c_uint32),
        ("max_restarts",   ctypes.c_uint32),
        ("use_phase_save", ctypes.c_uint8),
        ("use_lcg",        ctypes.c_uint8),
        ("fair_pick",      ctypes.c_uint8),
        ("seq_pick",       ctypes.c_uint8),
        ("max_shave_iters", ctypes.c_uint32),
        ("time_limit_ms",  ctypes.c_uint32),
        ("canonical",      ctypes.c_uint8),
    ]


# Mirror DVS_COMPILE_UNSUPPORTED_WIDTH and DVS_COMPILE_BAD_VAR in dv_solve.h.
_COMPILE_UNSUPPORTED_WIDTH = -3
_COMPILE_BAD_VAR = -4


class CompileUnsatError(Exception):
    """The constraints were shown to be unsatisfiable while compiling.

    Raised by :class:`SolveCtx` when narrowing the variables' ranges already
    proves there is no solution, before any search. Treat it like a
    ``SOLVE_UNSAT`` result.
    """


class CapacityError(RuntimeError):
    """The context cannot hold more: an add or an instance ran into a hard
    limit of the engine (``DVS_COMPILE_NOMEM``: the propagator table, or
    memory). A caller growing a problem treats it as its size limit."""


class CompileIncompleteError(Exception):
    """One or more constraints use a form this engine cannot compile.

    Raised by :class:`SolveCtx` rather than silently ignoring the constraint.
    The message says how many constraints were affected. The remaining
    cases are mostly 64-bit expressions, such as ``>>`` of a signed 64-bit
    variable.
    """


class CompileUnsupportedError(CompileIncompleteError):
    """The problem is larger than the API supports.

    Expressions may nest up to 20000 deep, and an all-different constraint
    is over variables of up to 32 bits.

    A variable wider than 64 bits must be declared with no range (``lo`` 0,
    or ``-2**63`` when signed, and ``hi`` ``2**63 - 1``). It is solved by the
    CDCL engine when it is only compared (``== != < <= > >=``) with a
    constant or with another variable of its width, is the sum or difference
    of such variables, or is read and built only in pieces within 64-bit
    words (slices and concatenations), up to 4096 bits. Anything else on it,
    such as a product or a bitwise operator, raises this error: a context
    does not move such a problem to the bit-blaster, and ``engine="bitblast"``
    does not apply to it. The SMT-LIB2 front end (``dv-solve-smt2``) solves
    those shapes on the bit-blaster. Read a wide value with
    :meth:`SolveCtx.get_value_wide`.
    """


class SolveCtx:
    """A compiled problem, ready to solve.

    Create it from the buffer returned by
    :meth:`SolveProblemBuilder.finalize() <dv_solve.builder.SolveProblemBuilder.finalize>`,
    call :meth:`solve`, then read values with :meth:`get_value`. Call
    :meth:`reset` before solving again. Use it as a context manager (``with``)
    or call :meth:`destroy` to release its native memory promptly.

    Args:
        problem: The finalized problem buffer.
        ctx_buf_size: Ignored, and deprecated: the context grows as the
            problem needs.
        oracle: A :class:`dv_solve.oracle.Oracle` to check every answer with;
            by default the one set by :func:`dv_solve.oracle.set_default_oracle`,
            if any. ``False``: none.
        label: Names this context in the oracle's records.
        engine: ``"auto"`` (the default): the context solves on CDCL and
            moves to the bit-blast engine when CDCL cannot compile the
            problem whole or its search gives up (``dvs_solver_set_engine``).
            ``"cdcl"`` or ``"bitblast"`` fix it, for tests and benchmarks.

    Raises:
        CompileUnsatError: The constraints are provably unsatisfiable.
        CompileIncompleteError: A constraint could not be compiled.
        CompileUnsupportedError: The problem goes beyond a supported limit.
    """

    def __init__(self, problem: "SolveProblem", ctx_buf_size: Optional[int] = None,  # noqa: F821
                 oracle=None, label=None, engine: str = "auto") -> None:
        if ctx_buf_size is not None:
            warnings.warn("SolveCtx(ctx_buf_size=...) is ignored: the context "
                          "grows as the problem needs", DeprecationWarning, stacklevel=2)
        lib = _load_lib()
        if lib is None:
            raise _library_not_found_error()
        self._lib = lib

        # Keep the SolveProblem buffer alive for the lifetime of this context.
        # dvs_solver_compile does not fully copy it, so the compiled context (and
        # any later reset()+solve()) reads from this buffer. A cached/reused ctx
        # outlives the call that built it, so without this reference the buffer
        # would be collected and the ctx would read freed memory.
        self._problem = problem

        # The context takes its memory from malloc and grows as needed.
        self._ctx = None
        ctx = lib.dvs_solver_new(None)
        if ctx is None:
            raise MemoryError("dvs_solver_new failed")
        self._ctx = ctx  # c_void_p value
        if engine not in ENGINES:
            raise ValueError(f"engine must be one of {sorted(ENGINES)}")
        lib.dvs_solver_set_engine(ctx, ENGINES[engine])

        # The oracle check, attached before compile: it takes the problem from
        # the compile call.
        if oracle is None:
            from .oracle import get_default_oracle
            oracle = get_default_oracle()
        self._oracle = oracle or None
        if self._oracle is not None:
            self._oracle._attach(self, ctx, label)

        # Compile constraints from the problem into this context.
        # Accept either SolveProblem (has _sp) or raw ctypes buffer
        sp_ptr = getattr(problem, "_sp", None)
        if sp_ptr is None:
            # Raw ctypes buffer -- cast to void pointer
            sp_ptr = ctypes.cast(problem, ctypes.c_void_p).value
        rc = lib.dvs_solver_compile(self._ctx, sp_ptr)
        if self._oracle is not None and rc != 0:
            # The context is about to be dropped without dvs_solver_destroy.
            oracle = self._oracle
            self._detach_oracle()
            if rc == -2:
                oracle._after()
        # Every error path below releases the context and NULLs self._ctx: the
        # half-constructed SolveCtx still exists (the exception unwinds out of
        # __init__) and will be garbage-collected, at which point __del__ ->
        # destroy() must NOT free it again.
        if rc == -2:
            self._drop_native()
            raise CompileUnsatError("Domain became empty during compile-time bound tightening")
        if rc == _COMPILE_UNSUPPORTED_WIDTH:
            self._drop_native()
            raise CompileUnsupportedError(
                "problem goes beyond a supported limit: a variable wider than "
                "64 bits with a declared range or used other than in "
                "comparisons, sums and differences or 64-bit slices, an "
                "expression wider than %d bits or nested more than 20000 "
                "deep, or an all-different over a variable wider than 32 "
                "bits" % self._lib.dvs_max_width()
            )
        if rc == _COMPILE_BAD_VAR:
            self._drop_native()
            raise ValueError(
                "variable ids must be 0..n-1, each declared once with add_var, "
                "and every variable an expression names must be declared"
            )
        if rc < 0:
            self._drop_native()
            raise RuntimeError(f"dvs_solver_compile failed (rc={rc})")
        if rc > 0:
            self._drop_native()
            raise CompileIncompleteError(
                f"{rc} constraint(s) could not be compiled natively"
            )

    def _drop_native(self) -> None:
        self._lib.dvs_solver_free(self._ctx)
        self._ctx = None

    # ------------------------------------------------------------------ #
    # Context manager support                                              #
    # ------------------------------------------------------------------ #

    def __enter__(self) -> "SolveCtx":
        return self

    def __exit__(self, *_) -> None:
        self.destroy()

    def __del__(self) -> None:
        # Free native resources if the ctx is dropped without an explicit
        # destroy()/context-manager exit (e.g. a long-lived cached ctx whose
        # owner is garbage-collected).
        try:
            self.destroy()
        except Exception:
            pass

    def _detach_oracle(self) -> None:
        if getattr(self, "_oracle", None) is not None:
            self._oracle._detach(self, self._ctx)
            self._oracle = None

    def destroy(self) -> None:
        """Release the native memory. Also called when the context is garbage-collected."""
        if getattr(self, "_ctx", None) is not None:
            self._detach_oracle()
            self._drop_native()

    # ------------------------------------------------------------------ #
    # Solve API                                                            #
    # ------------------------------------------------------------------ #

    def solve(
        self,
        seed: int = 0,
        max_conflicts: int = 0,
        max_restarts: int = 0,
        use_phase_save: bool = False,
        max_shave_iters: int = 0,
        fair_pick: bool = False,
        time_limit_ms: int = 0,
        use_lcg: bool = False,
        seq_pick: bool = False,
    ) -> int:
        """Search for a solution.

        Returns:
            ``SOLVE_OK`` (a solution was found), ``SOLVE_UNSAT`` (none exists)
            or ``SOLVE_TIMEOUT`` (the search gave up; the problem may or may
            not have a solution).

        Args:
            seed: Selects which solution is returned. The same seed gives the
                same solution.
            max_conflicts: The restart unit: the search restarts after
                ``luby(i) * max_conflicts`` conflicts (0: 100). It is NOT a
                total budget -- a large value means the search hardly ever
                restarts, which makes heavy-tailed problems slower, not
                bounded.
            max_restarts: Give up (``SOLVE_TIMEOUT``) after this many
                restarts (0: 10000). This, with ``max_conflicts``, is the
                deterministic bound on one solve.
            time_limit_ms: Work bound on this solve, in milliseconds of the
                reference machine (0: the ``DV_CDCL_TIME_LIMIT`` environment
                default, in seconds, 10). Counted in propagator firings and
                conflicts, never by the clock, so where a solve stops does not
                depend on the machine.
            use_lcg: Learn clauses from conflicts (lazy clause generation)
                and backjump, instead of backtracking chronologically. Much
                faster on problems whose conflicts come from early decisions.
                A :meth:`restore` to a checkpoint taken before any learning
                forgets everything learnt, so a reused context still solves
                exactly as a fresh one.
            use_phase_save: Search tuning; leave at the default.
            max_shave_iters: Search tuning; leave at the default.
            fair_pick: See below.
            seq_pick: With ``fair_pick``, draw variables one at a time in
                search order instead of uniformly over solutions. For a
                solve order (``solve x before y``), whose distribution is
                defined by that sequence.

        ``fair_pick`` selects the decision-variable tie-break: ``False`` (fast)
        uses deterministic MRV and finds *a* solution quickly; ``True``
        (uniform) breaks ties randomly so the solution distribution has uniform
        marginals / full coverage — the right mode for constrained-random
        stimulus generation.
        """
        opts = _SolveOpts(
            seed=seed,
            max_conflicts=max_conflicts,
            max_restarts=max_restarts,
            use_phase_save=1 if use_phase_save else 0,
            fair_pick=1 if fair_pick else 0,
            max_shave_iters=max_shave_iters,
            time_limit_ms=time_limit_ms,
            use_lcg=1 if use_lcg else 0,
            seq_pick=1 if seq_pick else 0,
        )
        rc = self._lib.dvs_solver_solve(self._ctx, ctypes.byref(opts))
        if self._oracle is not None:
            self._oracle._after()
        return rc

    def reset(self) -> None:
        """Clear the previous solution so :meth:`solve` can run again."""
        self._lib.dvs_solver_reset(self._ctx)

    def solve_n(
        self,
        n: int,
        var_ids: "ctypes.Array[ctypes.c_uint32]",
        n_vars: int,
        base_seed: int = 1,
        max_shave_iters: int = 0,
    ) -> "tuple[int, list[list[int]]]":
        """Run *n* independent solves, resetting between each.

        Returns ``(n_ok, solutions)`` where *solutions* is a list of
        ``n_ok`` value-lists (one per successful solve, each containing
        the values of *var_ids* in order).

        This keeps the entire loop in Python/ctypes but avoids rebuilding
        the SolveProblem and SolveCtx on each iteration.
        """
        out = (ctypes.c_int64 * (n * n_vars))()
        n_ok = self._lib.dvs_solver_solve_n(
            self._ctx, n, n_vars, var_ids, out,
            base_seed, max_shave_iters,
        )
        solutions: list[list[int]] = []
        for i in range(n_ok):
            row = out[i * n_vars : (i + 1) * n_vars]
            solutions.append(list(row))
        return n_ok, solutions

    def add_constraint(self, aux_problem, guard: Optional[int] = None) -> int:
        """Add constraints from an auxiliary SolveProblem to this context.

        New variables it declares are numbered from :attr:`n_vars`.

        With *guard*, a 0/1 variable the context has, every constraint holds
        only when *guard* is 1, and one that cannot hold makes *guard* 0
        rather than the problem unsat. The variables the problem declares
        form a group whose presence is *guard*: a member is decided only
        once *guard* is 1, and is fixed to its lower bound when *guard* is 0.
        The search tries a presence variable at 0 first, so a group nothing
        requires ends absent. Constrain members only through guarded adds of
        their group. A guarded problem may not have soft constraints,
        distributions or all-different constraints (-7); a *guard* that is
        not a variable with a domain in [0, 1] is -4.

        Returns 0 on success, -1 if capacity exceeded, -2 if UNSAT, -3 for
        an unsupported width, -4 for an undeclared variable or one numbered
        below :attr:`n_vars` that the problem did not declare, -7 for a
        distribution with expressions, or a positive count of constraints that could not be compiled.
        Soft constraints and distributions of the problem are kept, as at
        compile.
        """
        sp_ptr = getattr(aux_problem, "_sp", None)
        if sp_ptr is None:
            sp_ptr = ctypes.cast(aux_problem, ctypes.c_void_p).value
        if guard is not None:
            return self._lib.dvs_solver_add_constraint_guarded(self._ctx, sp_ptr, guard)
        return self._lib.dvs_solver_add_constraint(self._ctx, sp_ptr)

    def mark_first(self, var_id: int) -> int:
        """Decide the 0/1 variable *var_id* before every unmarked one, trying
        0 first (``dvs_solver_mark_first``). Returns 0, or -4 if it is not a
        0/1 variable of the context."""
        return self._lib.dvs_solver_mark_first(self._ctx, var_id)

    def set_mark(self, var_id: int, mark: int) -> int:
        """How the 0/1 variable *var_id*, which is no group's presence, is
        decided (``dvs_solver_set_mark``): :data:`MARK_NONE`,
        :data:`MARK_ZERO` (tried 0 first) or :data:`MARK_FIRST` (as
        :meth:`mark_first`). Returns 0, or -4 for a bad id or mark."""
        return self._lib.dvs_solver_set_mark(self._ctx, var_id, mark)

    def add_template(self, problem) -> int:
        """Keep *problem*, a SolveProblem over its own variables 0..n-1, as a
        template that :meth:`instantiate` copies onto fresh variables.

        Returns the template id (>= 0), or a negative code: -7 if it has
        soft constraints, distributions, all-different constraints, arrays
        or solve-before edges, -4 if its variables are not 0..n-1.
        """
        sp_ptr = getattr(problem, "_sp", None)
        if sp_ptr is None:
            sp_ptr = ctypes.cast(problem, ctypes.c_void_p).value
        return self._lib.dvs_solver_add_template(self._ctx, sp_ptr)

    def template_n_vars(self, tid: int) -> int:
        """The number of variables of template *tid* (0 if there is none)."""
        return self._lib.dvs_template_n_vars(self._ctx, tid)

    def instantiate(self, tid: int):
        """Add an instance of template *tid*: a 0/1 presence variable ``e``
        and the template's variables at ``base..base+n-1``, constrained as
        the template says while ``e`` is 1 (a group, as with a guarded
        :meth:`add_constraint`).

        Returns ``(e, base)``; raises ``RuntimeError`` with the add's code if
        it fails. A restore of an earlier checkpoint removes the instance.
        """
        e, base = ctypes.c_uint32(), ctypes.c_uint32()
        rc = self._lib.dvs_solver_instantiate(self._ctx, tid, ctypes.byref(e),
                                              ctypes.byref(base))
        if rc == -1:
            raise CapacityError(f"instantiate({tid}): the context is full")
        if rc != 0:
            raise RuntimeError(f"instantiate({tid}): {rc}")
        return e.value, base.value

    def add_reach(self, layers, labels, states, edges) -> int:
        """Constrain a chain of layers to a path in an explicit graph.

        *layers* is a list of L lists of F variable ids (layer k's fields),
        *labels* a list of L - 1 variable ids (step k's label), *states* a
        list of N tuples of F values and *edges* a list of
        ``(from_state, label, to_state)`` (indices into *states*). A step
        that may stay put needs an edge ``(s, l, s)``. See
        ``dvs_solver_add_reach``.

        Returns 0, -2 if it conflicts at once, -1 on a bad argument.
        """
        L = len(layers)
        F = len(layers[0]) if layers else 0
        if any(len(l) != F for l in layers) or len(labels) != L - 1:
            return -1
        U32, I64 = ctypes.c_uint32, ctypes.c_int64
        lv = (U32 * (L * F))(*[v for l in layers for v in l])
        av = (U32 * max(1, L - 1))(*labels)
        st = (I64 * max(1, len(states) * F))(*[x for s in states for x in s])
        E = len(edges)
        ef = (U32 * max(1, E))(*[e[0] for e in edges])
        el = (I64 * max(1, E))(*[e[1] for e in edges])
        et = (U32 * max(1, E))(*[e[2] for e in edges])
        return self._lib.dvs_solver_add_reach(self._ctx, L, F, lv, av, len(states), st,
                                              E, ef, el, et)

    def enumerate(self, var_ids, max_sols: int = 4096, seed: int = 1,
                  max_restarts: int = 1000):
        """Every distinct tuple of values of *var_ids* (1 to 16 variables)
        over the solutions, as the context stands (pins included). The
        context is left as it was. See ``dvs_solver_enumerate``.

        Returns a list of tuples; raises ``RuntimeError`` if a solve gave up
        (-2), there are more than *max_sols* (-3), or on a bad argument.
        """
        n = len(var_ids)
        ids = (ctypes.c_uint32 * max(1, n))(*var_ids)
        out = (ctypes.c_int64 * max(1, n * max_sols))()
        rc = self._lib.dvs_solver_enumerate(self._ctx, n, ids, max_sols, out,
                                            seed & ((1 << 64) - 1), max_restarts)
        if rc < 0:
            raise RuntimeError("dvs_solver_enumerate failed (%d)" % rc)
        return [tuple(out[r * n:(r + 1) * n]) for r in range(rc)]

    def pin(self, var_id: int, value: int) -> bool:
        """Fix *var_id* to *value* for the next solve, and propagate.

        Returns False if the pin conflicts with what is already known (the
        value is outside the variable's current domain, or propagation fails).
        With soft constraints a conflict is left to :meth:`solve`, which
        relaxes them, so the pin is accepted.
        A pin lasts until :meth:`restore` to a checkpoint taken before it, or
        :meth:`reset`; :meth:`solve` does not clear it. The incremental
        pattern: ``cp = checkpoint(); pin(...); solve(); ...; restore(cp)``.
        """
        return self._lib.dvs_solver_pin_var(self._ctx, var_id, value) == 0

    def checkpoint(self) -> int:
        """Save solver state; returns checkpoint index."""
        return self._lib.dvs_solver_checkpoint(self._ctx)

    def restore(self, cp: int) -> None:
        """Restore solver state to checkpoint *cp*."""
        self._lib.dvs_solver_restore(self._ctx, ctypes.c_uint32(cp))

    def propagate_only(self) -> int:
        """Run propagation to fixpoint without search.

        Returns PROP_OK (0) on fixpoint, PROP_CONFLICT (1) if UNSAT.
        Useful for fast feasibility checks without full solve.
        """
        return self._lib.dvs_solver_propagate_only(self._ctx)

    def check_unsat(self) -> bool:
        """Return True iff the current constraint set has no satisfying assignment.

        Calls ``propagate_only()`` first; if propagation detects a conflict the
        function returns ``True`` immediately without entering CDCL search.
        Falls through to ``solve()`` only when propagation is inconclusive
        (domains are non-empty but not fully fixed).

        This is the key primitive for the ODC analysis engine: repeated
        checkpoint → add_cube_constraint → check_unsat → restore queries can
        determine whether a candidate cube is disjoint from an observability
        region without any CDCL overhead for the common (propagation-decisive)
        case.
        """
        result = self._lib.dvs_solver_propagate_only(self._ctx)
        if result == 1:   # PROP_CONFLICT
            return True
        if result == 0:   # PROP_OK / all domains fixed → check if SAT
            return self._lib.dvs_solver_solve(self._ctx, ctypes.byref(_SolveOpts())) == SOLVE_UNSAT
        # Unexpected return code — fall back to solve()
        return self._lib.dvs_solver_solve(self._ctx, ctypes.byref(_SolveOpts())) == SOLVE_UNSAT

    def optimize(
        self,
        obj_var: int,
        minimize: bool = True,
        lo: int = 0,
        hi: int = 0x7FFF_FFFF,
    ) -> "Optional[int]":
        """Find the optimal value of *obj_var* subject to current constraints.

        Uses binary search over ``solve()`` calls (no native optimize needed).
        Returns the optimal integer value, or ``None`` if the problem is UNSAT.

        Args:
            obj_var:  Variable ID to optimise.
            minimize: If True, minimise; if False, maximise.
            lo:       Lower bound for binary search (inclusive).
            hi:       Upper bound for binary search (inclusive).
        """
        # Quick feasibility check first.
        cp = self.checkpoint()
        test_result = self._lib.dvs_solver_solve(self._ctx, ctypes.byref(_SolveOpts()))
        self.restore(cp)
        if test_result == SOLVE_UNSAT:
            return None

        if minimize:
            best = self.get_value(obj_var)  # any feasible solution is an upper bound
            lo_cur = lo
            while lo_cur < best:
                mid = (lo_cur + best) // 2
                cp2 = self.checkpoint()
                # Add constraint obj_var <= mid
                from .problem import SolveProblem, BIN_LTE
                aux = SolveProblem()
                v = aux.add_var(obj_var, width=32, is_signed=False, lo=lo, hi=mid)
                e_v = aux.expr_var(obj_var)
                e_mid = aux.expr_const(mid)
                aux.add_constraint(aux.expr_binary(BIN_LTE, e_v, e_mid))
                rc = self.add_constraint(aux)
                if rc == -2:  # UNSAT
                    self.restore(cp2)
                    lo_cur = mid + 1
                else:
                    r = self._lib.dvs_solver_solve(self._ctx, ctypes.byref(_SolveOpts()))
                    if r == SOLVE_OK:
                        best = self.get_value(obj_var)
                        self.restore(cp2)
                    else:
                        self.restore(cp2)
                        lo_cur = mid + 1
            return best
        else:
            # Maximise: symmetric, search from hi down.
            best = self.get_value(obj_var)
            hi_cur = hi
            while best < hi_cur:
                mid = (best + 1 + hi_cur) // 2
                cp2 = self.checkpoint()
                from .problem import SolveProblem, BIN_GTE
                aux = SolveProblem()
                v = aux.add_var(obj_var, width=32, is_signed=False, lo=mid, hi=hi)
                e_v = aux.expr_var(obj_var)
                e_mid = aux.expr_const(mid)
                aux.add_constraint(aux.expr_binary(BIN_GTE, e_v, e_mid))
                rc = self.add_constraint(aux)
                if rc == -2:
                    self.restore(cp2)
                    hi_cur = mid - 1
                else:
                    r = self._lib.dvs_solver_solve(self._ctx, ctypes.byref(_SolveOpts()))
                    if r == SOLVE_OK:
                        best = self.get_value(obj_var)
                        self.restore(cp2)
                    else:
                        self.restore(cp2)
                        hi_cur = mid - 1
            return best

    @property
    def n_vars(self) -> int:
        """The number of variables in the context, including those the
        compile made for itself. A problem passed to :meth:`add_constraint`
        numbers its new variables from here."""
        return self._lib.dvs_solver_n_vars(self._ctx)

    @property
    def engine(self) -> str:
        """The engine the context solves on now: ``"cdcl"`` or ``"bitblast"``."""
        n = self._lib.dvs_solver_engine(self._ctx)
        return {v: k for k, v in ENGINES.items()}[n]

    def get_value(self, var_id: int) -> int:
        """The value of variable ``var_id`` in the last solution.

        Only meaningful after :meth:`solve` returned ``SOLVE_OK``.
        """
        # No ctypes.c_uint32(var_id) here: argtypes already declares c_uint32, so
        # ctypes converts a plain Python int itself. Constructing the wrapper was
        # ~18% of the cost of this call, which runs once per field per solve.
        return self._lib.dvs_solver_get_value(self._ctx, var_id)

    def get_value_wide(self, var_id: int, width: int, is_signed: bool = False) -> int:
        """The value of variable ``var_id``, declared ``width`` bits wide, in
        the last solution, at any width. :meth:`get_value` gives only the low
        64 bits of a variable wider than that.

        Returns the bit pattern as an unsigned int, or, with ``is_signed``,
        read as two's complement at ``width``. Only meaningful after
        :meth:`solve` returned ``SOLVE_OK``.
        """
        if width < 1:
            raise ValueError("width must be at least 1")
        if not hasattr(self._lib, "dvs_solver_get_value_wide"):
            raise RuntimeError("the loaded libdv_solve has no dvs_solver_get_value_wide")
        n = (width + 63) // 64
        limbs = (ctypes.c_uint64 * n)()
        if self._lib.dvs_solver_get_value_wide(self._ctx, var_id, limbs, n) != 0:
            raise ValueError("no variable %d in this context" % var_id)
        v = 0
        for i in reversed(range(n)):
            v = (v << 64) | limbs[i]
        v &= (1 << width) - 1
        if is_signed and v >> (width - 1):
            v -= 1 << width
        return v

    def get_values(self, ids_arr, out_arr, n: int) -> None:
        """Bulk readback: write the solved values of ``ids_arr[0:n]`` into
        ``out_arr[0:n]`` in a single FFI call.

        Both arrays are **caller-owned and caller-allocated** — a ``c_uint32*n``
        and a ``c_int64*n`` — so a caller that reads back the same var-id list
        every solve allocates nothing per solve. That is the entire point: the
        per-element ``get_value`` loop was 28.8% of a warm 128-element
        randomize().

        Values are only meaningful after a solve that returned ``SOLVE_OK``, and
        only for variables that fit in an int64 — a >64-bit variable must use the
        wide reader instead.
        """
        self._lib.dvs_solver_get_values(self._ctx, n, ids_arr, out_arr)

    def validate_model(self) -> int:
        """Re-evaluate every constraint in the problem against the current
        assignment. Returns the number of violations; 0 means the model
        satisfies every constraint the evaluator can check.

        This is the post-solve net for the class of bug where a constraint is
        dropped at compile time and the search then satisfies only what it was
        given. `SolveCtx` raises `CompileIncompleteError` rather than dropping
        anything, so a violation here means a *mis*-compiled constraint rather
        than a missing one -- which is the harder failure to notice, since
        nothing reports it.

        Constructs the evaluator cannot handle (arrays, sums, countones, clog2,
        in_set, in_range) are skipped, so a 0 is not a proof of correctness
        over a problem built from those.

        Call only after a solve that returned SOLVE_OK.
        """
        sp_ptr = getattr(self._problem, "_sp", None)
        if sp_ptr is None:
            sp_ptr = ctypes.cast(self._problem, ctypes.c_void_p).value
        return self._lib.dvs_solver_validate_model(self._ctx, sp_ptr, None)
