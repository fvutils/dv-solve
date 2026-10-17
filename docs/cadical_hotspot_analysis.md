# CaDiCaL hot spots and allocation patterns

2026-10-17. Question: are we overlooking hot spots in CaDiCaL, or problematic
allocation/free patterns around it? Measured on `main` at 19c8eb5, `-O3 -g` builds,
Ryzen 9 9950X. Raw data: session scratch only; the commands are under "Reproduce".

## Verdict

1. **The biggest CaDiCaL problem is a setting, not a hot spot.** dv-solve turns off
   CaDiCaL's `factor` (bounded variable addition) to avoid a variable-id collision
   (`dvs_sat_cadical.c:165`, since 5064e4b). On the vlsat3 family that turns 4–17 s
   solves into timeouts. The collision can be removed properly, after which `factor`
   can come back on.
2. **CaDiCaL's own code has no hot spot to fix.** With `factor` on, a57's profile is
   an ordinary CDCL profile: `propagate` 55%, allocator calls 1.5%.
3. **The allocation problems are in dv-solve's incremental-session code, not in
   CaDiCaL.** In a push/pop session CaDiCaL's search is negligible, while per-pop
   rebuilds and whole-AIG scratch arrays dominate. Kernel page faults alone are 17% of
   the run.

## 1. Where CaDiCaL runs

One-shot solving defaults to kissat (`bb_new_sat`, `DV_SAT_BACKEND`). CaDiCaL is
forced only where incrementality is needed: the array engine (`_check_sat_array`),
`_check_sat_enum`, incremental bit-blast sessions (`_session_sync`), the cube engine
(`dvs_cube.c`), and half of the portfolio (`DV_PORTFOLIO`).

On the standard perf workloads it barely appears: 0% of the Verilator protocol run,
0.19% of the easy band.

## 2. `factor` is off, and that is what makes CaDiCaL lose on hard instances

`dvs_sat_cadical.c:160-165`: *"'factor' mints extension variables past our max var
during a solve, and our variable ids are AIG node ids, so the next clause added after
that solve … collides with one and CaDiCaL aborts."* The fix chosen was
`factor=0` for every CaDiCaL instance. With kissat, `factor=0` makes a67 4× slower.
For CaDiCaL (throwaway build with an env override):

| Instance | CaDiCaL one-shot, factor=0 (today) | factor=1 | cube engine (today) | cube, factor=1 | kissat |
|---|---|---|---|---|---|
| vlsat3_a57 | timeout >150 s | **9.9 s** | timeout >120 s | **16.9 s** | 1.2 s |
| vlsat3_a80 | timeout >150 s | **4.0 s** | timeout >120 s | **13.1 s** | ~1.2 s (20.0 G instructions, same as a57) |

So the cube engine and the CaDiCaL half of the portfolio are crippled on any instance
that needs BVA. That would also explain why the portfolio and cube work only paid off
on a narrow class of instances.

### Fix: declare variables instead of using raw AIG ids

CaDiCaL 3.0 has exactly the API for this (`cadical.hpp:596-632`):
`declare_more_variables(n)` / `declare_one_more_variable()` return ids that are
*protected from being used as extension variables*. `factorcheck=2` makes CaDiCaL
abort on any use of an undeclared variable, so a missed mapping cannot go unnoticed.

Design, all inside `dvs_sat_cadical.c`:

- `ext2cd[]` (our var → CaDiCaL var, 0 = not yet declared) and `cd2ext[]`, both
  growable.
- `add()` buffers one clause. At `0`, it declares any new variables in one
  `declare_more_variables` batch, then streams the translated clause to CaDiCaL.
  Buffering is needed because declaring requires the READY state, which a
  half-added clause is not in.
- `assume`, `val`, `failed`, `phase`, `frozen` and everything else that takes a
  literal translates it. `val` on a variable that was never declared returns
  "unassigned" as today.
- Turn `factor` back on (the default) and set `factorcheck=2` at least in debug and
  fuzz builds.

Soundness gate: the array-engine fuzzer and the incremental (`smt2-steps`) campaign,
which exercise clauses added after a solve with BVA active; QF_BV fuzzer; full pytest.
Then re-measure the cube engine and the portfolio on the corpus, because both were
tuned with BVA off (`docs/cube_and_conquer_design.md`, `docs/per_solve_strength_investigation.md`).

Effort: about 100 lines in one file. **This is the highest-value item in this note.**

## 3. CaDiCaL's own profile (a57, factor on)

| | value |
|---|---|
| `propagate` | 54.8% |
| `analyze` | 4.8% |
| subsumption (`try_to_subsume_clause`, eager subsume) | 6.1% |
| `walk_flip_lit` (local search) | 2.9% |
| allocator (malloc/free/new/delete) | 1.5% |
| IPC | 1.91 (kissat on the same instance: 3.1) |
| branch misses | 897M, about 25% of cycles |
| cycles | 54.8 G (kissat: 6.7 G, 8× fewer) |

Nothing here is ours to fix. It is standard CDCL. CaDiCaL allocates every clause
separately (kissat uses an arena), which shows up as lower IPC and more cache misses,
not as allocator time. One-shot solving should stay on kissat.

## 4. Allocation and free patterns in incremental sessions

Workload: `perf-out/property/dv/crc32x16_l8_push.smt2` (32 × push / assert ¬pᵢ /
check-sat / pop, all unsat). Allocation tracer: `tests/perf/alloc_trace`. One CaDiCaL
instance lives for the whole session (checked with gdb: one constructor and one
destructor call), so there is no solver re-creation. Time shares are `perf` with
DWARF unwinding.

| # | Pattern | Share | Where | Lever |
|---|---|---|---|---|
| A1 | **Bit-blast memo indexed by pool byte**: `dvs_bbsolver_rebase` grows it with copy + zero on every sync, and `bbsolver_new_ex` zero-fills it | ~82% of the 17% kernel time (page faults on fresh pages), plus user-mode memset/memmove | `dvs_bbsolver.c:3616-3628`, `:1962` | Malloc plan **P1** (not done): index by node, or hash. Its value is larger than the plan estimated, because sessions re-sync on every check-sat |
| A2 | **Variable-name index rebuilt after every pop**: `_find_var` wipes the hash table and rehashes every variable | 14% (`_var_index_put` 11.3%) | `smt2_frontend.c:272-300` | Keep the index across pops: skip entries whose slot is at or above `n_vars` at lookup and rebuild only on load factor. The name compare already rejects reused slots |
| A3 | **`bb_grow_vars`** re-walks every variable through the pool linked list after each pop (`refill`), and grows the array to the exact size with a full copy | 7% | `dvs_bbsolver.c:3527` | Malloc plan **P7** (doubling growth), plus a dense var-id array instead of the list walk |
| A4 | **`dvs_affine_check` scratch**: ~23 arrays sized by the *whole* AIG (`N+1`), calloc'd and freed on every check-sat; ~4.3 MB per check-sat here, alive ~130 µs, above the mmap threshold, so they are mapped, faulted in and unmapped every time | ~3% of kernel time here; grows with the AIG | `dvs_affine.c:381-401` | Size by the assertion cone, or keep a scratch buffer on the bbsolver (same idea as P3, "AIG snapshot") |
| A5 | CaDiCaL per-clause `new` | 221,753 allocations of median 32 B (original + learned clauses), ~2–3% | CaDiCaL internal | Upstream design; leave it |
| A6 | CaDiCaL teardown at exit (`~Internal` frees every clause and watch vector) | 4.4% | `_free_bb` from `smt2_frontend_destroy` | In the CLI only: skip freeing solver state on process exit (keep it under ASan/leak builds) |

A1–A4 together are roughly 40% of this session's time. All of them are dv-solve code,
and A1/A3 were already on the malloc plan.

## 5. Recommended order

1. **CaDiCaL variable translation and `factor` back on** (§2). Correctness and
   capability first: a 15–37× swing on hard instances for every CaDiCaL path.
2. **A1 (malloc plan P1) and A2**: local changes, about 30% of incremental-session time.
3. A3, A4, then A6 if CLI session latency matters.

## Reproduce

```
# CaDiCaL one-shot / cube, today's settings
DV_SAT_BACKEND=cadical build-prof/dv-solve-smt2 <corpus>/QF_BV/20210312-Bouvier/vlsat3_a57.smt2
DV_ENGINE=cube         build-prof/dv-solve-smt2 .../vlsat3_a57.smt2
# factor on needs a build with the option exposed (the experiment patched
# dvs_sat_cadical.c with a temporary DV_CADICAL_OPTS_TMP=factor=1 hook)

# session profile and allocation trace
perf record --call-graph dwarf,16384 build-prof/dv-solve-smt2 perf-out/property/dv/crc32x16_l8_push.smt2
gcc -O2 -shared -fPIC -o alloc_trace.so tests/perf/alloc_trace/alloc_trace.c -ldl
ALLOC_TRACE_OUT=/tmp/at/push LD_PRELOAD=./alloc_trace.so build-prof/dv-solve-smt2 <session>.smt2
python3 tests/perf/alloc_trace/alloc_report.py /tmp/at/push --top 25
```
