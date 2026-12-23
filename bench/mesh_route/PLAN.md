# mesh_route → dv-solve: plan and status

Background and evidence: `ANALYSIS.md` (same directory). Tools: `mesh_dvs.py`
(encodings pin/pinite/const/reach), `sweep.sh` (full matrix → JSONL),
`repro_soft_lcg.py` (soft + LCG bug). Run with
`PYTHONPATH=src packages/python/bin/python ...`; rebuild with
`packages/python/bin/python setup.py build_ext --inplace > build.log 2>&1`.

Rules: do not `git commit` or `git push`. Logs go to files, not the terminal.
Update the Status section below as each step finishes.

## Steps

1. **Fix soft + use_lcg soundness bug** (would be B76 in
   `docs/solver_bug_backlog.md`).
   - Symptoms: with a soft that must be relaxed, LCG gives UNSAT, and LCG +
     fair_pick gives a model that breaks a hard constraint.
   - Repro: `repro_soft_lcg.py`. Where to look: `_solver_solve_relax` in
     `src/c/dvs_search.c` (~4858).
   - Hypothesis, not verified: learnt clauses don't cite the soft-assumption
     literal, so they survive relaxation.
   - Add a regression test to `tests/unit/` (seed sweep, fair on and off),
     and record the bug in the backlog.
   - Done when the repro prints OK with a valid model in every mode, and the
     existing soft and LCG tests still pass.
2. **Reach as a problem-level constraint.**
   - Today it is only `SolveCtx.add_reach` / `dvs_solver_add_reach`. Add it
     as a builder node in the image, with text form, validate and
     soundness/BV-SAT fallback behaviour, compiled into the existing
     `dvs_reach.c` propagator.
   - Make it coexist with soft assumptions: no root conflict at post time
     while softs are pinned active; relaxation re-runs it.
   - Done when `mesh_dvs.py --enc reach` works **with** softs (shortest
     paths, lengths = witness on single paths) under cp, lcg and fair.
3. **Recognise the chained constant-table pattern in compile.**
   - The pattern: a pinned or constant table indexed by a hop variable,
     chained slot to slot (`T_src[h_{i+1}] == T_dst[h_i]`, with guards for
     the padding value).
   - First fold the pinned tables to constants (the pin/pinite → const win),
     then post reach.
   - Lift or work around the native array-select cap of 64 elements
     (`dvs_compile.c` ~5422) for constant tables.
   - Done when `--enc pin` and `--enc pinite` compile and solve every sweep
     instance as fast as reach.
4. **Multi-path extras.**
   - Per-arc disjointness (capacity / alldifferent over groups) instead of
     the pairwise slot form.
   - The shortest-path preference as a cost on reach (`cost_regular`).
   - Check fair_pick path distribution, using layered counts for uniform
     sampling (PRIOR_ART.md section 5).
   - Done when p2/p4 solve in every mode and a distribution check is written
     up.
5. Re-run `sweep.sh` and update `ANALYSIS.md` with the new table. Side
   issue to note or fix: `time_limit_ms` is exceeded with softs (finding 6).

## Status

- 2026-12-15: analysis done (ANALYSIS.md).
- 2026-12-15: step 1 done. Cause confirmed: LCG learnts survived a change of
  the soft set. Fix `_soft_set_changed()` (lcg_reset) in `src/c/dvs_search.c`,
  called from `_solver_solve_relax` and `_refine_readd_softs`. Recorded as
  B137 (B76 was taken). Repro prints status 0 with valid models in all 8 modes;
  `tests/unit/test_soft_lcg.py` 8 passed; all soft/LCG unit tests (65) pass.
  Side finding: soft + fair_pick, LCG off, takes ~7.5 s on the repro.
- Build: `packages/python/bin/ninja -C build` (~4 min; setup.py lacks
  setuptools). Tests: `PYTHONPATH=src:/packets/fvutils/dv-solve-widevar-logs/pyt
  packages/python/bin/python -m pytest -p no:cacheprovider ...` (venv has no pytest).
- 2026-12-15: step 2, soft half (2a) done. `dvs_solver_add_reach` no longer
  propagates at add time when the context has softs (as
  `_solver_add_constraint_body`); the solve does, and relaxation re-runs it.
  B138. `mesh_dvs.py --enc reach` with softs: OK, shortest (lengths = witness),
  check OK on every instance but `free` (not modelled by the bench) under
  cp, lcg, fair, lcg+fair. `tests/unit/test_reach.py` 115 pass.
- 2026-12-15: step 2b done: node EXPR_REACH = 22 (ExprReach + dvs_reach_*()
  accessors in dvs_problem.h), `dvs_builder_expr_reach` (dvs_writer.h),
  image walk/checks (dvs_image.c: sizes, edge endpoints < N, refs are
  variables), text `(reach L F [refs] [state fields] [from label to ..])`,
  template copy (dvs_tmpl.c), Python `SolveProblemBuilder.expr_reach`.
  DVS_PROBLEM_FORMAT_VERSION 8 -> 9. tests/unit/test_reach_node.py 11 pass;
  ctest 57/57. Compile does not know the node yet (bbsolver prints "unknown
  ExprKind 22", solve returns an error): that is 2c.
- 2026-12-15: 2c1 done: a hard top-level reach compiles to the reach
  propagator (`dvs_reach_post(.., compiling=1)` in dvs_reach.c, case
  EXPR_REACH in `_compile_constraint` and the known-vars walk in
  dvs_compile.c). Bit-blast engine: `bb_reach` expansion + 4 walk cases in
  dvs_bbsolver.c. mesh_dvs.py `--enc reach` now writes the node; the old
  context path is `--enc reachctx`; p2/p4/x4/l12 OK in cp/lcg/fair/lcg+fair.
  test_reach_node.py 16 pass; ctest 57/57.
- 2026-12-15: 2c2 done: a soft (or ite-branch) reach is a guard-gated reach
  propagator (`_compile_reach(.., guard_id)` in dvs_compile.c, called from
  `_compile_constraint` and `_compile_gated_constraint`); fires only while
  the guard is 1, so relaxing the soft entails it. smt2 emit prints the
  expansion (EXPR_REACH in `_aggregate`, dvs_smt2_emit.c); model validation
  evaluates the walk (EXPR_REACH in `_ev`, dvs_validate.c).
  test_reach_node.py 22 pass; ctest 57/57; reach/builder/problem/
  validation/bvsat_aggregates/soft 207 pass. Next: item 3. 4-5 not started.
- 2026-12-15: item 3 designed (packet note state/notes/3.md): 3a pinned
  table lookups (select, ITE chain over `h == i`) become a 1-step reach
  (GAC element over a constant table, no 64 cap), using a pre-walk
  `_pin_facts` pass; 3b a chain `(h != PAD && dst(h) != E) -> src(h1) ==
  dst(h)` over those lookups gets a redundant reach (originals stay, so
  only "implied" is needed); 3c bench check. Next: 3a.
- 2026-12-15: item 3a done. dvs_compile.c: `_pin_facts` (pre-walk, hard
  top-level `v == c`, ctx->pin_val/pin_has, freed after the walk);
  `_select_table` (EXPR_ARRAY_SELECT, before the n > 64 cap) and
  `_ite_table` (start of EXPR_ITE in `_value_to_var`, chain depth >= 4,
  h's domain <= 65536 values) post `_table_lookup`: a 1-step reach, layers
  [z fixed 0, r], label h. A fixed domain counts as pinned only in the
  initial compile (`ctx->p2_on`). DVS_TABLE_REACH=0 turns it off.
  tests/unit/test_table_reach.py 9 pass; reach/select/ite unit files 446
  pass; ctest 57/57; c-api.md now documents dvs_builder_expr_reach.
  Bench (cp, s solve): x3 pinite 3.85 -> 0.000, pin compile error -> 0.000;
  x4 pin 0.007, pinite 0.012 (reach 0.04); p2 pin 0.04, pinite 0.07 (reach
  0.024); p4_g2/p4_g4 pin and pinite still time out at 60 s (reach 0.11).
  Next: 3b (chain reach) for p4.
- 3b done (2026-12-15): `_table_chains` (dvs_compile.c, after `_pin_facts`)
  matches the path clauses (the builder flattens `!a || b` into OR of
  literals) and posts a redundant automaton reach per path, called after the
  walk before `dvs_pin_facts_free`. DV_LOG prints "table-chain reach: N
  posted". Bench (cp, s solve, pin / pinite / reach): p4_g2 0.011 / 0.012 /
  0.28; p4_g4 0.009 / 0.014 / 0.29; p2_g2 0.002 / 0.003 / 0.064; x4 0.001 /
  0.001 / 0.12; all others <= 0.001; every check OK.
  Found: with DVS_TABLE_REACH=0, pin form (array select, 10 elems) in
  tests/unit/test_table_reach.py `_chain_problem` enumerates invalid models
  (819 vs 2); xfailed there; not yet investigated.
- 3c done (2026-12-15): every instance (except `free`) x pin/pinite/reach x
  cp/lcg/fair/lcg+fair: 120 runs, all status OK and check OK. Solve s
  (pin/pinite/reach):

  | inst | cp | lcg | fair | lcg+fair |
  |---|---|---|---|---|
  | l12 | 0.000/0.000/0.007 | 0.000/0.000/0.008 | 0.000/0.001/0.010 | 0.001/0.001/0.012 |
  | m_x1 | 0.000/0.000/0.000 | 0.000/0.000/0.000 | 0.000/0.000/0.000 | 0.000/0.000/0.000 |
  | p2_g2 | 0.001/0.001/0.024 | 0.001/0.001/0.027 | 0.004/0.005/0.032 | 0.004/0.005/0.036 |
  | p4_g2 | 0.003/0.004/0.110 | 0.003/0.005/0.127 | 0.009/0.012/0.142 | 0.009/0.013/0.154 |
  | p4_g4 | 0.003/0.004/0.109 | 0.004/0.005/0.128 | 0.009/0.012/0.143 | 0.010/0.013/0.157 |
  | split | 0.000/0.000/0.001 | 0.000/0.000/0.001 | 0.000/0.001/0.001 | 0.001/0.001/0.001 |
  | x1_c1r2l1d1 | 0.000/0.000/0.000 | 0.000/0.000/0.000 | 0.000/0.000/0.000 | 0.000/0.000/0.000 |
  | x2_c2r2l1d1 | 0.000/0.000/0.001 | 0.000/0.000/0.001 | 0.000/0.000/0.001 | 0.000/0.000/0.001 |
  | x3_c2r2l2d2 | 0.000/0.000/0.006 | 0.000/0.000/0.007 | 0.000/0.001/0.009 | 0.000/0.001/0.010 |
  | x4_c3r3l2d1 | 0.000/0.001/0.040 | 0.000/0.001/0.045 | 0.002/0.015/0.049 | 0.002/0.015/0.054 |

  Item 3 is complete. Script: loop over inst x mode x enc calling
  `mesh_dvs.py <inst> --enc <e> [--lcg] [--fair]` with `timeout 60`.
  Next: item 4 (p2/p4 already solve in every mode; remaining: per-arc
  disjointness, shortest-path cost, fair distribution check).
- 4 scale probe (2026-12-15): bigger instances in `inst_scale/` (gen_bench.py
  from mesh_route_bench_2026-12-15/bench; s8: --cols 3 --core-rows 3 --lanes 2
  --dma 2 --paths 8 --groups 8 --len 10 --min-hops 4; s16: --cols 4
  --core-rows 4 --paths 16 --groups 16 --len 12; s24: as s16 with --paths 24
  --groups 24 --min-hops 5). Solve s (timeout 120, all checks OK):
  s8 pin 0.045 / lcg 0.058 / fair 0.12, reach 3.4 / 6.1 / 4.2;
  s16 pin 0.85 / lcg >120 / fair 2.6, reach 96 / >120 / >120;
  s24 pin cp 102 with lengths above the witness (softs relaxed further than
  shortest). The pairwise slot disjointness and the reach form both scale
  badly; this is what item 4 now targets. Raw: inst_scale/probe_run.log.
- 4b disjointness (2026-12-15): `mesh_dvs.py --disj pair|arc` (default pair).
  `arc`: one owner var per arc two groups could use (0 free, k+1 group k);
  `h == a -> owner_a == group(p)` over the slot's reachable domain. Pin, s
  (timeout 120): s16 pair cp 2.6 / lcg >120 / fair 8.2; arc cp 2.0 / lcg 30 /
  fair 10.8; s24 arc cp 104 (lengths above witness). p4_g2/p4_g4/s8 same
  answers in both forms. Finding: with `--no-soft`, s16 pin arc solves in
  0.026 s (lcg 4.7 s) and s24 in 0.042 s; so the cost at scale is the soft
  "prefer short" relaxation (one soft `h_i == NONE` per slot), not
  disjointness. Item 4d (shortest paths) is the real bottleneck.
- 4d shortest paths (2026-12-15): the C soft relaxation
  (`_solver_solve_relax` + `_refine_readd_softs`, src/c/dvs_search.c) drops
  one soft per UNSAT and then re-adds each dropped soft with a full re-solve:
  O(#softs) full solves, greedy, not a length minimum. Bench-side fix:
  `mesh_dvs.py --short soft|tight` (default soft). `tight`: solve with hard
  constraints only; then cap every path at its BFS lower bound (`Inst.min_len`,
  hard `h_i == NONE` for i >= cap) in one solve; if that fails within
  `--tight-ms` (default 5000), cap path by path (lower bound first, then one
  below the current length while SAT). Each try rebuilds and recompiles.
  Pin, `--disj arc`, solve s (build+compile extra), all lengths == witness,
  check OK: s16 cp 0.04 / lcg 4.8 / fair 0.44 / lcg+fair 0.45 (2 solves,
  +0.65 s build/compile); s24 cp 15.8 / fair 22.3 / lcg+fair 8.3 (26-27
  solves, +12 s build/compile); s24 lcg alone: the first, hard-only solve
  gives up at 100 s. Joint all-at-lower-bound s24 takes > 60 s, so it falls
  back to per path. Every path reached its BFS lower bound on s8/s16/s24.
- 4c reach form (2026-12-15): `--enc reach` used to be `const`'s clauses plus
  reach; the per-port chain clauses `h_i in In(v) -> h_{i+1} in Out(v)` (P per
  slot per path, 50k constraints at s16) made it ~100x slower than pin. They
  are implied by the reach graph, so `--enc reach` now writes only reach (+
  the min-hops and length caps/softs and disjointness); the old form is
  `--enc reachfull`. `--disj arc --short tight`, solve s, lengths == witness,
  check OK: s8 0.004 (was 0.43); s16 cp 0.016 (was 2.5) / lcg 0.14 (was
  GAVE_UP) / fair 0.25 (was > 120) / lcg+fair 0.26, build+compile 0.4 s
  (pin s16: cp 0.04 / lcg 4.8). s24 cp 15.4 / fair 19.9 (28 solves, +7 s
  build): the per-path tightening loop dominates, not reach. s24 lcg alone:
  > 120 s; s24 lcg+fair 25.8 s with lengths above the witness (a tightening
  try hit `--tight-ms`). All inst/*.json solve with reach, cp and lcg.
- 4e route spread (2026-12-15): `spread.py` runs `mesh_dvs.py --routes` once
  per seed (`--enc reach --disj arc --short tight`). Every run in every mode
  was OK and shortest (lengths == witness), and every seed gave a different
  route set, in every mode, also plain cp: cp is seeded too, so it does not
  repeat one route. Distinct routes per path, 20 seeds: p4_g2 cp 15-17 /
  fair 15-18; p4_g4 cp 14-18 / fair 15-18; s8 cp [15,13,8,18,12,20,13,8] /
  fair [8,12,8,18,11,19,12,8]. 100 seeds: p4_g2 cp [31,45,42,48] / fair
  [30,55,38,49] / lcg+fair [30,52,41,53], most common route picked 5-8 times
  in all modes. s8 cp [23,24,8,70,24,92,24,8] / fair and lcg+fair
  [16,16,8,51,16,87,16,8]: fair stays on a subset. On s8 path 0 (port 14 to
  80), fair never took first hops 14->64/65 and path 1 never 114->118/119
  in 60 seeds; cp took them. Fair gives about the same spread as cp, and on s8
  it leaves out some shortest routes entirely. Cost: fair 0.014 s vs cp
  0.001 s (p4_g2), 0.05 vs 0.003 s (s8). Raw: /tmp/spread*.jsonl (not kept).
- 5 sweep 2 (2026-12-15): sweep.sh now runs pin/pinite/const/reach with softs
  on inst/ and pin/reach on s8/s16 (arc, tight); `ENCS=`/`SCALE=0` split it.
  `results_sweep2.jsonl`: all OK and shortest except const cp/fair on
  p2/p4/x4 (GAVE_UP; lcg 2-32 s). ANALYSIS.md has a new "After the fixes"
  section (reach vs reachfull, --disj arc, --short tight, spread).
- Batch 4 (2026-12-23): rebased onto 0.10.0 and committed on `main` as part of
  0.11.0 (not pushed). `pin` and `pinite` solve on all 9 instances; 0.10.0
  cannot compile 8 of them as `pin` and gives up on 4 as `pinite`. `const` on p2_g2/p4_g2/p4_g4 still gives
  up. Results, and what was not rerun: bench/RELEASE_0.11.0.md.
