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
A level costs more than a path, so level growth stops at ``max_levels``
and returns :data:`SOLVE_DEEPER`; the caller then grows by path in a
context of its own.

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

from .ctx import MARK_NONE, MARK_ZERO, SOLVE_OK, SOLVE_TIMEOUT, SOLVE_UNSAT, SolveCtx
from .problem import BIN_ADD, BIN_EQ, BIN_GTE, BIN_LT, BIN_LTE, SolveProblem

SOLVE_LIMIT = 3
"""The problem needs more instances than the limit allows (or none exist)."""

SOLVE_DEEPER = 4
"""Level growth found no solution within ``max_levels`` levels: the chain
is longer, and path growth, in a new context, is the cheaper way to it."""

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


class Arrangement:
    """Templates, demands and growth in one context (see the module)."""

    def __init__(self, ctx: SolveCtx, limit: int = 64, share: bool = False,
                 order_width: int = 16, growth: str = "levels",
                 short_restarts: int = 1, max_levels: int = 4):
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
        self.built = 0                  # levels of shared instances so far
        self.level: Dict[Tuple[int, int], Instance] = {}     # (level, tid) ->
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
                 fixed: Dict[int, int] = None) -> int:
        """Register *problem* (over its variables 0..n-1) as a template with
        the given ports. *fixed*: template var -> the value it takes in every
        instance, so one problem serves contexts that differ only in such
        constants. Returns its id."""
        tid = self.ctx.add_template(problem)
        if tid < 0:
            raise ValueError(f"template refused: {tid}")
        n = self.ctx.template_n_vars(tid)
        if any(not 0 <= i < n for i in (fixed or {})):
            raise ValueError(f"fixed var out of range: {sorted(fixed)}")
        self.templates.append(Template(tid, n,
                                       {k: list(v) for k, v in (outputs or {}).items()},
                                       {k: list(v) for k, v in (inputs or {}).items()},
                                       fixed=dict(fixed or {})))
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

    def fix(self, var: int, value: int) -> bool:
        """Fix context variable *var* to *value* for every solve (a pin
        that ``reset`` keeps). False if that is unsat at once."""
        try:
            self._pin(var, value)
        except _Unsat:
            return False
        return True

    def demand(self, leaves: Sequence[int], extends: Sequence[Port] = (),
               exactly_one: bool = True, offers: Sequence = ()) -> int:
        """A demand of the scenario: *leaves* (context variables) must equal
        one supplier's. *extends* are the template outputs that growth may
        add for it. *offers* are the suppliers there are already, each its
        leaves or ``(leaves, presence)``: a leaf is a context variable, or
        :func:`value` for a fixed value. Returns the demand's index."""
        offs = [o if len(o) == 2 and not isinstance(o[0], int) else (o, None)
                for o in offers]
        try:
            return self._demand(list(leaves), None, None, list(extends), exactly_one, offs)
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
        if self.levels:
            return self._solve_levels(kw)
        capped = False
        while True:
            self.ctx.reset()
            rc = self.ctx.solve(**kw)
            self.rounds += 1
            if rc != SOLVE_OK:
                return SOLVE_LIMIT if rc == SOLVE_UNSAT and capped else rc
            need = [d for d in self.demands
                    if d.grow is not None and not d.grown and not d.capped
                    and self.ctx.get_value(d.grow) == 1]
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
        get = self.ctx.get_value
        while True:
            live = [d for d in self.demands
                    if d.grow is not None and not d.grown and not d.capped]
            deep = [d for d in live if d.level >= self.built]
            above = [d for d in live if d.level < self.built]
            short = dict(kw, max_restarts=min(kw.get("max_restarts") or self.short_restarts,
                                              self.short_restarts))
            rc = self._solve_with(live, short)                              # 1
            if rc == SOLVE_OK:
                return SOLVE_OK
            if rc not in (SOLVE_UNSAT, SOLVE_TIMEOUT):
                return rc
            rc = self._solve_with(above, kw) if deep else SOLVE_UNSAT      # 2
            need = []
            if rc == SOLVE_OK:
                deep = [d for d in deep if get(d.grow) == 1]
                if not deep:
                    return SOLVE_OK
            elif rc == SOLVE_TIMEOUT:
                pass                # says nothing: a level deeper
            elif rc != SOLVE_UNSAT:
                return rc
            else:
                rc = self._solve_with([], kw)                               # 3
                if rc != SOLVE_OK:
                    return SOLVE_LIMIT if rc == SOLVE_UNSAT and capped else rc
                need = [d for d in above if get(d.grow) == 1]
                deep = [d for d in deep if get(d.grow) == 1]
                if not need and not deep:
                    return SOLVE_OK
            if deep and self.built >= self.max_levels:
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
        """One solve with the ``g`` of each of *zero* pinned 0."""
        self.ctx.reset()
        self.rounds += 1
        for d in zero:
            if not self.ctx.pin(d.grow, 0):
                return SOLVE_UNSAT
        return self.ctx.solve(**kw)

    # ------------------------------------------------------------- reading
    def present(self) -> List[Instance]:
        """The instances present in the last solution."""
        return [i for i in self.instances if self.ctx.get_value(i.presence) == 1]

    def supplier_of(self, d: int):
        """What serves demand *d* in the last solution: an Instance, an offer
        index ``("offer", k)``, or None (an absent owner's demand)."""
        for bi in self.demands[d].bindings:
            b = self.bindings[bi]
            if self.ctx.get_value(b.lit) == 1:
                return self.instances[b.supplier] if isinstance(b.supplier, int) else b.supplier
        return None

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

    def _demand(self, leaves, owner, port, extends, exactly_one, offers) -> int:
        """A demand; *owner* an instance index and *port* its input port, or
        both None for the scenario's."""
        d = Demand(len(self.demands), leaves, owner, extends, exactly_one,
                   level=0 if owner is None else self.instances[owner].level)
        self.demands.append(d)
        for k, (sup, pres) in enumerate(offers):
            self._bind(d, ("offer", k), list(sup), pres)
        for tid, out in extends:
            x = self.level.get((d.level + 1, tid))
            if x is not None:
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

    def _bind_instance(self, d: Demand, x: Instance, port: str) -> int:
        leaves = [x.var(i) for i in self.templates[x.tid].outputs[port]]
        b = self._bind(d, x.index, leaves, x.presence, x.order)
        if self.levels:
            # it serves at most one demand: b + free' == free (1 at first)
            f = self._new_bit(first=False)
            self._relate([b, f], BIN_EQ, self._free.get(x.index))
            self._free[x.index] = f
        return b

    def _level_templates(self, level: int) -> List[int]:
        """The templates a growing demand at *level* may extend, in order."""
        got = {}
        for d in self.demands:
            if d.level == level and d.grow is not None and not d.grown and not d.capped:
                for tid, _ in d.extends:
                    got.setdefault(tid, None)
        return list(got)

    def _build_level(self) -> None:
        """Add level ``built + 1``: one instance of each template a growing
        demand at level ``built`` may extend, offered to each such demand;
        its ``g`` then also means none of them serves."""
        level = self.built
        tids = self._level_templates(level)
        grow = [d for d in self.demands
                if d.level == level and d.grow is not None and not d.grown and not d.capped]
        self.built += 1
        new = [self._instantiate(tid, None) for tid in tids]
        for d in grow:
            lits = [self._bind_instance(d, self.level[(self.built, tid)], port)
                    for tid, port in d.extends]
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
                                          t.offers.get(port, []))

    def _instantiate(self, tid: int, serves: Optional[int]) -> Instance:
        e, base = self.ctx.instantiate(tid)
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
            self.level[(level, tid)] = x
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


class _Unsat(Exception):
    """An add found the problem unsat at once."""


class _Value(int):
    """A fixed value in an offer (an int that is not a variable id)."""


def value(v: int) -> _Value:
    """Mark *v* as a fixed value in an offer's leaves."""
    return _Value(v)
