# Widevar solver vs. released versions, 2026-12-21

Question: does the solver with wide-variable support regress by more than 2-3%?

v0.9.0, the current release, already contains the widevar work (it shipped in
v0.8.0), so there are two comparisons:

1. v0.9.0 vs. the uncommitted split-compare fix in this checkout.
2. v0.7.0 (last release without widevar) vs. v0.9.0.

## Builds

All Release, same host and compiler. No C source differs between `rel` and `rel2`.

| arm | source |
|---|---|
| pre | v0.7.0 (7c010cf) |
| c1 | abff2da, first commit after v0.7.0 |
| base | 32138b2, last commit before widevar |
| wv | f61fd99, widevar branch tip |
| head | this checkout: v0.8.2 + uncommitted changes (lacks v0.9.0's two commits) |
| rel / rel2 | v0.9.0, and a copy of it as the noise control |
| relwip | v0.9.0 + the uncommitted changes (they apply cleanly) |

## 1. Uncommitted fix vs. v0.9.0

| surface | rel2 (noise) | relwip |
|---|---|---|
| 224 narrow one-shot files, cycles geomean | 1.001 | 1.001 |
| same, instructions | 1.000 | 1.000 (max 1.000) |
| 258 wide one-shot files, cycles geomean (wide / wide_corpus / scaled) | 1.007 / 1.003 / 1.003 | 0.999 / 1.000 / 1.008 |
| Verilator protocol, 20 benches, time | 1.001 | 0.999 |
| Python API reset+solve, 20 benches, time | 1.002 | 0.993 |
| field randomize, 24 shapes, time | 1.006 | 1.003 |

All 482 answers and outputs are identical. 20 of the 258 wide files execute >2%
more instructions, at most 6.5%. The largest are 256-bit ordering chains:

| file | instructions | cycles | CPU time |
|---|---|---|---|
| sorted_n032_w256_unsat | +6.5% | +9.6% | 0.85 -> 0.96 ms |
| sorted_n032_w256_sat | +6.0% | +8.6% | 0.94 -> 1.07 ms |
| sorted_n128_w256_unsat | +5.7% | +7.9% | 3.11 -> 3.55 ms |
| sorted_n128_w256_sat | +4.9% | +7.0% | 3.81 -> 4.35 ms |

This is the extra guard the fix adds per limb for variable-vs-variable compares.

`head` as it stands is also level with v0.9.0. Its tier3 files read 2% slower
(up to 8%) with equal instruction counts, and relwip does not show it, so that
is code placement or noise rather than extra work.

## 2. v0.7.0 vs. v0.9.0

Wide problems (CPU-time geomean): wide_corpus 0.65, scaled set 0.13.
Narrow one-shot files: 1.00. All answers identical.

### Narrow problems on a reused context: slower

Per solve, relative to v0.7.0; solutions are identical in every arm.
Instructions / cycles:

| bench | v0.7.0 | c1 | base | wv | v0.9.0 |
|---|---|---|---|---|---|
| linear_sys | 18.2 us | 1.081 / 1.312 | 1.087 / 1.246 | 1.097 / 1.236 | 1.099 / 1.277 |
| sum_unique | 59.4 us | 1.066 / 1.107 | 1.065 / 1.108 | 1.075 / 1.125 | 1.075 / 1.121 |
| memmap3 | 8.8 us | 1.040 / 1.079 | 1.040 / 1.098 | 1.052 / 1.057 | 1.052 / 1.073 |
| sum3_const | 3.8 us | 1.023 / 1.024 | 1.022 / 1.028 | 1.031 / 1.045 | 1.031 / 1.044 |

The step is at **abff2da "cdcl: order 64-bit compare bounds across widths"**,
before widevar. It fixes wrong UNSAT answers on mixed-width compares, so it
cannot just be reverted. Its extra call sites made GCC stop inlining
`var_lo64`/`var_hi64`, which then took about 10% of instructions as calls; see
section 3 for the fix. linear_sys cycles are noisy: a second v0.7.0 build read
1.09.

Widevar itself (wv / base):

- API benches: +0 to 2.4% instructions. crc_filter is the highest (1.024).
- Field shapes: geomean +1.2%. Above 3%: `csr exclusion N=64` +8%
  (2.94 -> 3.17 us) and `cva6 unsupported instr` +6% (v0.9.0: +3.6%).

### Wide files that got slower

| file | v0.7.0 | v0.9.0 | v0.9.0 instructions, DV_WIDE_CDCL=0 vs v0.7.0 |
|---|---|---|---|
| fuzz_w274_sat | 0.58 ms | 4.92 ms | 1.00 |
| s10_popcount_sat | 5.0 ms | 17.1 ms | 1.00 |
| fuzz_w136_sat | 1.03 ms | 1.35 ms | 1.00 |

These pay for the CDCL-first attempt before the bit-blaster. The `slices_n016`
and `slices_n064` files run 13-26% more instructions, 0.03-0.09 ms each.

## 3. Fix for the reused-context slowdown (uncommitted, in this checkout)

- v1: `var_lo64`/`var_hi64` forced inline (dvs_ctx.h).
- v2: v1 plus a path in `_bounds_le_64` for two variables with the same bound
  order: no conversion, and no call for a tightening that changes nothing.
  v2 is what the working tree has.

Instructions / cycles per solve relative to v0.7.0:

| bench | before (head) | v1 | v2 |
|---|---|---|---|
| linear_sys | 1.093 / 1.223 | 1.026 / 1.079 | 1.021 / 1.043 |
| sum_unique | 1.075 / 1.138 | 1.009 / 1.041 | 1.003 / 1.036 |
| memmap3 | 1.053 / 1.069 | 1.019 / 1.037 | 1.016 / 1.016 |
| sum3_const | 1.030 / 1.041 | 1.010 / 1.024 | 1.002 / 1.035 |
| crc_filter | 1.027 / 1.034 | 1.027 / 1.036 | 1.027 / 1.042 |

Solutions are unchanged, and all 482 one-shot outputs are identical to before.
ctest 55/55.
tests/unit: the same 8 failures with and without the change (3 known, 5 from
pointing DVS_SOLVER_PATH at a bare build). test_large_select_is_not_quadratic
also missed its 0.5 s limit (0.509 s) with both suites running at once; alone it
passes 8/8 on both builds.
The field shapes do not gain: geomean vs. v0.7.0 1.024 before,
1.031 after, a difference about the size of the noise. `csr exclusion N=64`
stays about +11%; not investigated.

## 4. Wrong answers found and fixed afterwards (uncommitted)

All in `src/c/smt2/smt2_frontend.c`; all present in v0.9.0.

| Problem | Trigger | Since |
|---|---|---|
| Wrong `sat`: the last model was returned after new assertions excluded it | `--mode=verilator` with Verilator's UniGen2 protocol | v0.7.0 or earlier |
| Wrong `unsat`: assertions of a popped scope stayed in force | variable wider than 64 bits, first check inside a `push` | widevar (not in 32138b2) |
| `unknown` instead of an answer | variable wider than 64 bits, assertions or assumptions the CDCL context cannot take | widevar (not in 32138b2) |

Checked against z3 with random push/pop/assumption sessions: 131,563 checks,
0 wrong. By default 0 `unknown`; with the retention cap forced to 64 bytes,
10,952 of 28,166 `unknown`. One session timed out at 60 s in Verilator mode.

Open: with that cap, 1,000 seeds give 1,256 of 3,475 `unknown` here, 1,562 in
v0.9.0 and 0 before widevar. So a wide problem past the real 16 MB cap may also
answer `unknown`; that was not tried.

### The 128-bit slowdown: CDCL solves with no work budget

Not specific to 128 bits, and older than widevar. `y != z`, a check, then
`y == z` took 10 s in Verilator mode at 16, 24, 32 and 64 bits on the pre-widevar
base too. The equality comes too late to merge the variables, so CDCL refutes it
one value at a time (340,000 conflicts) up to a 10 s wall-clock limit; the
bit-blaster then answers in about 2 ms. Widevar let > 64-bit problems into the
same trap. No work budget covered:

- Verilator's sticky route (the verdict is keyed on the compiled problem, not on
  what is asserted later) and its wide route;
- `check-sat-assuming`, in every mode;
- the propagation of an incremental add or of an assumption's pin.

All have one now (`_cdcl_work_budget`, `_add_budget` in smt2_frontend.c), and a
wide problem CDCL gave up on goes straight to the bit-blaster next time. Also
fixed: `check-sat-assuming` in Verilator mode dropped its assumptions when an
assert had cleared the last answer.

### The conflict itself: relating variables

The budget is the safety net; the conflict should not need it. `y == z` and
`y != z` each leave both variables' bounds full, so no bounds reasoning sees
them clash, and the two parts that do relate variables (equality merging,
`dvs_diffcycle`) are built once, at compile. `src/c/dvs_relate.c` keeps what is
known between variables: classes of variables at fixed distances (`x == y + c`),
an order over them (`<`, `<=`, signed or not), and `!=`. It grows with each add
and shrinks with each pop. A cycle of `<=` is an equality; a strict edge on a
cycle, two distances in one class, or `!=` between equals is a conflict.

With the bit-blaster off, the 128-bit case takes 2-3 ms at any width tried (16
to 300). On 500 random relational sessions without the bit-blaster, `unknown`
fell from 463 to 381 of 2254 checks. Against z3: 55,596 checks, none wrong.

### Relations under a condition

`p => y == z`, an arm of an `or`, an ite: the relation holds when a 0/1 variable
(its guard) says so. `src/c/dvs_relprop.c` is a propagator over those guards. It
fails when the relations set contradict each other, sets the guards the others
decide, and explains both by guards alone, so one learnt clause covers every
value. It is built only for relations on a loop with a conditional one in it;
other problems get none. A plain comparison in an `or` gets a guard only then.
After 64 conflicts in one solve the search decides these guards before
variables, in every other stretch of 64 conflicts, for conflicts that need a
case split.

Neither applies to a problem with groups or marks (`dvs_arrange.c`). There every
binding is a conditional relation that "exactly one of them" already prunes, and
deciding guards first overrode `dvs_solver_mark_first`. The first version did
both: tree case 292 of `test_arrange.py` went from 6 s to 460 s, and a later
case ran into its limit.

Thirteen small cases (`rel2.py` shapes, now `tests/unit/test_relate.py`) by
reasoning alone: before, 12 of 13 were `unknown` or over 8 s at 33 bits; now all
take under 10 ms. Of the wider ones, 128-bit offsets, signed compares and
wide ite values still need the bit-blaster (the clause engine does not compile
them).

Dense conditional orders (16 bits, 20 checks each, before / after):

| variables, density | default | `--mode=verilator` |
|---|---|---|
| 20, 0.5 | 977 ms / 4 ms | 130 ms / 15 ms |
| 40, 0.3 | 3 ms / 16 ms | 445 ms / 86 ms |
| 40, 1.0 | 2220 ms / 9 ms | > 30 s / 15 ms |
| 80, 0.3 | 10835 ms / 19 ms | > 30 s / 590 ms |
| 80, 1.0 | 15146 ms / 15726 ms | > 30 s / 2923 ms |

The last is past the propagator's size cap (1024 relations a component).

### Found on the way

- **Wrong unsat above 128 bits, also in 0.9.0.** A comparison of split
  variables used as a value (`p == (x == u)`, an ite condition, a gated
  `x == K`) compared the low 64 bits only.
- **Wrong sat in `--mode=verilator`, also in 0.9.0.** A wide constraint the
  clause engine could not compile was skipped: the model validation does not
  evaluate past 64 bits, and nothing else checked. It now bit-blasts.
- On 1,500 random sessions of wide comparisons 0.9.0 answered 4 wrong and 694
  `unknown` of 4,030; now none. Tests: `tests/unit/test_wide_compare_as_value.py`.
- **The work unit missed passes over all variables** (picking a decision,
  clearing the conflict analysis). At 25,000 variables a limit of 120 s ran over
  10 minutes. Both are charged now (`DVS_SCAN_PER_WORK`): 287 s.
- **This branch lacks two commits of `origin/main`.** One, `22db6e7`, fixes a
  wrong sat: a sum of more than 32 one-bit terms against a variable wraps.
  `test_arrange.py::test_tree_kinds_agree_with_the_oracle` hit it in case 204.
  The uncommitted changes here apply to `origin/main` without conflicts.
- `dvs_ctx_work_since`, the budget for part of a solve, left out the work
  charged outside propagator firings. It counts it now.

Not covered: a limit given as time is still a rough conversion, both ways. The
25,000-variable solve above runs 287 s on a limit of 120. `(a * b) ^ (a - b) == K`
ends a limit of 3 s after 0.13 s, because its 120,000 conflicts are far cheaper
than the flat 1300 units each is charged.

Final run, this tree: ctest 55/55; unit tests pass but for `test_arrange` tree
case 204 (needs `22db6e7`); formal 207 failures, the same 207 as before;
482 one-shot outputs unchanged; `ab_compare.py` 1.003, 1.004, 1.020, 1.006.
With `origin/main` merged in: ctest 57/57, unit tests all pass.

### No clock in a solve

A limit in wall-clock time makes a seed's values depend on the machine. With a
fake clock that leaps between reads, v0.9.0 gave other values in 2 of 150
Verilator-mode sessions. Every cutoff now counts work: see "No clock left in a
solve" in docs/deterministic_routing_plan.md. `time_limit_ms` and
`DV_CDCL_TIME_LIMIT` keep their names and are converted to work.

Speed against the build before these fixes (B/A, tests/perf/ab_compare.py):
swizzle 0.997, api 1.003, fixtures 1.016, field 0.999. All 482 one-shot outputs
are identical. Wide push/pop sessions were not timed; they now recompile after
such a pop, which the wrong answers had skipped.

Tests: ctest 55/55; tests/unit 2016 passed, 1 failed
(test_stack_recursion, which wants new recursion listed; listed since, and it
passes). tests/formal: 207 fail, the same 207 on v0.8.2. The ones looked at
come from the installed z3 4.8.12 (no `bvuaddo`, `const` arrays rejected) and
bitwuzla; test_deep_recursion was not explained.

## Method and limits

- 482 one-shot files: tests/formal/smt2 plus `gen_wide_scaled.py --seed 1`.
  Up to 30 runs each, builds in random order, one pinned CPU, 4 ms busy spin
  before each run, `perf stat` user cycles and instructions, minimum taken.
- Reused-context numbers: (long run - 200-solve run) / extra solves, 6 repeats.
- A first wall-clock pass was discarded: under the `powersave` governor two
  copies of the same binary differed by 31%.
- Noise: about 0.1-0.7% on geomeans, 1-3% on single reused-context benches, up
  to 8% on a few single files. Instruction counts are stable to about 0.2%.
- The host offers two CPUs (0 and 16) and was shared.
- Not run: simbench (real Verilator simulation), sat-core/rand-core `collect`.
  The recorded 2-3.5% unique_64 slowdown was seen in simbench and
  bench_vlt_replay. A 64-variable all-different on the API did not show it
  (instructions 1.000, cycles 0.95), but that is not the same test.
