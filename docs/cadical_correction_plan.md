# Plan: CaDiCaL `factor` and incremental-session allocation fixes

Started 2026-10-17. Source: `docs/cadical_hotspot_analysis.md` (§2 for Phase C, §4
for Phase S). This file is the resume point: keep the status table and each item's
**Log** line current.

## Status

| # | Item | Status | Result |
|---|---|---|---|
| C0 | Measurement harness: CaDiCaL, cube and session workloads | done (05a2b6d) | `cdl`, `cube`, `sess`, `gen-sess` |
| C1 | Reproduce the original `factor` id collision as a test | done (with C2) | C test; real suites never hit it |
| C2 | Variable translation layer in `dvs_sat_cadical.c` | done | +1.2–1.5% instructions on `sess`; pytest same 29 failures as main |
| C3 | Turn `factor` back on, with `factorcheck=2` | done (d94ad27) | a57 9.0 s, a80 3.5 s on CaDiCaL (were timeouts) |
| C4 | Soundness gates for C2+C3 | done | all clean; see Log |
| C5 | Measure, and decide whether `factor` needs a size gate | partial | no size gate needed; corpus sweep stopped (low memory) at 60/93, no disagreements |
| C6 | Re-evaluate cube/portfolio routing with BVA on (follow-up) | not started | |
| S1 | `_find_var`: keep the name index across pops (A2) | done (bbc3361) | |
| S2 | Bit-blast memo keyed by node, not pool byte (A1 = malloc plan P1) | done (c86813b) | Verilator draws byte-identical |
| S3 | `bb_grow_vars`: no full re-walk after pop (A3) | done (169ce87) | S1–S3: push −56%, assume −52%, incr −36% task-clock |
| S4 | `dvs_affine_check`: persistent scratch (A4) | dropped | no longer visible after S1–S3 |
| S5 | CLI: skip solver teardown at process exit (A6, optional) | done | −2.6 to −2.8% instructions |

## Ground rules

- One commit per item, with before/after numbers in the message and in the item's Log.
- Work on a branch in a separate worktree. Another session works in the main checkout
  (perf plan `docs/perf_plan_2026-10-17.md`, items 5–6 in `dvs_search.c` and the
  trail code). Rebase onto `main` before each merge, and tell that session before
  merging anything that moves its benchmark numbers.
- **Soundness gate before every commit**: whole `pytest -q` with `env -u
  LD_LIBRARY_PATH` (including `tests/bench`), compared against the parent commit
  (several tests already fail on `main`; the bar is *no new failures*), plus the
  item-specific gates below. Zero disagreements against z3 is the bar for every
  fuzzer.
- Timing: instruction counts (`perf stat -e instructions:u`) as the primary metric,
  because the machine is shared and wall-clock is noisy; wall-clock median of 3 when
  the load is low. Build both sides from refs, not copied binaries.
- Build, test and timing output goes to log files.

## Phase C: CaDiCaL `factor`

### Background

`dvs_sat_cadical.c:160-165` sets `factor=0` for every CaDiCaL instance (5064e4b).
`factor` (bounded variable addition) creates extension variables above the
highest variable it has seen. Our variable ids are AIG node ids, so a clause added
after a solve (incremental assert, array lemma, push selector, sampling plane) can
reuse an extension variable's id, and CaDiCaL aborts. With `factor` off, CaDiCaL
one-shot and the cube engine time out (>120–150 s) on vlsat3_a57/a80. With it on they
take 4.0–16.9 s (analysis §2).

CaDiCaL 3.0's `declare_more_variables(n)` returns a range of ids that BVA will never
use (`cadical.hpp:596-632`). `factorcheck=2` makes CaDiCaL abort on any literal that
was not declared, so a mapping bug fails loudly instead of corrupting the formula.

### C0: harness

Add to `tests/perf/hotspots/hotspots.py`:

- `cdl`: vlsat3_a57 and a80 one-shot with `DV_SAT_BACKEND=cadical`, 180 s cap.
- `cube`: the same two with `DV_ENGINE=cube`, 180 s cap.
- `sess`: the fw-hdl crc32x16 property sessions (`push` and `assume` variants,
  32 queries each) and the latency session (`crc32x16_l8_incr`). Today these exist
  only in the gitignored `perf-out/`. Add a `gen-sess` command that regenerates them
  through `tests/perf/property_session.py` / `latency_incr.py` (needs yosys from
  `tools.lock`) into `tests/perf/hotspots/out/`.

Record the baselines on `main`: instructions and wall-clock for all three, plus the
existing easy/a57/a67/vlt workloads with `DV_SAT_BACKEND=cadical` where they apply.

Log: 2026-10-17. Added `cdl`, `cube`, `sess` and `gen-sess`. `gen-sess` imports the
generators' `texts()` (their benchmark loops are now under `main()`); its output is
byte-identical to the `perf-out/` files the analysis used. In a worktree, set
`DVS_PERF_TOOLS=<main checkout>/perf-builds/tools` so yosys is found.

### C1: reproduce the collision

Before fixing it, prove the failure the workaround avoids. Add a temporary
`DV_CADICAL_FACTOR=1` override (an env switch next to `DV_KISSAT_SWEEP`; it stays as
the A/B switch after C3, inverted). With it, run `test_bb_session_fuzz.py`,
`test_array_lazy.py`, `fuzz_array_smt2.py`, `test_cube_engine.py` and the soundness
campaign doors `incr,steps` until CaDiCaL aborts on an undeclared or extension
variable. Shrink the first failure into a small SMT2 regression test, which must
fail (abort) on today's code with `factor` forced on.

If nothing aborts in a reasonable sweep, write a direct C test against `dvs_sat_t`:
add a CNF that `factor` reduces, solve, then add a clause on `max_var + 1`.

Log: 2026-10-17. With `DV_CADICAL_FACTOR=1`, `test_bb_session_fuzz.py`,
`test_array_lazy.py` and `test_cube_engine.py` all pass (963): their instances are too
small for BVA to fire. So the reproducer is the direct C test,
`test_factor_extension_vars` in `tests/c/test_dvs_sat_cadical.c`: an 8×8 complete
bipartite block of binary clauses (BVA's textbook case) plus random 3-SAT on 300
variables. CaDiCaL reports 301 variables after the first solve, and the next clause on
our variable 301 aborts with "extension variable '301' defined by the solver
internally". The test forces `DV_CADICAL_FACTOR=1` itself, so it keeps testing BVA
whatever the default is. It also covers a push selector, an assumption on a new
variable, `failed()`, and a full model check after each solve. Committed together
with C2, because on its own it fails.

### C2: translation layer (`dvs_sat_cadical.c` only)

State on `cadical_impl_t`:

- `ext2cd[]`: our var → CaDiCaL var (0 = not declared yet), grown by doubling.
- `cd2ext[]`: the inverse, for debugging and assertions.
- `clause[]`: the clause being added.

Behaviour:

- `cd_add(lit != 0)`: append to `clause[]`, nothing else.
- `cd_add(0)`: count the clause's undeclared variables; declare them with one
  `ccadical_declare_more_variables(k)` call, which returns the new max id, so the
  range is `max-k+1 .. max`; fill `ext2cd`; then stream the translated clause and
  the 0. Buffering is needed because declaring requires the READY state, and a
  half-added clause is not READY. The empty clause passes straight through.
- `cd_solve`: translate each assumption, declaring any variable used only as an
  assumption (selectors are added as clauses first, but don't rely on it).
- `cd_value(var)`: an undeclared variable is not in the formula. Return what today's
  code returns for a variable CaDiCaL never saw. Determine that first with a test,
  and keep it bit-identical. Otherwise translate, call `ccadical_val`, and map the
  sign back.
- `cd_failed(lit)`, `cd_phase(lit)`: translate. An undeclared literal is not failed;
  `phase` on an undeclared variable declares it.
- `cd_reserve(max_var)`: today it calls `declare_more_variables(max_var)`, which is
  *relative* (it adds `max_var` new variables). That is only correct on a fresh
  solver. Change it to pre-size `ext2cd` only.
- Seeds, limits, terminate and sampling are unchanged.

Declaration order follows first use, so CaDiCaL's internal variable order changes
even with `factor` still off. The search trajectory may change: compare answers, not
traces. Commit C2 with `factor` still off, so any regression is attributable to the
translation alone.

Gates for C2: all of C4's suites with `factor` off. Instruction overhead on the
`sess` and `cdl` workloads below 2%.

Log: 2026-10-17. Implemented as specified, except that `cd2ext[]` was left out, since
nothing needs the reverse map. An undeclared variable's value is `-var`, which is what
`ccadical_val` returned for an id above its maximum. Full `pytest -q` with factor off:
29 failed / 10095 passed, the same 29 as main d629b71. Instructions against main:
push +1.2%, assume +1.5%, incr +1.4% (gate 2%). Note: the 29 failures on main are up
from the 21 noted earlier; they are pre-existing and identical on both sides.

### C3: `factor` on

- Remove `ccadical_set_option(..., "factor", 0)`. Keep `DV_CADICAL_FACTOR=0` as the
  opt-out for A/B tests.
- Set `factorcheck=2`, unconditionally: a missed translation aborts at once rather
  than silently, which matches the loud-fail policy.
- Update the comment block at `dvs_sat_cadical.c:155-165`.

Log: 2026-10-17, d94ad27. Release build, factor on: vlsat3_a57 unsat in 9.0 s
(96.6 G instructions) and a80 unsat in 3.5 s (36.9 G) on `DV_SAT_BACKEND=cadical`.
The cube engine: a57 66 s CPU (17 s wall) and a80 44 s CPU. All four were timeouts
(>120–150 s) with factor off.

### C4: soundness gates (C2+C3)

- The C1 regression test passes.
- `test_bb_session_fuzz.py`, `test_array_lazy.py`, `test_cube_engine.py`,
  `test_cube_portfolio.py`, `test_cube_lookahead.py`,
  `test_incremental_protocol.py`, `test_incremental_escalation.py`,
  `test_unsat_core.py` (failed-literal translation), `test_stale_model.py`.
- `fuzz_array_smt2.py` and the soundness campaign doors `incr,steps`, `--n 2000`, at
  two seeds.
- QF_BV fuzzer `FUZZ_N=3000`.
- A CaDiCaL build with its asserts on (`cmake/cadical.cmake` builds it `NDEBUG`; do a
  one-off build without it, as was done for kissat) over the incremental suites
  above.
- Full `pytest -q` compared against the parent.

Log: 2026-10-17, run at the tip (169ce87: C2+C3+S1–S3), after the commits.
- Full `pytest -q`: 29 failed / 10099 passed, the same 29 failures as main d629b71.
  The +4 passes are corpus tests un-skipped by the corpus symlink.
- Soundness campaign `--doors incr,steps --n 2000`, seeds 1 and 2: 4000 problems,
  ~28,000 answers, no failures and no regressions written.
- `ARRAY_FUZZ_N=2000 test_array_lazy.py`: 6045 passed. `FUZZ_N=3000
  test_fuzz_cross_check.py`: 6001 passed. `FUZZ_N=5000 test_bb_session_fuzz.py`:
  5000 passed.
- CaDiCaL with its asserts on (`build-cdassert`: `cmake/cadical.cmake` without
  `NDEBUG` and `-DCMAKE_CXX_FLAGS_RELEASE=-O2`, since Release adds `-DNDEBUG`
  globally; the cmake file was restored afterwards): the seam tests, `FUZZ_N=2000`
  session fuzz, campaign seed 3 `--n 1000`, and a57 on CaDiCaL (unsat, 11 s) and
  on the cube engine (unsat, 17 s). No assertion fired.
- The C1 regression test passes.

### C5: measure and decide

- `cdl` and `cube` workloads: expect a57/a80 to go from timeouts to ~10 s and ~15 s.
- The 93-instance SMT-COMP corpus with `DV_SAT_BACKEND=cadical` and with
  `DV_ENGINE=cube`: answers must agree with kissat wherever both finish; count the
  new solves.
- `sess` workload and the Verilator protocol: BVA runs in preprocessing and
  inprocessing and can *cost* time on many small incremental solves. **Decision
  point:** if the small-solve workloads slow down by more than ~3%, gate `factor` by
  instance size (as `dvs_sat_set_light_search` does for kissat probing) rather than
  give up the hard-instance win.

Log: 2026-10-17. Decision point: factor costs nothing on the small sessions.
crc32x16 push/assume/incr with `DV_CADICAL_FACTOR=1` vs `0`: +0.04%/+0.04%/+0.03%
instructions, the same answers. No size gate.

Corpus sweep (60 s cap, 8 parallel, `build/logs/run1.sh` in the worktree): Claude
Code stopped it partway because the machine ran critically low on memory (other
sessions were running too). Partial result, 60 of 93 instances with all three
configurations: CaDiCaL tip 2 solved (vlsat3_a57 9.6 s, a80 4.0 s), CaDiCaL on main
0 solved, kissat tip 4 solved. **No disagreements.** Still to do: the remaining 33
instances, and the cube-engine sweep (tip vs main). Re-run with lower parallelism
when memory allows.

### C6: follow-up, cube/portfolio with BVA on

The cube engine and portfolio conclusions (`docs/cube_and_conquer_design.md`,
`docs/per_solve_strength_investigation.md`: lookahead and diversified portfolio "the
wrong lever", portfolio wins "narrow") were all measured with BVA off. Re-run their
benchmark sets (mcm/68, mcm/140, the backend-lucky class) and update those docs.
These are long runs; schedule them separately, not as a gate.

Log:

## Phase S: incremental-session allocation

Workload: C0's `sess`. Measured shares (analysis §4) are of the crc32x16 push session.

### S1: `_find_var` across pops (14%)

`smt2_frontend.c:272-300`: when `var_idx_n > n` (a pop happened), the whole hash
index is zeroed and every variable rehashed. Instead, keep the index:

- At lookup, skip entries whose slot is at or above `n` (popped). The name compare
  already rejects a slot that was reused for another name.
- Set `var_idx_n = n` on a pop without clearing, so re-pushed slots are inserted
  again; stale entries stay until the next resize.
- Rebuild only when the table passes its load factor (live plus stale), which
  `_var_index_put` already checks.
- Same treatment for the parallel index mentioned at `smt2_frontend.c:359`.

Gates: `test_smt2_conformance.py`, `test_incremental_protocol.py`, the campaign
`steps` door, full pytest. Shadowing after a pop and redeclaring a popped name are the
cases to add as tests if they are missing.

Log: 2026-10-17. The pop handler set `var_idx_n = UINT32_MAX` on *every* pop, even
when the scope declared nothing, so each pop rehashed every variable. Now a pop lowers
`var_idx_n` to the new `n_vars`, lookups skip entries at or above `n`, and a resize
rebuilds from the live slots (dropping stale entries). The same applies to `fun_idx`.

### S2: bit-blast memo keyed by node (A1, malloc plan P1)

`S->cache` (`bb_cache_entry_t`, one entry per *byte* of the expression pool) is
created by `bbsolver_new_ex` (`dvs_bbsolver.c:1962`) and grown with copy plus zero by
`dvs_bbsolver_rebase` (`:3616-3628`) on every session sync. `uses[]` and
`fo_seen[]` (`fanout_reserve`, `:845`) follow the same sizing. Together these are
~82% of the session's kernel (page-fault) time.

Replace them with an open-addressing hash from `dvs_expr_t` to a dense slot (or a
dense side index assigned at first visit), with `uses`/`fo_seen` indexed by that slot.
Session pops must clear the entries of popped expressions, exactly as the current
code does for the pool range above the pop mark: keep that invariant explicit and
tested.

Gates: QF_BV fuzzer, `test_bb_session_fuzz.py`, `test_fun_memo.py`, the campaign
`incr,steps` doors, the Verilator-protocol transcript (draws must be byte-identical:
the memo must not change encodings), full pytest. Coordinate with the perf-plan
session, which has also changed `dvs_bbsolver.c`.

Log: 2026-10-17. Simpler than a hash: the smallest expression node (`ExprVar`) is 8
bytes, so `ref >> 3` is unique per node. `BB_SLOT(ref)` indexes the memo, `uses[]`
and `fo_seen[]`, which shrinks all three 8× and keeps O(1) indexing. A
`_Static_assert` on every `Expr*` type guards the minimum size. Session pops need no
change, since pool offsets are never reused. With S1, page faults on the push session
dropped from 123k to 29k.

### S3: `bb_grow_vars` (A3, malloc plan P7)

`dvs_bbsolver.c:3527`: it grows `vars`/`subst` to the exact size with a full copy,
and after a pop (`refill`) it walks every variable through the pool's linked list.
Change it to doubling growth, and keep a dense list of variable ids, so the refill
touches only the slots the pop cleared.

Gates: as S2.

Log: 2026-10-17. With S1+S2 in, `bb_grow_vars` was the top symbol (25%): two
pointer-chasing walks of the whole variable list after every pop. The builder's list
is a stack (new specs at the head, a pop cuts from the head, the pool is never
reclaimed and `next` links never change). So the session keeps it as arrays in
insertion order (`sp_ref`, `sp_id`), plus `sp_prev`/`sp_last` (the newest spec per
id). A sync walks from the head only until the first position whose ref is unchanged,
truncates the cut positions (restoring each id's newest spec), and appends the new
ones. A refill after a pop scans only ids from the lowest popped `var_mark`. Non-session
callers, and a session after an OOM, keep the old walk. Exact-size growth was not
the cost (the annotation shows the two walk loops), so the vars table still grows
exactly.

### S4: `dvs_affine_check` scratch (A4)

`dvs_affine.c:381-401` callocs and frees ~23 arrays sized by the whole AIG on every
check-sat (~4.3 MB per check-sat on crc32x16, mapped and unmapped each time). Keep
one scratch block on the bbsolver, grown by doubling and released with it. Clear only
the parts that need it (or use epoch stamps for the `seen`/`mark` arrays). Sizing by
the assertion cone instead of the whole AIG is the larger follow-up; do the scratch
first and measure.

Gates: affine tests (`grep -l affine tests`), QF_BV fuzzer, full pytest.

Log: 2026-10-17. Dropped. After S1–S3, kernel time on the push session is 4.6% of
samples (was 17%), and `dvs_affine` no longer appears in the profile. Revisit if a
larger AIG brings it back.

### S5: CLI teardown at exit (A6, optional)

`smt2_frontend_destroy` → `_free_bb` frees every CaDiCaL clause and watch vector at
process exit (4.4% of the session). In `smt2_main` only, flush the output and exit
without the teardown, unless built with a sanitizer (`__SANITIZE_ADDRESS__`) or an
env switch asks for the full teardown (leak checks, alloc tracer). The library API
keeps its full destroy.

Log: 2026-10-17. Done as specified (`_full_teardown()` in `smt2_main.c`; ASan/LSan
builds and `DV_FULL_TEARDOWN` keep it). crc32x16 push/assume/incr: −2.8%/−2.8%/−2.6%
instructions, identical output.

## Expected outcome

- Phase C: CaDiCaL one-shot and the cube engine stop timing out on the vlsat3 family
  (a 15–37× swing there), and every CaDiCaL path regains BVA.
- Phase S: about 30–40% off incremental-session latency (S1+S2 alone ~30%).
