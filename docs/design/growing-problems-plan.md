# Growing problems: plan and status

Design: `growing-problems-design.md`. This file is the status page. A fresh
session picks up from here.

| Step | What | Status |
|---|---|---|
| R1 | `prop_reach` in C: fire, explainer, solver-API constructor (`dvs_solver_add_reach`), Python binding (`SolveCtx.add_reach`) | done: `src/c/dvs_reach.c`; C API page |
| R2 | Harness: exhaustive small-graph cases; step-checker build passes | done in Python (`tests/unit/test_reach.py`: brute force + side constraints that force learning; clean under `build-check/`, and a broken explainer is caught 85 times). C harness rows: todo |
| R3 | Graph enumeration (`dvs_solver_enumerate`, projected) | done: `src/c/dvs_enumerate.c`, `SolveCtx.enumerate`, `tests/unit/test_enumerate.py` |
| R4 | dv-solve-level benchmark: power models as raw problems (per-step guarded encoding, with and without `prop_reach`), depth 4..32. **Decision point** | done: `bench/reach/power_chain.py`; results below. Decision: go |
| R5 | be-bc: state chains through the chain encoding; replace `_chain_probe` for state reads | done: be-bc `interp/state_chain.py` plans on `add_reach`, edges by `enumerate`; pssc `test_bc_infer_state_chain.py` |
| R6 | Hard cases, pssc `bench/infer_hard/`, and refinement | done: 9 models pass 3/3 seeds (`bench/infer_hard/run_hard.sh`) |
| G1 | Optional groups, templates, open demands (Stage A). Steps G1a-d in `scenario-shapes-design.md` §8 | done: G1a; G1b `src/c/dvs_instance.c`; G1c/d `dv_solve/arrange.py` (grow literals, not a core: see the design §4.3) |
| G4 | Buffer and stream demands on templates; retire the hidden-node tree. Steps G4a-d in `scenario-shapes-design.md` §8 | done, Stage A: G4a (ir-core `shapes.py`), G4b-c (be-bc `shape_infer.py`; level growth, shortest first), G4d (no switch; the hidden tree kept for state chains only) |
| G5 | Precedence, disjunctive and cumulative propagators | done as hoisting before a `parallel` (`scenario-shapes-design.md` §5.3a); the C propagators only if a bench shows the decomposition is slow |
| G0b | The learn-then-plain portfolio as a solve option | todo |
| G7 | Shapes and templates from the image | done for pyvm (`scenario-shapes-design.md` §5.2e); rt-eng guard only |

## Status notes

- 2026-12-02: G5 done as hoisting (`scenario-shapes-design.md` §5.3a;
  owner ruling: decomposed first). Driver: a parallel branch's consumer
  whose only producers lock an instance the branch cannot have failed
  ("hold + read" on one instance), and leaked dv-solve's `_Unsat`. Now
  `Arrangement.demand` records a demand nothing serves and `solve`
  returns `SOLVE_UNSAT`. be-bc `Activation.par_infer` runs such a chain
  before the parallel, as `atomic_infer` does for an atomic block, and
  keeps a chain that can be had in its branch there. Pending fault
  `par-hoist` calibrates the 4 new tests in `test_shape_infer.py` (model
  and image). No image or bytecode change. Suites: pssc unit 5,428 pass, 6
  strict xfails (the 2 untracked-doc failures only); compliance 2,769
  pass; be-bc 626; inference integration 157 + 2 xfail; dv-solve 1,799
  pass with the same 2 old failures.
- 2026-12-02: G7 done for pyvm (`scenario-shapes-design.md` §5.2e). The
  image carries a shape section (`zbc_act.shape0`, the record's old pad
  word): stream groups, the shapes a run reads, each shape node's template
  as a dv-solve blob built at write time, and the consumers' cones' read
  sets. A component attribute is no longer baked into a template: the
  arrangement fixes it per instance (`Arrangement.template(fixed=)`,
  dv-solve `test_arrange.py`). G4d's inert shape nodes and the image's
  stream refusal are gone; the activation round-trip check covers every
  tree again, shapes included. rt-eng refuses at load an image whose shape
  section counts a stream partner. `release_zbc_sha256.json` regenerated:
  the same 9 models (`flow.stream.infer` now images). The G7 strict
  xfails pass (image runs in `test_infer_planner.py`, the sim bench's
  shape cases). `bench/infer_buffer --image`: the same chains and times
  as in memory. Suites: pssc unit 5,424 pass with 6 strict xfails (the 2
  untracked-doc failures only); compliance 2,769 pass; be-bc 626; ir-core
  263; dv-solve the same 2 old failures (`test_stack_recursion`, fails on
  HEAD; be-py `then_body`). Next: G5, or the arrangement's "why".
- 2026-12-02: G4d done for buffers and streams (`scenario-shapes-design.md`
  §5.2d). Owner ruling on scope: state chains keep their hidden writer
  nodes (`_infer_next`'s state path, `_chain_probe`, the planner), and an
  image does not carry shapes until G7. The switch is gone
  (`PSSToScenarioPass(shapes=)`, `ZSP_SHAPES`); retired: the hidden buffer
  and stream-partner nodes, `_stream_pick`, `_why_producers`,
  `ScBufferPick.infer`, `ScActionNode.stream_infer`. Added for it: shapes
  per candidate instance (a consumer whose instance is a choice is arranged
  one instance at a time, tied by an INFER constraint), component
  attributes in shapes (`comp_constraints`, `ScShape.comp_reads`), a
  located refusal for a port only multi-stream actions serve, and the cut
  report's view of shape nodes. An image keeps shape nodes, inert when read
  (`tree.inert`), so a model that never needs inference still images and
  runs on both engines; a stream partner through shapes refuses the image.
  The arrangement names no conflict yet: two `test_infer_debug.py` tests
  are strict xfails for it, and the image runs of inference are strict
  xfails on G7. `release_zbc_sha256.json` regenerated: the 9 corpus
  models with inferable producers (`flow.stream.infer` now refuses).
  Suites: ir-core 263, be-bc unit 626, bc compliance and hand-off 1,286
  (with the calibration files), pssc unit 5,408 pass with 10 strict
  xfails (the 2 untracked-doc failures only); dv-solve unchanged.
  `bench/infer_buffer`: W = 4, d = 3 gives 4 actions on every seed;
  W = 8, d = 20 gives 26-104 actions in 40-445 ms. Next: G7 (shapes in the
  image), or G5. (G7 done since: see above.)
- 2026-12-02: G4c done, Stage A, behind the same switch
  (`scenario-shapes-design.md` §5.2c). A shape with a stream port takes
  part, in a chain role (its stream a demand) or a partner role (its
  stream the supply), one template each; a pair starts together, both
  sides' stream leaves pinned. An explicit traversal's unpartnered stream
  is arranged at its solve (`tree.stream_shapes`), replacing
  `stream_infer`. Lifted, with calibrated tests: an inferred action whose
  stream needs a partner, and a stream of an action traversed more than
  once (none of its traversals in a parallel or schedule block).
  With it, the owner's ruling on §9 question 8 (prefer shorter chains):
  growth by level (`Arrangement(growth="levels")`, the default; §5.2b),
  the shortest chain where structure decides it, up to `max_levels` when
  one is set (none by default since 2026-12-04: the reach hulls of
  scenario-shapes §5.2b make an unclosable level free and a closable one
  a propagation walk); past them `SOLVE_DEEPER`, and the caller grows by
  path in a new context. dv-solve adds `dvs_solver_set_mark` (`DVS_MARK_NONE`/`ZERO`/
  `FIRST`). A hull propagator over a demand's suppliers was built and
  removed: before an instance's presence is decided its leaves are
  unbounded, so it narrowed nothing. Not done: shapes with more than one
  stream port, same-type pairs, early `pre_solve`, the shapes "why",
  images. Suites: dv-solve 1,794 pass (the same 2 old failures); ir-core
  263, be-bc unit 626; bc compliance and hand-off pass with shapes on and
  off (1,286 on, with the lookahead and claim calibration files; 1,281
  off, without them); pssc unit off 5,413 pass (the
  2 untracked-doc failures). Switch on: 29 fail, all by design: the 21 of
  G4b, plus 3 `test_activity_bc_runs.py` and 2 `test_infer_planner.py`
  tests that inspect `stream_infer` hidden nodes or run a stream from an
  image, `test_atomic_inference_runs_from_a_saved_image`, and
  `test_bc_c_engine_refusals.py[flow/stream_infer]` (image refusals).
  Next: G4d (retire the hidden tree).
- 2026-12-02: G4b done, Stage A, behind `PSSToScenarioPass(shapes=True)` /
  `ZSP_SHAPES=1` (as built: `scenario-shapes-design.md` §5.2a). One hidden
  node per (consumer, shape), reused for each instance. bc's arrangement
  is over the consumer's cone, with offers of pool objects
  (`Arrangement.offer`, `Arrangement.fix` added here). Corpus and bc
  compliance: same verdicts on and off (1,478 pass; 374 arrangements).
  `bench/infer_buffer/run.py`: W = 8, d = 20 in 19-351 ms, where the hidden
  tree fails at d = 3. With the switch on, these pssc tests fail by design,
  since each inspects the hidden tree, runs from an image, or asks the
  planner's "why": `test_infer_planner.py` (`..._is_a_hidden_node_solved_with_its_consumer`,
  `..._runs_from_a_saved_image` x2), `test_infer_debug.py` (2),
  `test_cuts.py::test_an_inferred_producer_is_bounded_by_the_model`, and
  every test that writes an image of an inferring tree, which now refuses
  (`test_sim_tb.py::test_sim_inferred_actions_match_standalone_pyvm`,
  `test_native_session.py::test_buffer_picks_run_alike_on_both_engines` x12,
  `test_release_zbc.py::test_release_zbc_unchanged`,
  `test_bc_c_engine_refusals.py`): 21 in all, besides the two doc failures on
  untracked files that fail either way. With the switch off the suite is
  unchanged (5,398 pass). Open:
  early `pre_solve`, a "why" for arrangements, shapes in images (G7), and
  growth bias (§9 question 8). Next: G4c (streams).

- 2026-12-01: G1b-G1d done. Templates and instances in C
  (`dvs_solver_add_template`/`dvs_solver_instantiate`, `dvs_instance.c`:
  the template's expressions renumbered by `dvs_tmpl_assemble` and added
  guarded, 8-40 us per instance). Demands and Stage A growth in Python
  (`dv_solve/arrange.py`) over them: a demand's GROW literal, decided before
  everything and tried 0 first (`dvs_solver_mark_first`), is the place to
  grow when a solution sets it, so no failed-assumption core was needed.
  `bench/arrange_tree.py`: W = 8, d = 20 in 12 ms, 180 instances (the
  pre-expanded tree is refused at W = 4, d = 7). Sharing is correct but off:
  it times out at d = 10. Tests `test_instantiate.py`, `test_arrange.py`
  (an independent oracle over 150 random template sets, calibrated with
  limit 0). Next: G4a.
- 2026-12-01: G1a done: `dvs_solver_add_constraint_guarded` /
  `SolveCtx.add_constraint(guard=)` (groups: members wait for presence 1,
  pinned to lo when absent; presence tried 0 first). Tests
  `tests/unit/test_add_guarded.py`; bench `bench/guarded_tree.py`; per-solve cost `bench/piece_overhead.py`. Findings
  and the piecewise-scaling requirement in `scenario-shapes-design.md` §6:
  LCG required; one context caps at 65,535 propagators (`uint16_t prop_id`),
  ~7k instances, so growth (G1c/d) and the cut points are mandatory. Next:
  G1b (templates, instantiate in C).
- 2026-12-01: G1/G4 designed in `scenario-shapes-design.md` (shapes =
  templates per inferable action type; dv-solve arranges instances to meet
  demands; bc builds actions from the scenario shape). Open questions §9.

- 2026-11-30: Design revised. The reach propagator replaces the table
  constraint as the core of state chains.
- 2026-11-30: R1, R2, R4 done. R4 (`bench/reach/power_chain.py`, 3 seeds,
  median; `steps` = per-step encoding alone at the exact horizon, `ladder` =
  `steps` growing H 4, 8, 16, ... from below, `reach` = `steps` + reach):

  | model | depth | steps | ladder | reach |
  |---|---|---|---|---|
  | 4 domains, levels 0..5 | 20 | 0.14 s | 0.27 s | 0.009 s |
  | 8 domains, levels 0..3 | 16 | 9.2 s | 9.2 s | 0.055 s |
  | 8 domains, levels 0..3 | 24 | 10.3 s | 14.5 s | 0.10 s |
  | 6 domains, levels 0..7 | 30 | 10.6 s | 11.0 s | 0.16 s |
  | 6 domains, levels 0..7 | 42 | 10.7 s | 23.8 s | 0.46 s |

  The chain-with-skips encoding alone already beats bc's probe search by two
  orders of magnitude on the report's model: bc's 32 s at depth 16 came from
  its encoding, not from the solver. On bigger state spaces only reach stays
  flat. Horizon slack (H = distance + 12) costs reach about 2x.
- 2026-11-30: R3 done. Fixed in it: the forbidding clause watched the
  projected variables as given, but a variable the compile made an alias
  (`o.d1 == i.d1`) is never assigned, so the clause never fired and the
  same row came back until the propagator table was full (300 s, then -1, on
  the per-domain power model's `d0_up`). It now watches representatives, as
  `dvs_reach.c` does, and is queued when added (`test_a_projected_alias`).
