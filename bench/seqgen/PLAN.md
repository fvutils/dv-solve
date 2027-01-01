# Plan: how general is the reach / table-chain solution?

Follow-on to bench/mesh_route (all done there; see its ANALYSIS.md). Question:
does dv-solve find the "sequence over a fixed transition table" structure when
it is written naturally for problems other than mesh routing, and is it fast?

Rules: never git commit/push. Build/test output to log files. Update Status
below after each step.

## Steps

1. **Examples** (`bench/seqgen/gen.py`): non-mesh sequence problems, each written in
   several natural styles, with a model checker. Problems:
   - `hdr`: packet header stack (next layer allowed by the current layer's
     type; END padding; a target type must appear).
   - `fsm`: protocol command FSM, `s[k+1] == delta(s[k], c[k])` (state +
     command label, ternary), target final state, plus per-command limits.
   - `desc`: descriptor chain / linked list: `next[i]` points into a pinned
     table of slots, chain must reach a sentinel in exactly L hops.
   - `roster`: shift pattern (rostering, `regular`'s home): day/night/off
     with forbidden successions and run-length rules over a window.
   Styles: `impl` (`x[k]==A -> x[k+1] in S_A`), `ite` (ITE lookup of a
   pinned table), `sel` (array select of a pinned table), `delta` (ternary
   next-state function). Baseline sweep on the current build.
2. **General recogniser**: replace the mesh-shaped `_table_chains` matcher
   (dvs_compile.c) with a shape-free one: group hard constraints by their free
   (non-pinned) variables; constraints over 1 var are unary filters, over 2-3
   vars with small domains are "factors" enumerated into a table (exact, via
   the model evaluator); factors that link into a chain (each var in <= 2
   factors of its class; a var in only one factor is a label) become one
   redundant reach (states per layer = (step, value), so steps may differ).
3. **Corner cases**: wrong models from the array-select lowering with the
   recogniser off (test_table_reach.py xfail, "819 models"); tables over
   STATE vars changed between solves; cycles, branching (trees), empty
   relation (UNSAT at compile), huge domains (decline), soft constraints
   (not recognised), chains broken by an unrecognised constraint.
4. **Re-sweep** mesh_route and seqgen; write bench/seqgen/RESULTS.md.

## Design notes for step 2 (from the planning session)

- Evaluate factors exactly with the model evaluator in dvs_validate.c: add an
  override to ctx (`ev_val[]/ev_has[]/ev_n`) read in `_ev`'s EXPR_VAR case
  (before the wide-split branch; a var not in the override -> skip), and an
  exported `dvs_expr_truth_at(...)`. Gives width-correct semantics for every
  op for free; anything `_ev` skips -> decline the factor.
- Scope of a hard top-level constraint: its vars, mapped as: pinned
  (`_pinned_value`) -> constant; result var of a top-level array select over
  pinned elements -> its index var (derived; value = table[idx]); else the
  resolved var. ITE lookups are evaluated inline by `_ev`.
- Only "weak" constraints are candidates (contain OR / ITE / IN_SET / NOT or a
  derived select var); plain comparisons such as `x[k] < x[k+1]` are skipped so
  existing problems do not pay for reach.
- Group by exact scope set into factors (size 2-3); absorb a factor whose scope
  is a subset of another's. Per-var domain cap ~2^16, factor product cap
  ~2^20, cache relations by a positional structural hash + domains.
- Chain detection without enumerating cliques: class = orientation-free
  structural hash of a factor (scope vars anonymised). Reject classes where
  some var is in > 2 factors (mesh disjointness pairs, all_different-like
  cliques). Within the union of accepted classes, a var in 2 factors is a link,
  in 1 factor a label (<= 1 label per factor) or chain end; stop at branch
  points; skip cycles; need >= 2 factors.
- Post one redundant reach (originals stay compiled): F = 2 fields per layer,
  [step aux var pinned to k, x_k], so per-step relations can differ; states per
  layer filtered by that var's unary constraints (bounds-only domains miss
  holes); binary factors use a fixed aux label var (all edges label 0).
- Run before `_table_chains`; if the general pass covers the mesh forms, drop
  `_table_chains` (3b). Check `--enc const` on mesh now gets reach.
- Known gap to measure, not necessarily fix: windows of > 3 consecutive vars
  (roster) need sliding-window states.

## Status

- Step 1 done (2026-12-15). gen.py smoke-tested (fixed: desc/sel passed raw var
  ids to expr_array_select). Sweep: `bench/seqgen/sweep.sh OUT.jsonl` (env
  SIZES="q:len:dead ...", SEEDS, STYLES, TMS), summary `bench/seqgen/summary.py`.
  Baseline: results_base.jsonl / results_base.txt (3 sizes x 3 inst seeds, 10 s).
  All finished models check OK. Where the current build struggles:
  hdr impl/case at q=1000 len=64 (GAVE_UP at 10 s, esp. dead=0.7; case 7 s
  at dead=0.4), fsm impl/ite at q=1000 dead=0.4 (one GAVE_UP, ite 7.8 s),
  desc ite at q=1000 (TIMEOUT > 70 s: 1000-deep ITE lookups; not yet
  diagnosed whether build or compile). Easy: desc sel (0.06 s, select
  table reach already fires), roster. fsm at dead=0.7 q=1000 spends ~50 s in
  Python instance generation (build_s), not the solver.
- Step 3 "819 models" done early: B139 in docs/solver_bug_backlog.md.
  sel819.diff applied (array-select EQ uses the 64-bit propagator on wide
  vars; xfail removed). validate_model now evaluates EXPR_ARRAY_SELECT
  (`_var_own` + case in `_ev`, dvs_validate.c); test
  tests/unit/test_validate_select.py. Checked: repro_select_wide.py PASS with
  DVS_TABLE_REACH=0/1; pytest table_reach/reach/reach_node/array_select/
  lcg_array_select/problem_validation 173 passed; ctest 57/57.
- 2b done: ctx `ev_vids/ev_vals/ev_n` (dvs_ctx.h, end of dvs_ctx_t), read at
  the top of `_var_own` (dvs_validate.c); `dvs_expr_truth_at(ctx, sp, expr,
  vids, vals, n)` -> 1/0/-1 (dvs_problem.h). Values wrap to the var's own
  type. Test tests/c/test_truth_at.c (ctest 58/58).
  Also `dvs_expr_truth3_at` (Kleene 0/1/2 over a partial assignment;
  `_t3` in dvs_validate.c: AND/OR/NOT/boolean ITE decide on known parts)
  and `dvs_expr_value_at` (value or -1). Test covers both (18 checks).
- 2c split (why: brute-force tabulation of hdr impl is Q=1000 constraints x
  Q^2 pairs per step ~ 5e8 evals; too slow):
  - 2c.1 Factor collection + tabulation, logged under DV_LOG, no posting.
    Scope per weak hard constraint (design notes above); group by resolved
    scope set. Tabulate a binary factor (x,y) per value u of x: truth3 of
    each constraint at x=u only; those still 2 are enumerated over y. A
    constraint `y == f(x[,c])` (EQ with a var side not in f) is functional:
    value_at f per (x[,c]) gives the one y (fsm ite, desc). Override lists
    must include pinned vars (table elements, with `_pinned_value`) and
    derived select results (value = table[idx]), by raw var id.
    Cache a class's relation by positional structural hash + domains.
  - 2c.2 Chain detection + reach post (F=2: [step aux pinned k, x_k]; label
    = the ternary factor's 3rd var, or a fixed aux 0), run before
    `_table_chains` (dvs_compile.c, call site after the defer loop,
    `int nch = _table_chains(ctx, sp)`). Model `_tc_post` for posting.
    Measure hdr impl/case, fsm impl/ite, desc ite at q=1000 len=64.
- 2c.1 done: `_factor_chains`/`_fc_tab` (dvs_compile.c), logged under DV_LOG.
  Tabulation keeps, per level, the residual (`dvs_expr_truth3r_at`: the
  still-open sub-tree, e.g. the taken ITE branch) of each undecided
  constraint; the enumeration order is the one with the least estimated
  evaluator work (`_fc_est`, Knuth sampling of ctx->ev_steps), and a factor
  whose estimate is > 1e8 nodes is declined at once. q=1000 len=64 dead=0.4
  factors total: hdr impl 245 ms, hdr case 212, fsm impl 189 (ternary
  relation 2.47M tuples!), fsm ite 546 (functional path; last step
  declined), desc sel 52, roster 0.2; desc ite/impl declined (dense
  1000x1000 step relation, ~355k tuples; 95 / 3 ms). factor-check ok on all
  8 combos at q=30 and q=150.
- 2c.2a done: `_fc_chains`/`_fc_post` (dvs_compile.c) post a reach over
  runs of factor steps (same constraint hash, nested domain boxes -> widest
  relation; F=1, layers = the x vars, label = ternary private var or a fixed
  aux 0); end layers to/from a sentinel state carry the end var's one-var
  factor intersected with the neighbour step's projection. Posting is on by
  default now (DVS_FC_OFF=1 disables). q=1000 len=64 seeds 1-3: hdr impl
  0.69/0.22/0.19 s, hdr case 0.28/0.25/0.17 (all OK); fsm ite 0.06/2.6/1.6
  (end step into the pinned state declined); fsm impl, desc impl/sel: step
  relation too dense, not posted.
- 2c.2b done: `_fc_tab` has a constant-side path (`k == f(scope)`, e.g. a
  pinned end state): per value of the widest position the ITEs it decides
  are resolved once, then value_at per tuple. fsm ite end step now 11 ms;
  q=1000 len=64 seeds 1-3 solve 0.06/0.06/0.05 s (were 0.06/2.6/1.6).
  Mesh: tabulating every factor cost ~5 s on s16 (0 chains), so a shape
  pre-pass (scopes only) tabulates only factors with a link var shared by
  exactly two factors (+ one-var factors on their vars); and `_table_chains`
  now runs first and marks its hop vars (`cov`), whose factors
  `_factor_chains` skips. Mesh sweep pin+reach: 3.04 s vs 2.87 s with
  DVS_FC_OFF, same statuses/lengths/checks.
- 2d decided: keep both passes. With `_table_chains` off (DVS_TC_OFF=1, new
  switch) the general pass finds short chains only (s16 pin: 6 chains of 2
  steps, 285 ms; split: 1 chain of 6 steps, 38 ms vs 2 ms) and the mesh
  sweep pin+reach goes 2.87 s -> 247 s (s16 pin lcg 1.6 -> 36 s) with p4_g2
  and p4_g4 pin GAVE_UP. `_table_chains` reads hop chains through selects
  directly; the general pass stays for non-mesh shapes (it skips `cov` vars).
- 3 done: tests/unit/test_factor_chains.py (15 tests) solves each problem
  with the general pass on and off (DVS_FC_OFF) and checks status + models
  in Python; DV_LOG "factors: ... chains P" asserts posting. Covered: plain
  chain, reachable/unreachable end set, cycle (not posted, SAT and UNSAT),
  tree (3 chains), empty step relation and empty successor graph (UNSAT
  kept), huge domains (declined), softs on the chain end, a skip edge t3->t5
  (SAT and UNSAT), dense `!=` side constraints, a STATE var in the step
  tables (SolveHandle), and a random fuzz over binary and labelled chains.
  No bug found (300-seed fuzz per form: no mismatch). Note: a table whose
  vars all have degree > 2 (the skip edge) is not tabulated by the shape
  pre-pass, so the chain through it is posted whole; safe, as the reach is
  only redundant.
- 4a done: mesh sweep -> bench/mesh_route/results_batch2.jsonl (cmp_sweep.py vs
  results_sweep2.jsonl). pin/pinite/reach unchanged; const 1-path 3-10x faster,
  x4 const cp/fair GAVE_UP -> 0.3-0.5 s; const p2/p4 still GAVE_UP (no factor
  found: nfac 0).
- 4b done: seqgen sweep -> bench/seqgen/results_batch2.jsonl (cmp_sweep.py vs
  results_base.jsonl). 15 faster, 3 GAVE_UP -> OK (hdr); 4 slower: fsm impl
  200:48 0.017 -> 0.7-2.2 s (search with a 46-step labelled reach), hdr case
  1000:64:0.7 s1 0.8 -> 2.5 s (pass 0.7 s). Notes: packet notes 4a.md, 4b.md.
- 4c done (2026-12-16): bench/seqgen/RESULTS.md written (what was built,
  before/after tables, reproduce commands, open issues). Batch 2 finished.
- Batch 3 (2026-12-16): full unit suite + ctest on the uncommitted work; new
  recursions bounded or made loops (test_stack_recursion); the two batch-2
  slowdowns fixed (`_fc_est` 16 probes, deterministic `_FC_STEP_CAP`, post cap,
  one-var factor filter). Re-sweep: bench/seqgen/results_batch3*.jsonl,
  bench/mesh_route/results_batch3.jsonl; no regressions. RESULTS.md "Batch 3".
- Batch 4 (2026-12-23): rebased onto 0.10.0 and committed on `main` as part of
  0.11.0 (not pushed). Slowdowns of the general pass on small comparisons and
  one-bit helper conditions fixed; the hdr and fsm:ite gains hold against
  0.10.0 at 200:48:0.7 (1000:64 not rerun on the final code). Results, remaining slowdowns, and what was not rerun:
  bench/RELEASE_0.11.0.md.
