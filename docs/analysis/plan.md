# dv-solve analysis: results schema and sizing algorithms

Branch `analysis` (from `main` 7c010cf, release 0.7.0). Nothing committed yet.

## Goal

dv-solve answers questions about the *space* of a constraint problem, not just
one solution: how big each variable's reachable range is, which ranges are
reachable at all, and how many solutions there are. Results go out as a
documented, versioned JSON file. The first consumer is the Verilator dv-solve
fork, which will use the bounds to choose coverage bins (`bounds.json` in the
Verilator design). Later consumers are blind-spot classification and PyVSC.

Background (read first, outside this repo):

- `/packets/verilator/verilator-rand-coverage/verilator-rand-coverage/rand-coverage/analysis-engine.md`
  -- §1, §2.1, §4 (layer 4 "Analysis results", §4.1), §5 (engine primitives).
- `/packets/verilator/verilator-rand-coverage/verilator-rand-coverage/rand-coverage/design.md`
  -- §5.3 (`bounds.json` draft), §5.4 (`analysis.json` draft).
- In this repo: `docs/verilator_problem_buffer.md` §2 "Analysis section"
  (:137-160, planned, unimplemented), `docs/text_form.md`.

## Ground rules

- Do NOT `git commit` or `git push`. The owner does that.
- Build and test output goes to log files; report pass/fail and tails only.
- Least code that works. Reuse existing machinery (compile-time propagation,
  `bounds_shave`, checkpoint/restore, `dvs_solver_enumerate`, solve budgets);
  don't add a parallel mechanism.
- Every result carries a precision (`exact` | `over` | `unknown`). A budget that
  runs out gives `unknown` or a sound over-approximation, never a wrong answer.
- Sound means: a reported range always contains every solution value; a value
  reported unreachable really is.
- Tests: C tests in `tests/c/` registered with `add_test`; Python in
  `tests/unit/`. Cross-check exact results against brute-force enumeration on
  small problems.
- Ask (NEEDS_INPUT) on unsettled design choices, with a recommendation.
- Update **Status** below after each step.

## What exists (survey, 2026-12-11)

- Root propagation runs at the end of `dvs_solver_compile`; per-var interval
  bounds afterwards via internal `dvs_var_lo64/hi64` (`src/c/dvs_ctx.h:709`),
  with interior holes (`TRAIL_HOLE`) and known bits (`src/c/dvs_kb.h`).
- `bounds_shave(ctx, max_iters)` (`src/c/dvs_shave.c:15`) -- singleton-arc
  consistency on bounds -- runs only inside solve, after the search-base setup at
  `src/c/dvs_search.c:~4060-4086`. Not public.
- Temporary constraints without rebuilding: `dvs_solver_checkpoint/restore`,
  `add_constraint[_guarded]`, `pin_var`, `exclude_value` (`src/c/dv_solve.h`);
  Python `SolveCtx.checkpoint/restore/pin/add_constraint` (`src/dv_solve/ctx.py`).
- Per-call budget: `dvs_solve_opts_t.max_restarts` (deterministic) and
  `time_limit_ms`; exhaustion returns TIMEOUT.
- Projected enumeration: `dvs_solver_enumerate` (<=16 vars, `max_sols`, -3 on
  overflow). No model counting.
- Independent groups: union-find in `src/c/dvs_components.h`, used only by the
  bit-blaster.
- Text form: `dvs_problem_parse_text` / `write_text` (`src/c/dvs_text.c`);
  variables and constraints have names/ids and file/line/source; subexpressions
  (guards) have NO stable id. No Python binding for the text form. No CLI that
  reads the text form.
- No JSON library in the C build (hand-rolled writers in `dvs_oracle_core.c`).
- UNSAT cores only under `DVS_CONTRADICTION_ANALYSIS` (debug build). Not needed
  for this plan.

## Decisions (made by the owner's side; raise a question if code disagrees)

- **Algorithms in C**, exposed through a small public API in a new header
  (`src/c/dvs_analysis.h`); Python wraps it through ctypes as for `SolveCtx`.
- **JSON is written and read in Python**, not C (no C JSON dependency). The
  schema ships as a JSON Schema file in the repo plus a Markdown spec.
- **CLI:** a Python console script `dvs-analyze <problem.txt> -o results.json`
  that parses the text form (via a new ctypes binding for
  `dvs_problem_parse_text`), runs the analyses, writes JSON.
- **Scope of this plan: sizing only** -- bounds, segments, groups, counts,
  constraint-level (not subexpression-level) reachability. Predicate backbone,
  cell enumeration, MUSes and sampling dry-runs are later (they need stable guard
  ids, which is an open question for the text form).
- Results are keyed by a content hash of the problem text, so stale results are
  detectable.

## Phase A: results schema

- **A1.** Write `docs/analysis/results_schema.md`: the analysis-results format
  (layer 4 of analysis-engine.md §4). Top level: `format`
  ("dv-solve-analysis"), `version` 1, `problemHash` (sha256 of the canonical text
  form), `tool` {name, version}, `budget` used, and per problem:
  - `groups`: independent variable groups (var names), with per-group count.
  - `vars`: per var `{name, width, signed, lo, hi, precision, intervals?,
    values?, knownBits?, count?}`. `intervals` = sorted disjoint reachable
    ranges at the granularity asked for (segments); `values` for small domains.
  - `constraints`: per constraint id `{id, canHold, canFail, precision}`
    (constraint-level reachability: SAT(rest & c) / SAT(rest & !c); `canFail`
    false means redundant/implied).
  - `count`: `{value | log2, precision}` for the whole problem, product of group
    counts.
  Map each field to design.md §5.3 `bounds.json` so the Verilator fork can read
  this file directly (or say what a thin adapter must do). Keep fields that
  §5.4 / blind-spot work will add out, but leave room (`callsites`-style
  extension, unknown keys ignored).
- **A2.** `src/dv_solve/schemas/analysis-results-v1.schema.json` matching A1,
  plus one hand-written example under `docs/analysis/examples/`, validated in a
  unit test (use `jsonschema` if already a dev dependency; otherwise a minimal
  structural check -- don't add a dependency without asking).

## Phase B: sizing algorithms (C, then Python, then CLI)

- **B1. Hull bounds.** Public `dvs_analysis_bounds(ctx, var, mode, opts,
  &result)` with mode HULL: after compile, read lo/hi (+ holes, known bits).
  Precision `over`. Test: compile-time propagation results on small problems vs
  brute force (lo<=min, hi>=max).
- **B2. Shaved bounds.** Mode SHAVE: factor the search-base setup in
  `dvs_search.c` so `bounds_shave` can run standalone (no duplicate copy), run it
  under the budget, read lo/hi. Still `over`, tighter than HULL; a test where
  SHAVE is strictly tighter.
- **B3. Exact bounds.** Mode EXACT: binary search on the bound using
  checkpoint + `add_constraint(var <= m)` (or `>=`) + budgeted solve + restore,
  starting from the SHAVE interval; signed vars handled correctly. At most ~W
  solves per bound. Budget exhaustion returns the SHAVE result with precision
  `over`. Test: equals brute-force min/max; signed and wide (>64-bit: say what
  is supported, `unknown` otherwise).
- **B4. Segments.** `dvs_analysis_segments(ctx, var, cuts[], n, opts, out[])`:
  partition the exact (or shaved) range at the cut points plus N equal
  sub-ranges; one budgeted SAT check per segment (sat | unsat | unknown).
  Merge adjacent sat segments into `intervals`. Test vs brute force.
- **B5. Independent groups.** Union-find over constraints' variables on the
  CDCL side; reuse `dvs_components` if it fits rather than a second union-find.
  Expose group membership. Test: separable problem gives the expected groups.
- **B6. Counting.** Per group: (a) only unary constraints -> product of domain
  sizes from exact intervals (exact); (b) small group -> `dvs_solver_enumerate`
  up to a limit (exact), lifting the 16-var limit only if trivial; (c) otherwise
  an upper bound (product of exact per-var interval sizes, precision `over`).
  Problem count = product of group counts (log2 when large). No hashing-based
  approximate counting in this plan. Test vs brute force.
- **B7. Constraint reachability.** Per constraint: canHold / canFail via
  checkpoint + guarded add of c / !c + budgeted solve. Test: a redundant
  constraint reports canFail=false; a never-satisfiable one (soft) reports
  canHold=false.
  **Witness pool (added 2026-12-12, after B7 was done; built in C2):** B7
  probes `rest ∧ c` / `rest ∧ ¬c` with all other hards kept, so a model
  from one probe never falsifies another hard constraint: the pool cannot
  settle hard canFail. It does settle (a) canHold of every hard constraint
  from one SAT of the hards and (b) canHold/canFail of every soft, by
  evaluating the soft on pooled models of the hards. C2 applies those two
  shortcuts to B7.
- **B8. Python + CLI.** ctypes wiring for B1-B7 and for
  `dvs_problem_parse_text`; `dv_solve.analysis.analyze(problem, opts) -> dict`;
  `dvs-analyze` console script writing A1-format JSON, validated against A2's
  schema in a test. Run it on at least one problem text dumped by the Verilator
  `--solver-dvs` fork (or a hand-written equivalent if none is at hand; say
  which) and save it plus its output under `docs/analysis/examples/`.
- **B9.** Format, run the full C (`ctest`) and Python (`pytest tests/unit`)
  suites; record results here. Write `docs/analysis/README.md` (what the tool
  does, how to run it, precision semantics) -- short.

## Phase C: joint (cross) domains for 2-3 linked variables

Goal: per-variable bin edges that make a cross meaningful when constraints link
the variables, plus the reachability of each cross cell. Background and
sources: `research.md` § "Multi-variable (joint) domains for crosses" and
§ "Assessment". Do Phase C after B9.

Rules specific to this phase:
- A cell is `reachable` (has a witness) | `unreachable` (UNSAT of C ∧ cell) |
  `unknown` (budget). Never claim a cell is wholly feasible: with other vars
  present that is a ∀∃ query.
- Unreachable cells are **findings** (dead intent or over-constraint), reported
  for review. dv-solve does not decide to emit `ignore_bins`; the consumer
  does, opt-in.
- Bin edges must be **stable** under re-running and under unrelated
  constraint edits: derive them from constraint constants and exact
  breakpoints, not from samples. Samples may only *add* reachable witnesses
  and mass estimates, never move an edge.

Steps:
- **C1. Schema.** Add `crosses` to `results_schema.md`, the JSON schema and the
  example: `{vars, edges{var:[...]}, cells[{bins, status, witness?, count?,
  countPrecision?, nSamples?, hits?}], forbidden[...], derived[...]}`. Reserve
  `approx` precision, `lower` counts and `blockingConstraints` (names only).
- **C2. Witness pool + sampling pass.** Per analysis run, a bounded pool of
  full solutions: every SAT probe's model plus n draws from the normal solve
  path (seeded, deterministic). Used by C4/C5. Keep it local to the analysis
  code (no change to solve).
- **C3. Pair selection and coupling.** Pairs come from the caller (explicit
  cross list), else every pair of vars within a group that share a
  constraint. For each pair: EXACT min/max of `x+y` and `y-x`, done as for
  bounds but on an expression added through `add_constraint`, evaluated one
  bit wider than the vars so it cannot wrap (if the builder cannot widen,
  restrict to pairs whose HULL proves no overflow and report `unknown`
  otherwise). A derived range strictly tighter than the one implied by the
  per-var ranges means "coupled". For coupled pairs, emit a `derived` entry
  (`expr`, exact range, ON/OFF border values).
- **C4. Edges from a staircase.** For var x: its cut points (constants it is
  compared with) plus its EXACT range ends. For each x-segment between those
  edges, EXACT bounds of y under a temporary `x in segment`; y's edges are
  the union of its own cut points and the per-segment y bounds (merged
  within a tolerance, capped at N edges). Symmetric for y. An empty
  x-segment is a column of unreachable cells for free.
- **C5. Cell status.** Mark cells hit by the witness pool `reachable`. One
  budgeted SAT check `C ∧ cell` for each remaining cell. Compress the
  unreachable cells into maximal rectangles / projected subspaces
  (`forbidden`).
- **C6. Cell mass.** `hits` / `nSamples` from the sampling pass (estimate;
  labelled as the sampler's distribution, not uniform). Exact per-cell counts
  when the group is within the enumeration limit.
- **C7. Python + CLI + tests.** `dvs-analyze --cross x,y`; brute-force
  cross-checks on small problems: `x < y`, `addr + len <= LIMIT`,
  `mode == A -> len inside {...}`, an uncoupled pair (expect no `derived`,
  product edges), a pair with a third linked var (checks the ∀∃ rule). Record
  ctest/pytest results here.

## Open questions (ask when you reach them, with a recommendation)

1. Stable ids for guards/subexpressions in the text form (needed by the later
   predicate work, not by this plan): what should they be? Note findings only.
2. Wide variables (>64 bits): which modes support them in this plan?
3. Should results be embeddable as the problem image's "analysis section"
   (`verilator_problem_buffer.md` §2)? Note what that would take; don't build it.

### Findings (2026-12-13)

1. **Stable ids.** Only whole constraints have ids: `(id N)` in the text form
   (`docs/text_form.md:110`, `dvs_text.c` print/parse), printed only when
   non-zero; `dvs_prop_constraint_id` maps a propagator back to it. Without
   one, results fall back to `#<k>` (text order), which moves on any reorder.
   Subexpressions have nothing stable: `%N=` labels are renumbered on each
   print, node offsets follow build order, and the builder does not
   hash-cons (DAG sharing comes from Verilator reusing nodes). The image
   format has no subexpression ids either. Recommendation: name a node by
   its owning constraint id plus a child-index path from the root
   (`c12/0.1`), with a structural hash of the subtree's canonical text as a
   cross-check. That needs Verilator to always emit a non-zero `(id N)`
   derived from something stable (class, block, constraint index).
2. **Wide variables (>64 bits).** No analysis supports them. Bounds,
   segments, derived, staircase and cell return `DVS_ANALYSIS_WIDE`; count
   leaves a group with a wide member inexact; sample, enumerate and reach use
   CDCL, whose compile rejects them (`DVS_COMPILE_UNSUPPORTED_WIDTH`); pool
   and sample values are `int64_t`. **Gap found:** `analysis.py` compiles
   the whole problem on CDCL first, so one wide variable makes *every*
   variable `unknown` with no groups (checked: `(var x u4) (var w u80)
   (hard (< x 5))` gives `x` unknown). Recommendation: per-variable
   `unknown` for wide vars only (analyse the narrow groups without them, or
   fall back to bit-blast for groups/reach); bit-blast EXACT bounds are
   feasible later (`dvs_bbsolver` `sess_push/sess_add/sess_pop`,
   `solve_assuming`, `value_wide`; incremental CaDiCaL only) but need a wide
   value path through `dvs_bounds_t` and Python. Per-variable fallback done
   (see Status, 2026-12-13); bit-blast bounds for wide vars still open.
3. **Image "analysis section".** `verilator_problem_buffer.md:137-160` plans
   an optional versioned section (ignored on version mismatch, never needed
   for correctness, re-derived and compared in debug builds) holding groups,
   per-var `[lo, hi]`, elaboration rewrites, engine per group and a sampling
   plan. Of the results JSON it covers only `groups[]` and `vars[].lo/hi`;
   precision, intervals, knownBits, counts, reachability and crosses have no
   slot. Building it: a header field (offset + version) and a format-version
   bump (v8 today, `dvs_writer.h:28`), layout asserts (`dvs_image.c`), a
   writer in `dvs_builder.c`, checks in `dvs_validate.c` and `dvs_handle.c`,
   text print/parse (`dvs_text.c`), and a compile-side consumer with the
   debug re-derive check. Recommendation: embed only exact, cheap-to-check
   facts (groups, EXACT `lo/hi`, maybe knownBits); keep the full JSON as a
   sidecar keyed by `problemHash`.

## Status

(Runner: one line per step, newest last.)

- 2026-12-11: plan written; branch `analysis` created; nothing implemented.
- 2026-12-11: A1 done -- `docs/analysis/results_schema.md` (format, precision
  rules, integers > 2^53 as decimal strings, constraint ids `c<id>` / `#<k>`,
  mapping to `bounds.json`).
- 2026-12-11: A2 done -- `src/dv_solve/schemas/analysis-results-v1.schema.json`
  (added `schemas/*.json` to package-data in `pyproject.toml`),
  `docs/analysis/examples/hand_written.json`,
  `tests/unit/test_analysis_schema.py` (10 passed). `jsonschema` 4.26 is in the
  venv but not a declared dependency: the test skips without it.
- 2026-12-11: B1 done -- `src/c/dvs_analysis.h/.c` (`dvs_analysis_bounds`,
  modes HULL/SHAVE/EXACT, `dvs_bounds_t` {lo, hi, kb_mask/value, width,
  is_signed, precision, n_solves}); HULL only so far (SHAVE/EXACT return
  `DVS_ANALYSIS_BAD_MODE`). Vars > 64 bits return `DVS_ANALYSIS_WIDE`
  (precision unknown): CDCL compile rejects them anyway
  (`DVS_COMPILE_UNSUPPORTED_WIDTH`). Under bit-blast HULL is the declared
  range. `tests/c/test_analysis_bounds.c` (ctest `test_analysis_bounds`):
  80/80, also with `DVS_KB=1`.
- 2026-12-11: B2 done -- `DVS_BOUNDS_SHAVE`: checkpoint, propagate,
  `dvs_search_seal_root` (factored out of `_solver_solve`, which now calls
  it), `bounds_shave` (cap 100000 removals, `opts->time_limit_ms` via
  `prop_deadline`; `max_restarts` unused), read like HULL, restore. New code
  `DVS_ANALYSIS_UNSAT` (-4). Test: all cases in HULL/SHAVE/HULL, SHAVE within
  HULL, HULL unchanged after, solve afterwards OK; `(|| (== x 3) (== x 9))`
  HULL [0,15] vs SHAVE [3,9]; UNSAT case. 295/295; full ctest 51/51.
- 2026-12-11: B3 done -- `DVS_BOUNDS_EXACT` (`bounds_exact_mode`): SHAVE
  range, one solve for a witness, then binary search per bound in key order
  (signed: sign bit flipped), each probe = checkpoint + add `var [US]GE/[US]LE
  m` + reset + budgeted solve + reset + restore; SAT probes jump to their
  value. TIMEOUT -> SHAVE range, OVER. Test: EXACT == brute force for every
  case; u40/u64 and s40/s64 cases; EXACT UNSAT. 401/401; ctest 51/51.
  Found (not fixed, solver bug): `(var y u64) (hard (>= y x))` -- compare
  propagation wrong for a u64 range past 2^63 (pin x=1000 fails), so
  SHAVE/EXACT say UNSAT there. No budget-exhausted test (no easy hard case).
- 2026-12-11: B4 done -- `dvs_analysis_segments` (EXACT range, split into
  n_equal parts plus at each cut; a cut c starts a segment at c) and
  `dvs_analysis_intervals` (drop UNSAT, join touching SAT/UNKNOWN; EXACT
  precision only if no UNKNOWN). One solve per segment with `lo <= var <=
  hi` (`exact_probe2`). Fix: a probe whose add returns DVS_COMPILE_UNSAT is
  UNSAT (was taken as TIMEOUT; also affected EXACT). Intervals are an
  over-approximation at segment granularity (header doc). Test: one-value
  segments == brute force; coarse/cut splits SAT iff a solution inside;
  full u64 range in 3 parts + a one-value gap. 1035/1035; ctest 51/51.
- 2026-12-11: B5 done -- `dvs_analysis_groups(ctx, group_of, n, &n_groups)`.
  `dvs_components` only exists on the bit-blast side (built in
  dvs_bbsolver.c), so the CDCL side gets its own small union-find over
  propagators' watched vars (`prop_watched_vars`), guard vars and
  `var_alias`, the same joins `dvs_linprobe.c` `_build` makes. Aux vars join
  but get no entry; groups numbered by first declared var; bit-blast ctx ->
  one group. Constraint ids per group not yet given (B8 can map
  `dvs_prop_constraint_id` per prop to its group). Test: 3 problems
  (separable, aux + disjunction, chain). 1044/1044; ctest 51/51.
- 2026-12-11: B6 done -- `dvs_analysis_count(ctx, group_of, n, group,
  enum_limit, opts, &dvs_count_t)` and `dvs_analysis_count_product`.
  `dvs_count_t` = value (if it fits 64 bits) + log2 + precision + n_solves.
  Per group: product of members' EXACT range sizes (each cut to 2^unknown
  bits) = upper bound, OVER; then if <=16 members and enum_limit > 0,
  `dvs_solver_enumerate` projected on the members (other groups' vars are
  free, so the projection is the group's own count) -> EXACT, or the bound
  if it passes the limit. UNSAT -> exact 0. Deviation from plan (a): no
  separate "unary only" path -- a single-var group is exact only by
  enumeration (a unary `!=` leaves no hole in the root domain, so the range
  size alone is not provably exact); large unary domains give OVER.
  Test vs brute force on all `g_cases`, limit/bound paths, 2^128 log2-only,
  UNSAT, product rules. 1073/1073 (also DVS_KB=1); ctest 51/51.
- 2026-12-11: B7 done -- `dvs_analysis_constraint(problem, soft, k, opts,
  &dvs_constraint_reach_t)`: can_hold / can_fail each YES/NO/UNKNOWN, plus
  constraint_id and n_solves. Deviation from plan: works on the
  `dvs_problem_t`, not a ctx -- a compiled ctx cannot drop a hard
  constraint, and a guarded add would still leave c in. Per answer: copy the
  problem (pool + room), unlink top-level constraint k (text order) and all
  top-level softs, add c or `!c` as hard, compile a fresh CDCL ctx, one
  budgeted solve (compile UNSAT -> NO). New rc `DVS_ANALYSIS_COMPILE` (-5).
  Foreach-body constraints are neither tested nor removed. Test
  `test_reach`: redundant hard -> can_fail NO, never-holding soft ->
  can_hold NO, contradicting hards, others-unsat, non-boolean `x`, id 7,
  brute force on `g_cases`. 1101/1101 (also DVS_KB=1); ctest 51/51.
- 2026-12-11: B8 done -- `src/dv_solve/analysis.py` (ctypes wiring for
  B1-B7, `analyze()`, `main()`; console script `dvs-analyze`), example
  `docs/analysis/examples/packet.dvs/.json` (hand-picked problem; test checks
  it is schema-valid and matches a fresh run). Analysis + schema tests 20/20.
- 2026-12-11: B9 done -- ctest 51/51. `pytest tests/unit` in 5 chunks
  (needs `CMAKE_GENERATOR=Ninja`: the `libdvs` fixture runs `cmake --build
  --parallel`, i.e. unbounded `make -j`, and got the run OOM-killed):
  1904 passed, 13 skipped, 1 xfailed, 5 failed. All 5 failures also fail on
  HEAD (7c010cf, built in a scratch worktree), so they are not from this work:
  `test_e2e::test_implication_constraint[native]` (zuspec-be-py
  `ImplicationConstraint` has no `then_body`), and 4 Verilator-mode tests
  (`test_verilator_mode_sampling::test_verilator_mode_randomizes_a_large_array`,
  `test_vlt_protocol::test_a_lt_b_commands_and_distribution`,
  `test_vlt_protocol::test_wide_hash_commands`,
  `test_vlt_shapes::test_cleared_array_default_constrains_reads`: solver
  answers `unknown`). No formatter configured. `docs/analysis/README.md` added.
- 2026-12-12: C0 done -- no problem *text* from the Verilator `--solver-dvs`
  fork exists (it compiles images into the model; its `--solver-log` writes
  SMT-LIB2). Hand-translated the linked problems of a real solver log
  (`verilator-dvs-integ/test_regress/obj_vlt/t_constraint_rand_sampler/solver.log`)
  to the text form: `examples/vlt_sampler_lt.dvs` (v0 u7, v1 u15:
  `v1 > v0`, `v0 < 100`) and `examples/vlt_sampler_le33.dvs` (v0 u33, v1 u5:
  `v0 <= v1`, `v1 < 20`), with `dvs-analyze` output beside them. Linked
  pairs: (v0, v1) in both. The log's third problem (three u31 vars, each
  `< 1000`) has no linked pair. Another log (`logs/p5f-solver.smt2`) links
  8 s32 vars through a signed sum. No SMT2-to-text converter exists.
  Test `test_saved_verilator_examples_are_current` keeps both outputs current.
- 2026-12-12: C1 done -- `crosses[]` in `results_schema.md`, the JSON
  schema (`cross`, `cell`, `forbidden`, `derived`, `countPrecision` defs)
  and `examples/hand_written.json` (len x kind). Choices: `edges[v]` are
  bin starts plus `hi + 1` (bin i = `[e_i, e_{i+1} - 1]`); `cells[].bins`
  are bin indices in `vars` order; `forbidden[].bins` = `{var: [first,
  last]}` index boxes, a var left out = all bins; `nSamples` sits on the
  cross (also allowed on a cell), `hits` on cells; `derived` carries
  `impliedLo/Hi` and `on`/`off` border values. Reserved (accepted, not
  produced): precision `approx`, count precision `lower`,
  `blockingConstraints`. Schema + analysis tests 30/30.
- 2026-12-12: C2 done -- witness pool in `dvs_analysis.{h,c}`:
  `dvs_analysis_pool_new(p, cap)/_free/_add(ctx)/_sample(n, seed, opts)/
  _size/_solves/_model(i)/_holds(i, soft, k)`, passed to the analyses as
  `dvs_analysis_opts_t.pool` (new field; Python `_Opts` updated, passes
  NULL). A model keeps all var values plus whether each top-level hard/soft
  holds (`dvs_expr_truth`, unevaluable = unknown), computed at add time.
  Fed by every SAT probe of bounds/segments (`exact_probe2`) and
  `dvs_analysis_constraint`; dupes dropped, full = drop new. B7 shortcut,
  general form: answer YES with no solve when a pooled model satisfies every
  hard except k and makes k hold/fail (covers hard canHold and soft
  canHold/canFail; NO always needs a probe). `test_pool` in
  test_analysis_bounds.c: 7 solves with the pool (2 of them draws) vs 12
  without, same answers. Found: SHAVE/EXACT bounds treat soft constraints as
  hard (`x<5`, soft `x>3` gives EXACT [4,4]; an unsatisfiable soft gives
  DVS_ANALYSIS_UNSAT); HULL is right. Pre-existing (B2/B3); item C2b.
- 2026-12-12: C2b done -- bounds, segments and count describe the hard
  constraints only. `softs_off()` in dvs_analysis.c, called after each reset
  inside the analysis checkpoints (SHAVE propagate, `exact_probe2`, count's
  enumerate): pins each soft's assumption var to 0 on the trail and sets
  `n_assumptions` to 0 (the checkpoint restore brings both back). New cases
  `soft`, `soft-unsat`, `soft-two` (brute force over hards) and
  `test_softs_kept` (a solve after the analyses still honours the softs);
  1395/1395, 46 fail without the fix. Saved example JSONs unchanged.
  Residual (guess, untested): a `!=` soft's compile-time tightening may not
  undo (see `_solver_solve_relax` comment in dvs_search.c).

- 2026-12-13: B3 u64 bug fixed -- compare propagators passed a u64 var's raw
  int64 bound to a narrower var (2^64-1 stored as -1 read as `<= -1`), so
  u40/u64 `y >= x` was UNSAT. New `var_bound_to_order` / `var_val_lt`
  helpers (dvs_ctx.h) used in le/lt/eq/ne_64, both reifications,
  `disj_clause` (dvs_prop_templates.c) and the alias merge (dvs_compile.c).
  Tests: test_wide64 back on `y >= x` (EXACT/SHAVE), `run_mixed_all` in
  test_cdcl_typed.c (15 solves), 13 mixed-width cases in
  test_prop_exhaustive.c (9 fail at HEAD). test_analysis_bounds 2006/2006
  (also DVS_KB=1); ctest 51/51; pytest analysis 47/47; `-k "compare or wide
  or u64 or unsigned"` 230 passed, 1 failed (test_wide_hash_commands, known).
  Full `pytest tests/unit` not yet re-run.
- 2026-12-13: review before commit. Soft cases `soft-ne`, `soft-ne-pair`,
  `soft-clash`, `soft-many` added to `g_cases` (`!=` softs at domain ends,
  contradicting softs, 7 softs on 3 vars; brute force over hards): all pass,
  so neither the `!=` tightening residual (C2b) nor the "all assumption vars
  pinned to 0" quirk (`dvs_search.c` `_solver_solve_relax` comment) shows up
  in the analyses. The count "limit too small" check now runs only on
  one-group cases (the limit is per group). test_analysis_bounds 2871/2871
  (also DVS_KB=1); ctest 51/51; full `pytest tests/unit` in 5 chunks: 1931
  passed, 13 skipped, 1 xfailed, 5 failed -- the same 5 as B9. `jsonschema`
  added to the `dev` extra and ivpm.yaml. Open questions answered below
  (findings only). Committed in two parts: the u64 compare fix, then the
  analysis work.
- 2026-12-13: wide-var fallback (follow-up to open question 2), Python
  only. `_split_wide` (analysis.py) links top-level items by the variables
  and `%N` labels they name; every item linked to a declaration over 64 bits
  is dropped and its variables tainted, and wide declarations become 1-bit
  placeholders (ids kept). The CDCL analyses run on that narrowed problem;
  tainted vars and dropped constraints are `unknown` with `reason: "wide"`,
  the problem count `unknown`. `_wide_check` runs `BVSatCtx` on the dropped
  part alone (declarations + dropped items): SAT -> narrow results exact
  (the parts share no variable); UNSAT -> problem UNSAT, kept constraints
  canHold/canFail false; undecided (`unique`/`source` in the dropped part,
  or the engine gives up) -> `_unproven` turns exact into over and drops
  reachability claims. Explicit `--cross` with a tainted var -> ValueError;
  `auto` skips them. `reason` added to the schema (var, constraint) and to
  results_schema.md/README. Tests: `test_wide_vars_split` (7 problems, each
  checked equal to its narrow part analysed alone, incl. a label-numbering
  gap, a narrow `unique`, a `dist` on a signed wide var with bounds),
  `test_wide_part_unsat`, `test_wide_part_unproven`, `test_wide_crosses`;
  analysis pytest 57/57. No budget on the bit-blast check (kissat runs to
  the end).

## Notes

- 2026-12-11: prior-work survey in `docs/analysis/research.md`. Main
  takeaways: reuse SAT witnesses across probes (B3/B4/B7), box-partition
  upper+lower count bounds (B6), hashing-based approx counting and sampling
  dry-runs as the next scope; multi-variable (cross) domains: per-cell
  status with sample-first witnesses, staircase breakpoints as bin edges,
  octagon-by-probes coupling detection, derived coverpoints. Not yet
  adopted into the steps above.
- 2026-12-12: Phase C (joint/cross domains) added at the owner's request.
  Witness-pool reuse in B3/B4/B7 and box-partition count bounds are in
  `research.md` but not adopted.
- 2026-12-12: C3 done -- `dvs_analysis_derived()` (dvs_analysis.c/.h):
  EXACT min/max of x+y / y-x, cast signed to max(wx+!sx, wy+!sy)+1 bits
  (the builder widens with `dvs_builder_expr_cast`; >64 bits -> WIDE),
  searched inside the range the per-var ranges imply; budget out -> implied
  range, OVER; `coupled` only when both per-var ranges are EXACT. Python:
  `analyze(crosses="auto"|[(x, y)])` emits `crosses[]` with one bin per var
  and one cell (C4/C5 refine), `derived` with impliedLo/Hi, on/off. Auto
  pairs: random vars in one group sharing a hard constraint (by name refs).
  Tests: test_derived_cases (all g_cases pairs, brute force), test_derived_misc;
  1460/1460; pytest crosses tests. No CLI flag yet (C7).
- 2026-12-12: C4 done -- `dvs_analysis_staircase()` (dvs_analysis.c/.h): EXACT
  y range per given x-segment (segment pinned in every probe; `exact_search`
  shared with EXACT bounds via `exact_probe3`'s pin), UNSAT segment = empty
  column. Python: `_cuts` reads `var op const` compares into `info["cuts"]`;
  `_cross` edges = EXACT ends + own cuts + the other var's staircase steps,
  capped at 17 edges (`_cap_edges`); one cell per bin pair, status from the
  staircases (`_cells`: unreachable columns / outside the y range, reachable
  y-end cells of unsplit segments), else `unknown` (C5). Tests:
  test_staircase_cases (all g_cases ordered pairs, brute force),
  test_staircase_misc; 1594/1594; pytest test_crosses_staircase_edges,
  test_crosses_cells_brute_force.
- C5 done (step 16): `dvs_analysis_cell()` (src/c/dvs_analysis.c): a pooled
  model inside the box answers SAT at once, else one budgeted solve with x
  pinned and y bounded (`exact_probe3`, pin now reports its value); returns
  SAT (witness x, y) / UNSAT / UNKNOWN. Python `_cross` checks every cell the
  staircases leave `unknown`, adds `witness`, and `_forbidden` compresses the
  unreachable cells into maximal boxes (greedy; a var spanning all bins is
  left out). Tests: test_cell_cases (g_cases pairs, 4x4 boxes, brute force),
  test_cell_misc; C 1990/1990; ctest -R analysis ok; quick pytest 39/39
  (test_crosses_cells_brute_force now requires no `unknown` cells, checks
  witnesses and that `forbidden` covers exactly the unreachable cells with
  maximal boxes). `blockingConstraints` not produced (left for later).
- C6 done (step 17). New C API `dvs_analysis_sample()` (keeps every draw of
  the default sampler, duplicates included; `pool_sample` now shares its
  loop, `sample_run`) and `dvs_analysis_enumerate()` (distinct hard-constraint
  solutions of up to 16 vars; `DVS_ANALYSIS_OVER` past the limit; count uses
  it). Python `analyze(samples=256)`: one seeded pass (seed 1, full problem,
  softs on) when crosses are asked; cross `nSamples`, cell `hits`,
  `budget.samples` (`_cell_hits`). Exact cell `count`/`countPrecision` when
  each group holding a cross var has <= 16 members and <= enum_limit
  solutions: product over those groups (`_cell_counts`). Schema: budget
  `samples`, `hits` description. Tests: test_sample, test_enumerate; C
  2002/2002; ctest 51/51; quick pytest 41/41 (brute-force test checks counts,
  hits sum, no hits off reachable cells; 2 new tests). No CLI flag yet (C7).
- 2026-12-12: C7 done -- `dvs-analyze --cross X,Y` (repeatable, or `auto`)
  and `--samples N`; bad pair / unknown var -> exit 1 with a message.
  README options table updated. Brute-force cases added to
  `test_crosses_cells_brute_force`: `x < y`, `x + y <= 12` (addr+len),
  `x == 1 -> y in {2,4,8}`, an uncoupled pair (`coupled` false, one cell),
  a third linked var z (cell reachable iff some z fits; count = (x,y,z)
  solutions). `test_cli_cross`. Results: test_analysis_bounds 2002/2002;
  ctest 51/51; quick pytest 47/47; full `pytest tests/unit` in 5 chunks:
  1931 passed, 13 skipped, 1 xfailed, 5 failed -- the same 5 as B9, all
  failing on HEAD 7c010cf.
