"""Demands and growth over templates (scenario-shapes design 4.3, steps
G1c and G1d, Stage A).

An :class:`Arrangement` holds, in one :class:`~dv_solve.ctx.SolveCtx`:

- templates (:meth:`Arrangement.template`) with named output and input
  ports, each a list of the template's variables, and for each input port
  the template outputs that may serve it (its candidates);
- demands (:meth:`Arrangement.demand`): leaves that one supplier must
  match. Each demand has binding literals, one per supplier offered to it:
  an object with fixed values or variables (``offers=``), or an
  instance's output port. ``b -> leaves == supplier`` and ``b ->``
  the supplier's presence.

:meth:`Arrangement.solve` grows the problem between solves. A demand that
can grow has a GROW literal ``g``, decided before every other variable and
tried 0 first (``SolveCtx.mark_first``): the demand is ``sum(b) + g == 1``. A solution with ``g == 1`` means no supplier
offered so far served it on that branch, and ``g`` is the place to grow:
one instance of each template that may serve it is added, each instance's
inputs becoming demands in turn, and ``g`` then means ``sum(new b) == g``.
A solution with every unspent ``g`` at 0 is a solution of the problem.

Growth is by LEVEL (the default, ``growth="levels"``): the scenario's
demands are level 0, an instance at level L+1 serves a demand at level L,
and its inputs are demands at level L+1. When a demand at the deepest
level grows, the next level is added whole: one instance of each template
that a demand there may extend, offered to every one of them. An instance
serves at most one demand. So a round adds a level, not a path, and the
first solution has the fewest levels there are: the shortest chains (owner
ruling, scenario-shapes design 9, question 8). A demand above the deepest
level that still grows (two demands of a level want one template) gets
instances of its own at the next level, once. ``growth="path"`` is G1d's:
it grows only the demands a solution names, one instance of each template
per demand, so it follows one path per round and its chains are long.
With ``max_levels`` set, level growth stops there and returns
:data:`SOLVE_DEEPER`; the caller then grows by path in a context of its
own. By default there is no level cap: the instance ``limit`` bounds it.

**Reach.** Templates and demands may declare the range of their port
variables (``ranges``). With them the arrangement keeps, per depth k, the
interval each output leaf of each template can take in a chain of at most
k levels (``_reach``): a template's output hull given its input ports'
hulls, each the union of its candidates' hulls one level up and of the
offers. The hulls are over-approximations, found by binary search on the
template's own problem, so what they exclude is excluded. They serve three
ends, each sound. (1) A depth whose hulls exclude the scenario's demand
cannot close a chain, and is built without asking the solver. (2) Once the
hulls stop growing (the fixpoint) and still exclude the demand, nothing can
serve it at any depth: ``SOLVE_UNSAT``, with ``unsat_reach`` saying which
leaf and what the templates reach. (3) In every solve, each demand that
is served (its grow literal 0) is bounded by the hull of the levels left
to it, which lets the solver walk a long chain by propagation rather than
search: before, an instance's constraints held only once its presence was
decided, so nothing bounded a demand by what its suppliers could give
(scenario-shapes design 9, "what shortest means"). A leaf with no range
has no hull and prunes nothing.

The ``g`` set to 1 is a correction set, not the failed-assumption core the
design names in 4.3: it says where growth lets the problem be satisfied,
and needs no assumption levels in the search. Each demand grows once. A
second instance of the same template would offer the demand nothing the
first does not, since a buffer may have any number of consumers. A problem
unsat with every ``g`` free is unsat at any size: growth only adds options
to a demand that ``g`` already frees. Growth stops at ``limit`` instances,
and a demand that would pass it has its ``g`` pinned 0. An unsat solve
after such a pin is :data:`SOLVE_LIMIT`.

With ``share`` (path growth only), a new instance's input demand is also offered every
earlier instance whose output fits it (LRM 14.4, Figure 5). Each instance
then has an order variable, and a binding orders its producer before its
consumer, so the arrangement stays acyclic. It is correct (the harness runs
it) but off by default and not for use yet: on bench/arrange_tree.py it
turns 12 ms at W = 8, d = 20 into a 10 s timeout at d = 10, as the search
tries bindings among interchangeable instances that only the order
variables refute (scenario-shapes design 9, question 1).
"""
from dataclasses import dataclass, field
from typing import Dict, List, Optional, Sequence, Tuple, Union

import ctypes

from .ctx import (MARK_NONE, MARK_ZERO, SOLVE_OK, SOLVE_TIMEOUT, SOLVE_UNSAT, CapacityError,
                  CompileUnsatError, SolveCtx)
from .problem import BIN_ADD, BIN_AND, BIN_EQ, BIN_GTE, BIN_LT, BIN_LTE, BIN_OR, SolveProblem

SOLVE_LIMIT = 3
"""The problem needs more instances than the limit allows (or none exist)."""

SOLVE_DEEPER = 4
"""Level growth found no solution within ``max_levels`` levels: the chain
is longer, and path growth, in a new context, is the cheaper way to it."""

TABLE_MIN = 16
"""A demand offered at least this many fixed objects binds them as one
table (:meth:`Arrangement._bind_table`), not one literal each: a pool
that keeps every object it ever had would otherwise make each solve grow
with the run."""

Port = Tuple[int, str]          # (template id, port name)


@dataclass
class Template:
    tid: int
    n_vars: int
    outputs: Dict[str, List[int]]
    inputs: Dict[str, List[int]]
    candidates: Dict[str, List[Port]] = field(default_factory=dict)
    #: input port -> the suppliers there are already, offered to every
    #: instance's demand on it (as :meth:`Arrangement.demand`'s *offers*)
    offers: Dict[str, list] = field(default_factory=dict)
    #: template var -> the value it has in every instance (a constant
    #: known only when arranging, so not in the template's problem)
    fixed: Dict[int, int] = field(default_factory=dict)
    #: the problem, kept for the reach hulls (a SolveProblem or its buffer)
    problem: object = None
    #: template var -> its declared (lo, hi); a port leaf without one has
    #: no hull
    ranges: Dict[int, Tuple[int, int]] = field(default_factory=dict)


Interval = Optional[Tuple[int, int]]     # None: unbounded (no range known)
Hull = Optional[List[Interval]]          # None: nothing reaches the port


@dataclass
class Instance:
    index: int
    tid: int
    presence: int
    base: int
    order: Optional[int]
    serves: Optional[int]       # the demand it was grown for (None: a level's)
    level: int = 1
    inputs: Dict[str, int] = field(default_factory=dict)   # port -> demand

    def var(self, i: int) -> int:
        """The context variable of the template's variable *i*."""
        return self.base + i


@dataclass
class Binding:
    lit: int
    demand: int
    supplier: Union[int, Tuple[str, int]]   # an instance index, or ("offer", k)


@dataclass
class Demand:
    index: int
    leaves: List[int]
    owner: Optional[int]        # instance index, or None for the scenario's
    extends: List[Port]
    exactly_one: bool
    bindings: List[int] = field(default_factory=list)      # Binding indices
    grow: Optional[int] = None
    grown: bool = False
    capped: bool = False
    level: int = 0
    #: leaf -> its declared (lo, hi), where known (the scenario's demand)
    ranges: Dict[int, Tuple[int, int]] = field(default_factory=dict)
    #: offers fixed in every leaf, as intervals (an offer with a variable
    #: leaf makes the port's hull unbounded)
    offer_hulls: List[Optional[List[Interval]]] = field(default_factory=list)


class Arrangement:
    """Templates, demands and growth in one context (see the module)."""

    def __init__(self, ctx: SolveCtx, limit: int = 64, share: bool = False,
                 order_width: int = 16, growth: str = "levels",
                 short_restarts: int = 1, max_levels: Optional[int] = None):
        if growth not in ("levels", "path"):
            raise ValueError(growth)
        if share and growth != "path":
            raise ValueError("share is for path growth")
        self.ctx = ctx
        self.limit = limit
        self.share = share
        self.levels = growth == "levels"
        self.short_restarts = short_restarts
        self.max_levels = max_levels
        #: the last solution's values, by context variable (``get_value``)
        self.values: Dict[int, int] = {}
        #: the reach hulls: ``_reach[k][tid]`` is output port -> Hull for a
        #: chain of at most k levels (None: the template cannot be present)
        self._reach: List[Dict[int, Dict[str, Hull]]] = []
        self._tctx: Dict[int, SolveCtx] = {}     # tid -> its own context
        self._offer_split: Dict[Port, tuple] = {}   # (tid, port) -> _split_offers
        self._tables: Dict[int, tuple] = {}       # id(table) -> (table, groups, rows)
        self._hull_memo: Dict[tuple, Dict[str, Hull]] = {}
        self._scratch = SolveProblem()           # one bound at a time (_range_sp)
        self._demand_hull: Dict[int, Optional[List[Interval]]] = {}
        #: the depth at which the hulls stopped growing, once they have
        self.fixpoint: Optional[int] = None
        #: set when solve() answered SOLVE_UNSAT from the hulls: (demand
        #: index, leaf position, the demand's interval, {tid: interval it
        #: reaches, or None when it never serves the demand})
        self.unsat_reach: Optional[tuple] = None
        self._excluded: Optional[tuple] = None   # the latest depth's exclusion
        #: set when growth stopped because the context could hold no more
        self.full = False
        #: rounds that took no solve, the hulls excluding the demand at
        #: their depth (depth 0, nothing built, counts)
        self.skipped = 0
        #: levels whose "a solution in the levels built?" solve ran out of
        #: its short budget: a chain found after one may not be the shortest
        self.short_timeouts = 0
        #: the mark before the pruned levels, while they stand (_try_pruned)
        self._pruned: Optional[tuple] = None
        self._pruned_done = False
        #: set when the pruned levels closed the chain: how many instances
        #: the full levels would have held instead
        self.pruned_from: Optional[int] = None
        self.built = 0                  # levels of shared instances so far
        self.level: Dict[Tuple[int, int], Tuple[Instance, ...]] = {}     # (level, tid) ->
        self._free: Dict[int, int] = {}     # instance -> "serves none yet"
        self.order_hi = (1 << order_width) - 2      # roots' consumers are above
        self.order_width = order_width
        self.templates: List[Template] = []
        self.instances: List[Instance] = []
        self.demands: List[Demand] = []
        self.bindings: List[Binding] = []
        self.rounds = 0
        #: a demand found unsat when it was added: :meth:`solve` says so
        self.unsat = False

    # ------------------------------------------------------------ building
    def template(self, problem: SolveProblem, outputs: Dict[str, Sequence[int]] = None,
                 inputs: Dict[str, Sequence[int]] = None,
                 fixed: Dict[int, int] = None,
                 ranges: Dict[int, Tuple[int, int]] = None) -> int:
        """Register *problem* (over its variables 0..n-1) as a template with
        the given ports. *fixed*: template var -> the value it takes in every
        instance, so one problem serves contexts that differ only in such
        constants. *ranges*: template var -> its declared (lo, hi), for the
        port leaves whose reach the arrangement is to track (see the
        module). Returns its id."""
        tid = self.ctx.add_template(problem)
        if tid < 0:
            raise ValueError(f"template refused: {tid}")
        n = self.ctx.template_n_vars(tid)
        if any(not 0 <= i < n for i in (fixed or {})):
            raise ValueError(f"fixed var out of range: {sorted(fixed)}")
        self.templates.append(Template(tid, n,
                                       {k: list(v) for k, v in (outputs or {}).items()},
                                       {k: list(v) for k, v in (inputs or {}).items()},
                                       fixed=dict(fixed or {}), problem=problem,
                                       ranges=dict(ranges or {})))
        assert self.templates[tid].tid == tid
        return tid

    def candidates(self, tid: int, port: str, serving: Sequence[Port]) -> None:
        """The template output ports that may serve input *port* of *tid*."""
        t = self.templates[tid]
        if port not in t.inputs:
            raise KeyError(port)
        for st, sp in serving:
            if len(self.templates[st].outputs[sp]) != len(t.inputs[port]):
                raise ValueError(f"port {st}.{sp} does not fit {tid}.{port}")
        t.candidates[port] = list(serving)

    def offer(self, tid: int, port: str, offers: Sequence) -> None:
        """Suppliers there are already for input *port* of *tid*, offered to
        every instance's demand on it: each its leaves (:func:`value`s), in
        the port's order."""
        t = self.templates[tid]
        if port not in t.inputs:
            raise KeyError(port)
        t.offers[port] = [(list(o), None) for o in offers]
        self._offer_split.pop((tid, port), None)
        self._offer_split.pop(("hulls", tid, port), None)

    def fix(self, var: int, value: int) -> bool:
        """Fix context variable *var* to *value* for every solve (a pin
        that ``reset`` keeps). False if that is unsat at once."""
        try:
            self._pin(var, value)
        except _Unsat:
            return False
        return True

    def demand(self, leaves: Sequence[int], extends: Sequence[Port] = (),
               exactly_one: bool = True, offers: Sequence = (),
               ranges: Dict[int, Tuple[int, int]] = None) -> int:
        """A demand of the scenario: *leaves* (context variables) must equal
        one supplier's. *extends* are the template outputs that growth may
        add for it. *offers* are the suppliers there are already, each its
        leaves or ``(leaves, presence)``: a leaf is a context variable, or
        :func:`value` for a fixed value. *ranges*: leaf -> its declared
        (lo, hi), for the leaves whose reach is tracked. Returns the
        demand's index."""
        offs = [o if len(o) == 2 and not isinstance(o[0], int) else (o, None)
                for o in offers]
        try:
            return self._demand(list(leaves), None, None, list(extends), exactly_one, offs,
                                ranges=ranges)
        except _Unsat:
            # nothing can serve it (no supplier, no template): unsat at
            # any size, which solve() reports
            self.unsat = True
            return len(self.demands) - 1

    # ------------------------------------------------------------- solving
    def solve(self, **kw) -> int:
        """Solve, growing between solves (see the module). Keyword arguments
        go to :meth:`SolveCtx.solve`; ``use_lcg`` defaults on. Returns
        SOLVE_OK, SOLVE_UNSAT (unsat at any size), SOLVE_LIMIT, or the
        solve's own code."""
        kw.setdefault("use_lcg", True)
        if self.unsat:
            return SOLVE_UNSAT
        try:
            if self.levels:
                return self._solve_levels(kw)
            return self._solve_path(kw)
        except _Full:
            # the context can hold no more instances: the chain, if there
            # is one, needs more than fit (reported as the limit)
            self.full = True
            return SOLVE_LIMIT

    def _solve_path(self, kw) -> int:
        capped = False
        while True:
            self.ctx.reset()
            rc = self.ctx.solve(**kw)
            self.rounds += 1
            if rc != SOLVE_OK:
                return SOLVE_LIMIT if rc == SOLVE_UNSAT and capped else rc
            self._snapshot()
            need = [d for d in self.demands
                    if d.grow is not None and not d.grown and not d.capped
                    and self.values[d.grow] == 1]
            if not need:
                return SOLVE_OK
            self.ctx.reset()        # adds see the problem, not the solution
            try:
                for d in need:
                    if len(self.instances) + len(d.extends) > self.limit:
                        d.capped = capped = True
                        self._pin(d.grow, 0)
                    else:
                        self._grow(d)
            except _Unsat:
                # an add that is unsat at once: what grew cannot serve, or
                # the pin leaves nothing that can
                return SOLVE_LIMIT if capped else SOLVE_UNSAT

    def _solve_levels(self, kw) -> int:
        """Level growth (see the module), for the first ``max_levels``
        levels. Each round asks, in turn:

        1. Is there a solution in the levels built? Every ``g`` pinned 0,
           within ``short_restarts`` restarts: proving there is none can
           take a case split per level, as a demand is bounded by its
           suppliers only once their presence is decided. Out of budget,
           the round goes on, so a chain is the shortest the budget finds:
           exact where structure decides it, not always where values do.
        2. Does the next level help? The ``g`` of every demand above the
           deepest level pinned 0; those at the deepest level are tried 0
           first but not decided first, so a path that ends in one is no
           conflict. A solution with one at 1 adds the level (so does a
           solve out of budget); with none, it is the answer.
        3. Else, which demands need instances of their own? Every ``g``
           free: unsat is unsat at any size.

        A level costs a solve or two over every instance so far, so past
        ``max_levels`` this returns :data:`SOLVE_DEEPER`: a longer chain is
        cheaper grown by path, in a context of its own (grown within these
        levels, path growth loses the preference for closing a chain, and
        wanders).
        """
        capped = False
        get = self.get_value
        while True:
            if self.built == 0 and not self._pruned_done and not capped:
                rc = self._try_pruned()
                if rc is not None:
                    return rc
            live = [d for d in self.demands
                    if d.grow is not None and not d.grown and not d.capped]
            deep = [d for d in live if d.level >= self.built]
            above = [d for d in live if d.level < self.built]
            short = dict(kw, max_restarts=min(kw.get("max_restarts") or self.short_restarts,
                                              self.short_restarts))
            need = []
            closable = self._closable(self.built)
            if closable is False and deep and not capped:
                # the hulls exclude the scenario's demand at this depth:
                # no solve can close a chain, so build the next level (0),
                # unless the hulls have stopped growing: then nothing can,
                # at any depth (1)
                if self.fixpoint is not None and self.fixpoint <= self.built:
                    self.unsat_reach = self._excluded
                    return SOLVE_UNSAT
                self.skipped += 1
            else:
                rc = self._solve_with(live, short)                          # 1
                if rc == SOLVE_OK:
                    return SOLVE_OK
                if rc not in (SOLVE_UNSAT, SOLVE_TIMEOUT):
                    return rc
                self.short_timeouts += rc == SOLVE_TIMEOUT
                rc = self._solve_with(above, kw) if deep else SOLVE_UNSAT  # 2
                if rc == SOLVE_OK:
                    deep = [d for d in deep if get(d.grow) == 1]
                    if not deep:
                        return SOLVE_OK
                elif rc == SOLVE_TIMEOUT:
                    pass                # says nothing: a level deeper
                elif rc != SOLVE_UNSAT:
                    return rc
                else:
                    rc = self._solve_with([], kw)                           # 3
                    if rc != SOLVE_OK:
                        if self._pruned is not None:
                            self._unprune()     # the pruned levels say nothing
                            continue
                        return SOLVE_LIMIT if rc == SOLVE_UNSAT and capped else rc
                    need = [d for d in above if get(d.grow) == 1]
                    deep = [d for d in deep if get(d.grow) == 1]
                    if not need and not deep:
                        return SOLVE_OK
            if self._pruned is not None:
                # the pruned levels did not close at their depth (a hull is
                # an over-approximation): back to nothing built, and grow
                # the full levels
                self._unprune()
                continue
            if deep and self.max_levels is not None and self.built >= self.max_levels:
                return SOLVE_DEEPER
            self.ctx.reset()        # adds see the problem, not the solution
            try:
                if deep:
                    if len(self.instances) + len(self._level_templates(self.built)) \
                            > self.limit:
                        for d in deep:
                            d.capped = capped = True
                            self._pin(d.grow, 0)
                    else:
                        self._build_level()
                for d in need:
                    if len(self.instances) + len(d.extends) > self.limit:
                        d.capped = capped = True
                        self._pin(d.grow, 0)
                    else:
                        self._grow(d)
            except _Unsat:
                return SOLVE_LIMIT if capped else SOLVE_UNSAT

    def _solve_with(self, zero: Sequence[Demand], kw) -> int:
        """One solve with the ``g`` of each of *zero* pinned 0, every served
        demand bounded by the hull of the levels left to it (the bounds are
        this solve's: added after a checkpoint and taken back after it, the
        solution kept in :attr:`values`)."""
        self.ctx.reset()
        self.rounds += 1
        bounds = self._demand_bounds()
        if not bounds:
            # nothing to add: solve in place, as the context learns across
            # rounds
            for d in zero:
                if not self.ctx.pin(d.grow, 0):
                    return SOLVE_UNSAT
            rc = self.ctx.solve(**kw)
            if rc == SOLVE_OK:
                self._snapshot()
            return rc
        cp = self.ctx.checkpoint()
        try:
            try:
                self._bound_demands(bounds)
            except _Unsat:
                return SOLVE_UNSAT
            for d in zero:
                if not self.ctx.pin(d.grow, 0):
                    return SOLVE_UNSAT
            rc = self.ctx.solve(**kw)
            if rc == SOLVE_OK:
                self._snapshot()
            return rc
        finally:
            self.ctx.restore(cp)

    def _demand_bounds(self) -> List[Tuple[Demand, List[Tuple[int, int, int]]]]:
        """The bounds this solve adds: for each demand with a grow literal
        and a hull at the depth left to it, its ranged leaves with the
        hull's interval, where that is tighter than the declared range."""
        got = []
        for d in self.demands:
            if d.grow is None or d.capped or not d.ranges:
                continue
            hull = self._port_hull(d, self.built - d.level)
            if hull is None:
                continue
            leaves = [(leaf, iv[0], iv[1]) for leaf, iv in zip(d.leaves, hull)
                      if iv is not None and leaf in d.ranges
                      and (iv[0] > d.ranges[leaf][0] or iv[1] < d.ranges[leaf][1])]
            if leaves:
                got.append((d, leaves))
        return got

    def _bound_demands(self, bounds) -> None:
        """Add *bounds* (:meth:`_demand_bounds`): a demand's leaves lie in
        their intervals while its grow literal is 0."""
        for d, leaves in bounds:
            # a guard holds its constraint while it is 1: ng is "served", g
            # 0 with the owner present (an absent owner's g is 0 too, and
            # its leaves sit at their lower bound: no bound applies)
            ng = self._new_bit(first=False)
            own = None if d.owner is None else self.instances[d.owner].presence
            self._relate([ng, d.grow], BIN_EQ, own)
            for leaf, lo, hi in leaves:
                self._add(self._range_sp(leaf, lo, hi, d.ranges[leaf]), guard=ng)

    def _snapshot(self) -> None:
        """Keep the last solution's values (:attr:`values`)."""
        n = self.ctx.n_vars
        ids = (ctypes.c_uint32 * n)(*range(n))
        out = (ctypes.c_int64 * n)()
        self.ctx.get_values(ids, out, n)
        self.values = dict(zip(range(n), out))

    # ------------------------------------------------------------- reading
    def get_value(self, var: int) -> int:
        """Context variable *var*'s value in the last solution."""
        return self.values[var]

    def present(self) -> List[Instance]:
        """The instances present in the last solution."""
        return [i for i in self.instances if self.values[i.presence] == 1]

    def supplier_of(self, d: int):
        """What serves demand *d* in the last solution: an Instance, an offer
        index ``("offer", k)``, or None (an absent owner's demand)."""
        for bi in self.demands[d].bindings:
            b = self.bindings[bi]
            if self.values[b.lit] == 1:
                if isinstance(b.supplier, int):
                    return self.instances[b.supplier]
                if b.supplier[0] == "table":
                    got = [self.values[v] for v in self.demands[d].leaves]
                    return next(("offer", k) for k, sup in b.supplier[1] if sup == got)
                return b.supplier
        return None

    # --------------------------------------------------------------- reach
    def _closable(self, depth: int) -> Optional[bool]:
        """Whether the scenario's demands may be served within *depth*
        levels by what the hulls say: False when a leaf of one is excluded,
        True when nothing is excluded or nothing is known."""
        for d in self.demands:
            if d.owner is not None or d.grow is None:
                continue
            want = self._demand_hull_of(d)
            if want is None:
                continue
            have = self._port_hull(d, depth)
            for j, (w, h) in enumerate(zip(want, have if have is not None else [])):
                if w is None or h is None:
                    continue
                if h[0] > w[1] or h[1] < w[0]:
                    self._note_unsat(d, j, w, depth)
                    return False
            if have is None and any(w is not None for w in want):
                self._note_unsat(d, None, None, depth)
                return False
        return True

    def _note_unsat(self, d: Demand, j, want, depth: int) -> None:
        """What the hulls excluded at *depth*: ``unsat_reach`` once they
        have stopped growing (:meth:`_solve_levels`)."""
        reach = self._reach_to(depth)
        self._excluded = (d.index, j, want, {
            tid: (reach[tid][port][j] if j is not None and reach.get(tid) is not None
                  else None)
            for tid, port in d.extends})

    def _demand_hull_of(self, d: Demand) -> Optional[List[Interval]]:
        """The interval of each leaf of scenario demand *d* under the
        context's own constraints (None: no leaf has a range)."""
        if d.index in self._demand_hull:
            return self._demand_hull[d.index]
        if not d.ranges:
            self._demand_hull[d.index] = None
            return None
        got = []
        for leaf in d.leaves:
            r = d.ranges.get(leaf)
            got.append(None if r is None else self._min_max(self.ctx, leaf, *r))
        self._demand_hull[d.index] = got
        return got

    def _port_hull(self, d: Demand, depth: int) -> Hull:
        """What may serve demand *d* within *depth* more levels: the union
        of its offers and of its candidates' hulls at *depth*. None when
        nothing can; an interval None when a leaf is unbounded."""
        hulls = [h for h in d.offer_hulls]
        if depth > 0:
            reach = self._reach_to(depth)
            for tid, port in d.extends:
                r = reach.get(tid)
                if r is not None:
                    hulls.append(r[port])
        return _union(hulls, len(d.leaves))

    def _reach_to(self, depth: int) -> Dict[int, Dict[str, Hull]]:
        """The templates' output hulls for chains of at most *depth*
        levels, computed as far as needed and memoized by depth."""
        while len(self._reach) <= depth:
            k = len(self._reach)
            if k == 0 or (self.fixpoint is not None and self.fixpoint <= k - 1):
                # depth 0: no instance; past the fixpoint: as before
                self._reach.append({} if k == 0 else self._reach[-1])
                continue
            prev, cur = self._reach[k - 1], {}
            for t in self.templates:
                ins = {}
                for port, vars_ in t.inputs.items():
                    hulls = [h for h in self._template_offer_hulls(t, port)]
                    for ctid, cport in t.candidates.get(port, ()):
                        r = prev.get(ctid)
                        if r is not None:
                            hulls.append(r[cport])
                    ins[port] = _union(hulls, len(vars_))
                if any(h is None for h in ins.values()):
                    cur[t.tid] = None          # an input nothing can serve
                    continue
                cur[t.tid] = self._tmpl_hull(t, ins, prev.get(t.tid))
            self._reach.append(cur)
            if cur == prev and self.fixpoint is None:
                self.fixpoint = k - 1
        return self._reach[depth]

    def _template_offer_hulls(self, t: Template, port: str) -> List[Optional[List[Interval]]]:
        """The hull of *t*'s offers on *port*, as a list of none or one:
        their union, which is all a reach hull needs of them."""
        key = ("hulls", t.tid, port)
        got = self._offer_split.get(key)
        if got is None:
            u = _union([[(int(v), int(v)) if isinstance(v, _Value) else None for v in leaves]
                        for leaves, _ in t.offers.get(port, ())], len(t.inputs[port]))
            got = self._offer_split[key] = [] if u is None else [u]
        return got

    def _tmpl_hull(self, t: Template, ins: Dict[str, List[Interval]],
                   prior: Optional[Dict[str, Hull]] = None) -> Optional[Dict[str, Hull]]:
        """Template *t*'s output hulls with its input ports in *ins*
        (None: no instance can be present with such inputs). *prior* is
        its hull one depth up, which seeds the search (hulls only grow)."""
        key = (t.tid, tuple((p, tuple(ins[p])) for p in sorted(ins)))
        if key in self._hull_memo:
            return self._hull_memo[key]
        if not any(i in t.ranges for vars_ in t.outputs.values() for i in vars_):
            # nothing to bound: the template may be present, unbounded
            out = {port: [None] * len(vars_) for port, vars_ in t.outputs.items()}
            self._hull_memo[key] = out
            return out
        ctx = self._template_ctx(t)
        if ctx is None:
            self._hull_memo[key] = None
            return None
        cp = ctx.checkpoint()
        try:
            for port, vars_ in t.inputs.items():
                for i, iv in zip(vars_, ins[port]):
                    if iv is None or i not in t.ranges:
                        continue
                    sp = self._range_sp(i, iv[0], iv[1], t.ranges[i])
                    if sp is not None and ctx.add_constraint(sp) != 0:
                        self._hull_memo[key] = None
                        return None
            ctx.reset()
            if ctx.solve() != SOLVE_OK:
                self._hull_memo[key] = None
                return None
            out = {}
            for port, vars_ in t.outputs.items():
                hull = []
                seeds = prior.get(port) if prior else None
                for j, i in enumerate(vars_):
                    if i not in t.ranges:
                        hull.append(None)
                        continue
                    seed = seeds[j] if seeds else None
                    iv = self._min_max(ctx, i, *t.ranges[i], seed=seed)
                    if iv is None:
                        self._hull_memo[key] = None     # no solution at all
                        return None
                    hull.append(iv)
                out[port] = hull
        finally:
            ctx.restore(cp)
        self._hull_memo[key] = out
        return out

    def close(self) -> None:
        """Release the templates' own contexts (the reach hulls'). The
        arrangement's context is the caller's."""
        for ctx in self._tctx.values():
            if ctx is not None:
                ctx.destroy()
        self._tctx.clear()

    # ------------------------------------------------------------- pruning
    def _mark(self) -> tuple:
        """The growth state, for :meth:`_rewind`: a context checkpoint and
        what the Python side has built."""
        roots = [(d, d.grow, d.grown, d.capped) for d in self.demands if d.owner is None]
        return (self.ctx.checkpoint(), len(self.instances), len(self.demands),
                len(self.bindings), dict(self.level), dict(self._free), self.built, roots)

    def _rewind(self, mark: tuple) -> None:
        """Back to *mark*: the levels built since are gone, context and
        Python side alike."""
        cp, n_inst, n_dem, n_bind, level, free, built, roots = mark
        self.ctx.restore(cp)
        del self.instances[n_inst:]
        del self.demands[n_dem:]
        del self.bindings[n_bind:]
        for d in self.demands:
            d.bindings = [b for b in d.bindings if b < n_bind]
        self.level, self._free, self.built = level, free, built
        for d, grow, grown, capped in roots:
            d.grow, d.grown, d.capped = grow, grown, capped
            if grow is not None:
                self.ctx.set_mark(grow, MARK_ZERO)
        self.values = {}

    def _try_pruned(self) -> Optional[int]:
        """With nothing built: the first depth the hulls allow a chain at,
        built with only the templates that can take part in one
        (:meth:`_pruned_levels`), ready for the round that tries to close
        it. Returns SOLVE_UNSAT when the hulls prove there is no depth,
        else None (the pruned levels stand, or nothing was known)."""
        self._pruned_done = True
        depth = 0
        while True:
            if self._closable(depth) is not False:
                break
            if self.fixpoint is not None and self.fixpoint <= depth:
                self.unsat_reach = self._excluded
                return SOLVE_UNSAT
            depth += 1
            if depth * len(self.templates) > self.limit:
                return None             # past the limit: let growth say so
        if depth == 0:
            return None
        plan = self._pruned_levels(depth)
        if plan is None:
            return None
        mark = self._mark()
        try:
            for tids in plan:
                self._build_level(tids)
        except _Unsat:
            self._rewind(mark)
            return None
        self._pruned = mark
        self.skipped += depth
        self.pruned_from = depth * len(self.templates)
        return None

    def _unprune(self) -> None:
        """Take the pruned levels down; growth continues from nothing."""
        self._rewind(self._pruned)
        self._pruned = None
        self.pruned_from = None

    def _pruned_levels(self, depth: int) -> Optional[List[List[int]]]:
        """The templates worth an instance at each of levels 1..*depth* for
        chains closing within *depth*: at level L, those whose output over
        the ``depth - L + 1`` levels left to them meets what the level
        above NEEDS, where a level's need is the union, over the templates
        kept there, of the input hull its outputs so bounded leave (the
        root's need is the scenario demands' own hull). None when nothing
        is known to prune by (no root demand has a hull)."""
        roots = [d for d in self.demands if d.owner is None and d.grow is not None]
        need: Dict[Port, List[Interval]] = {}       # output port -> what is needed of it
        known = False
        for d in roots:
            want = self._demand_hull_of(d)
            if want is None:
                want = [None] * len(d.leaves)
            else:
                known = True
            for tid, port in d.extends:
                need[(tid, port)] = _union([need.get((tid, port)), want], len(d.leaves))
        if not known:
            return None
        levels = []
        for L in range(1, depth + 1):
            reach = self._reach_to(depth - L + 1)
            keep, below = [], {}
            for (tid, port), want in need.items():
                t = self.templates[tid]
                r = reach.get(tid)
                if r is None:
                    continue                      # cannot be present in the levels left
                have = r[port]
                if have is not None and any(
                        h is not None and w is not None and (h[0] > w[1] or h[1] < w[0])
                        for h, w in zip(have, want)):
                    continue                      # its reach misses the need
                if tid not in keep:
                    keep.append(tid)
                ins = self._need_hull(t, port, want)
                if ins is None:
                    continue
                for iport, hull in ins.items():
                    for ctid, cport in t.candidates.get(iport, ()):
                        below[(ctid, cport)] = _union([below.get((ctid, cport)), hull],
                                                      len(hull))
            levels.append(keep)
            need = below
        return levels

    def _need_hull(self, t: Template, port: str, want: List[Interval]
                   ) -> Optional[Dict[str, List[Interval]]]:
        """What template *t*'s inputs may be when output *port* lies in
        *want*: input port -> leaf intervals (None where unbounded);
        None when no instance can output that."""
        key = ("need", t.tid, port, tuple(want))
        if key in self._hull_memo:
            return self._hull_memo[key]
        if not t.inputs:
            self._hull_memo[key] = {}
            return {}
        outs = t.outputs[port]
        if not any(i in t.ranges for i in outs) or all(w is None for w in want):
            out = {p: [None] * len(v) for p, v in t.inputs.items()}
            self._hull_memo[key] = out
            return out
        ctx = self._template_ctx(t)
        if ctx is None:
            self._hull_memo[key] = None
            return None
        cp = ctx.checkpoint()
        try:
            for i, w in zip(outs, want):
                if w is None or i not in t.ranges:
                    continue
                sp = self._range_sp(i, w[0], w[1], t.ranges[i])
                if sp is not None and ctx.add_constraint(sp) != 0:
                    self._hull_memo[key] = None
                    return None
            ctx.reset()
            if ctx.solve() != SOLVE_OK:
                self._hull_memo[key] = None
                return None
            out = {}
            for iport, vars_ in t.inputs.items():
                out[iport] = [None if i not in t.ranges else self._min_max(ctx, i, *t.ranges[i])
                              for i in vars_]
        finally:
            ctx.restore(cp)
        self._hull_memo[key] = out
        return out

    def _template_ctx(self, t: Template) -> Optional[SolveCtx]:
        """Template *t*'s own context, its fixed values pinned; None when
        it has no solution at all."""
        ctx = self._tctx.get(t.tid)
        if ctx is not None or t.tid in self._tctx:
            return ctx
        try:
            ctx = SolveCtx(t.problem)
        except CompileUnsatError:
            self._tctx[t.tid] = None
            return None
        for i, val in t.fixed.items():
            sp = SolveProblem()
            sp.add_constraint(sp.expr_binary(BIN_EQ, sp.expr_var(i), sp.expr_const(val)))
            if ctx.add_constraint(sp) != 0:
                ctx.destroy()
                self._tctx[t.tid] = None
                return None
        self._tctx[t.tid] = ctx
        return ctx

    def _range_sp(self, var: int, a: int, b: int, declared: Tuple[int, int]) -> Optional[SolveProblem]:
        """``a <= var <= b`` as a problem over the context's *var*, each side
        left out where *declared* already gives it (a bound at the declared
        range does not compile); None when both are. The problem is the
        arrangement's scratch one, good until the next call."""
        sp, root = self._scratch, None
        sp.reset()
        signed = declared[0] < 0
        if a > declared[0]:
            root = sp.expr_binary(BIN_GTE, sp.expr_var(var), sp.expr_const(a, signed))
        if b < declared[1]:
            e = sp.expr_binary(BIN_LTE, sp.expr_var(var), sp.expr_const(b, signed))
            root = e if root is None else sp.expr_binary(BIN_AND, root, e)
        if root is None:
            return None
        sp.add_constraint(root)
        return sp

    def _min_max(self, ctx: SolveCtx, var: int, lo: int, hi: int,
                 seed: Interval = None) -> Interval:
        """The least and greatest value *var* takes in a solution of *ctx*,
        within its declared [lo, hi], by binary search; None if *ctx* has
        no solution. *seed* is an interval known feasible (the hull one
        depth up: hulls only grow), searched outward from by doubling
        steps, so a hull that moved a little costs a few solves."""
        def feasible(a: int, b: int) -> bool:
            cp = ctx.checkpoint()
            try:
                sp = self._range_sp(var, a, b, (lo, hi))
                if sp is not None and ctx.add_constraint(sp) != 0:
                    return False
                ctx.reset()
                return ctx.solve() == SOLVE_OK
            finally:
                ctx.restore(cp)

        def least_in(a: int, b: int) -> int:        # some value in [a, b] is feasible
            while a < b:
                mid = (a + b) // 2
                if feasible(a, mid):
                    b = mid
                else:
                    a = mid + 1
            return a

        def greatest_in(a: int, b: int) -> int:
            while a < b:
                mid = (a + b + 1) // 2
                if feasible(mid, b):
                    a = mid
                else:
                    b = mid - 1
            return a

        if seed is None:
            if not feasible(lo, hi):
                return None
            least = least_in(lo, hi)
            return least, greatest_in(least, hi)
        # Exact, from the seed outward: each doubling step asks whether
        # anything lies beyond the window; the first "no" puts the bound
        # inside the window, which a binary search then settles.
        slo, shi = seed
        least = slo
        if slo > lo and feasible(lo, slo - 1):
            w, b = 1, slo - 1               # the window is [b - w + 1, b]
            while b - w + 1 > lo and feasible(lo, b - w):
                b, w = b - w, w * 2
            least = least_in(max(lo, b - w + 1), b)
        greatest = shi
        if shi < hi and feasible(shi + 1, hi):
            w, a = 1, shi + 1               # the window is [a, a + w - 1]
            while a + w - 1 < hi and feasible(a + w, hi):
                a, w = a + w, w * 2
            greatest = greatest_in(a, min(hi, a + w - 1))
        return least, greatest

    # ------------------------------------------------------------ internals
    def _new_bit(self, first: bool) -> int:
        """A new 0/1 variable; with *first*, decided before every other and
        tried 0 first (a grow literal)."""
        v = self.ctx.n_vars
        sp = SolveProblem()
        sp.add_var(v, 1, False, 0, 1)
        self._add(sp)
        if first and self.ctx.mark_first(v) != 0:
            raise RuntimeError("mark_first")
        return v

    def _add(self, sp: SolveProblem, guard: Optional[int] = None) -> None:
        rc = self.ctx.add_constraint(sp, guard=guard)
        if rc == -2:
            raise _Unsat()
        if rc == -1:
            raise _Full()
        if rc != 0:
            raise RuntimeError(f"add_constraint: {rc}")

    def _pin(self, v: int, value: int) -> None:
        sp = SolveProblem()
        sp.add_constraint(sp.expr_binary(BIN_EQ, sp.expr_var(v), sp.expr_const(value)))
        self._add(sp)

    @staticmethod
    def _sum(sp: SolveProblem, lits: Sequence[int]) -> int:
        e = sp.expr_const(0)
        for v in lits:
            e = sp.expr_binary(BIN_ADD, e, sp.expr_var(v))
        return e

    def _relate(self, lits: Sequence[int], op: int, rhs: Optional[int]) -> None:
        """sum(lits) op rhs, rhs a variable or None for the constant 1."""
        sp = SolveProblem()
        r = sp.expr_const(1) if rhs is None else sp.expr_var(rhs)
        sp.add_constraint(sp.expr_binary(op, self._sum(sp, lits), r))
        self._add(sp)

    def _demand(self, leaves, owner, port, extends, exactly_one, offers,
                ranges=None) -> int:
        """A demand; *owner* an instance index and *port* its input port, or
        both None for the scenario's."""
        d = Demand(len(self.demands), leaves, owner, extends, exactly_one,
                   level=0 if owner is None else self.instances[owner].level,
                   ranges=dict(ranges or {}))
        key = None if owner is None else (self.instances[owner].tid, port)
        split = self._offer_split.get(key) if key is not None else None
        if split is None:
            split = self._split_offers(key, offers)
            if key is not None:
                self._offer_split[key] = split
        table, rest, d.offer_hulls = split
        self.demands.append(d)
        if table:
            self._bind_table(d, table)
        for k, sup, pres in rest:
            self._bind(d, ("offer", k), list(sup), pres)
        for tid, out in extends:
            for x in self.level.get((d.level + 1, tid), ()):
                self._bind_instance(d, x, out)
        if self.share and owner is not None:
            for tid, out in self.templates[self.instances[owner].tid].candidates.get(port, ()):
                for x in self.instances:
                    if x.tid == tid and x.index != owner:
                        self._bind_instance(d, x, out)
        if extends:
            d.grow = self._new_bit(first=not self.levels)
            if self.levels:
                # at the deepest level: tried 0 first, but not decided first
                # (_solve_levels, 2)
                self.ctx.set_mark(d.grow, MARK_ZERO)
        lits = [self.bindings[b].lit for b in d.bindings]
        if d.grow is not None:
            lits.append(d.grow)
        own = None if owner is None else self.instances[owner].presence
        self._relate(lits, BIN_EQ if exactly_one else BIN_GTE, own)
        return d.index

    def _bind(self, d: Demand, supplier, sup_leaves, presence, order=None) -> int:
        b = self._new_bit(first=False)
        sp = SolveProblem()
        for a, s in zip(d.leaves, sup_leaves):
            rhs = sp.expr_const(int(s)) if isinstance(s, _Value) else sp.expr_var(s)
            sp.add_constraint(sp.expr_binary(BIN_EQ, sp.expr_var(a), rhs))
        if order is not None and d.owner is not None:
            sp.add_constraint(sp.expr_binary(BIN_LT, sp.expr_var(order),
                                              sp.expr_var(self.instances[d.owner].order)))
        self._add(sp, guard=b)
        for p in (presence, None if d.owner is None else self.instances[d.owner].presence):
            if p is not None:
                self._relate([b], BIN_LTE, p)
        self.bindings.append(Binding(b, d.index, supplier))
        d.bindings.append(len(self.bindings) - 1)
        return b

    def _split_offers(self, key: Optional[Port], offers):
        """*offers* to a demand on input port *key* (None: the scenario's)
        as ``(table, rest, hulls)``: the fixed ones bound as one table when
        there are :data:`TABLE_MIN` of them, the others one by one, and the
        hulls of all. A fixed offer outside the hull the port's template
        allows its input leaves on its own is left out: no solution binds
        it, and a pool may hold many such objects."""
        allow = None if key is None or len(offers) < TABLE_MIN else self._input_hull(*key)
        table, rest = [], []
        for k, (sup, pres) in enumerate(offers):
            if pres is None and all(isinstance(v, _Value) for v in sup):
                if allow is not None and any(
                        iv is not None and not iv[0] <= v <= iv[1] for v, iv in zip(sup, allow)):
                    continue
                table.append((k, sup))
            else:
                rest.append((k, sup, pres))
        if len(table) < TABLE_MIN:
            rest = sorted(rest + [(k, sup, None) for k, sup in table])
            table = []
        hulls = [[(int(v), int(v)) if isinstance(v, _Value) else None for v in sup]
                 for _, sup in table] + [
                     [(int(v), int(v)) if isinstance(v, _Value) else None for v in sup]
                     for _, sup, _ in rest]
        return table, rest, hulls

    def _input_hull(self, tid: int, port: str) -> Optional[List[Interval]]:
        """The interval each leaf of template *tid*'s input *port* takes in
        a solution of the template's own problem (None where unknown), or
        None when nothing is known."""
        t = self.templates[tid]
        if t.problem is None:
            return None
        ctx = self._template_ctx(t)
        if ctx is None:
            return None
        return [_min_max_or_none(self, ctx, i, t.ranges.get(i)) for i in t.inputs[port]]

    def _bind_table(self, d: Demand, offers) -> int:
        """One binding for many fixed offers ``(k, leaves)``: ``b -> leaves``
        equal one of theirs, as a set per prefix of all but the last leaf.
        A pool of N objects then adds one literal and one constraint, not
        N of each (:data:`TABLE_MIN`); :meth:`supplier_of` finds the offer
        by the solution's values."""
        b = self._new_bit(first=False)
        sp = SolveProblem()
        got = self._tables.get(id(offers))
        if got is None or got[0] is not offers:
            groups: Dict[tuple, set] = {}
            for _, sup in offers:
                groups.setdefault(tuple(int(v) for v in sup[:-1]), set()).add(int(sup[-1]))
            got = self._tables[id(offers)] = (
                offers, [(pre, sorted(last)) for pre, last in groups.items()],
                [(k, [int(v) for v in sup]) for k, sup in offers])
        _, groups, rows = got
        root = None
        for pre, last in groups:
            e = self._in_values(sp, d.leaves[-1], last)
            for a, v in zip(d.leaves, pre):
                e = sp.expr_binary(BIN_AND, sp.expr_binary(
                    BIN_EQ, sp.expr_var(a), sp.expr_const(v)), e)
            root = e if root is None else sp.expr_binary(BIN_OR, root, e)
        sp.add_constraint(root)
        self._add(sp, guard=b)
        if d.owner is not None:
            self._relate([b], BIN_LTE, self.instances[d.owner].presence)
        self.bindings.append(Binding(b, d.index, ("table", rows)))
        d.bindings.append(len(self.bindings) - 1)
        return b

    @staticmethod
    def _in_values(sp: SolveProblem, var: int, values: List[int]) -> int:
        """``var`` in the sorted *values*, each run of consecutive ones a
        range: the set compiles to a variable per element, so a pool
        whose objects fill an interval costs one range, not one variable
        per object (5b2)."""
        runs, single = [], []
        i = 0
        while i < len(values):
            j = i
            while j + 1 < len(values) and values[j + 1] == values[j] + 1:
                j += 1
            if j - i >= 2 and values[i] >= 0:      # (a signed compare needs no care)
                runs.append((values[i], values[j]))
            else:
                single += values[i:j + 1]
            i = j + 1
        root = None
        if single:
            root = sp.expr_in_set(sp.expr_var(var), [sp.expr_const(v) for v in single])
        for lo, hi in runs:
            e = sp.expr_binary(BIN_AND,
                               sp.expr_binary(BIN_GTE, sp.expr_var(var), sp.expr_const(lo)),
                               sp.expr_binary(BIN_LTE, sp.expr_var(var), sp.expr_const(hi)))
            root = e if root is None else sp.expr_binary(BIN_OR, root, e)
        return root

    def _bind_instance(self, d: Demand, x: Instance, port: str) -> int:
        leaves = [x.var(i) for i in self.templates[x.tid].outputs[port]]
        b = self._bind(d, x.index, leaves, x.presence, x.order)
        if self.levels:
            # it serves at most one demand: b + free' == free (1 at first)
            f = self._new_bit(first=False)
            self._relate([b, f], BIN_EQ, self._free.get(x.index))
            self._free[x.index] = f
        return b

    def _level_copies(self, level: int) -> Dict[int, int]:
        """The templates a growing demand at *level* may extend, in order,
        each with its number of copies: one shared by the owners with one
        growing demand that extends it (a chain), plus one per such demand
        of each owner with several (a node whose inputs may all come from
        it, as in 6 == 6 & 6)."""
        per: Dict[int, Dict[Optional[int], int]] = {}
        for d in self.demands:
            if d.level == level and d.grow is not None and not d.grown and not d.capped:
                for tid in dict.fromkeys(tid for tid, _ in d.extends):
                    n = per.setdefault(tid, {})
                    n[d.owner] = n.get(d.owner, 0) + 1
        return {tid: any(c == 1 for c in n.values()) + sum(c for c in n.values() if c > 1)
                for tid, n in per.items()}

    def _level_templates(self, level: int) -> List[int]:
        """The instances level ``level + 1`` would add, as template ids."""
        return [tid for tid, k in self._level_copies(level).items() for _ in range(k)]

    def _build_level(self, tids: Optional[Sequence[int]] = None) -> None:
        """Add level ``built + 1``: one instance of each template a growing
        demand at level ``built`` may extend (or of each of *tids*, a
        pruned level), offered to each such demand; its ``g`` then also
        means none of them serves."""
        level = self.built
        copies = self._level_copies(level)
        if tids is None:
            tids = list(copies)
        grow = [d for d in self.demands
                if d.level == level and d.grow is not None and not d.grown and not d.capped]
        self.built += 1
        new = [self._instantiate(tid, None) for tid in tids for _ in range(copies.get(tid, 1))]
        for d in grow:
            lits = [self._bind_instance(d, x, port)
                    for tid, port in d.extends for x in self.level.get((self.built, tid), ())]
            g = self._new_bit(first=True)
            self._relate(lits + [g], BIN_EQ if d.exactly_one else BIN_GTE, d.grow)
            # the old g is now defined by the new level's bindings and g:
            # decided 0 first it would keep the new level out
            self.ctx.set_mark(d.grow, MARK_NONE)
            d.grow = g
        for x in new:
            self._inputs(x)

    def _inputs(self, x: Instance) -> None:
        """Instance *x*'s input ports become demands."""
        t = self.templates[x.tid]
        for port, vars_ in t.inputs.items():
            x.inputs[port] = self._demand([x.var(i) for i in vars_], x.index, port,
                                          list(t.candidates.get(port, ())), True,
                                          t.offers.get(port, []),
                                          ranges={x.var(i): t.ranges[i] for i in vars_
                                                  if i in t.ranges})

    def _instantiate(self, tid: int, serves: Optional[int]) -> Instance:
        try:
            e, base = self.ctx.instantiate(tid)
        except CapacityError:
            raise _Full()
        for i, val in self.templates[tid].fixed.items():
            # holds when the instance is present, as its own constraints do
            sp = SolveProblem()
            sp.add_constraint(sp.expr_binary(BIN_EQ, sp.expr_var(base + i), sp.expr_const(val)))
            self._add(sp, guard=e)
        order = None
        if self.share:
            order = self.ctx.n_vars
            sp = SolveProblem()
            sp.add_var(order, self.order_width, False, 0, self.order_hi)
            self._add(sp, guard=e)
        level = self.built if serves is None else self.demands[serves].level + 1
        x = Instance(len(self.instances), tid, e, base, order, serves, level)
        self.instances.append(x)
        if serves is None:
            # copies of one template: the later only when the earlier is
            # there, so their orderings are not searched apart
            for y in self.level.get((level, tid), ())[-1:]:
                self._relate([e], BIN_LTE, y.presence)
            self.level[(level, tid)] = self.level.get((level, tid), ()) + (x,)
        return x

    def _grow(self, d: Demand) -> None:
        new, lits = [], []
        for tid, port in d.extends:
            x = self._instantiate(tid, d.index)
            new.append(x)
            lits.append(self._bind_instance(d, x, port))
        # g now means: one of the new instances serves d
        self._relate(lits, BIN_EQ if d.exactly_one else BIN_GTE, d.grow)
        d.grown = True
        # the new instances' inputs are demands in turn
        for x in new:
            self._inputs(x)


def _min_max_or_none(a: "Arrangement", ctx: SolveCtx, var: int, declared) -> Interval:
    return None if declared is None else a._min_max(ctx, var, declared[0], declared[1])


class _Unsat(Exception):
    """An add found the problem unsat at once."""


class _Full(Exception):
    """The context can hold no more (:class:`CapacityError`)."""


def _union(hulls: Sequence[Optional[List[Interval]]], n: int) -> Hull:
    """The leaf-wise hull of *hulls*: None when there is none, an interval
    None where any leaf is unbounded."""
    got = [h for h in hulls if h is not None]
    if not got:
        return None
    out: List[Interval] = []
    for j in range(n):
        ivs = [h[j] for h in got]
        if any(iv is None for iv in ivs):
            out.append(None)
        else:
            out.append((min(iv[0] for iv in ivs), max(iv[1] for iv in ivs)))
    return out


class _Value(int):
    """A fixed value in an offer (an int that is not a variable id)."""


def value(v: int) -> _Value:
    """Mark *v* as a fixed value in an offer's leaves."""
    return _Value(v)
