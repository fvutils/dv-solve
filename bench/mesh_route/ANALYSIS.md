# mesh_route on dv-solve alone (2026-12-15)

The mesh_route benchmark (`mesh_route_bench_2026-12-15/`, from a PSS model)
rebuilt directly on the dv-solve builder, without pssc, so that solver
behaviour can be separated from front-end lowering. dv-solve 0.9.0 (HEAD
`1c3ee24`, built in place). The pssc runs in the bench's HANDOFF.md used
dv-solve 0.7.

## Files

| file | what |
|---|---|
| `mesh_dvs.py` | builds an instance (gen_bench.py JSON) in one of four encodings, solves, checks the paths |
| `sweep.sh` | every instance x encoding x {cp, lcg} x {plain, fair_pick}, plus s8/s16 in pin and reach; writes JSONL (`ENCS=`, `SCALE=0` run parts) |
| `results_sweep2.jsonl` | the sweep after the fixes (see "After the fixes") |
| `inst_scale/` | s8/s16/s24: 8-24 paths on a bigger mesh |
| `spread.py` | how many different routes each mode picks over N seeds |
| `inst/` | instances regenerated with `gen_bench.py` from the bench's `cases.txt` (same seed; x2 matches the bench's JSON) |
| `results_0.9.0.jsonl` | the sweep below (20 s time limit per solve) |
| `repro_soft_lcg.py`, `soft_lcg_unsat.dvs` | 28-clause reproducer for the soft + LCG bug (below) |
| `soft_lcg_fair_badmodel.dvs` | the same bug's wrong-model form, ddmin-reduced |

```
PYTHONPATH=src packages/python/bin/python bench/mesh_route/mesh_dvs.py \
    bench/mesh_route/inst/x3_c2r2l2d2.json --enc reach
bench/mesh_route/sweep.sh /tmp/out.jsonl 20000
```

## Encodings

- **pin**: as pssc 0.6.0 writes it. `arc_src/arc_dst/arc_part`, `starts`,
  `ends` and `part` are rand vars pinned by `x == c`, and each `arr[hops[p][i]]`
  is an `EXPR_ARRAY_SELECT`.
- **pinite**: like pin, but each select is an ITE chain over the pinned
  elements, the vsc-layer form for selects the solver doesn't take natively.
- **const**: the pinned tables folded to constants (HANDOFF item 1).
  `arc_src[h] == c` becomes `h in Out(c)`, and the chain becomes
  `h_i in In(v) -> h_{i+1} in Out(v)` for each port v. These are plain
  `in_set` clauses.
- **reach** (as first run; now `--enc reachfull`, see "After the fixes"):
  const's clauses plus one `dvs_solver_add_reach` per path. The
  layers are ports, the labels are hops and the edges are the owned arcs.
  This is the `regular`/MDD global that PRIOR_ART.md section 3 recommends,
  and dv-solve already has it (`src/c/dvs_reach.c`, forward/backward layered
  sets). It runs with `--no-soft` (see finding 4), so its paths are valid but
  not the shortest.

## Results (seed 1, solve time)

`cp` = default search, `lcg` = `use_lcg=True`, `fair` = `fair_pick=True`
(what a randomizing front end uses).

| inst | arcs | paths | pinite cp | const cp | reach cp | reach lcg+fair |
|---|---|---|---|---|---|---|
| x1 | 20 | 1 | 0.000 s | 0.000 s | 0.000 s | 0.000 s |
| x2 | 80 | 1 | 0.024 s | 0.002 s | 0.001 s | 0.002 s |
| x3 | 304 | 1 | 3.9 s | 0.074 s | 0.002 s | 0.007 s |
| l12 | 304 | 1 | 4.1 s | 0.075 s | 0.003 s | 0.010 s |
| x4 | 559 | 1 | gave up | 25 s | 0.009 s | 0.024 s |
| split | 698 (45 usable) | 1 | 0.56 s | 0.001 s | 0.000 s | 0.001 s |
| p2_g2 | 304 | 2 | gave up | gave up | 0.004 s | 0.013 s |
| p4_g2 | 304 | 4 | gave up | gave up | 0.012 s | 0.032 s |
| p4_g4 | 304 | 4 | gave up | gave up | 0.009 s | 0.031 s |

All OK results pass the path check, except the case in finding 1. With soft
constraints, every `lcg` run of pinite and const returns UNSAT (finding 1).
`pin` doesn't compile at all: `CompileIncompleteError`, because native array
selects are capped at 64 elements and x2 already has 81 (finding 5).

## Findings

1. **Soundness bug: soft constraints + `use_lcg`** (new; would be B76).
   - Without fair_pick, a satisfiable problem whose soft must be relaxed comes
     back **UNSAT**.
   - With fair_pick, it comes back **OK with a model that breaks a hard
     constraint**.

   `repro_soft_lcg.py` shows both on 8 variables, 28 `in_set` implications
   and one soft (`v4 == 80`). The hard part alone is SAT under both modes,
   and without LCG the soft is relaxed correctly. This also caps everything
   else here: no `lcg` result with softs can be trusted until it is fixed.
   - Unverified hypothesis: `_solver_solve_relax` (`dvs_search.c` ~4886)
     resets and pins relaxed assumptions to 0. But clauses learnt while an
     assumption was a root fact at [1,1] don't cite it, so they survive the
     reset and no longer hold. Learnt clauses need the assumption literal
     (or must be dropped on relax).
2. **x2 does not reproduce on 0.9.0.** In every non-LCG encoding, x2 and x3
   solve, including pinite, which is closest to what pssc emits. The
   "gave up after 10000 restarts" in HANDOFF.md is from dv-solve 0.7, and/or
   comes from pssc's actual lowering, which we haven't seen.
3. **Folding constants is worth 50-300x, but it isn't enough.** pinite →
   const takes x3 from 3.9 s to 0.07 s and x4 from gave-up to 25 s. But const
   still gives up on every multi-path case. The chain clauses only propagate
   one slot at a time, and pairwise disjointness adds nothing until hops are
   fixed (HANDOFF item 2/3, PRIOR_ART section 3).
4. **The reach propagator solves everything, in milliseconds.** That includes
   2 and 4 paths with arc-disjoint groups, which no other encoding solves.
   PRIOR_ART predicts this: it is `regular` over the unrolled graph. But as it
   exists today it can't serve the source model:
   - it is ctx-only (`SolveCtx.add_reach` after compile). It isn't in the
     builder or the problem image, so pssc (or any front end that hands
     dv-solve a problem) can't emit it;
   - it doesn't coexist with soft constraints. At `add_reach` time the soft
     assumptions are pinned active, so the shortest-path softs make it
     conflict at once (`rc=-2`). The soft shortest-path preference (PRIOR_ART:
     `cost_regular`) has to be dropped.
5. **Array select past 64 elements is not native.** `EXPR_ARRAY_SELECT` with
   n > 64 raises `CompileIncompleteError` (`dvs_compile.c` ~5422). That cap
   applies to every table here, since arcs+1 ≥ 81.
6. **`time_limit_ms` isn't a bound on a solve with softs.** With a 20 s limit,
   const p2 took 40 s and x4 took 25 s. This looks like the limit restarting
   on each soft-relaxation round (not confirmed).
7. **Not reproduced here:** `dvs_solver_compile failed (rc=-1)` on
   x4/split/p4. Our encodings compile at those sizes, so the failure depends
   on pssc's lowering. To get it in dv-solve terms, capture the problem pssc
   hands over (`dvs_capture_replay`, or the text form).

## What this suggests

In order:
1. Fix soft + LCG (finding 1). It is a wrong-answer bug, independent of
   routing.
2. Make reach a problem-level constraint, i.e. a builder node in the image
   that the text form, BV-SAT fallback and soft relaxation all see, so a
   front end can emit it. Then make it respect soft assumptions.
3. Have the compiler recognise the pattern: a pinned/constant table indexed by
   a hop variable, chained slot to slot (`T_src[h_{i+1}] == T_dst[h_i]`). For
   that pattern it would fold the tables to constants and post reach, with no
   front-end change. This is the general form of HANDOFF items 1-3. The same
   pattern turns up in FPGA/CGRA routing, RWA and NoC path generation
   (PRIOR_ART sections 1-4), so it is worth a native global, not a
   mesh-specific special case.
4. Per-arc disjointness instead of pairwise (PRIOR_ART section 2); with reach
   it may not be needed at these sizes. Shortest-path softs then become a
   cost on reach (`cost_regular`), and with fair_pick the layered counts give
   uniform path sampling (PRIOR_ART section 5).

## After the fixes (sweep 2, 2026-12-15)

Fixed since the first sweep: soft + LCG (finding 1, backlog B137); reach is a
problem node (builder, image, text form, bit-blast engine, validate) and works
with softs, also soft or nested (findings 4, B138); a lookup into a pinned
table of any size compiles to a constant-table step, and a chain of such
lookups gets a reach constraint posted by the compiler (findings 3, 5).
`--enc pin` (pssc's form) now compiles and solves.

Encodings now: `--enc reach` writes **only** the reach constraints (plus
min-hops, length softs/caps, disjointness). The old form, const's clauses plus
reach, is `--enc reachfull`: the per-port chain clauses (one per port per slot
per path, 50k at 16 paths) are implied by reach and made it ~100x slower at
8-16 paths. `--disj arc` keeps paths apart with one clause set per arc instead
of per pair. `--short tight` gets the shortest routes by re-solving with hard
length caps (all at the BFS lower bound at once, else per path) instead of
softs; softs on 16-24 paths were the bottleneck.

Sweep 2 (`results_sweep2.jsonl`, seed 1, solve s; inst/ with softs, s8/s16
with `--disj arc --short tight`). Every OK run passes the path check and has
the witness lengths (shortest).

| inst | paths | pin cp | pin lcg | pin lcg+fair | reach cp | reach lcg | reach lcg+fair | const cp |
|---|---|---|---|---|---|---|---|---|
| x3 | 1 | 0.000 | 0.000 | 0.001 | 0.000 | 0.000 | 0.000 | 0.18 |
| x4 | 1 | 0.001 | 0.001 | 0.005 | 0.000 | 0.000 | 0.003 | gave up |
| p2_g2 | 2 | 0.002 | 0.002 | 0.012 | 0.000 | 0.000 | 0.005 | gave up |
| p4_g2 | 4 | 0.008 | 0.010 | 0.027 | 0.002 | 0.002 | 0.009 | gave up |
| p4_g4 | 4 | 0.009 | 0.011 | 0.028 | 0.002 | 0.003 | 0.010 | gave up |
| s8 | 8 | 0.008 | 0.008 | 0.107 | 0.003 | 0.005 | 0.052 | - |
| s16 | 16 | 0.038 | 4.76 | 0.45 | 0.016 | 0.14 | 0.26 | - |

pinite is within 2x of pin everywhere. const (hand-folded clauses, no reach)
still gives up in cp and fair on every multi-path case and x4 (lcg: 2-32 s):
the compiler only posts reach for table lookups, not for hand-written
`in_set` chains. s24 (not in the sweep): reach cp 15.4 s / fair 19.9 s,
almost all in the 28-solve tightening loop; s24 lcg alone > 120 s.

**Route spread** (`spread.py`, reach, arc, tight, 20-100 seeds): every seed
gives a different route set in every mode, also plain cp, and every run is
shortest. Distinct routes per path are about the same for cp and fair on
p4_g2/p4_g4. On s8, fair covers fewer routes than cp (100 seeds: fair
[16,16,8,51,16,87,16,8], cp [23,24,8,70,24,92,24,8]) and never takes some
shortest routes at all (e.g. path 0's first hops 14->64/65): fair_pick is not
uniform over the shortest routes here. Not yet explained.

Still open: finding 6 (time limit with softs) was not re-checked; finding 7
needs pssc's own problem; s24 lcg; why fair skips some routes on s8;
`cost_regular`-style shortest in the propagator instead of re-solving.
