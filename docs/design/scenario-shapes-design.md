# Scenario shapes: dv-solve arranges inferred actions

Status: design draft, 2026-12-01. Refines `growing-problems-design.md` §4.5
(optional groups, templates, open demands) for buffer and stream inference.
Steps G1 and G4 of `growing-problems-plan.md` follow it.

## 1. The idea

Each action type that inference may add becomes one **shape**. A shape is
its ports (the flow objects it produces and consumes, and the resources it
claims) plus only the variables and constraints that bear on them. That
means the port leaves, whatever the type's constraints connect to them, and
whatever an enclosing scope may constrain. Everything else about the action
is left out and solved when bc builds it. Each port of a shape carries its
**candidate shapes**, from its pool binding: the shapes that can supply
(or, for a stream, partner) it. The shapes and their port candidates form a
static graph over types. ir-core builds it once, at compile time.

dv-solve does not get a tree of possible actions laid out in advance. It gets the shapes and the demands of the scenario: inputs that
need a producer, and streams that need a partner. The solver decides:

- how many instances of which shapes to add;
- which supplier serves each demand, whether an object already in the
  pool, an explicit traversal or an instance;
- every variable's value, together with the rest of the cone.

That answer is the **scenario shape**, a small graph of instances and
bindings. bc builds actions from it and runs them.

In short, this is **a CDCL search over the inference tree**. The tree is
the shape graph unrolled from the scenario's demands. It is never built in
full: growth (§4.3) unrolls only the branches the search needs.

| Search part | In the inference tree |
|---|---|
| decision | which candidate serves a port (a binding literal), then values |
| propagation | each instance's projected constraints, the port equalities, and resource and order constraints |
| conflict | a set of bindings and values that cannot hold together, such as "a type-A producer on this port cannot meet the consumer's `size` constraint" |
| learnt clause | prunes that combination everywhere in the tree, not only on the branch that found it |
| backjump | returns to the decision the conflict depends on, not to the last candidate tried |

Today's Python search is chronological backtracking over a tree built in
advance, with a full probe solve per candidate and nothing learnt between
probes (§2).

## 2. Why: what it replaces

Today (pssc `docs/design/inference-scaling-report.md`):

- ir-core `xf/pss_lower/action_tree.py` `_infer_nodes` lays out one hidden
  `ScActionNode` per (consumer, candidate path). It is capped at `MAX_DEPTH=8`
  and `MAX_SLOTS=32` (`infer.py`). The tree grows as W^d in the number of
  producer types W and the depth d. Its size comes from the caps, not from
  the problem.
- be-bc `interp/activation.py` `_infer_next`/`_chain_probe` shuffles the
  candidates by seed. It probes each one with a full solve of the cone, with
  no learning in between. `_stream_pick` does the same for stream partners.
- Known limits:
  - Only one unbound buffer input per node can be inferred.
  - An inferred action whose stream needs a partner is refused.
  - Stream partners are inferred only for an action traversed once.
  - A producer is never shared, although LRM 14.4 allows a buffer to have
    any number of consumers and Figure 5 binds a chain to a previously
    inferred action.

State chains are already off this path, using `add_reach` (R5). This design
does the same for buffers and streams, and lifts those limits.

## 3. Vocabulary

| Term | Meaning |
|---|---|
| **shape** | A template: the ports of an inferable action type, plus the variables and constraints that reach them (§5.1). It is a projection of the action, not its whole layout |
| **port** | A named group of the shape's variables that carries a flow object or resource reference: a kind (buffer, stream or state; input or output; or a resource lock or share), a pool id, an object type id, its leaf variables, and its **candidates**: the shapes that may serve it, fixed by its pool binding |
| **residual** | The rest of the action: variables and constraints that share nothing with a port or an enclosing scope. It is solved only when bc builds the action |
| **instance** | A copy of a shape with fresh variables and a presence literal `e` |
| **demand** | A port that must be bound: a buffer input, a stream on either side, or (later) a state input. It holds the suppliers that may serve it |
| **supplier** | A completed pool object (values), an output of an explicit traversal in the cone, or an output port of an instance |
| **binding** | A selector literal `b`. `b -> leaves(demand) == leaves(supplier)`, and the supplier's presence holds whenever it is bound |
| **scenario shape** | The answer: present instances (shape, parent demand), the bindings, all values, and the order the bindings imply |

## 4. dv-solve: the generic pieces

dv-solve knows nothing about actions. It sees templates, presence literals,
demands and guarded constraints.

### 4.1 Guarded constraints (exposed)

The C core has guards (`prop_set_guard`: undecided means skipped, 0 means
entailed, 1 means it fires). The Python binding and the C API do not expose
them. The guard is not exposed: bc switches a constraint by compiling or
leaving out its blob (`solve_cache.py`). Add:

- `add_constraint(blob, guard=var)`: every propagator the blob compiles to
  carries the guard.
- `VAR_AUX`-style marking for variables of a group, so that **an absent
  group's variables are never search decisions**, and an undecided group
  ends absent. Without this, the search labels and randomizes variables that
  mean nothing.

### 4.2 Templates and instances

```
t    = ctx.template(n_vars, blob, ports)   # vars 0..n-1 are the template's own
ctx.candidates(t, port, [(t2, port2), ...])  # who may serve each input port
inst = ctx.instantiate(t)                  # -> (e, base): presence literal, first var id
```

The port candidates are part of the template set, not of a demand.
Instantiating a shape therefore makes its input ports demands with their
candidates known, and growth (§4.3) follows the static graph with no call
back to the caller. `extend` below is needed only for the scenario's own
demands, which are not template ports.

Instantiation clones the template's propagators with every variable shifted
to `base` and guarded by `e`. Templates live in the solver. The image can
carry them, and rt-eng then needs no callback into the caller (G7).

### 4.3 Demands and growth

```
d = ctx.demand(leaves, kind)               # kind: exactly-one | at-least-one
ctx.offer(d, supplier_leaves, presence)    # a fixed supplier -> binding literal
ctx.extend(d, t, port)                     # t's output port may serve d
ctx.share(d, inst, port)                   # an existing instance's output may serve d
```

A demand is `b_1 + ... + b_k >= 1` (exactly one for a stream), together
with the templates that may extend it. When propagation makes every member
false, the solver would conflict. A demand that can still grow instead adds
an instance of a template and a binding to it. Its new input ports are new
demands, which grow the same way. Growth stops at a **count** of instances
(deterministic, never a time limit). Running out is the located `infer_limit`
error the corpus expects (`neg/infer_limit`).

**Stage A (do first): grow between solves.** This works like the horizon
ladder of state chains:

1. Each demand that can still grow carries a *version literal*, pinned
   false. A conflict that comes from the demand being empty cites it.
2. Solve. SAT gives the scenario shape.
3. On UNSAT, take the **final conflict in terms of the pinned literals**: a
   failed-assumption core. Grow only the demands whose version literal is in
   it, by one instance of each template that `extend` offers, then re-solve.
   Learnt clauses not citing a version literal stay.

Growing only the demands in the core keeps the problem as small as the
answer, so growth is proportional to the chain, not to W^d. dv-solve has no
failed-assumption core today (`growing-problems-design.md` §3). Adding one
(MiniSat's `analyzeFinal` over the pinned literals) is part of G1. Without
it, the only sound fallback is to grow every open demand, which is W^d
again.

**As built (G1c/G1d, 2026-12-01): a grow literal, not a core.** Each
demand that can grow has a grow literal `g`, and the demand is
`sum(b) + g == 1`. `g` is decided before every other variable and tried 0
first (`dvs_solver_mark_first`), so a solution sets it only where the
bindings offered so far cannot serve the demand. The demands whose `g` is
1 are a correction set: grow exactly those. Growing turns `g` into
`sum(new b) == g`, one instance of each template that may serve, and each
demand grows once, since another instance of a template offers nothing the
first does not. Unsat with every unspent `g` free is unsat at any size.
This needs no assumption levels in the search, which a core over pinned
literals would. `dv_solve/arrange.py`; measured in
`growing-problems-plan.md`.

**Stage B (only if measured to be needed):** grow inside the search, at the
conflict, as §4.5 of the growing-problems design describes.

### 4.4 Choice and variety

LRM 18.2: "the type of the inferred action is randomly selected from all
available compatible action types". The search decides binding literals
before the instance's own variables, in a seeded order, as `fair_pick` does
for selectors. Which shape serves a demand then varies with the seed,
across every shape that can serve it, not only the first that fits. Growth
adds one instance per offered template, so every compatible type is present
in the problem when the demand first grows.

### 4.5 Symmetry

Each instance is created for one demand, so instances form a tree rooted at
the demands, and no two instances are interchangeable. Sharing (`share`)
adds edges between branches but does not create symmetric copies. Order
constraints (§5.3) must stay acyclic: a shared producer must complete before
every consumer it serves, and a cycle is a conflict through
`dvs_diffcycle.c`.

## 5. PSS onto it

### 5.1 ir-core: the shape table replaces the hidden tree

- `ScShape` per (action type, component type), built as a **projection**
  of the type's slot layout (`layout.py`, and the subtree as `action_tree`
  lays it out for a site, so a compound's sub-actions can be in it):
  1. Seeds: the leaves of every port; the component-choice variable when a
     constraint reads component attributes; and every slot that an enclosing
     scope may constrain (a compound's constraint over a sub-action's field,
     once shapes nest).
  2. Closure: add every constraint that reads a seed, and every slot that
     such a constraint reads. Repeat to a fixpoint.
  3. The shape is the closure, renumbered densely: one blob and the port
     records. What is left is the **residual**.

  The projection is exact. The residual shares no variable with the shape,
  so any value of the shape extends to a whole action exactly when the
  residual is satisfiable on its own, and that does not depend on the
  shape's values. ir-core checks it once per type: an unsatisfiable residual
  makes the type never viable (an INFER `FlowProblem`), not a shape.
- Port candidates come from the one binding walk (`pools.py`) and `IclTable`:
  for an input, the producers into its pool whose output type fits
  (`_fits`); for a stream, the partners on the other side. They are stored
  on the port as shape ids.
- `ScBufferPick.infer`/`infer_nodes` and `ScActionNode.stream_infer` become
  the candidate list of the consumer's port, in the same form.
- `InferPlanner` stays as a **static filter**, a fixpoint over types and not
  over paths: drop a shape whose inputs can never be fed. There is no
  `MAX_DEPTH` and no `MAX_SLOTS`. The INFER `FlowProblem` for "has producers,
  none viable" stays.
- The image carries a SHAPE section: a blob and port records per shape.
  `ScBufferPick.infer` (the `InferCand` trees) is not serialized today, so
  nothing in the image is lost.

### 5.2 bc: from the scenario shape to actions

At a node's solve, when no completed pool object fits (where `_infer_next`
runs today):

1. In the cone's solve session, register the shapes (once per session),
   make the node's unbound inputs demands, and offer the pool's completed
   objects and the cone's explicit outputs. Lookahead holds: later
   traversals in the cone are in the same solve.
2. Solve with growth (§4.3).
3. Read the scenario shape. Allocate a **dynamic node** for each present
   instance. The activation object grows past the static tree, as its slot
   ranges already do per node. Its node id records `inferred_for` and its
   shape.
4. Run the instances in a topological order of the bindings (producers
   first), each as today's blocking inferred child (`ops_orch._run_inferred`).
   Each is solved by itself with its shape's values pinned (as
   `state_chain._start` pins a writer). Only the residual is free, and §5.1
   guarantees it has a solution. It then runs its exec body and its
   subtree. Its output is published to the pool.
5. The consumer re-solves, as today, and picks the published object.

A stream instance starts in parallel with its partner (`_start_partner`),
not before it.

### 5.2a As built (G4b, 2026-12-02)

Behind `PSSToScenarioPass(shapes=True)`, or `ZSP_SHAPES=1`; off by
default. ir-core `action_tree._shape_nodes`, be-bc
`interp/shape_infer.py`, pssc `tests/unit/integration/test_shape_infer.py`,
`bench/infer_buffer/run.py`.

- **No dynamic nodes.** Step 3 above is replaced by something cheaper.
  Each consumer's unbound buffer input gets ONE hidden node per viable shape
  that may take part, at any depth (the port's candidates, then those of
  each shape's inputs; a shape with a stream port was left out until G4c, §5.2c). The
  node runs every instance of its shape in the arrangement, one after
  another. Instances never overlap: each runs to completion before the
  consumer is solved again. So the tree grows by consumers × shapes, not
  by depth. A consumer whose instance its solve chooses keeps the
  planner's hidden nodes.
- **The arrangement** (`ShapeInfer._arrange`) runs when no completed object
  fits, where `_infer_next` probed. It is a fresh context of the consumer's
  cone with its constraints in force; the pins become constraints
  (`Arrangement.fix`), since `reset` drops pins. Each shape node is a
  template: the shape's constraints, without soft and dist ones (the
  instance's own solve honours them), and each non-rand field it reads at
  its constant initial value. The consumer's rand input leaves are the
  root demand. Each instance's input is offered the completed objects of
  its pool (`Arrangement.offer`). Ports pair leaves by name below the
  reference.
- **Running it.** The instances are queued producers first. Each runs as
  an inferred child (`_run_inferred`), with its constraints in force
  (`infer_on`) and with pins on only the matched leaves that the consuming
  side's constraints read. Every other value is chosen again by its own
  solve. The arrangement's solution shows that one exists, and a value
  that bc places at the solve, such as an address claim kept apart by the
  ledger, is not fixed by the arrangement. An arrangement is made once per
  traversal. An object that still does not fit after its producers have
  run is an error.
- **Locks (§5.3).** A shape node whose claims cannot be granted at the
  time of the solve is left out of the arrangement. This is its cone solved
  alone, with the holds pinned.
- **Variety (LRM 18.2).** A binding literal is a guard and is tried 0
  first, so the order in which a demand's candidates are offered decides
  among equals. That order is drawn from the seed. With a fixed order,
  every seed gave the same chain. With a seeded order, growth wanders
  through small steps, so chains are longer and use more instances. The
  limit is 1,024 instances.
- **Measured.** The corpus inference cases and the whole bc compliance set
  give the same verdicts with the switch on and off: 1,478 pass both ways,
  with 374 arrangements, all solved. `bench/infer_buffer/run.py` at
  W = 8, d = 20 runs in 19-351 ms over 6 seeds, with 26-104 actions. The
  hidden tree already fails at W = 2, d = 3. On a failure, the message
  names the candidates and says whether none can serve at any depth or the
  limit was passed.
- **Not done.** Early `pre_solve` (§5.4): a non-rand field with no constant
  initial value is left free in the template. The failure explanation names
  no constraints. The planner's cores span hidden nodes, and an
  arrangement has none yet. Images: shapes are in memory only, and writing
  an image of a tree with shape nodes is refused. The pssc tests that
  inspect the hidden tree, or run from an image, fail with the switch on
  (listed in `growing-problems-plan.md`).

### 5.2b Growth: shortest chains first (2026-12-02)

Owner ruling on §9 question 8: prefer shorter chains, generally. A
region may later carry an inference limit of its own.

- **Level growth** (`dv_solve/arrange.py`, `growth="levels"`, the
  default). The scenario's demands are level 0. An instance at level L+1
  serves a demand at level L, and its inputs are demands at level L+1.
  When a demand at the deepest level grows, the whole next level is added:
  one instance of each template that a demand there may extend, offered
  to every one of them. An instance serves at most one demand. A demand
  above the deepest level that still needs more (two demands of a level
  want one template) gets instances of its own, once. So a round adds a
  level, not a path, and every chain up to the depth built is in the
  problem.
- **A round** asks three questions in turn (`_solve_levels`). (1) Is there
  a solution in the levels built, every grow literal pinned 0? This step
  has a budget of `short_restarts` (1) restarts. (2) Does the next level
  help? The grow literals above the deepest level are pinned 0, and those
  at the deepest level are tried 0 first but not decided first
  (`dvs_solver_set_mark`, `DVS_MARK_ZERO`), so a path that ends in one is
  no conflict. (3) Only when (2) is unsat: which demands need instances
  of their own? Every grow literal is free there, so unsat means unsat at
  any size. When a level is added, the old grow literal of each demand is
  defined by the new bindings and a new one. It goes back to an ordinary
  variable (`DVS_MARK_NONE`), or, decided 0 first, it would keep the new
  level out.
- **Past `max_levels`**, when one is set, the answer is `SOLVE_DEEPER`,
  and the caller then grows by path (`growth="path"`, G1d's growth) in a
  context of its own. There is no cap by default (2026-12-04; it was 4):
  with the reach hulls below, a level the demand cannot close at costs no
  solve, and a level it can is a propagation walk, so levels stay cheaper
  than a path, which has no preference for closing a chain and wandered
  to the instance limit (over a thousand instances where 50 levels
  sufficed; `examples/inference/07_wide_pipeline.pss` at 400).
- **Reach** (`arrange.py`, "Reach"; 2026-12-04). A template or demand
  may declare the range of its port variables (`ranges`; bc gives every
  leaf's declared width). The arrangement then keeps, per depth k, the
  interval each template's output leaf can take in a chain of at most k
  levels: its own problem solved with its inputs bounded by the union of
  its candidates' hulls one depth up (and the offers), min and max by
  binary search, seeded from the depth above since hulls only grow.
  Three uses, each sound because a hull over-approximates: a depth whose
  hull excludes the scenario's demand is built without a solve; hulls
  that have stopped growing and still exclude it mean no chain at any
  depth (`SOLVE_UNSAT` with `unsat_reach`, which bc words as "the
  inferred producers reach size 1..65535 ..., and the input needs 0");
  and in every solve a demand that is served is bounded by the hull of
  the levels left to it, guarded by its grow literal, so values propagate
  down a long chain. This is the "bounds conditional on presence" the
  next bullet wanted, done at the arrangement rather than in the engine.
  A leaf with no range has no hull and prunes nothing. The engine's hard
  size (`DVS_MAX_PROPS`, about 750 instances of the pipeline's shapes) is
  `CapacityError`, which growth reports as `SOLVE_LIMIT` with `full` set,
  not an internal error.
- **Pruned levels** (`_try_pruned`, `_pruned_levels`; 2026-12-04). The
  hulls also run backward: what the scenario's demand needs of level 1,
  and, per template kept there, what its inputs may be when its outputs
  are so bounded (`_need_hull`), is what level 2 needs, and so on. With
  nothing built, the arrangement finds the first depth the forward hulls
  allow (no instances, no solves), then builds only the templates whose
  forward reach over the levels left to them meets the backward need at
  their level, and tries to close there. That is one `T8` per level on the
  pipeline (101 instances at 800, where the full levels hold 909 and the
  engine about 750), and the solve is a walk. A hull over-approximates, so
  the pruned levels may fail to close; then they are taken down
  (`_mark`/`_rewind`: a context checkpoint plus the Python side) and
  growth proceeds in full from nothing, exactly as before. `pruned_from`
  says, after a close, how many instances the full levels would have held.
- **What "shortest" means here.** Where structure decides the depth (which
  shapes can produce what), step 1 finds the shortest chain: the oracle
  test holds it to the exact minimum on 150 random template sets with no
  level cap. Where values decide it, step 1 may miss it within its budget.
  On `bench/infer_buffer` the shortest chain past depth 2 is a single
  exact sequence of values, and step 1 found it only at small depths. A
  bigger budget did not help (1 to 64 restarts gave the same chains). The
  reason: an instance's constraints hold only once its presence is
  decided, so before that its leaves are unbounded, and nothing bounds a
  demand by what its suppliers can give. A propagator over a demand's
  suppliers (the hull of their bounds, which I built and removed) had
  nothing to work with for the same reason. Bounds conditional on
  presence would fix it. That is a larger dv-solve change, not made.
- **Measured** (`bench/infer_buffer/run.py`, 6 seeds). W = 4, d = 3: S T4 T4
  on every seed (before: up to 5 transforms). W = 4, d = 7 and W = 8,
  d = 8: 9-26 and 10-40 actions, as before, since the chain is past 4
  levels. W = 8, d = 20: as G4b in actions (26-104), in 37-384 ms
  (G4b: 19-351 ms); `bench/infer_buffer/results.log`. dv-solve
  `bench/arrange_tree.py` (fixed candidate order): the shortest chain
  on every case, 20 instances at W = 8, d = 20 in 36-39 ms.

### 5.2c As built (G4c, 2026-12-02)

Streams through shapes, behind the same switch. ir-core
`action_tree._shape_nodes`, `shapes.py` (`_filter`); be-bc
`shape_infer.py` (`_arrange_in`, `stream_step`); pssc
`test_shape_infer.py`.

- **A shape with a stream port takes part.** Its stream port is one more
  demand, partnered by another shape exactly once. The static filter now
  also needs each stream port to have a viable partner of another shape:
  a greatest fixpoint over the buffer filter's least one, since two
  partners may need each other.
- **Two roles, two templates.** In its chain role a shape serves a buffer
  input, and every input of its own is a demand, its stream included. In
  its partner role it serves a stream with its stream port, which is then
  no demand. Stage A takes shapes with at most one stream port, so a
  stream group is a pair. A partner is never of the same shape, since
  one hidden node runs one instance at a time and a pair runs together.
- **Running a pair.** The partner's producers run first, as any
  instance's. The owner then runs with its stream's leaves pinned and
  starts the partner once it is solved (`_start_partner`, as
  `stream_infer` partners start today). The partner's stream leaves are
  pinned to the same values. The pair solve apart and exchange one
  object (13.2).
- **A stream nothing in the activity partners** (an explicit traversal's)
  gets shape nodes too (`tree.stream_shapes`), and its solve arranges
  them, replacing `stream_infer`'s probe. This lifts the limit to an
  action traversed once (`_stream_pairing`): with shapes on, an action
  traversed at several places, none of them in a parallel or schedule
  block, is partnered at each traversal. Paired streams of such an action
  are still refused.
- **The limits lifted.** An inferred action whose stream needs a partner
  (was refused at lowering) and a stream of an action traversed more than
  once (was refused). Each was a calibrated test, refused with shapes off,
  until G4d retired the hidden tree (§5.2d).
- **Not done.** Shapes with more than one stream port. Partners of
  different shapes than their owner only (no same-type pair). The
  component of a partner started by an inferred owner is computed as
  `_inferred_child` does for any inferred node, which assumes one
  component instance; a model with several is untested.

### 5.2d As built (G4d, 2026-12-02)

Shapes are the only way a buffer producer or a stream partner is
inferred; the switch is gone. Owner ruling on scope: buffers and streams
now, state chains stay on the hidden writer nodes (§5.5, §9 question 3),
and images refuse shapes until G7 (done since, §5.2e).

- **Retired.** The hidden buffer and stream-partner nodes
  (`ScBufferPick.infer`, `ScActionNode.stream_infer`), bc's
  `_stream_pick`, the buffer path of `_infer_next`, and the hidden tree's
  "why" for a buffer input (`_why_producers`). `PSSToScenarioPass(shapes=)`
  and `ZSP_SHAPES` are removed. A state input keeps its writer nodes, so
  `InferPlanner` (state candidates and the INFER flow problems),
  `_infer_next`'s state path and `_chain_probe` stay. A state writer's own
  buffer inputs are fed through shapes. The image's stream-partner group
  stays in the format, empty.
- **Several candidate instances.** A consumer whose input has a pool per
  candidate component instance gets shape nodes per instance. When its
  instance is a choice of its cone, the arrangement tries one instance at a
  time, in an order drawn from the seed, with the choice fixed to it, and
  each shape node carries an INFER constraint tying the consumer's choice
  to its instance (as the hidden nodes did, M9b1c).
- **Component attributes in a shape.** A type constraint reading
  `comp.f` was the cone's only, so a shape left it out and an arrangement
  could choose a producer value its own solve then refused. The type's
  problem now keeps such constraints aside (`comp_constraints`, in memory),
  and the shape table makes each `comp.f` a variable past the object's
  slots (`ScShape.comp_reads`), which bc pins to the attribute's value in
  the shape's instance when it builds the template. A list attribute
  leaves the constraint out, as before.
- **Refused, located.** A port only actions with more than one stream
  reference may serve (Stage A: a stream group is a pair).
- **Not done.** As §5.2a-c: early `pre_solve`, the arrangement's "why"
  (a failure names the candidates, no conflict), images (G7, done:
  §5.2e), shapes with more than one stream port, same-type pairs.

### 5.2e As built (G7, 2026-12-02)

An image carries what an arrangement reads, and pyvm infers from an image
as it does in memory: the same chain from the same seed (bench
`bench/infer_buffer`, `--image`).

- **The shape section.** `zbc_act.shape0` (the record's old pad word)
  indexes a block of the ACT section's u32 lists: the streams partnered
  through shapes (`stream_shapes`), the shapes a run reads (each shape
  node's and each consumer's own: ports, leaves, candidates; not their
  constraints), each shape node's template, and its consumers' cones'
  read sets (an image keeps no constraint to compute `con_vars` from).
  A template is a dv-solve problem blob in the ACT blob area, built at
  write time where the constraints are (bc `shape_infer.shape_template`).
  The reader rebuilds `tree.shapes` (`ImageShapes`, `of` only),
  `shape_nodes`, `stream_shapes` and `shape_templates`; an image read and
  written back is the same bytes. The inert shape nodes of G4d are gone.
- **Component attributes.** A template no longer bakes in `comp.f`'s
  value, which exists only once the component tree is constructed: the
  attribute stays a template variable, and the arrangement fixes it per
  instance, guarded by the instance's presence (dv-solve
  `Arrangement.template(fixed=)`). The in-memory path does the same, so
  one template serves both.
- **rt-eng.** Guard only (owner direction: the C engine may lag). It
  refuses at load an image whose shape section counts a stream partner
  (`act_infers_streams`, "action inference ... not supported"); an
  inferred buffer producer still fails at the solve that needs one, as
  before ("may need an inferred action").

### 5.3 Order and resources

- A buffer binding orders the producer before the consumer. Within one
  scenario shape, bc's topological run order is enough in Stage A. A
  precedence propagator (G5) is needed only once instances can interleave
  with explicit traversals or other branches.
- Locks and shares of an instance are ports like any other. In Stage A
  they are pinned against the instances held at the time of the solve, as
  bc does today. Parallel footprints keep treating inferred lockers as
  optional (`_optional_locker`). The disjunctive and cumulative propagators
  of G5 later let a scenario shape plan around locks.

### 5.3a As built (G5, 2026-12-02)

**What failed.** A branch of a `parallel` whose consumer's only
producers lock an instance that the branch's footprint leaves it none
of. Examples: `parallel { hold; read; }` with one `rs_s` instance, and
`read`'s only producer locking it; or two `read`s sharing one instance.
The candidates were filtered out (`_grantable`), the demand had nothing
to serve it, and dv-solve's private `_Unsat` escaped from
`Arrangement.demand`. The LRM allows these models: an inferred action
"could be inferred at any point in the schedule prior to the start of"
its consumer (3.1 p. 57, Figure 1), and resources "may limit which
actions actually get inferred" (p. 63), never whether a scenario exists.

**Owner ruling (2026-12-02):** hoisting first, decomposed. Write the
C global propagators only if a bench shows the decomposition is slow.

**As built:**

- dv-solve: a demand that nothing can serve is recorded
  (`Arrangement.unsat`), and `solve` returns `SOLVE_UNSAT` for it
  (`test_arrange.py`). bc then reports it as any failed arrangement:
  located, with its candidates.
- be-bc (`Activation.par_infer`, called at the parallel's
  `SCOPE_ENTER`): this reuses the atomic block's mechanism (M9a7). It
  runs after the footprints are dealt. It asks each traversal in a
  branch that no completed object feeds, and whose shape candidates lock
  a pool the branches share (`_hoist_cands`), whether its arrangement
  can be made in its branch. That is a dry arrangement, so the existing
  footprint and grant filter decide it. If the arrangement can be made,
  it stays in the branch, as before (a parallel that ran before G5 keeps
  its trace). If not, it is arranged with the parallel's footprints set
  aside (`_hoisting`), and its instances run before the parallel, one at
  a time. The block is entered again after each, so the footprints are
  dealt again, and a claim the hoisted action made is not concurrent
  with the branches (`entered_at` has moved past it). A hoisted node
  (`Activation.hoisted`) is held to no footprint of that parallel or of
  a block in it (`_fp_mask`). An action earlier in the block counts as
  feeding a traversal only if it is not concurrent with it (`_unfed(par=)`).
- Placement is per consumer's chain: all of it before the parallel, or
  all of it in the branch. So "a hoisted instance's producers are
  hoisted" holds by construction, and no precedence constraint is needed.
  Locks are not arrangement variables: the grant filter
  (`_grantable`), with or without the parallel's footprints, still
  decides which candidates take part. That is all the decomposition
  needs here. A placement bit per instance in the arrangement (hoist
  only the locking producer, run the rest in the branch) is the next
  refinement. It needs the claims' instance variables in the
  templates, which shapes do not carry yet.
- Tests (pssc `test_shape_infer.py`): a producer the branch cannot lock
  for; a chain whose source locks; two branches sharing one instance
  (one producer before the parallel, both reads take its object); and
  producers that can lock in their branches staying there. Each runs
  from the model and from its image (the hoisting is run time only),
  and each fails with the pending fault `par-hoist` on.
- Not done: `schedule` blocks (bc builds footprints for `parallel` only);
  hoisting past an enclosing block (only to just before the parallel);
  a random choice between the two placements when both are possible (the
  LRM allows either; bc keeps the branch); the C engine, which refuses
  activations.

### 5.4 Values set by exec blocks (LRM 13.4.12, 13.4.13, 11.3.1.1)

**`post_solve` and `body` never shape inference.** `post_solve` "is
processed after random-variable relationships have been solved" and
computes non-random fields from solved values (20.1.2). The traversal steps
of 11.3.1.1 b) are: random values selected (iv), `post_solve` (v), ...,
`body` (viii), and then (x) "the validity of the constraint system is
confirmed, given any changes by the post_solve or body exec blocks". For
`body`, 13.4.13 adds that it "shall be illegal if the new values ...
conflict with other attribute field values and constraints. Backtracking is
not performed." Such a value is checked against the arrangement after it is
fixed. It never steers the arrangement.

- In a shape, a leaf that `post_solve` or `body` assigns is a non-random
  field like any other. At solve time it holds the value it had before the
  solve.
- After the block runs, bc re-checks the constraints that read it, as it
  checks any non-random field. A violation is a located error at that
  action. It does not undo the arrangement or try another one.

**`pre_solve` does feed the solve, but with values known before it.**
`pre_solve` sets "non-random attribute fields that are subsequently read by
the solver" (13.4.12; 20.1.2: "used to initialize non-random variables that
the solve process uses"). So `exec pre_solve { max = get_max(); }` with
`constraint out.size <= max` can rule a producer out. But `pre_solve` cannot
access handle fields (inputs, outputs, locks, action handles), and a random
field read there gives its initial value (13.4.12). Its result therefore
does not depend on the solution, nor on which arrangement is chosen.

- Early evaluation is needed **only when a field `pre_solve` sets governs
  bind legality**: when a constraint connects it to a port's leaves, so
  that it decides which suppliers the port may bind (an input) or which
  demands it may serve (an output). Such a field is in the shape (§5.1) as a
  **per-instance constant**, not a variable. ir-core marks the types where
  this holds.
- For a marked type, bc runs the instance's `pre_solve` when growth adds
  the instance (§4.3), before the solve that may bind it, and passes the
  values in as pins. The block runs once: a present instance does not run
  it again when it is built.
- For every other type, `pre_solve` runs when the action is built, in the
  normal order. Its values reach only the residual, which is solved then.
- An instance of a marked type that ends up absent has still had its
  `pre_solve` run. The LRM does not say how many candidates a tool may
  evaluate, so this is allowed. It is visible only through the side effects
  of a solve-time function.
- For present instances, the order rules of 13.4.12 (producer, then flow
  object, then consumer) are kept. Only the early `pre_solve` of a marked
  type falls outside that order.

### 5.5 State

State chains stay on `add_reach`. Two meeting points:

- An instance with a state input gets its chain when it runs (step 4),
  exactly as an explicit reader does.
- Later (open question 3): a state demand becomes a demand whose supplier
  is a chain, so a buffer producer's state precondition takes part in
  choosing among buffer producers.

## 6. Scale: a piece at a time

Requirement (owner, 2026-12-01): scenarios far larger than any one solve,
solved a piece at a time, fast enough to keep pace with hardware emulation.
The scenario sits well above transactions. Tools that solve a whole
scenario at once cap how far they scale, and tools that solve piece by
piece have been slow. Both failures are design constraints here.

### 6.1 Cut points

A solve never spans more than one of these pieces:

1. **The cone.** Today's `ScScopeProblem` boundary. Two cones share nothing
   but committed values.
2. **The commit.** A node, once run, is constants: its pool objects are
   offered to later demands as fixed suppliers (`offer`), never as
   variables. An arrangement never reaches back past a commit, so the
   problem does not grow with the length of the run.
3. **The shape/residual split** (§5.1). The arrangement solves only the
   shapes. Each action's residual is a small solve of its own at build,
   and the solve cache reuses it per type.
4. **Growth by the failed core** (§4.3, Stage A). The instances in a solve
   are proportional to the chain that answers the demand, not to W^d.

Inside one piece, the context is compiled once per session. Shapes are
registered once. Each consumer solve is checkpoint, add demands, solve,
restore. No piece recompiles, and no instance is built in Python.

### 6.2 What G1a measured

`bench/guarded_tree.py` pre-expands an inference tree as nested guarded
groups. Each instance is a group, and its children's presence variables are
members of its group. Only one chain of depth d satisfies the root, which
is the case the hidden tree's chronological probing does worst on.

| W, d | groups | vars | build (Python adds) | solve, LCG | solve, no LCG |
|---|---|---|---|---|---|
| 2, 5 | 93 | 800 | 0.01 s | 0.0-0.4 ms | 0.1-1.0 ms |
| 3, 4 | 160 | 1274 | 0.01 s | 0.1-0.4 ms | 0.1-1.1 ms |
| 3, 6 | 1456 | 11642 | 0.03 s | 0.7-8.8 ms | 18-67 ms |
| 4, 5 | 1705 | 12952 | 0.03 s | 0.8-10.5 ms | 19-52 ms |
| 4, 7 | (7276 reached) | 55364 | refused: -1 | | |

- Every seed found the minimal answer: exactly d instances present, and
  every absent subtree fixed by propagation alone (presence variables are
  members of their parent's group).
- **Clause learning is required.** In an early variant whose root was
  unsatisfiable by mistake, proving it took about 9 s without LCG and 0 ms
  with it, at 160 groups. Arrangement solves must run with `use_lcg`.
- **One context holds at most 65,535 propagators.** The id is a `uint16_t`
  (`Propagator.prop_id`, `dvs_propagator.h`). This tree spends about 9 per
  group, so a single context tops out near 7,000 instances. A W = 8, d = 20
  scenario cannot be laid out whole on any engine change short of widening
  that id. Growth (G1c/G1d) is required, not an optimisation, and the cut
  points of 6.1 are what keep each piece far below the limit.
- An absent group still costs its propagators in every solve. Growth keeps
  absent groups few. A template-level form (G1b) should make an instance
  cost one shift and one guard, not a compile.
- The first seed of a context solves about 10x slower than later ones
  (8.8 ms against 0.7 ms at W = 3, d = 6). Session reuse (6.1) pays it once.

### 6.3 Cut points

The exploration of cuts, the LRM's limits on them, a census of today's
cones, and the open questions of §9 worked through: pssc
`docs/design/cut-points.md`.

## 7. Validation

- **Equivalence:** the corpus inference cases (`flow/buffer_infer_*`,
  `stream_infer`, `select_infer_enum`, `par_infer_enum`,
  `atomic_no_infer_inside`, `resource/prevents_inference`,
  `neg/infer_limit`) give the same verdicts. `test_enum_oracle.py` reaches
  every structure it reaches today, and the sharing that §4.3 newly allows.
- **Scaling:** a buffer analogue of `bench/infer_power`, `bench/infer_buffer/`:
  W producer types per hop, depth d, the W^d case the hidden tree cannot
  build. Data routing (applications D1) also goes in it. Target: d = 20 with
  W = 8 well under a second.
- **Soundness:** exhaustive harness cases for demand growth (small template
  sets, brute-forced structures up to the count). The step checker checks
  every explanation that cites a version literal. A failed-assumption core is
  cross-checked by re-solving under it alone.
- **Calibration:** each new bc test fails with growth turned off, and the
  W^d bench model fails under the old tree's caps.
- **Kill matrix:** `fault_kill.toml` still kills `atomic-infer`,
  `drop-stream-partner` and `ignore-lock`.

## 8. Steps

| Step | What |
|---|---|
| G1a | dv-solve: guarded `add_constraint`; absent groups are not decisions. **Done** 2026-12-01: `dvs_solver_add_constraint_guarded`, `SolveCtx.add_constraint(guard=)`, `tests/unit/test_add_guarded.py`; findings in §6.2 |
| G1b | dv-solve: templates and `instantiate` (C, Python, image-serializable form). **Done** 2026-12-01: `dvs_instance.c`; the template is a problem image, so it serializes as one |
| G1c | dv-solve: what to grow. **Done** 2026-12-01 as grow literals (§4.3, "As built"), not a failed-assumption core |
| G1d | dv-solve: demands, `offer`/`extend`/`share`, Stage A growth; harness. **Done** 2026-12-01: `dv_solve/arrange.py`, `tests/unit/test_arrange.py`; sharing off by default (§9, question 1) |
| G4a | ir-core: `ScShape` table and the static filter, built beside the hidden tree. **Done** 2026-12-01: ir-core `xf/pss_lower/shapes.py` (`tree.shapes`, per export: explicit candidates depend on its activity); pssc `test_shape_table.py` holds the filter to the planner on every corpus inference case, with no depth cap. Not yet in a shape: a compound's sub-actions, the component choice, enclosing-scope constraints, resource ports, the residual's satisfiability (bc's, at registration) |
| G4b | bc: buffer inference through shapes, behind a switch: early `pre_solve` for types where it governs bind legality, the re-check after `post_solve` (§5.4); corpus equivalence and the new bench. **Done (Stage A) 2026-12-02**, as built in §5.2a; early `pre_solve`, the shapes "why", and images are not done (§5.2a) |
| G4c | bc: streams through shapes; lift the stream limits. **Done (Stage A) 2026-12-02**, as built in §5.2c; with it, growth by level, shortest first (§5.2b, §9 question 8) |
| G4d | Retire the hidden tree, `_infer_next`, `_chain_probe` and `_stream_pick`. **Done 2026-12-02** for buffers and streams (§5.2d); state chains keep their writer nodes, `_infer_next`'s state path and `_chain_probe` (owner ruling) |
| G5 | Inferred producers before a `parallel` when their locks cannot be had in the branch. **Done 2026-12-02** as hoisting (owner ruling: decomposed; C propagators only if measured slow), as built in §5.3a |
| G7 | Shapes from the image. **Done 2026-12-02** for pyvm, as built in §5.2e; rt-eng refuses what it cannot run (a stream partner at load, a buffer producer at its solve) |

## 9. Open questions

1. **Sharing.** Should a demand be offered an instance that already serves
   another demand (LRM Figure 5)? It costs one binding literal per (demand,
   compatible instance) and widens the variety. Proposal: yes, within one
   cone. **Measured (G1d):** offering every earlier instance, with order
   variables to keep it acyclic, is correct but times out at W = 8, d = 10
   (12 ms at d = 20 without it): the search tries bindings among
   interchangeable instances that only the order variables refute. Sharing
   needs an encoding without that symmetry, such as offering only
   committed objects and explicit outputs (which need no order variables).
2. **Arrangement scope.** One scenario shape per consumer solve, or per cone
   (all of a cone's demands at its first solve)? Per cone lets two consumers
   share a producer and see each other's choices. Proposal: per cone, with
   the shape committed node by node as today's lookahead commits values.
3. **State demands in the arrangement.** Keep them out (Stage A), or let a
   state demand's supplier be a chain so that state preconditions steer the
   choice of buffer producer?
4. **Learning at the template level.** A learnt clause names one
   instance's variables, so another instance of the same shape does not
   inherit it. A clause whose literals are all on one instance's variables
   and ports is valid for every instance of that shape. It could be lifted
   to the template and copied into each later instance, so that a fact
   learnt once (such as "shape A cannot serve a port with `size > 64`")
   prunes every depth of the tree. Measure before building it.
5. **Growth count.** One budget per export run (today's `MAX_SLOTS` per
   demand) or per demand? And what is the default?
6. **Throughput target.** What rate must a piece keep up with: actions per
   second of emulated time, or solves per host second, for which models?
   §6.2's 1 ms per solve at ~1,700 groups is the first data point.
7. **Propagator id width.** Widen `prop_id` beyond 16 bits, or hold every
   piece under 65,535 propagators by the cut points alone? The second keeps
   the engine as it is. The first is a safety margin for large cones.
8. **Growth bias.** With a seeded candidate order, growth reaches long
   chains of small steps (104 actions where 26 would do at W = 8,
   d = 20). The LRM does not ask for short chains, but a test writer may
   expect them, and each round adds W + 1 instances per open demand.
   Should growth prefer fewer instances: grow breadth-first by round, or
   weight the grow literals? **Answered (owner, 2026-12-02):** prefer
   shorter chains, generally; a region may later carry an inference
   limit. Built as level growth (§5.2b).
