# Batch 2 results: a general factor-chain pass for sequence problems

Question: the batch-1 reach / table-chain work made mesh routes fast, but it
only recognised mesh-shaped pinned-table lookups. Is there a general form that
speeds up other sequence problems written in natural styles, without slowing
mesh routes down?

Short answer: yes for most chains. The two regressions batch 2 left were fixed
in batch 3 (see "Batch 3" below); no measured case is now slower than with the
pass off by more than 1.5x + 10 ms. Nothing is committed.

## What was built

- **Four example problems** (`bench/seqgen/gen.py`): `hdr` (packet header
  stack), `fsm` (protocol command FSM, ternary next-state), `desc`
  (descriptor chain into a pinned slot table), `roster` (shift rostering), in
  styles `impl`, `case`, `ite`, `sel`. Each run checks its model in Python.
  Sweep driver `sweep.sh`, tabulator `summary.py`, compare `cmp_sweep.py`.
- **B139 fix**: array selects over wide vars gave wrong models
  (`sel819.diff`); `validate_model` now evaluates array selects
  (`src/c/dvs_validate.c`, test `tests/unit/test_validate_select.py`).
- **Partial-assignment evaluator**: `dvs_expr_truth_at`, `dvs_expr_truth3_at`,
  `dvs_expr_truth3r_at`, `dvs_expr_value_at` (`src/c/dvs_validate.c`,
  `src/c/dvs_problem.h`; test `tests/c/test_truth_at.c`). Lets the compiler
  tabulate any constraint exactly, with the solver's own width semantics.
- **General factor-chain pass** (`src/c/dvs_compile.c`, `_factor_chains`,
  `_fc_tab`, `_fc_chains`, `_fc_post`): groups hard constraints by their free
  vars; small 1-3 var groups ("factors") are enumerated into tables; factors
  that link into a chain (each link var in 2 factors, a third var is a label)
  get one redundant reach constraint, with end conditions from one-var
  factors. A shape pre-pass keeps only candidates with a degree-2 link var;
  estimates above `_FC_EST_CAP` (1e8 evaluations) or tables above
  `_FC_POST_CAP` (2^18 tuples) are declined.
  - Runs after the batch-1 mesh matcher `_table_chains`, and skips the vars
    that matcher already covered.
  - Off switch: `DVS_FC_OFF` (any value, even empty). `DVS_TC_OFF` turns off
    `_table_chains`. `DV_LOG=1` prints a `factors: ... chains P (S steps, D declined)`
    line; `DVS_FC_CHECK=1` brute-force checks each table.
- **Tests**: `tests/unit/test_factor_chains.py` (15 tests: chains, cycles,
  trees, empty relations, huge domains, softs, skip edges, STATE vars, and a
  300-seed fuzz), each solved with the pass on and off; models are checked.

Design and history: `bench/seqgen/PLAN.md` (Status).

## Seqgen: before / after

`results_base.jsonl` (build before batch 2) vs `results_batch2.jsonl`; solve
seconds, 10 s limit, 3 instance seeds per size. All 61 OK runs check OK.
15 faster, 3 GAVE_UP -> OK, 4 slower, the rest within noise.

Faster:

| size q:len:dead | prob style | seed | before | after |
|---|---|---|---|---|
| 1000:64:0.7 | hdr impl | 1 / 3 | GAVE_UP / GAVE_UP | 0.21 / 0.50 |
| 1000:64:0.7 | hdr case | 2 / 3 | GAVE_UP / 3.56 | 0.07 / 0.32 |
| 1000:64:0.4 | hdr case | 2 | 7.34 | 0.69 |
| 1000:64:0.4 | fsm ite | 1 / 2 / 3 | 0.77 / 7.80 / 2.01 | 0.14 / 0.13 / 0.13 |
| 1000:64:0.7 | fsm ite | 2 | 0.24 | 0.12 |
| 200:48:0.7 | hdr impl | 1 / 2 / 3 | 2.35 / 0.17 / 0.056 | 0.009 / 0.034 / 0.029 |
| 200:48:0.7 | hdr case | 1 / 2 | 1.77 / 0.32 | 0.009 / 0.024 |
| 200:48:0.7 | fsm ite | 2 | 0.025 | 0.008 |

With `DVS_FC_OFF=1` these go back to the baseline, so the gain is the pass.

Slower (reproduced standalone):

| size | prob style | seed | before | after | where the time goes |
|---|---|---|---|---|---|
| 200:48:0.7 | fsm impl | 1 / 2 / 3 | 0.017 / 0.017 / 0.011 | 2.15 / 0.98 / 0.68 | search with a 46-step labelled reach (157k tuples); pass 26 ms |
| 1000:64:0.7 | hdr case | 1 | 0.81 | 2.50 | pass 0.69 s (64 factors, 46 declined) plus slower search |

Unchanged: `desc` (all styles) and `roster`; `fsm impl` at q=1000 (ternary
relation is 2.5M tuples, not posted); `desc ite`/`impl` dense 1000x1000 steps
(declined by design).

## Mesh routes: before / after

`bench/mesh_route/results_sweep2.jsonl` (batch-1 final) vs
`results_batch2.jsonl`, 160 rows. 154 OK (all check OK), 6 GAVE_UP (batch 1: 8).

- `pin`, `pinite`, `reach` (all sizes up to s16): no change beyond noise.
- `const` (hand-written `in_set` chains, which batch 1 did not recognise):

| inst | mode | before s | after s |
|---|---|---|---|
| l12 | cp / lcg / fair / lcg+fair | 0.18 / 0.16 / 0.49 / 0.38 | 0.023 / 0.060 / 0.049 / 0.097 |
| x3_c2r2l2d2 | cp / lcg / fair / lcg+fair | 0.18 / 0.14 / 0.47 / 0.34 | 0.021 / 0.057 / 0.043 / 0.17 |
| x4_c3r3l2d1 | cp / fair | GAVE_UP / GAVE_UP | 0.28 / 0.54 |
| x4_c3r3l2d1 | lcg+fair | 7.5 | 3.6 |
| x2_c2r2l1d1 | fair / lcg+fair | 0.029 / 0.042 | 0.004 / 0.005 |

- `const` multi-path (p2_g2, p4_g2, p4_g4): unchanged, cp/fair still GAVE_UP.

Why both passes are kept: with `_table_chains` off (`DVS_TC_OFF=1`) the
general pass alone finds only short mesh chains, and the pin+reach mesh sweep
goes from 2.9 s to 247 s, with p4 pin cases giving up. `_table_chains` reads
hop chains through selects directly; the general pass covers everything else.

## Batch 3: regressions fixed, re-sweep

Fixes in `_factor_chains` (`dvs_compile.c`): cap posted chains and filter
one-var factors; `_fc_est` probes 16 outer values (4 all hit dead states on
hdr case s1 and picked a ~120x costlier order); the `clock()` caps in `_fc_tab`
became a deterministic evaluator-step cap (`_FC_STEP_CAP`), so what is posted no
longer depends on host load. Unit suite and ctest pass (only the known
Verilator/z3 `test_vlt_protocol` env failure; `test_arrange` stalls at HEAD too).

The host ran ~2.6x faster than for the batch-2 numbers (desc/roster, which the
pass does not touch, are 2.4-2.7x faster with the same code), so the table
compares pass on (`results_batch3.jsonl`) with pass off (`results_batch3_fcoff.jsonl`)
on the same host:

| size | prob style | seed | pass off | pass on |
|---|---|---|---|---|
| 200:48:0.7 | fsm impl | 1 / 2 / 3 | 0.006 / 0.006 / 0.004 | 0.012 / 0.005 / 0.005 |
| 1000:64:0.7 | hdr case | 1 | 0.30 | 0.057 |
| 1000:64:0.7 | hdr impl | 1 | 7.45 | 0.10 |
| 200:48:0.7 | hdr case / impl | 1 | 0.60 / 0.78 | 0.003 / 0.003 |
| 1000:64:0.7 | fsm ite | 1 | 0.079 | 0.021 |

No row slower than 1.5x + 10 ms; desc and roster within 2%. Against batch 2,
hdr impl 1000:64:0.4 s1 and 1000:64:0.7 s2 went GAVE_UP -> OK (0.69 / 0.068 s).
All 65 OK runs check OK; left: fsm impl 1000:64:0.4 s2 GAVE_UP, desc ite
1000:64 TIMEOUT in gen.py (both as at baseline). Mesh routes
(`bench/mesh_route/results_batch3.jsonl`): same 154 OK / 6 GAVE_UP rows as
batch 2, no OK row slower.

## Reproduce

```
packages/python/bin/python bench/seqgen/cmp_sweep.py bench/seqgen/results_base.jsonl bench/seqgen/results_batch2.jsonl
packages/python/bin/python bench/mesh_route/cmp_sweep.py bench/mesh_route/results_sweep2.jsonl bench/mesh_route/results_batch2.jsonl
```

Re-run: `bench/seqgen/sweep.sh OUT.jsonl` (split by `SIZES=q:len:dead SEEDS=n`;
1000:64 sizes take 150-300 s each) and `bench/mesh_route/sweep.sh OUT` in three
parts (`ENCS="pin reach"`, `ENCS=pinite SCALE=0`, `ENCS=const SCALE=0`).
Compare with the pass off: `DVS_FC_OFF=1`.

## Open issues

1. ~~fsm impl 200:48:0.7 regressed~~ fixed in batch 3.
2. ~~hdr case 1000:64:0.7 seed 1 slower~~ fixed in batch 3.
3. **mesh `const` multi-path** (p2_g2, p4_*) still GAVE_UP in cp/fair: DV_LOG
   shows no factor at all. Guess, unchecked: with 2+ paths the step
   constraints span more than 2 vars or share vars, so the pre-pass finds no
   degree-2 link.
4. **TIMEOUT in instance build** (gen.py, not the solver): `desc ite` 1000:64,
   `fsm impl/ite` 1000:64:0.7 seed 1; same as baseline.
5. **Still GAVE_UP**: fsm impl 1000:64:0.4 s2 (hdr impl 1000:64:0.4 s1 and
   1000:64:0.7 s2 solve since batch 3).
6. `fsm ite` interior ternary tabulation takes ~0.5 s at q=1000 (6000-leaf ITE
   evaluated per tuple); resolving the ITE per outer value would cut it.
