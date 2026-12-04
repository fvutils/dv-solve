# Problems that grow during the solve: inference and scheduling in dv-solve

Status: design, revised 2026-11-30. Work is tracked in
`growing-problems-plan.md` (same directory).

## 1. Why

PSS inference (LRM 18.2) and scheduling build part of the problem while it
is being solved. To find a producer for an input, the solver may add an
action. That action has inputs of its own, so it may need more actions in
turn. A state pool goes further: reaching a target power state may take a
chain of about 20 state-change actions.

Today the zuspec stack splits this work across three layers.

- **ir-core** lays out, before anything runs, a fixed tree of *possible*
  inferred nodes (`xf/pss_lower/infer.py`, `action_tree._infer_nodes`).
  Each node's constraints are switched on by its own `INFER` flag. The tree
  is capped at 8 levels and 32 nodes per demand.
- **be-bc**, in Python (`interp/activation.py`, `_infer_next` and
  `_chain_probe`), searches that tree depth first. Each candidate chain is a
  full *probe* solve of the whole cone with that chain switched on, tried
  one after another with no learning between them.
- **dv-solve** sees one closed problem per probe.

pssc measured the result on a four-domain power-state model (pssc
`docs/design/inference-scaling-report.md`; models in pssc
`bench/infer_power/`). This is after fixing how bc called dv-solve, with the
depth limit lifted:

| chain depth | time per run |
|---|---|
| 4 | 0.02 s |
| 8 | 0.17 s |
| 12 | 1.8 s |
| 16 | 32 s |
| 20 | fails: the search budget runs out |

With one writer action per domain and direction (8 writers), the tree grows
as W^d: depth 4 ran for 11 minutes at 2.1 GB and never finished.

The model's whole state space is 196 states and 980 transitions. Every
question the planner asks of it, such as "can all-5 be reached in 19 steps",
is a breadth-first search of microseconds. The solver spends 30 s and more
because the question reaches it in a form it is weak at.

1. **Short chains are refuted one at a time.** To reach a state d steps
   away, bc first proves that every chain shorter than d fails. "Four
   domains each need 5 single-level moves, and one step moves one domain"
   is a counting argument. Over per-field bounds, CDCL can only learn it
   one case at a time.
2. **The tree is built in advance.** Its size is set by the limits, not by
   the problem, and it grows exponentially with the number of writers.
3. **Backtracking happens outside the solver.** "This candidate failed, try
   the next" is chronological backtracking in Python.

## 2. Principles

- **dv-solve stays a generic constraint solver.** It knows nothing about
  actions, pools or PSS. It provides generic pieces: a reachability
  constraint over an explicit transition graph, optional groups, open
  demands and their templates, and ordering propagators. ir-core and bc map
  PSS onto them.
- **One place for both engines.** pyvm and rt-eng call dv-solve already.
  What dv-solve does, rt-eng gets without porting `activation.py`'s search
  (pssc plan M14).
- **The right reasoning for each kind of argument.** Distance in a state
  graph is a graph algorithm, not a search. A global propagator does it
  exactly. The search and clause learning handle what is left.
- **Deterministic in the seed.** A count of work, never a time limit,
  decides when growth stops.
- **Soundness is checked as for every other feature.** Each new
  propagator gets exhaustive harness cases (`tests/c/test_prop_exhaustive.c`)
  and explanations that the step checker (`DVS_STEP_CHECK`) tests.

## 3. What dv-solve has today

From the source (2026-11-30):

| Needed | Today |
|---|---|
| Add constraints and variables after compile | yes, between solves (`dvs_solver_add_constraint`; new ids from `dvs_solver_n_vars()`); a running search is discarded first |
| Learnt clauses kept across an add | yes; adding only strengthens the problem |
| Checkpoint and restore across adds | yes; restore drops propagators, variables and learnt clauses made since |
| A group of constraints switched by one boolean | yes: a *guard* per propagator; an undecided guard skips the firing, 0 entails it; analysis adds `guard >= 1` to every reason |
| Domains with holes | **no**: bounds only (randc holes are the search's, not propagation's) |
| Explanations | at most 32 literals (`MAX_EXPLAIN_LITS`); the explainer is called during analysis with the domains *rewound* to the moment of the narrowing (`_rewind_before`), so a global propagator can recompute its reason |
| Conflict seed of a propagator that fails | every watched variable's current bounds |
| Table, regular or reachability constraint | **no** |
| Precedence, disjunctive or cumulative propagators | **no** |
| Assumptions with a failed-assumption core | **no** (pins and checkpoints only) |
| A hook from inside the search to the caller | **no** |

Bounds-only domains decide much of the design. A state variable whose
values are "state number 0..195" would lose every hole the graph makes. The
graph therefore lives inside one global propagator, which keeps its own exact
sets of states, and the solver sees only the bounds of each field.

## 4. Design

### 4.1 State chains: the encoding

A state pool read that may need writers first is a **chain** of H steps
over the pool's objects:

- `s_0` is the pool's current object (pinned).
- Step k has a **selector** `a_k`. Value 0 is *skip* (`s_k = s_{k-1}`);
  value w > 0 is "writer w runs" (`T_w(s_{k-1}, s_k)`).
- The reader's constraints apply to `s_H`.
- Skips come last: `a_k = 0 -> a_{k+1} = 0`. A plan is then the prefix of
  non-skip steps, and plans of every length up to H have one encoding
  each.

So a single solve covers every chain length up to H. No chain is refuted
just for being short, and the search never has to prove "not in k steps"
for each k below the answer.

Two constraint layers hold the chain. They have different jobs.

1. **Per-step constraints (exact).** Each writer w's own constraints over
   its input `s_{k-1}`, its output `s_k` and its other fields, guarded by
   `a_k == w`. This is the existing guarded compile, with one optional copy
   of the writer's fields per step. It is what makes the plan *correct*.
   When the reach graph below is exact (4.3), these constraints are not
   needed during planning: each writer is then solved by itself, with its
   input and output pinned, when it runs.
2. **One reach propagator (global).** It holds an explicit graph over
   (a projection of) the state, and reasons over all H steps at once by
   layered forward and backward reachability. It is what makes planning
   *fast*: every distance and counting argument is propagation.

### 4.2 The reach propagator (`prop_reach`)

Data, given once when the constraint is added:

- the state table: N states, each a tuple of F field values;
- the edges: `(s, label, s')`, with label 0 for skip. Skip edges `(s, 0, s)`
  are implicit;
- the variables: `x[k][f]` for layers k = 0..H and fields f, and the
  selectors `a[k]` for k = 1..H.

**Firing.** From the current bounds:

```
F_0 = { s : s fits the bounds of layer 0 }
F_k = { s' fits layer k : (s, l, s') an edge, s in F_{k-1}, l in bounds(a_k) }
B_H = F_H
B_k = { s in F_k : (s, l, s') an edge, s' in B_{k+1}, l in bounds(a_{k+1}) }
```

Then each `x[k][f]` is narrowed to the hull of field f over `B_k`, and each
`a_k` to the hull of the labels on edges between `B_{k-1}` and `B_k`. An
empty `B_0` is a conflict. It is reported as a wipe-out of one variable, so
that analysis goes through the explainer and not through the watched-variable
seed, which would cite every variable of the chain. The cost is
O(H · edges) per firing, with bitsets per layer. The 196-state model at
H = 20 is about 20,000 edge visits.

This is GAC for the chain as a whole over the explicit graph, restricted to
what bounds can express. Holes stay inside the propagator's own sets.

**Explanations.** The explainer runs with the domains rewound to the
narrowing (§3). It tries reasons that cite less first, and keeps the first
one under which the narrowing still follows:

1. *Distance:* the bounds of layer 0, of the last layer, and of the
   narrowed variable's own layer. Intermediate layers and selectors are
   taken at their root bounds. This is the "too far to reach" argument, at
   most 3·2·F literals.
2. *Plus selectors:* also the bounds of every selector on the path.
3. *Everything* that is tighter than its root bound, if it fits the literal
   cap.
4. Otherwise no explanation (the analysis falls back as it does today for
   any propagator without one).

A cited bound is left out when it is no tighter than the variable's root
bound, since the root holds anyway. Each candidate reason is checked by
re-running the layered sets under just the cited bounds. That makes every
reason sound by construction, and the step checker re-checks it.

### 4.3 Building the graph

**Narrow states.** The state's rand leaves have a small product domain once
the state invariants are applied (the 4-domain model: 196 states). The
caller builds the graph:

- states: every solution of the state's own constraints over its fields;
- edges: for each writer w and each state s, every s' that w's constraints
  allow with input s. That is an existential projection over w's other
  fields: `T_w(s, s') ⇔ ∃ rest: constraints of w`.

dv-solve provides the enumeration: `dvs_solver_enumerate` lists every
distinct projection of a problem's solutions onto chosen variables. It
branches on the projected variables under propagation, and checks each leaf
with a solve of the rest. A narrow-state limit (states and edges) decides
whether a graph is built at all.

The graph is *exact* when it projects the whole state, and the writers'
constraints read nothing else that can change. Then a plan over the graph is
always realizable: each writer, solved alone with its input and output
pinned, has a solution, because the enumeration found one.

**Wide states, or writers that read changing values.** The graph is built
over a *projection* onto the narrow fields only, with T_w projected
existentially. That is a sound relaxation: every real step is an edge of
the projected graph. `prop_reach` then prunes and the per-step constraints
(4.1, layer 1) decide. This is the pattern-database idea from heuristic
search, used as a propagator. A state with no narrow field gets no graph,
and the chain runs on the per-step constraints alone, under the horizon
policy below.

**What may change.** A writer whose constraints read a component attribute
(set at `init`, fixed afterwards) has its graph built after `init`, and it
is cached per writer and component instance. A writer constraint that reads
something that changes during the run (a different pool's state, a resource
attribute) makes the graph a relaxation, not exact, for that writer. Its
edges then come from enumerating with those reads free.

### 4.4 Horizon

The horizon H is the number of steps in the encoding.

- **With a graph:** the propagator knows the exact distance from `s_0` to
  the hull of the target bounds. H starts there, plus a seeded slack for
  variety (§8.1). If the search fails at H for a reason that is not the
  distance (other constraints of the cone), H grows by doubling, up to the
  growth budget.
- **Without a graph:** plans with skips at horizon H include every shorter
  plan, so H grows geometrically (4, 8, 16, 32). A failure at a horizon too
  short is the hard proof the reach propagator otherwise removes, so each
  horizon gets a conflict budget. The next horizon starts when the budget
  runs out, rather than when the proof is done (Rintanen's "algorithm B").
  The order is deterministic in the seed.
- **The budget.** Growth stops at a horizon cap (the counterpart of today's
  `MAX_DEPTH`, much larger). An unreachable target is reported as the
  located error `MAX_DEPTH` gives today, now naming the cap and the
  distance the graph computed when there is one.

Stage A (outer loop): the caller re-solves at a new H, using
`dvs_solver_add_constraint` for the new steps. Learnt clauses survive the add.
The constraint "skip from step H on" is a pin that is dropped when H grows,
so no clause depends on it without citing it. Stage B (grow inside the
search) is only for if measurement shows Stage A's re-solves cost too much.

### 4.5 Optional groups, open demands, templates (buffers and streams)

Buffer inference has no state graph. A consumer's input needs one producer:
an explicit one, or an inferred action whose own inputs need producers in
turn. This is a tree, not a chain, and it is what the general mechanism is
for.

- An **optional group** is a set of variables and constraints that apply only
  when a presence variable `e` is 1, using the existing guard. Variables of
  an absent group take no part in the search, and an undecided group ends
  the search absent.
- A **template** is a group described once, with *ports* that are bound
  to existing variables when it is instantiated (a producer's output
  object, bound to the consumer's input). Instantiation clones it with fresh
  variables. Templates make growth native to dv-solve: the image carries
  templates, and rt-eng needs no callback (§8.3).
- An **open demand** is `e_1 ∨ … ∨ e_k`, together with the templates that may
  extend it. When propagation makes every member false, the solver adds a
  member from a template, rather than conflicting. It conflicts only when the
  templates are exhausted or the growth budget is spent.

**Learnt clauses stay valid.** Adding a group only adds guarded constraints.
The exception is a clause derived from "this demand is empty", whose
derivation used the current member set. Its reason cites a *demand-version*
literal, which is pinned false while the demand can still grow and freed when
a member is added. In Stage A that literal is a pin under a checkpoint, which
analysis keeps in the clause (§3).

### 4.6 Scheduling propagators

| PSS | Propagator |
|---|---|
| a producer runs before its consumer; `sequence`, `schedule` and activity order | precedence, `start_a + 1 <= start_b` (difference constraints; `dvs_diffcycle.c` already detects negative cycles) |
| `lock` of a resource instance | disjunctive: two nodes locking one instance do not overlap |
| `share` alongside `lock` | cumulative with capacity, or disjunctive between each lock and the shares |
| state write | serialized per pool (the chain of 4.1) |

All of these work on optional groups. An absent group neither orders anything
nor holds a resource. This follows CP Optimizer's and CP-SAT's optional
intervals.

### 4.7 Choosing the search: dv-solve's job, not the caller's

be-bc and rt-eng each hand-code a portfolio around `dvs_solver_solve`. They run
a clause-learning search for 20 restarts and take its solution or its UNSAT.
If it gives up, they restore and run the plain search under the full budget
(be-bc `solve_cache.py`; rt-eng `zbc_solver.c`; set to this on 2026-11-30).

- Learning alone, under the full budget, thrashes on a wide all-different
  (70 of 100 lock instances), where the plain search answers at once.
- The plain search alone cannot refute the short-chain probes of §1.

This portfolio belongs in dv-solve, as an option on `dvs_solve_opts_t`, so the
two callers cannot drift. rt-eng mirrors `dvs_solve_opts_t` byte for byte (a
`_Static_assert` checks its size and offsets), so it changes in step. An
all-different explanation that learning can use would remove the reason for
the fallback.

## 5. How ir-core and bc use it

- **ir-core** stops laying out the hidden-node tree. For each state demand
  it records the pool's leaves, the state constraints and the writers. For
  each buffer or stream demand it records the producer templates, from
  `IclTable`/`InferPlanner` with no depth or size cap.
- **bc (pyvm, then rt-eng)**, at a state read:
  1. builds or reuses the graph (4.3);
  2. adds the chain at the horizon of 4.4 to the consumer's cone, with
     layer 0 pinned to the pool's current object and layer H being the
     consumer's input;
  3. solves the cone once;
  4. runs the plan's writers in order, each solved by itself (input pinned
     to the pool's object, output pinned to the planned `s_k`), and its exec
     body run;
  5. the consumer then solves as today, its input pinned to the pool's
     object, which is now `s_H`.

  The consumer's other constraints, and lookahead onto later traversals,
  take part in step 3, so the target state is chosen together with the rest
  of the cone.
- **The image** carries, per state demand, the writers and the narrow-state
  limit. The graph is built at run time, since it may depend on component
  attributes. For buffers it carries templates.

## 6. Validation

- **Scaling.** pssc `bench/infer_power`, swept to depth 32 or more, and a
  set of harder cases (pssc `bench/infer_hard/`, to be written): per-domain
  writers, wide state fields, writers with resource claims, several pools,
  targets that are unreachable, and cones that couple the target to other
  traversals. Target: depth 20 well under a second on both power models;
  growth roughly linear in depth at fixed state width.
- **Equivalence.** The pss-corpus inference tests (`flow/state_infer_writer`,
  `flow/buffer_infer_*`, `flow/stream_infer`, `flow/atomic_no_infer_inside`,
  `resource/prevents_inference`, `neg/infer_limit`, `flow/par_infer_enum`,
  `flow/select_infer_enum`) give the same checker verdicts. The enumeration
  oracles still reach every structure they reach today.
- **Soundness.**
  - Exhaustive harness cases for `prop_reach` (random small graphs, every
    bound combination of a short chain).
  - Every `prop_reach` explanation checked by the step checker.
  - Metamorphic: a chain at horizon H, with and without `prop_reach`, has the
    same solutions (the per-step constraints alone are exact).
  - A graph-built plan is cross-checked against BFS distance in tests.
- **Kill matrix.** pssc's fault-injection set (`fault_kill.toml`) still kills
  every fault, `atomic-infer` and `ignore-lock` in particular.

## 7. Plan

The plan, and its status, are in `growing-problems-plan.md`.

## 8. Open questions

1. **Variety.** With skips allowed, the shortest plan is the natural answer.
   The LRM does not fix a distribution. Proposal: a seeded slack s in
   [0, S] added to the graph distance, with the skip-last rule and
   `fair_pick` on the selectors, so that plans of length d..d+s are all
   possible. Detours then come only from what a longer plan admits.
2. **Several pools.** A writer that reads or writes two state pools couples
   their chains. One chain over the product state works when the product is
   narrow. Otherwise there are two chains with per-step coupling constraints,
   each with its own `prop_reach`. This is to be measured in the hard cases.
3. **Where the generator lives for rt-eng.** Templates (4.5) are generic
   enough to belong in dv-solve. The graph enumeration (4.3) is already a
   dv-solve function. What is left for rt-eng is the horizon loop, which is a
   few lines.
4. **Bit-blast engine.** It has no pins and no checkpoints, so growing
   problems stay on CDCL.
