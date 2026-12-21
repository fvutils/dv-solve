# Wide (>64-bit) variables in the CDCL solver — plan and status

Plan and status file for the `widevar` branch. Section 0 tracks what has
been done, milestone by milestone (milestone 6 is the current one); 0a is the
original goal and value layout; sections 1–4 are the original options survey.

## 0. Status

Decided (owner): value layout `DvsBv {uint32_t width; uint32_t flags; uint64_t w[1];}`;
in-house permissively licensed `dvs_bv` (option A); prototype Option 2 (one
flow, tagged wide values) first and decide with the A/B data below.

First milestone:

- [x] 1. Baseline for A/B. Worktree of `32138b2` (the `widevar` head before any
  wide-var work) at `../dv-solve-widevar-base`, Release build in its `build/`.
  `32138b2` rather than the merge base `7c010cf`, so that the A/B measures only
  the wide-var changes, not the three earlier commits on this branch (one of
  which, `abff2da`, changes CDCL bound ordering).
  - [x] Perf suites, base vs `head0` (the working build with no wide-var code
    yet, so any difference is noise). 2-core shared host, one run after another.
    The rand arms measured are dv-solve only (z3/bitwuzla do not change between
    builds and would take ~30 min a run).

    | suite (unit)              | group       |   n | base geomean | head0/base | per-item ratio range |
    |---------------------------|-------------|----:|-------------:|-----------:|---------------------:|
    | sat-core (cpu ms/fixture) | gaps        |  24 |  0.870 |  0.965 | 0.93–1.00 |
    |                           | tier1       |  34 |  1.352 |  0.999 | 0.95–1.04 |
    |                           | tier2       |  60 |  3.422 |  0.980 | 0.91–1.02 |
    |                           | tier3       |  24 |  9.403 |  0.979 | 0.91–1.01 |
    |                           | tier4       |  20 | 10.19  |  0.944 | 0.92–0.99 |
    |                           | verilator   |  40 |  0.886 |  0.959 | 0.90–1.01 |
    |                           | wide        |  35 |  0.677 |  0.975 | 0.90–1.03 |
    |                           | **all**     | 237 |        | **0.974** |        |
    | rand-core (cpu ms/draw)   | dv-api      |  20 | 0.00523 | 1.000 | 0.97–1.03 |
    |                           | dv-capi     |  20 | 0.00196 | 0.998 | 0.98–1.02 |
    |                           | dv-seed     |  20 | 1.405   | 0.996 | 0.90–1.04 |
    |                           | dv-swizzle  |  20 | 0.728   | 0.995 | 0.98–1.01 |
    |                           | dv-swizzle-nohash | 20 | 0.0965 | 1.001 | 0.99–1.01 |
    |                           | **all**     | 100 |        | **0.998** |        |

    calib z3 kernels: ops 344.6 vs 348.3 ms, php10 2267.5 vs 2266.2 ms.

    Noise: about 3% on sat-core geomeans (one-sided: head0 ran in one
    invocation after base, so this may be a drift in host load). Up to 10% on
    single fixtures or benches. rand-core geomeans are within 0.5%. So a
    sat-core change under about 3%, or a single-item change under 10%, is not
    a signal.
  - [x] ab_compare, simbench and in-process bench numbers (base vs head0).

    `tests/perf/ab_compare.py` (defaults: reps 5, n 200; the two builds are
    interleaved), about 70 s:

    | surface  | items | base total | head0 total | head0/base |
    |----------|------:|-----------:|------------:|-----------:|
    | swizzle  |    20 | 6320.9 ms  | 6304.0 ms   | 0.997 |
    | api      |    20 |   46.3 ms  |   46.5 ms   | 1.003 |
    | fixtures |    98 |  147.8 ms  |  145.6 ms   | 0.985 |
    | field    |    24 |    0.1 ms  |    0.1 ms   | 1.005 |

    Noise is within 1.5%. This is the main gate for item 3.

    simbench `dvs-standalone` (N=200, seed 1; packaged Verilator 5.055 with
    sampler control), replay µs/call, in the order base, head0, base again:

    | bench            | base  | head0 | base (2nd) |
    |------------------|------:|------:|-----------:|
    | arith.wide_add_64 |  14.1 |  13.9 |  13.8 |
    | arith.mul_div_64  | 298.2 | 352.5 | 320.9 |
    | hard.unique_64    | 215.3 | 215.0 | 214.2 |

    mul_div_64 swings by about 18% between runs, so it needs repeated runs
    before any conclusion. The other two vary by about 2%.

    `bench_inproc` (200k rediversify on the bit-blast engine):
    `wide/w128_range_sat.smt2` gives 0.01443/0.01439 ms (base) and
    0.01435/0.01431 ms (head0) per randomize. This is the bit-blast fallback
    that wide CDCL would replace for this fixture. `tier1/alignedaddr.smt2`
    does not go to the bit-blast engine, so bench_inproc cannot measure it.
- [x] 2. `dvs_bv` library + randomized differential tests (Python ints).
  - [x] `src/c/dvs_bv.{h,c}`: mpn-style kernels over `uint64_t *` words
    (add/sub/neg/mul, udivrem/sdiv/srem/smod with SMT-LIB total semantics,
    shl/lshr/ashr, and/or/xor/not, ucmp/scmp/eq, extract/concat/zext/sext,
    u64 and hex conversion) and the `DvsBv` header. Widths <= 64 use native
    ops; <= 128 use `unsigned __int128` unless `DVS_NO_INT128`. Division
    above 128 bits: one-word divisor by short division (needs `__int128`),
    else bit-serial restoring division (O(width^2/64); Knuth D is a later
    speed-up if wide division matters). Ops alias-safe except `concat`'s
    `hi`. Smoke test `test_dvs_bv` and `test_dvs_bv_noint128` (also clean
    under ASan/UBSan).
  - [x] Randomized differential tests vs Python ints, both builds:
    `tests/unit/test_dvs_bv_diff.py` drives `dvs_bv_driver` /
    `dvs_bv_driver_noint128` (tests/c/dvs_bv_driver.c) with 110k seeded
    cases (every op, widths 1..1024, edge values, shifts past width,
    division by 0, signed overflow). Pass on both builds, also under
    ASan/UBSan and other seeds (`DVS_BV_DIFF_SEED`). Drivers found via
    `$DVS_BV_DRIVER_DIR`, else `build/`, `build-dev/`; skip if not built.
  - [x] SMT2 evaluator switched to `dvs_bv`: `smt2/smt2_eval.c` limb
    helpers (`_add`/`_sub`/`_mul`/`_udivrem`/`_shift`/`_extend`, compares,
    bitwise, extract, bvsdiv/srem/smod) are thin wrappers over `dvs_bv`.
    All 53 ctest tests pass; `dv-solve-smt2` (model check on, so every
    assertion is evaluated) prints identical output to the baseline on 650
    SMT2 files (tests/formal/smt2/{wide,tier2,verilator,fw_hdl}, conformance,
    uniformity corpus).
  - [x] Micro-benchmark `bench_dvs_bv` / `bench_dvs_bv_noint128`
    (tests/c/bench_dvs_bv.c), ns/op, old evaluator loops vs `dvs_bv`
    (int128 build; noint128 in brackets):

    | op | 65 | 128 | 256 | 1024 |
    |---|---|---|---|---|
    | add | 1.2 -> 1.0 (1.4) | 1.0 -> 0.9 (1.2) | 1.8 -> 2.2 (1.9) | 6.0 -> 6.2 (6.1) |
    | mul | 5.5 -> 1.9 (6.3) | 6.7 -> 1.9 (7.7) | 15.6 -> 11.4 (15.3) | 178 -> 93 (166) |
    | udiv, wide divisor | 153 -> 3.0 (144) | 365 -> 3.0 (292) | 834 -> 840 (831) | 7685 -> 7899 (9056) |
    | udiv, 1-word divisor | 169 -> 3.0 (146) | 359 -> 3.9 (324) | 1242 -> 11.8 (1196) | 18825 -> 49 (17442) |
    | shl by 13 | 54 -> 1.3 (2.0) | 80 -> 1.2 (1.8) | 154 -> 3.5 (2.6) | 564 -> 12 (8.9) |

    65..128 bits run as one `unsigned __int128` op (the fast path a 2-word
    variable gets); above that, add/sub are on par, multi-word-divisor
    division is still bit-serial (Knuth D would fix it), and the
    `DVS_NO_INT128` build lacks the short-division path.
- [x] 3. Tag prototype + narrow bit-identity check + A/B. Decision point.
  - [x] Tag prototype (commits b7f0d48, 00f2b92, dca1a8f): tier-2 wide
    bound storage/trail (`dvs_wide.{h,c}`), `LIT_WIDE` literals with their
    own watch lists, wide arms in clause propagation and conflict analysis;
    other readers reject wide values. Compile still refuses width > 64.
  - [x] Narrow bit-identity, base (32138b2) vs dca1a8f, both Release:
    - `dv-solve-smt2` output (model check on) identical on all 839 `.smt2`
      files under tests/ and bench/ (auto engine), and on the 466 outside
      fw_hdl/gen with `--engine=cdcl` (3 s per-file cap; fw_hdl/gen is mostly
      bit-blast-sized and too slow under forced CDCL).
    - Seeded solves through the C API (`SolveCtx.solve(seed=...)`, with and
      without `fair_pick`) and verilator-mode swizzle sessions: 200 seeds on
      each of the 20 perf rand benches (ENUMERABLE + WIDE); a hash of every
      returned value is identical (60/60 lines). Script kept outside the
      repo (`seed_values.py`, run with `DVS_SOLVER_PATH=<build>/lib`).
  - [x] A/B, base vs tag prototype (Release, 2-core shared host, load 2-3;
    noise on identical code: sat-core geomean +-2.6%, ab_compare 1.5%,
    simbench mul_div_64 18%). B/A, below 1 = prototype faster:

    | measure | B/A |
    |---|---|
    | ab_compare swizzle / api / fixtures / field | 0.993 / 0.992 / 0.991 / 0.990 |
    | sat-core, base and new run back to back, geomean (237 fixtures) | 0.987 (groups 0.87..1.03, medians 0.97..1.03) |
    | sat-core vs the phase-1 base record | 1.019 (calib z3-ops was 16% slower this run) |
    | rand-core vs phase-1 base record, dv-api / capi / swizzle / nohash / seed | 1.002 / 1.003 / 1.001 / 1.000 / 1.032 |
    | simbench us/call, two runs each: mul_div_64 | 322, 356 -> 310, 354 |
    | simbench wide_add_64 / unique_64 | 14.0, 13.9 -> 14.3, 13.8 / 216, 217 -> 216, 220 |

    Every difference is inside the noise of identical code. The wide tags
    (one `lflags` test on the literal paths, tier checks on the trail) cost
    narrow problems nothing measurable.
  - **Recommendation: go ahead** with section 4 (Option A + Option 2: one
    CDCL flow, wide bounds as a second tier). Next milestone: let compile
    accept 65..128-bit vars for compare/add/sub/eq first (int128 tier),
    with wide propagators and explanations, then re-run this A/B, since
    generalized propagators touch hotter code than the tags did.
- Milestone 2 (65..128-bit vars in the search), in progress:
  - 4.2 compile gate: with `dvs_wide_accept` (dvs_wide.h; off by default,
    tests turn it on) `dvs_solver_compile` makes a 65..128-bit variable
    tier-2 at full range, and `_wide_gate` (dvs_compile.c, a `KnownWalk`
    mode) refuses the problem if any constraint, soft, alldiff, source or
    dist names it. Wider than 128 bits and incremental adds still refuse.
    Tier-2 vars are excluded from eq/CSE aliasing (64-bit domain merge).
    Test: tests/c/test_wide_gate.c. Users see no change yet.
  - 4.3a search: dvs_search.c `_decide_wide` (lo when seed=0, else a
    uniform draw in [lo,hi]) and `_undecide_wide` (chronological fallback);
    selection uses `var_fixed`/`_var_dom`; shave, canon and box/enum are off
    while a tier-2 var exists; the weighted fair pick (`_pick_value_weighted`,
    `_wpick_box`) leaves tier-2 vars out. Reset and the compile snapshot copy
    WideBoundsN (`dvs_wide_clone/copy`). test_wide_gate solves unconstrained
    65/100/128-bit vars (signed and unsigned, plain/fair/seq/canonical) over
    201 seeds next to narrow constraints. A trap in `var_lo64` found the two
    stray reads above; `dvs_var_lo64` (by id) was not trapped.
    Known gaps: `ctx->wlit` gains one entry per wide decision and is never
    trimmed; a `dvs_wide_lit` allocation failure in a decision returns
    TIMEOUT.
  - 4.3b read-back, switch on: `dvs_wide_accept` is now 1 by default.
    `dvs_solver_get_value_wide(ctx, id, limbs, n)` (dv_solve.h; ctypes in
    lib.py) returns the raw bit pattern in little-endian 64-bit words;
    `dvs_solver_get_value` gives the low 64 bits of a wide var. Only a var
    declared with the full-range sentinel (hi == INT64_MAX, lo 0 or
    INT64_MIN) takes the wide path; any other declared lo/hi on a >64-bit
    var still refuses (UNSUPPORTED_WIDTH), since int64 bounds cannot be
    honoured on the wide path yet. dv-solve-smt2 output identical to base
    on 222 files (31 with 65..128-bit decls). Python test:
    test_variable.py `test_wide_100bit_value_read_back`.
  - 4.4a compare with a constant: a top-level constraint `x OP K` with x a
    tier-2 var and OP one of == < <= > >= (either side; K plain or wide,
    through width/sign-preserving SV casts; signed iff both signed) narrows
    x's WideBoundsN at compile (`_wide_cmp_match`, `_compile_wide_var_const`
    in dvs_compile.c); `_wide_gate` lets those roots through. != and compares
    nested under AND/OR/NOT/inside still refuse. A trap (abort on tier-2 in
    `var_lo64/hi64`) over test_wide_gate and the Python test found no stray
    64-bit read. Python test: `test_wide_100bit_compare_with_constant`.
  - 4.4b/c not equal to a constant: `x != K` on a tier-2 var compiles to a
    propagator (`_fire_wide_ne_const`, dvs_prop_templates.c) that trims K off
    whichever end of x's range it sits on (shared `dvs_wide_tighten` in
    dvs_wide.c). No explanation yet: conflict analysis
    (`lcg_analyze_conflict`) reads every bound as 64-bit, so a solve with any
    tier-2 var turns clause learning off (dvs_search.c, after the `has_wide`
    scan) and backtracks chronologically. Wide-aware learning is outline
    item 5.4. Trap check rerun with != and `use_lcg=1` (test_wide_gate) and the
    Python tests: clean. Python test: `test_wide_100bit_not_equal_constant`.
  - 4.5 two wide variables compared: a top-level `x OP y` (== != < <= > >=)
    with x and y tier-2 vars of one width and signedness (`_wide_vv_match`,
    dvs_compile.c; > and >= swap sides) compiles to `_fire_wide_le` (strict
    for <), `_fire_wide_eq` or `_fire_wide_ne` (dvs_prop_templates.c), bounds
    reasoning on the 2-word patterns; `x OP x` is decided at compile. Mixed
    widths or signedness, and wide vs narrow vars, still refuse. No
    explanations (learning is off with tier-2 vars). test_wide_gate
    `_vv_tests` (counts of distinct pairs, signed across zero, top of range,
    unsat); trap check clean; smt2 output identical to base on 231 files.
  - 4.6 add and subtract: a top-level `r == a + b` or `r == a - b` (either
    side of ==), r a tier-2 var, a and b tier-2 vars of r's width and
    signedness or constants no wider than r (`_wide_arith_match`,
    dvs_compile.c), compiles to `_fire_wide_arith` (`prop_add_wide_arith`,
    dvs_prop_templates.c). Arithmetic is modulo 2^width. Propagation works on
    arcs of the w-bit circle: it derives r from a and b and a/b from r and
    the other operand, and gives no information when an arc covers every
    value or crosses the end of the variable's order (unsigned 2^w-1 -> 0,
    signed max -> min). No explanations (learning is off with tier-2 vars).
    test_wide_gate `_ar_tests` (forward, backward, wrap at 128 bits, unsigned
    sub below zero, signed across zero, constants, unsat, all free); trap
    check clean; smt2 output identical to base on 231 files. Known limit
    (guess, untested): bound creep such as `a == b + 1 && b == a + 1` may
    narrow one step per firing before failing.
  - 5.1 random wide problems: tests/formal/fuzz_wide_cdcl.py runs CDCL
    (forced, `DV_NO_BITBLAST=1 --engine=cdcl`) and the bit-blaster on random
    65..128-bit problems of the shapes above and checks CDCL's model in
    Python. The smt2 front end reads constants in the forms it builds (sized
    >64, extend, concat: `_wide_const_val`, dvs_compile.c) and reads wide
    CDCL values in full (`_fe_get_var_value_wide` -> dvs_solver_get_value_wide)
    for get-value and its model check. 300 problems: no wrong answer and no
    bad model; 209 answered, 91 unknown (83 of them unsat by the bit-blaster),
    nearly all "propagation ran past the deadline": the bound creep above,
    e.g. `v0 - 12 == v1 && v0 - (-3) == v1` narrows by 15 per round across
    2^128. Unknown is sound, and normal routing sends these to the bit-blaster;
    learning on wide bounds (5.4) is the fix. `--strict` counts unknowns as
    failures.
  - 5.2 narrow problems unchanged (milestone-2 head vs base 32138b2, Release):
    dv-solve-smt2 output identical on all 843 .smt2 in the tree; seeded values
    (20 rand benches x 200 seeds, API fair/plain + swizzle hashes) identical;
    ab_compare B/A swizzle 1.002, api 1.013, fixtures 0.999, field 0.995;
    sat-core geomean 0.970 (identical code measured 0.974 earlier), rand-core
    1.001. No regression. The Python binding now loads a library without
    `dvs_solver_get_value_wide` (pre-wide builds), so A/B tools can drive the base.
  - 5.4 learning with wide vars: clause learning now stays on when a tier-2
    var exists (the `has_wide` LCG-off line in dvs_search.c is gone; the
    "no explanation / learning is off" remarks above are history).
    `lcg_analyze_conflict` (dvs_lcg.c) keeps LIT_WIDE/LIT_STRICT through
    ADD_EXPL_LIT, finds empty wide domains and seeds them with strict wide
    literals, seeds propagator conflicts with wide bound literals, and
    compacts ctx->wlit after each analysis (only the learnt clause's wide
    literals stay). Every wide propagator explains with
    `explain_wide_bounds` (both bounds of each watched var, after rewind).
    Fuzz 300: fails=0, unknown=91 -- the same seeds as before. Learning fires
    (~500 learnt clauses/s on them) but cannot help: the unknowns are
    wrap-around add/sub (`v2 - K == v2`, `v1 == v2 + 10 && v0 == v2 && v0 >= v1`)
    that arc bounds cannot refute, so the search enumerates. smt2 output
    identical to base on 843 files; ctest 55/55; Python wide tests pass.

### Milestone 2 results and next steps (item 5.3)

What works (65..128-bit, int128 tier): a wide variable is accepted by compile
when every constraint on it is supported (`_wide_gate`), otherwise it keeps
today's UNSUPPORTED_WIDTH refusal and falls back to the bit-blaster. Supported:
compare with a constant or with another wide var of the same width and sign
(== != < <= > >=), add and subtract modulo 2^width (`r == a +/- b`, vars or
constants), decisions on wide vars, `dvs_solver_get_value_wide` (C, Python and
smt2 get-value), and clause learning with wide bounds. Fuzz 300 vs the
bit-blaster: no wrong answer, no bad model. Narrow problems are unchanged
(output, seeded values and speed; numbers in the 5.2 bullet).

Limit: 91 of 300 fuzz problems end "unknown" on forced CDCL (83 of them unsat).
All are wrap-around add/sub that interval bounds cannot refute (`v2 - K == v2`,
`v1 == v2 + 10 && v0 == v2 && v0 >= v1`): propagation creeps by K per round
across 2^128, and learning does not help (5.4). Users do not see this today:
normal routing sends problems with wide smt2 constants to the bit-blaster, and
unknown is never a wrong answer.

Recommendation: fix the add/sub weakness before adding operators.
1. Compile-time rewrite of linear add/sub chains: fold `r == r +/- K` (K != 0
   -> unsat, K == 0 -> drop), and more generally substitute var == var +/- K
   offsets so cycles of offsets are summed and checked mod 2^width (an offset
   graph, cheap and exact for the fuzz shapes).
2. A safety net in the engine: when a solve with wide add/sub stalls (a
   propagation-step or conflict budget), retry on the bit-blaster instead of
   returning unknown. This also covers shapes (1) misses.
3. Then new operators by user demand, suggested order: bitwise and/or/xor and shifts
   by constant (bound propagation is simple), extract/concat (bridge wide to
   narrow vars), then mul (hardest to propagate; bit-blast first). Each needs a
   gate case, a propagator with `explain_wide_bounds`, fuzz shapes, and the
   smt2 A/B identity check.
Widths above 128 (multi-word DvsBv in the search) stay out until a user needs
them; the dvs_bv library already supports them.

### Milestone 3 plan: corpus, cheap wide problems, add/sub fixes

Status legend: [ ] open, [x] done (with commit). Updated as each item finishes.

A. Wide-variable test and benchmark corpus
- [x] A1 Survey real SystemVerilog constraints with >64-bit rand vars (crypto
  keys/IVs/nonces, AXI/CHI/PCIe/Ethernet data and address, IPv6, ECC/CRC,
  UVM RAL wide registers, OpenTitan and other open UVM testbenches, forum
  examples, CRV papers). Sources (URL, license) and the constraint shapes,
  restated in our own words, go in `docs/design/wide_vars_corpus.md`.
  Checked online: real open testbenches mostly leave wide values free or
  fixed, or split them into 32-bit words; wide arithmetic shapes come from
  forums, tool tests and fuzzing.
- [x] A2 Classify the shapes by operator (compare, add/sub, bitwise, shifts,
  extract/concat, mul, inside/dist, unique, arrays of wide) -> operator priority.
- [x] A3 Corpus as tests: smt2 files and Python/API cases with expected
  sat/unsat, models checked against the bit-blaster or Python; the 91
  wrap-around fuzz unknowns as regression cases.
  Done as smt2 only (`tests/formal/smt2/wide_corpus/`, run by
  `tests/formal/test_wide_corpus.py`): 24 shape files (S1-S3, S5-S10, S13,
  S14, S17; sat/unsat pairs) and the 91 fuzz unknowns; answers checked against
  z3 and the bit-blaster, models re-solved with z3. Python/API cases left out:
  the API reaches the same engines. Finding: CDCL (no fallback) answers only
  S5 (range); it refuses >128-bit vars, n-ary `distinct`, `extract`,
  `concat`, `bvand`, a wide `=` under `=>`, and the 129-bit no-wrap add; these
  are listed in `cdcl_unknown.txt` (xfail) so B/C work shows up as removals.
- [x] A4 Perf suite running every corpus case on CDCL and on the bit-blaster
  (A/B-able), with a baseline record.
  Done as `tests/perf/wide_corpus_bench.py` (`run`: per file, arms bitblast /
  default route / cdcl without fallback, median of 3 process wall times,
  answer checked against the file name; `compare A.json B.json`: geomean
  B/A per arm on files both decide). Not added to `collect.py`: its run
  records need suite manifests and reference-solver arms this does not use.
  Baseline (build-dev at a08ad8c): bit-blaster and default route decide all
  115 files, geomean ~2-4 ms per process (startup dominated; slowest S10
  popcount unsat 0.16 s bit-blast / 0.12 s default). The default route
  already reaches the bit-blaster on every fuzz file (~2 ms). CDCL alone
  decides only S5 (~2 ms) and gives up on the fuzz files after ~1 s or ~10 s
  (sample of 16). So today's cost of wide problems is not time but the
  CDCL refusals; B/C are measured by files moving to "decided" on the cdcl
  arm and by default-route time not rising.

B. What makes wide problems cheap (driven by the corpus)
- [ ] B1 Effective-range narrowing: a wide var bounded to a range that fits in
  64 bits (or fixed high bits + narrow low part, `x inside [BASE:BASE+N]`)
  becomes a narrow var plus offset at compile time.
  Dropped after measuring (no code): no corpus file is refused only for lack
  of narrowing. The wide gate (`_wide_gate`, dvs_compile.c) already accepts a
  wide var whose constraints are all compares with constants or same-width
  vars and `r == a +/- b`, which is S5 (decided by CDCL in ~2 ms). Every
  other refused shape names an operator the gate rejects or a >128-bit var:
  S1-S3, S6 (256-bit; S3 `=>`, S2 `distinct`), S7/S9/S10 (`extract`,
  `concat`), S8/S13 (`bvand`), S17 (n-ary `distinct`), S14 (a wide `bvadd`
  inside a compare). Narrowing would unlock only S14 no-wrap, and only after
  deriving `base <= 2^127` from the add constraint (`base + len <= 2^127`,
  `len >= 0`); that is the offset-graph rewrite of C1, so S14 moves there.
  S14 wrap (`base >= 2^128-11`) narrows to 11 values but `base + len` then
  wraps, a case split narrowing alone does not express. Narrowing a var the
  gate already accepts would only save time on files CDCL decides in ~2 ms.
- [x] B2 Slices: a wide var touched only through slices/fields is split into
  narrow vars per used slice; untouched bits randomized freely.
  Done (commits 0e2dde0, c4db6e3, 9a870e9). Design, in dvs_compile.c:
  - A wide var (any width, including >128 bits) whose every use is an
    `extract` that stays inside one 64-bit limb is split into one 64-bit
    limb var per limb; each extract becomes a select on its limb. Limbs no
    constraint touches are free and randomized like any narrow var. A wide
    var with no constraints at all (S1 256-bit free key) is split too.
  - Roots `v == concat(...)` and `v == u` are also accepted when every leaf
    is an unsigned <=64-bit var or another split/splittable wide var. The
    smt2 frontend writes an n-ary concat as a chain of wide aux vars
    (`aux128 == concat(aux96, f0)`, ...), so the split scan
    (`_wide_split_scan`) iterates to a fixpoint to split the whole chain.
    The root is lowered per limb (`_split_cat_match`/`_cat_leaves`); leaves
    may straddle limbs and are cut into <=32-bit slices, because a full
    64-bit bit-slice caps its value at INT64_MAX (values with bit 63 set
    were lost, giving a wrong unsat; follow-up).
  - Split vars are excluded from equality aliasing and CSE merging (merging
    a split var aliased only limb 0 and dropped the upper limbs).
  - Model validation (`_split_of`, dvs_validate.c) types a split var at its
    declared width and reads it limb by limb.
  Results (shapes bench, `wide_corpus_bench.py`, 24 s* files): the CDCL arm
  decides 8/24 (A4: 2): S5 x2 as before, plus s01_free_key_sat,
  s07_prefix_sat, s09_fields_sat/unsat, s10_popcount_sat/unsat (removed from
  cdcl_unknown.txt). Bit-blast and default arms decide 24/24, time vs A4
  within noise (geomean B/A 1.03, ~0.2 s total). smt2 output identical to
  base on all 843 tree files; ctest 55/55.
  Not done (left for B3): s07_prefix_unsat (a full-width `bvult addr C` on
  the same var blocks the split), s08/s13 (`bvand` with a constant mask).
- [x] B3 Other corpus patterns (constant high bits, alignment masks, equality to
  another var); findings, proposal and measured gains on the corpus here.
  Done (commits b7d61d9, 868e283, 92892c9, 13dde4b, 7e2f7b4). Finding: the
  smt2 frontend writes a wide literal as an aux var `aux == concat(<=64-bit
  consts)` (or `zext[64->W] K`) and then `v OP aux`; an n-ary `distinct` as
  an AND of `!=`; `x & K == K2` as `t == (x & m)`, `m == K`, `t == K2`;
  `bvnot s` as `t == ~s`. What was added to the split (all in
  dvs_compile.c; the scan skips each shape in `_kw_top`, and
  `_compile_constraint` lowers it per limb):
  - Constant concat leaves (`_cat_leaves`, incl. zext of a <=64-bit const):
    the split var's pieces become one-value aux vars (<=32-bit slices).
  - Full-width compares `v OP K` / `v OP y` (y a split var of v's width;
    == != < <= > >=, unsigned; `_split_cmp_match`): a guard over the limbs
    (eq: AND of limb eqs, neq: OR, order: lexicographic from the top limb)
    forced true, plus direct limb bounds from the top limb down while the
    limbs above are fixed to K's. A wide const must have the var's width.
  - The scan walks each constraint's AND spine (`_kw_top`).
  - `t == a & m` and `t == ~a`, all split of one width
    (`_split_and_match`): one 64-bit `band`/`bnot` propagator per limb. A
    mask need not be constant; with constant m the limb bounds do the rest.
  Regression found and fixed: the first compare change (b7d61d9) failed
  ctest test_wide_gate: windows `B <= v <= T` on 100/128-bit vars timed
  out, because the lexicographic guard alone gave the 64-bit limbs no
  bounds (search over free limbs), and a 120-bit const vs a 100-bit var
  was accepted. 868e283 adds the direct limb bounds and the width check.
  Results (shapes bench, 24 s* files, CDCL arm decided): A4 2, B2 8, B3
  part 1 11 (s06 x2, s07_prefix_unsat), part 2 15 (s02 x2, s17 x2), part 3
  19 (s08_align x2, s13_strobe x2). Bit-blast and default arms 24/24
  throughout. Times: each shapes file runs in ~2 ms and is dominated by
  process start-up, so geomean ratios between runs (0.8-1.2, including on
  the untouched bit-blast arm) are host noise; no speed claim is made.
  After each commit: ctest 55/55; smt2 output identical to base on all 843
  tree files; corpus test 0 fail (now 19 pass / 96 xfail).
  Still unknown on CDCL: s03_knob_fixed x2 (a wide `key == K` under `=>`:
  the split compare is only lowered as a top-level root, not as a
  reifiable sub-expression; the next step would compile `_split_cmp_guard`
  for a non-root compare), s14 x3 (wrap-around add/sub, item C1).

C. Add/sub fixes and routing
- [x] C1 Compile-time rewrite of linear add/sub chains (offset graph) so the
  wrap-around unknowns are decided.
  Done as a refutation pass, not a rewrite: `_wide_offset_unsat` in
  `dvs_compile.c`, run right after `_wide_gate` in `_solver_compile_body`
  (tier-2 and B2 split vars). It only ever proves unsat; it adds no
  constraints, so the solver sees the same problem when it proves nothing.
  - Offset classes: top-level conjuncts `r == a +- K`, `r == K + a`,
    `r == a`, `v == K`, `r == a - a` union vars as rep + offset (mod 2^w);
    constants form one class. Two offsets for one pair -> unsat. An operand
    in r's own class (`r == (r+d) + b` -> `b == -d`; `r == (r+d) - b` ->
    `b == d`; `r == a + (r+d)` -> `a == -d`) fixes the other operand; the
    front end makes `r` an aux var, so this is by class, not by var id.
    `r == K - (r+d)` with `K - d` odd -> unsat (2r is even).
  - Compare arcs per class: `x OP K` and `x OP y` in one class become arcs
    of the rep's circle (<= 16 pieces); an empty intersection -> unsat.
  - Order cycles across classes (`_wo_order_unsat`): `x < y`, `x <= y`
    (per sign) and `x != y` over (class, offset) nodes, <= 64 nodes; a
    strict or `!=` edge inside a cycle -> unsat (`x < y`, `y <= x`).
  Result: of the 83 fuzz unsat files the CDCL engine left unknown, 81 are
  now refuted at compile time (59 in part 1, 22 in part 2); corpus test 100
  pass / 15 xfail / 0 fail (was 19 / 96 before B3). No sat file is refuted;
  smt2 output identical to base on all 843 tree files; ctest 55/55. Fuzz
  times (`wide_corpus_bench.py`, bitblast/default arms) are ~2.5 ms per
  file, start-up bound; geomean 1.09 vs a fresh base run, within the
  0.8-1.2 host noise seen in B3.
  Left: fuzz_w127, fuzz_w283 need a negated relation (`v1 == K1 + v0`,
  `v0 == K2 - v1` -> `2*v0 == K2 - K1`; a class with sign +-1 would read
  them). The 8 fuzz sat files and s14 x3 (a 128-bit base plus a
  zero-extended 16-bit len against a bound: interval reasoning over two
  vars of different widths, not offsets) need a model, not a refutation,
  so they go to C2 (bit-blaster retry).
- [x] C2 Engine fallback to the bit-blaster when a wide add/sub solve stalls
  (step/conflict budget) instead of returning unknown.
  Survey: the retry already existed. `_check_sat_cdcl` (smt2_frontend.c)
  escalates a CDCL `DVS_SOLVE_TIMEOUT` and a refused compile to
  `_check_sat_bitblast` unless DV_NO_BITBLAST is set (the audit mode the
  corpus test's cdcl arm uses, which is why it shows `unknown`). And no user
  path reached CDCL with a wide problem: any >64-bit var, wide constant or
  >=64-bit arithmetic sets `needs_bitblast` (nb=wide-var / wide-arith /
  wide-const), which `_engine_is_bitblast` obeys even under `--engine=cdcl`.
  So users never saw `unknown`; they never ran wide CDCL either.
  Change: `needs_bitblast` now records whether a non-width reason set it
  (`nb_hard`: sext64, flush-failed). With DV_WIDE_CDCL=1, a problem flagged
  only for width goes to CDCL first on the one-shot QF_BV work budget
  (`SMT2_QFBV_CDCL_WORK`, ~20 ms; not under `--engine`/DV_ENGINE, which keep
  the 10 s budget), then the existing escalation. Default off: routing is C3.
  Result: all 15 files in cdcl_unknown.txt answer in 10-50 ms
  (route: cdcl, then bitblast); the corpus test gained a cdcl-first run
  that must answer all 115 files (it does). DV_NO_BITBLAST=1 still gives the
  raw CDCL answer, so cdcl_unknown.txt keeps its 15 lines. ctest 55/55;
  smt2 output identical to base on 843 files (knob off).
- [x] C3 Benchmark CDCL vs bit-blaster on the corpus; recommend whether normal
  routing should send wide problems to CDCL.
  Method: `tests/perf/wide_corpus_bench.py` gained a `cdcl-first` arm (no
  flags, DV_WIDE_CDCL=1; DV_QFBV_CDCL_WORK from the caller's env sets the
  budget). Shapes (24 files) and fuzz (91) each run 3x (each run = median of
  3), alone on the host, build-dev at dbff0ae. Per-file value = median of
  the 3 runs. `default` = bitblast today (within 3%), so it is left out below.
  Every one of the 115 files is width-only (route: cdcl nb=wide-var); none
  is `nb_hard`.

  | arm (CDCL budget)    | geomean ms | total ms | max ms | slower >1.25x | faster <0.8x | CDCL answered |
  |----------------------|-----------:|---------:|-------:|--------------:|-------------:|--------------:|
  | bitblast             | 2.5        | 479      | 123    | -             | -            | -             |
  | cdcl-first, 2 ms     | 1.8        | 258      | 44     | 4             | 40           | 104/115       |
  | cdcl-first, 5 ms     | 1.8        | 270      | 37     | 11            | 36           | -             |
  | cdcl-first, 20 ms    | 2.0        | 401      | 39     | 11            | 32           | 105/115       |
  | cdcl-first, 100 ms   | 3.0        | 3271     | 583    | 14            | 24           | -             |

  (slower/faster counted per file against bitblast; whole-ms process wall
  time, ~1.5 ms of it start-up, so ratios near 1 are noise.)
  Where CDCL wins: unsat and many-way shapes the bit-blaster pays for in
  clauses: s10_popcount_unsat 123 -> 4.4 ms, s17_unique_unsat 30 -> 2.8,
  s17_unique_sat 9.8 -> 2.1, fuzz unsat 7-14 -> 1.5 ms. Where it loses:
  the 10-11 files CDCL cannot finish (fuzz_w127/w283 wrap-around unsat, 8
  fuzz sat with wide add chains) pay the whole budget before bit-blasting
  (at 20 ms: 1.7-4.9 -> 10-30 ms); s10_popcount_sat 18 -> 39-44 ms even
  though CDCL answers it. A large budget is clearly wrong (100 ms: 3.3 s
  total, w287 300x slower); 2 ms catches as many CDCL wins as 20 ms (104 vs
  105 answered) and caps the loss on the rest at ~2 ms.
  Recommendation: send width-only wide problems to CDCL first by default in
  the SMT2 front end, with its own small budget (~2 ms, 105200 work units)
  instead of the shared 20 ms one-shot QF_BV budget, keeping the bit-blaster
  as the fallback. Cost: answers (models) for wide sat problems come from a
  different engine, so wide smt2 output changes vs base; narrow problems and
  the runtime randomization API are untouched (the knob is read only in
  `_engine_is_bitblast`, smt2_frontend.c). Caveat: corpus problems are tiny
  (all < 125 ms); larger real problems were not measured.
  Logs: $L/c3/ (shapes-*.json, fuzz-*.json, budget-*.json, routes.txt).
- [x] C3b CDCL-first is the default for width-only wide problems (owner: yes,
  2 ms; the fallback must be effort-based, not time-based). `_engine_is_bitblast`
  (smt2_frontend.c) sends a `needs_bitblast` problem without `nb_hard` to CDCL
  unless `DV_WIDE_CDCL=0`; its budget is `SMT2_WIDE_CDCL_WORK` = 105200 work
  units (dvs_ctx_work: propagator firings and conflicts, ~2 ms on the reference
  machine), so the switch to the bit-blaster depends only on the problem, not
  on load or wall time. `DV_QFBV_CDCL_WORK` still overrides. Bench arm
  `wide-off` = old default. Corpus (115 files, all decided on every arm):
  geomean bitblast 2.3 ms, new default 1.6 ms, wide-off 2.2 ms; totals
  0.47 / 0.24 / 0.45 s.
  Bug found and fixed on the way: the CDCL 64-bit select propagator
  (`_fire_bit_slice_64`, dvs_prop_templates.c) capped a 64-bit slice at
  INT64_MAX, so a select of exactly 64 bits could not take a value with bit
  63 set: `((_ extract 127 64) x) == #x8000000000000001` was a wrong unsat on
  CDCL (pre-existing in base; hidden because such problems always went to the
  bit-blaster). Now capped at the all-ones pattern. Regression files
  tests/formal/smt2/wide/w64_extract_top_sat, w128_halves_top_sat. After the
  fix, smt2 output vs base: 843 files, 0 diffs.
- [x] C4 Narrow problems unchanged vs base 32138b2 (repeat the 5.2 checks:
  smt2 output identity, seeded values, A/B speed); -DDVS_NO_INT128 path tested.
  At c558667 (build/ rebuilt): dv-solve-smt2 output identical to base on all
  843 .smt2 files; seed_values 200 seeds identical to seed-base.txt;
  ab_compare B/A over three runs swizzle 1.010 / 1.002, api 0.960 / 0.958,
  field 0.98, fixtures 1.025 / 1.018 / 1.013 (reps 9; per-file median
  1.008). The fixtures are ~4 ms one-shot process runs; the per-file
  outliers (up to 1.16) flip sign when rerun 100x, but the total stayed
  above 1.0 three times, so up to ~1-2% one-shot overhead is possible and
  was not tracked down (milestone 2 ended at 0.999). No-int128:
  test_dvs_bv with -DDVS_NO_INT128 under ASan/UBSan, test_wide_trail
  portable build, test_dvs_bv_diff (incl. the noint128 driver) all pass.

### Milestone 4 plan: scale, narrow overhead, remaining CDCL unknowns

Order: D1 and D2 first (they gate merging), then D3. Clean up dead code,
stale TODOs and obsolete knobs from milestones 1-3 as they are touched.

- [x] D1 Scaled wide benchmarks. The corpus is tiny (all < 125 ms, start-up
  dominated), so the CDCL-first default and its ~2 ms budget
  (SMT2_WIDE_CDCL_WORK) are untested at scale. A seeded generator in the repo
  makes scaled cases: arrays of wide fields (unique, sorted, per-element
  ranges), many wide vars, long wide add/sub chains, slices/concat at scale,
  wide+narrow mixes, sat and unsat. Run through wide_corpus_bench (bitblast /
  cdcl-first / wide-off arms), measure in-process solve time where start-up
  hides the signal, and revisit the budget and routing with the data.
  - Part 1 (54a946a): `tests/perf/gen_wide_scaled.py --seed S --out DIR
    [--check z3]` writes 105 files: uniq, sorted, chain, slices, mix, many;
    sizes 4..256, widths 96/128/256, sat+unsat (uniq unsat only N <= 8:
    z3 times out on pigeonhole 16). Seeds 1 and 2: z3 agrees on all 105.
    `wide_corpus_bench.py run --dir DIR` runs a generated set.
  - Bug found and fixed: a > 128-bit split var reached the C1 offset check
    (`_wo_var`), whose offsets are 128-bit; at > 192 bits this overran the
    stack and answered unsat on sat problems (`(bvand m 7) = 0` at 256
    bits). Regression file wide_corpus/s18_mask_256_sat.smt2. ASan CDCL
    run over both seeds and the corpus: no other error or wrong answer.
  - Seed 1, 3 reps, cdcl-first / wide-off geomean per group (files with
    all arms decided): sorted 0.16, uniq 0.26, chain 0.30, mix 0.71,
    many 0.89, slices 1.04; by width w96 0.40, w128 0.34, w256 0.70.
    Totals 46.5 s vs 48.3 s (mix n=64, ~25 s, equal on all arms; mix
    n064 w256 unsat times out at 15 s on all arms).
  - Loss: 256-bit vars, 32 or more of them. many n=64/256 w256 1.9-3.1x
    (0.15 -> 0.48 s), sorted n=32/128 w256 1.17/1.33x. Not the 2 ms search
    budget: CDCL compiles 256 x 256-bit vars into ~30k split vars and gives
    up after 13 conflicts. 256-bit wins stop at 16 vars (4096 bits of
    > 128-bit vars); 128-bit problems still win at 128 vars (0.02x).
    Next: route problems with more than ~4096 bits of > 128-bit vars to
    the bit-blaster, and sweep the budget (DV_QFBV_CDCL_WORK) on the set.
  - Part 3 (D1.2): a width-only problem whose *declared* vars wider than
    128 bits total more than 4096 bits (`SMT2_WIDE_SPLIT_BITS`, override
    `DV_WIDE_SPLIT_BITS`; counted in the declare-const path only, since
    aux vars made while lowering e.g. `bvult` of wide vars overcounted and
    pushed sorted_n008_w256 over) skips CDCL-first. `DV_WIDE_CDCL=1` still
    forces CDCL. Seed 1, 256-bit files: default/min(wide-off, cdcl-first)
    geomean 1.02 (many_n064/n256 now 39-184 ms vs 80-511 on CDCL; the
    CDCL wins sorted_n008, uniq_n004/n008, many_n016 kept). Whole set:
    default/min 1.03 (the >1.2 files are 96/128-bit, few-ms, same route as
    cdcl-first, i.e. noise); default/wide-off 0.40. Data
    $L/d12-ws1.json, $L/d12-w256-summary.txt. Corpus 101 pass / 15 xfail.
  - Part 4 (D1.3): budget sweep, default arm, `DV_QFBV_CDCL_WORK` (52600
    = 1 ms), geomean time vs the current 105200 (~2 ms):

    | budget | ws1 (99 files, no mix_n064) | corpus (116) |
    |---|---|---|
    | 26300 (0.5 ms) | 1.140 | 1.003 |
    | 420800 (8 ms) | 0.997 | 1.131 |
    | 1683200 (32 ms) | 1.033 | 1.349 |

    All files decided at every budget. Per-file ratios spread +-25% (also
    on files routed to bitblast, so that is noise). Decision: keep 105200;
    smaller loses on the scaled set, larger loses on the corpus. Data
    $L/d13-{ws1,corp}-<budget>.json. D1 closed.
- [x] D2 Track down the ab_compare fixtures overhead seen in C4 (B/A
  1.013-1.025 vs base; milestone 2 ended at 0.999). Result: not extra work;
  code placement plus run-order bias. Measured at c558667 (no code change):
  - ab_compare fixtures, A/B order alternated, 6 runs: head/base 1.013,
    1.001, 1.017, 1.000, 0.999, 0.994 (geomean ~1.004). The high values all
    came with base as A, so ab_compare's fixed A-then-B order biases it.
    Head vs the milestone-2 end (a7735c9), 6 runs: geomean ~0.997, so
    milestone 3 added nothing.
  - Per-fixture min-of-20/30 wall time, builds interleaved call by call
    (3 runs): per-file geomean head/base 1.000, 1.000, 0.998; totals
    1.002-1.006, carried by a few bit-blast sampling files: alignedaddr
    +4%, product4_chain_sat +3%, array_symbolic_index_sat +1.6% (60 reps).
    The same files are as slow at a7735c9, so they predate milestone 3.
  - gprof (-pg builds, 300 runs of the two slow files): base and head make
    the same number of calls to every function, hot time is bb_eval /
    bb_self_width / bb_signed (dvs_bbsolver.c, unchanged since base), and
    the normalized disassembly of bb_eval is identical. Only its address
    moved, since the binary grew by ~140 KB of wide-var code. Nothing to fix
    in source; a layout shift like this can go either way with any change.
  The narrow-identity checks (smt2 output, seeds, ab_compare, sat-core) are
  rerun at the end of the milestone, after D1/D3 change code (item D4).
- [ ] D3 Clear the 15 xfails in tests/formal/smt2/wide_corpus/cdcl_unknown.txt:
  S3 wide == under `=>`, S14 no-wrap/wrap (base + len <= K), fuzz w127/w283
  wrap-around unsat, 8 fuzz sat files with long wide add chains. Remove lines
  as files become decided on CDCL; corpus bench default-route time must not
  rise.
  - Part 1 (S3, s03_knob_fixed_{sat,unsat}): cause was the wide gate
    accepting a split (>128-bit) variable's `v OP K` / `v OP y` only as a
    whole constraint; under `=>` (lowered to an OR) it was refused (rc -3).
    Now _kw_visit accepts the compare nested anywhere, and _bool_to_var
    compiles it to the existing limb guard (_split_cmp_bool ->
    _split_cmp_guard). The OR compiler skips _flatten_or when the context
    has split vars and _flatten_or_reify routes split compares to the guard:
    _classify_or_leaf would read the var id (= low limb) as a narrow
    compare, which gave a wrong model (caught by model check). Both files
    decided; corpus 103 pass / 13 xfail; 200 random nested split-compare
    files (or/and/not/=>/ite, 192-320 bits; $L/d3/gen_nested.py) vs z3: 0
    mismatches, 58 still unknown. Corpus default arm new/old 0.961 (same
    host conditions; an earlier run vs d13-corp-105200 read 1.31 from host
    noise, uniform on 1.3 ms files that never reach the new code).
  - Part 2 (S14 wrap, e00e11e): `w == zero_extend(n)` (n unsigned <= 63
    bits) compiles to the new prop_add_wide_zext. s14_wrap_sat decided.
    200 random `base +/- zext(len) OP K` files (128-bit base, 8-40-bit len,
    $L/d3/gen_zext.py) vs z3: 0 mismatches, 0 bad models, 2 unknown.
    s14_no_wrap_{sat,unsat} dropped: they need a 129-bit sum.
  - Part 3 (fuzz_w*): a tier-2 value decision tried lo, then excluded one
    value per conflict, so a 2^w domain whose solutions sit at the top
    (w274: v1 == v0 + 10 && v0 >= v1) or that is empty (w127/w283: a
    modular cycle) was enumerated. _decide_wide now makes a bound decision
    (`x <= mid`, seeded: random half) once x has VSIDS activity and spans
    more than DVS_BOUND_DECISION_MIN values, as _bound_decision does for
    narrow vars (seeded solves first spend DVS_BOUND_DECISION_TRIES failed
    value draws). 9 of 10 fuzz_w files decided in ~12 ms; fuzz 300 vs the
    bit-blaster: fails 0, unknown 1 (was 91). Left: w274, whose no-wrap
    half is refuted only by bounds creeping 10 per round across 2^71 (a
    guard skipping small moves was tried: then that half is never refuted;
    reverted). Needs a compile-time rewrite of `x >= x + K`. Corpus 113
    pass / 3 xfail (and ~6 s instead of ~4 min). Bench new/old (pre-D3
    binary): shapes default 0.84, fuzz default 0.98 (bitblast 1.01),
    ws1-nomix64 default 0.84.
- [x] D4 Narrow problems unchanged vs base 32138b2 after D1/D3 (5.2/C4
  checks: smt2 output identity on all .smt2 files, seeded values,
  ab_compare, sat-core); -DDVS_NO_INT128 paths tested. Result at d0ead83:
  - smt2 output A/B on all 843 .smt2 files in the tree: 0 diffs (wide
    files included).
  - Seeded values (seed_values.py, 200 seeds, build/ rebuilt at d0ead83):
    identical to base.
  - ab_compare B/A: swizzle 1.012, api 0.966, fixtures 0.995, field 0.975
    (fixed A-then-B order, see D2).
  - Interleaved per-file min-of-15 (tier1/verilator/gaps): total 1.0006,
    per-file geomean 0.998 (D2 read 1.000/1.000/0.998). tier2+tier3 (84
    files, min-of-3): total 1.012, geomean 1.005, median 1.011; same code
    path and identical output, so taken as the D2 code-placement shift.
  - sat-core via collect_subset vs the stored perf-base-sat records read
    2.84x uniformly across all groups (incl. files that never reach wide
    code); the one-shot interleaved runs above show ~1.0, so that is host
    speed now vs when the base records were taken, not the code.
  - -DDVS_NO_INT128: test_dvs_bv under ASan/UBSan (int128 and portable)
    and test_wide_trail portable path pass.

### Milestone 5 plan: CDCL at least as fast as the bit-blaster on wide problems at scale

Goal: CDCL beats or matches the bit-blaster on wide problems at scale, as it
does on narrow ones. Today it loses with many >128-bit vars (the reason D1.2
added the 4096-bit routing cutoff).

Findings that start the milestone (seed-1 gen_wide_scaled set, RelWithDebInfo
build + callgrind):
- many_n256_w256_sat: bit-blaster 0.07 s, pure CDCL 0.83 s; 256x128-bit 0.03
  vs 0.04; 64x256-bit 0.01 vs 0.02. 4x the vars = ~40x the time (quadratic).
  The problems are trivial (independent vars: mask + range), so the cost is
  overhead, not search.
- 49% in `_select_unassigned_scan` (dvs_search.c): once a conflict was
  analysed, `_mrv_usable` disables the heap and every decision linearly scans
  all vars for the best VSIDS activity. O(V) per decision; split
  limbs/slices/aux vars make V large.
- 33% in `_slice_var` (dvs_compile.c): the slice memo is a flat array scanned
  linearly (twice per call), and `_link_slices` rescans it and adds pairwise
  overlap vars: O(S^2) compile.
- ~62 conflicts and ~7% `_wake_var` from `ctx_tighten_lb64` on a problem with
  no real search. Likely cause (to confirm in E1): split (>128-bit) vars
  enforce x >= K / x <= K / masks per limb via limb guards, so there is no
  whole-word interval and bounds are rediscovered through conflicts.

- [x] E1 Confirm the conflict cause (trace the conflicts on
  many_n256_w256_sat), then give >128-bit vars whole-value bounds.
  Found: all conflicts (2 per var on many_n064_w256_sat) came from the
  limb-guard ite chains of `_split_cmp_guard`. The frontend builds a wide
  literal as a concat of 64-bit constants and the compile names it as a split
  aux var y (`y == concat(K...)`), so `m >= K` took the var-vs-var path, which
  bounds only m's top limb against y's; and the `y == concat` lowering only
  sliced the constant into one-value auxes, never fixing y's limbs. Fix (no
  native wide domain needed): the concat lowering also fixes each limb a
  constant leaf covers whole; `v OP y` with every limb of y fixed is bounded
  as `v OP K` (`_split_fixed_value`, `_split_bound_limbs`); and after the
  constraint walk `_split_bound_fixpoint` re-applies the limb bounds of
  top-level compares (conjuncts included) until none changes, so the two sides
  of a window B <= v <= T each see the limbs the other fixed. Pure CDCL:
  many_n256_w256_sat 2.5 s -> 0.33 s, unsat 1.7 s -> 0.33 s (bit-blaster
  0.25 / 0.17 s); mix_n{004,016,064}_w256_sat went from unknown at 10 s to
  sat in <=0.13 s. ws1 results agree with z3 (chain_*_w256 stay unknown on
  pure CDCL as before); smt2 output identical on all 843 tree files.
- [x] E2 Revive B1 range narrowing, judged on speed this time: a wide var with
  a fixed high part plus a narrow low range (x in [BASE:BASE+N]) compiles to a
  narrow var + constant high part.
  Found first: gprof of uniq_n032_w256_sat (pure CDCL, 0.54 s; bit-blaster
  1.06 s) showed conflict analysis (~64%, reported as `vsids_decay` because
  gprof drops `_analyze.constprop.0`) and the decision scan (~19%). w256 and
  w128 run the same search (4069 conflicts); w256 paid ~2.7x per conflict
  for the guard aux vars of `distinct` over every limb. A split var already
  is a 64-bit low limb plus upper limbs, and E1 fixes the upper limbs from
  the bounds; what was missing is that `distinct` was compiled before the
  bounds, so its guards covered fixed limbs. Now the compile walk defers
  top-level constraints comparing two declared split vars (`_split_defer`)
  until after `_split_bound_fixpoint`, and `_split_cmp_guard` builds no
  guard for an upper limb fixed to the same value on both sides
  (`_split_limb_same`). Outputs identical (843 tree files, all 105 ws1
  files vs 759ca46). Pure CDCL: uniq_n032_w256_sat 0.54 -> 0.23 s,
  uniq_n032_w128_sat 0.28 -> 0.17 s, many_n256_w256_sat 0.33 -> 0.04 s;
  ws1 total 3.27 -> 1.45 s.
- [x] E3 VSIDS decision heap: keep an activity-ordered heap after conflicts
  instead of the linear scan. Helps all large problems, narrow included; seeded
  values must stay identical where the order rules say so, else document and
  justify. Full narrow A/B.
  - [x] E3.1 Conflict-analysis cost first: gprof after E2 (uniq w256, -pg -g
    line profile) put ~45% in `_analyze`, mostly O(n_vars) work per conflict:
    the `_mk_index` prefix sum over all 2*n_vars slots, the cur-level emit loop
    walking the whole trail, and the minimize/LBD passes walking back from
    `trail_top` per literal. Now `_mk_index` resets and lays out only the slots
    with above-root entries (`mk_touch`; bucket = `mk_start..mk_cur`), the
    minimize/bt-level/LBD lookups use the bucket's newest entry
    (`_mk_newest`; `_root_has` walks only the level-0 part), and the emit loop
    stops below cur_level. Same results by construction (trail ordered by
    level). Outputs identical (843 tree files, 105 ws1 files vs 6097948),
    seeds identical, narrow d2_interleave total 0.9999. Pure CDCL:
    uniq_n032_w256_sat 243 -> 139 ms, uniq_n032_w96_sat 174 -> 115 ms,
    uniq_n008_w256_unsat 199 -> 175 ms; ws1 total 2.70 -> 2.38 s (with
    process start).
  - [x] E3.2 Decision scan. gprof of uniq_n032_w256_sat alone after E3.1:
    `_select_unassigned_scan` 26%, `_analyze` 20%, `_fire_reification_eq_64`
    11%, `_check_watch` only 8% (the 40% seen earlier came from
    uniq_n008_w256_unsat in the mixed profile; per crossed entry it is
    O(clause), with its cost in clause memory loads and sorted watch inserts;
    no exact cut found). The VSIDS scan walked every variable (mostly aux)
    per decision; it now walks a cached list of non-aux variables in index
    order (`vsids_cand`, rebuilt when wmemo_epoch, n_vars, restore_gen or
    the limit change), so the pick is the same. Outputs identical (843 tree,
    105 ws1 vs 4a90a35), seeds identical, ctest 55/55, corpus 113/3 xfail;
    narrow d2_interleave total 1.014 / geomean 1.0006, the three slowest
    rechecked at 15 reps B/A 0.997-1.008 (noise). Pure CDCL
    uniq_n032_w256_sat 131 -> 110 ms (min of 7, interleaved). Heap dropped:
    with the list, the scan no longer dominates.
  - Closed by E3.1 + E3.2: the heap itself was deliberately not built,
    since after them the decision scan is no longer the hot spot.
- [x] E4 Index the slice memo by source var; `_link_slices` cost proportional
  to that source's overlaps only. Done first: gprof of many_n256_w256_sat after
  E1 showed compile, not search: `_slice_var` 62% (linear memo scans, ~12k
  entries) and `_wake_var` 26% (the guard index was rebuilt on every wake
  because compile adds props between wakes). Now the memo has a var-keyed
  open-addressing index with src/r chains in entry order (`_slice_ix_sync`,
  used by `_slice_var` and `_link_slices`, from 16 entries up), and the guard
  index scans props added since its build until that costs as much as a
  rebuild (`_guard_ix_build`; a guard written on such a prop no longer marks
  it dirty). Same lookup and wake order, so outputs are identical (843 tree
  files, all 105 ws1 files vs 51743a7). Pure CDCL: many_n256_w256 sat/unsat
  0.34 -> 0.05 s (bit-blaster 0.25 / 0.17 s), many_n256_w128 0.12 -> 0.05 s,
  mix_n064_w256_sat 0.11 -> 0.04 s; ws1 total 4.3 -> 3.1 s (the rest is
  uniq_* search, unchanged).
- [x] E5 Re-run the scaled bench (seeds 1 and 2, plus n up to 1024, widths
  256/512) and the corpus; remove or raise the D1.2 SMT2_WIDE_SPLIT_BITS /
  DV_WIDE_SPLIT_BITS cutoff if CDCL no longer loses. Budget only if the data
  says so. Done: cutoff raised 4096 -> 131072 bits (512 vars of 256 bits);
  budget unchanged. `gen_wide_scaled.py --sizes/--widths` make the big sets
  (seed 1/2, families many/chain/sorted/slices at n 256/1024, uniq at
  64/128, widths 256/512; mix left out: the bit-blaster takes 7-9 s at
  n=64 already). Seed 2 standard set: default 22.8 s -> 4.9 s total
  (mix_n064_w256 7.3 s -> 0.015 s, sorted_n128_w256_unsat 1.15 -> 0.009 s);
  cdcl-first never >30% slower than wide-off on any file. Big sets (1 rep):
  seed 1 wide-off 129.7 s / 30 decided, new default 105.4 s / 31; seed 2
  129.6 / 30 vs 107.8 / 31; no file >10% slower. Why not removed: past ~512
  256-bit vars the CDCL compile fails with DVS_COMPILE_NOMEM (guess: the
  65535 propagator-id cap, `DVS_MAX_PROPS`, Propagator.prop_id is 16 bits)
  and the fallback costs: many_n1024_w256 1.3 s vs 0.77 s bit-blasted.
  Other CDCL gaps seen: bvadd/bvsub on > 128-bit vars fails compile
  (rc=-3, so every chain_*_w256/w512 file falls back, cheaply); uniq_n064+
  and sorted_n1024 sat run out of the CDCL-first budget and fall back.
  Sat models change on files now routed to CDCL (10 of ws1+ws2, all checked
  valid with z3); answers and the 843 tree files are unchanged.
- [x] E5.1 CDCL compiles past 65535 propagators. Confirmed: the n=768+
  NOMEM was `dvs_ctx_reserve_props` refusing n=65536 (`DVS_MAX_PROPS`).
  `Propagator.prop_id` is now a 20-bit field packed with a 4-bit `priority`
  (the header stays 24 bytes, static-asserted); `DVS_MAX_PROPS` 0xFFFFF.
  Pure CDCL now answers many/sorted at n=1024 w256/w512 in 0.25-0.85 s.
  Narrow: 843 tree outputs identical, seeds identical, d2_interleave 5 reps
  total 1.0000 / geomean 1.0011. Cutoff left at 131072: with it lifted the
  default route's ~2 ms CDCL budget runs out before the first conflict at
  n=1024 (118784 internal vars), falls back and costs more
  (many_n1024_w256_sat 0.77 -> 1.39 s; sorted_n1024_w512_unsat times out,
  while with DV_QFBV_CDCL_WORK=5000000 it is unsat in 0.4 s). See E5.3.
- [x] E5.3 The CDCL-first budget for width-only wide problems is now
  max(105200, 24 x CDCL vars) work units (`_wide_cdcl_work`). Measured need
  at n=1024: sorted_w256 (86088 vars) between 1.0M and 1.5M units, the
  others <= 1.0-1.5M; 24/var gives 2.1M / 2.9M. Below 4384 vars the budget
  is unchanged, and the set of files that run out of it on ws1-nomix64 and
  seed-2 ws2 is identical to E5.1. Cutoff `SMT2_WIDE_SPLIT_BITS` raised
  131072 -> 1048576 (twice the largest measured, n=1024 x 512). Big set
  seed 1 (1 rep): wide-off 130.1 s / 30 decided, default 69.9 s / 33
  (sorted_n1024 unsat 15 s timeout -> 0.27-0.35 s, many_n1024_w512_sat
  1.47 -> 0.82 s). Only slices_* are within noise of +10% (3 ms; CDCL
  refuses their compile, E5.2). Sat models at n=1024 valid (z3); 843 tree
  outputs identical to E5.1.
- [x] E5.2 `r == a +/- b` on >128-bit split vars (the frontend's wide
  `(= x1 (bvadd x0 K))`, K an aux fixed by a concat root) compiles on CDCL
  as a ripple-carry chain of 32-bit chunks (`_split_add_match`; per chunk a
  34-bit aux sum, carry = its bit 32; sub as a = r + b). chain_* now solve
  on CDCL with 0 conflicts: ws1 chain_* default 0.75 -> 0.07 s, big set
  chain_n256/n1024 8-12x faster (chain_n1024_w512_sat 2.25 -> 0.21 s), no
  file slower (interleaved min-of-15 on the ms-scale flagged files: within
  2.4%). 65..128-bit sums keep the tier-2 path. slices_* stay on the
  bit-blaster: cross-limb selects compile with a frontend rewrite, but CDCL
  has no bit-level reasoning across misaligned slices (rotations: 130k
  conflicts in 10 s) and the default route got 1.66x slower, so it was
  dropped. 843 tree outputs identical to E5.3; models valid (z3).
- [x] E6 Narrow problems unchanged vs base 32138b2 (D4 checks). All 843 tree
  smt2 outputs identical to base 32138b2 (not only narrow files); seed_values
  (200 seeds) identical to base; narrow one-shot timing d2_interleave
  min-of-5 total 1.0007x base, per-file geomean 0.9968x; -DDVS_NO_INT128
  test_wide_trail OK; ctest 55/55. ASan (build-asan) on ws1-nomix64 (99
  files) and big1nomix chain_n256 (4): no memory errors, but LeakSanitizer
  found the `split` array (n bytes) leaked in `_solver_compile_body` when
  compile returns early (UNSUPPORTED_WIDTH, the slices_* route to the
  bit-blaster; also BAD_VAR / NOMEM). Fixed: those returns release it;
  ASan rerun clean.

Milestone 5 done: E1-E6 above. Open: slices_* (misaligned cross-limb
selects) still go to the bit-blaster.

### Milestone 6 plan: close the remaining gaps, merge-ready

Goal: close the remaining wide-var gaps on CDCL and get the branch
merge-ready with a full A/B against base 32138b2. Starting point (head
7fc33a0): CDCL matches or beats the bit-blaster on wide problems at scale
(many/chain/sorted/uniq/mix, n to 1024, widths 256/512); routing cutoff
SMT2_WIDE_SPLIT_BITS 1048576; wide CDCL-first budget max(105200, 24 x CDCL
vars); narrow outputs/seeds/timing identical to base. Open: slices_*
(misaligned cross-limb selects, e.g. rotations) go to the bit-blaster; the
E5.2 frontend rewrite compiled them but CDCL had no bit-level reasoning
across misaligned slices (130k conflicts in 10 s; default route 1.66x
slower), so it was dropped.

- [x] F1 Doc cleanup: E3 ticked (heap dropped on purpose), the original
  goal/value-layout intro given its own heading (section 0a below).
- [x] F2 slices_* on CDCL: findings recorded, routing kept (no code change).
  The CDCL compile still refuses cross-limb extracts (UNSUPPORTED_WIDTH,
  rc=-3) and the default route escalates to the bit-blaster, whose GF(2)
  affine pass (bb-affine) solves every rotation/slice system by Gaussian
  elimination in under 0.1 ms (slices_n004_w256_sat: 240 equations, 0.05 ms).
  On ws1 slices_* (18 files, reps 5) default and wide-off both decide 18/18
  at ~1 ms per file (process start-up); the refused CDCL compile costs
  ~0.1 ms. Splitting at the union of slice cut points would turn rotations
  into chunk equalities, but the cut points close over a rotation chain
  towards 1-bit chunks, i.e. a bit-blast on CDCL, which cannot beat 0.05 ms;
  the E5.2 rewrite to per-limb concats was correct but 1.66x slower. The
  gate (set total faster) cannot be met, so slices stay on the bit-blaster.
  CDCL would only matter for slices mixed with arithmetic the affine pass
  cannot take; ws1 has none (mix_* extracts stay inside one 64-bit limb
  and compile on CDCL).
- [x] F3 Bench mix_* at n 64/128/256, widths 256/512, CDCL vs bit-blaster
  (30 s cap); recheck uniq_n064+ and sorted_n1024 sat against the E5.3
  budget (still falling back?). Tune the budget only if the data says so.
  Findings: budget kept (no code change). mix_* (seed 1, 12 files) all
  route to CDCL and decide within budget: default 12/12 in 0.74 s total
  (n064 7 ms, n128 23-33 ms, n256 0.13-0.17 s); wide-off (bit-blaster)
  decides 5/12 in 239 s (n064 4.5-11 s; n128/n256 mostly 30 s timeouts;
  n256_w512 kissat out of memory at 512 MiB realloc). sorted_n256/n1024
  (w256/512, sat and unsat) solve on CDCL within budget, 10-195 ms.
  uniq_* sat (n032+) still exhaust the budget and fall back every time:
  pure CDCL needs ~4000 conflicts on uniq_n032 (0.04 s, ~64x the budget;
  4x and 16x budgets still fall back), and cannot do uniq_n064 in 10 s
  while the bit-blaster takes 4.7 s; n064_w512 and n128 time out on both.
  Fallback costs ~2 ms on a 0.15-4.7 s solve (default = wide-off). A 64x
  budget would win 0.1-0.45 s on three uniq_n032 files but D1.3 showed 4x
  already costs the tree corpus 1.13x, so the budget stays.
- [x] F4 Full A/B of HEAD vs base 32138b2 as in item 1 (perf collect
  calib/sat-core/rand-core, ab_compare, simbench, bench_inproc /
  bench_vlt_replay); table beside the milestone-1 baseline. Gate: <2%
  geomean slowdown, no item >5% beyond noise (recheck flagged items
  interleaved with more reps).
  **Passes.** HEAD a6b2c39 (perf `build/` rebuilt), both builds run fresh
  on the same host, load 1.5-5. B/A = HEAD/base; "M1 noise" is base vs
  head0 (no wide-var code) from item 1:

  | measure | HEAD/base | M1 noise (head0/base) |
  |---|---|---|
  | sat-core geomean, 237 fixtures (base run first) | 0.999 (groups 0.966..1.052) | 0.974 |
  | rand-core geomean, 100 (dv arms) | 1.010 (groups 1.004..1.017) | 0.998 |
  | calib z3 ops / php10 | 1.032 / 0.990 (same z3 binary) | 1.011 / 0.999 |
  | ab_compare swizzle / api / fixtures / field | 1.000 / 1.014 / 0.992 / 1.013 | 0.997 / 1.003 / 0.985 / 1.005 |
  | narrow one-shot tier1+verilator+gaps, interleaved min-of-20: total / per-file geomean | 0.990 / 0.997 | - |
  | simbench us/call, 2 runs: mul_div_64 | 313, 293 -> 314, 312 | 298 -> 353 |
  | simbench wide_add_64 | 14.0, 13.9 -> 13.9, 14.1 | 14.1 -> 13.9 |
  | simbench unique_64 (6 alternating runs) | 218 avg -> 226 avg (1.035) | 215 -> 215 |
  | bench_vlt_replay unique_64, 4 alternating: text / api / api-cache per call | 0.978 / 0.988 / 1.020 | - |
  | bench_inproc rt_sign_extend_64 / t_constraint_struct_complex / t_constraint_assoc_arr_basic | 1.014 / 0.983 / 0.999 | - |
  | bench_inproc w128_range_sat (base) vs HEAD `DV_WIDE_CDCL=0` | 0.997 | 0.995 |

  sat-core items above 1.08 in the collect run (16, all tier1/tier2/
  verilator/wide fixtures of 0.4-2.4 ms, tier1 group 1.052) were rerun
  interleaved, min-of-20: B/A 0.79..1.06 (w2_range_unsat 0.79; the 1.06 is
  w128_concat_sat at 0.42 -> 0.45 ms, median 1.01), so the tier1 group
  reading was drift during the run. The one steady change is unique_64 on a
  reused API context (simbench and bench_vlt_replay api-cache): 2-3.5%
  slower in every alternating run, below the 5% item gate; the text and api
  passes of the same session are not slower. On HEAD w128_range_sat no
  longer reaches the bit-blaster (it solves on CDCL), so bench_inproc
  measures it only with `DV_WIDE_CDCL=0`.
- [x] F5 Merge readiness: rebase-check against main (report conflicts, no
  push), remove dead code and stale knobs, docs in sync with code, a short
  user-facing note on wide-var support and its knobs.
  - Rebase: `main` (7c010cf) is the merge base, so `widevar` (79 commits
    ahead, 0 behind) fast-forwards onto it; `git merge-tree` reports no
    conflicts.
  - Knobs added by the wide-var work: `DV_WIDE_CDCL`, `DV_WIDE_SPLIT_BITS`
    (kept, now in the user docs) and `DV_NO_WIDE_SPLIT` (removed: no doc or
    test used it; the `dvs_wide_split` global, which test_wide_gate sets,
    does the same). `DV_QFBV_CDCL_WORK`, `DV_NO_BITBLAST`, `DV_LOG` predate
    it and stay. Defines `SMT2_WIDE_SPLIT_BITS`, `SMT2_WIDE_CDCL_WORK`,
    `SMT2_WIDE_CDCL_PER_VAR`, `DVS_WIDE_SEARCH_MAX` are all in use.
  - User note: docs/site/guides/smt2-solver.md "Wide bit-vectors" (what CDCL
    takes directly, what is split, what goes to the bit-blaster, the
    CDCL-first route); the two knobs in docs/site/reference/environment.md;
    `DVS_COMPILE_UNSUPPORTED_WIDTH` text in docs/site/reference/c-api.md
    brought up to date.
  - Checks: ctest 55/55; wide corpus 113 passed, 3 xfailed; 843 smt2 files
    identical to base 32138b2.
- [x] F6 Narrow unchanged vs base 32138b2 (E6 checks: 843 smt2 outputs, 200
  seeds, interleaved timing, -DDVS_NO_INT128, ctest) plus ASan on the scaled
  sets including slices_*. If F2 changes a narrow output or seed: stop and
  report.
  - All at 6f8337a: 843 smt2 outputs identical to base (F5); 200-seed values
    identical (perf build/ rebuilt); interleaved min-of-20 narrow timing
    total 0.982, per-file geomean 0.996 vs base; -DDVS_NO_INT128
    test_wide_trail OK; ctest 55/55.
  - ASan (Debug -O1) on the 99 seed-1 scaled files without mix_n064
    (includes all 18 slices_*) plus 4 chain_n256: no ASan/LeakSanitizer
    reports, no timeouts, every sat/unsat answer matches its file name.

### After release 0.8.2 (2026-12-15)

- [x] G3 Split order compare crawl. Through the in-process API
  (SolveProblemBuilder -> SolveCtx), a 128-bit `a > K && a < b` (split
  variables) returned SOLVE_TIMEOUT in ~6 ms on 12 of 40 seeds (any width
  100-300). `_split_cmp_guard` builds a limb's order compare as
  `lt_i | (eq_i & acc)` from two separate reified guards; a search that set
  both made the reifications shave one value per round off the limbs until
  DVS_PROP_TRAIL_CAP aborted the solve. Fix: when both sides are variables,
  pin `lt_i & eq_i` to 0. dv-solve-smt2 never showed it: its CDCL-first
  budget ran out and the bit-blaster answered. Sweep (widths 100/128/200/300,
  4 ops, 2 constant directions, 15 seeds): 286/480 OK before, 480/480 after,
  all validate_model 0. Test: tests/unit/test_wide_split_order.py (29 of its
  cases fail without the fix). Checks: ctest 55/55; wide unit and corpus
  tests 322 passed, 3 xfailed; 843 smt2 outputs identical to base apart
  from the version string.
- [x] `SolveCtx.get_value_wide(var_id, width, is_signed=False)`: the Python
  API had no way to read a variable wider than 64 bits.
- [x] Docs brought in line with the in-process behaviour (problem-model
  Limits, CompileUnsupportedError, add_var, DVS_COMPILE_UNSUPPORTED_WIDTH,
  dvs_solver_set_engine, engines, propagators internals; SMT-LIB2 width cap
  is 65535, not 2^24). Docs site builds with -W.
- [ ] Open: a context never moves a problem with a variable over 64 bits to
  bit-blast (`_needs_cdcl`, dvs_engine.c), so shapes CDCL refuses (products,
  bitwise ops) raise UNSUPPORTED_WIDTH there, and `engine="bitblast"` is
  ignored for them. The bit-blaster already reads wide values
  (dvs_bbsolver_value_wide); the engine glue needs a limb value store and a
  dvs_engine_value_wide hook in dvs_solver_get_value_wide (~100-150 lines).
- [ ] Open: the diff-cycle detector (prop_difference_relations) has no edges
  for reified relations whose guard is fixed, so the same crawl may exist on
  narrow reified compares; not checked.
- [ ] Open (from F): unique_64 cached-context replay 2-3.5% slower than
  base; uniq_* sat with n >= 32 still falls back to the bit-blaster.

## 0a. Original goal and value layout

Goal: CDCL handles variables of any width natively, instead of rejecting
`width > 64` at compile time (`DVS_COMPILE_UNSUPPORTED_WIDTH`) and falling back
to the bit-blaster. Values are stored as

```c
typedef struct {
    uint32_t width;
    uint32_t flags;        /* e.g. signed; spare */
    uint64_t w[1];         /* little-endian words; ceil(width/64) of them */
} DvsBv;                   /* 16 bytes: a <=64-bit value lives on the stack */
```

A `width <= 64` value uses `w[0]` with native operators. A wider one is the same
header allocated with `ceil(width/64) - 1` extra words (arena or pool, not the
stack), and goes through a wide-math library. Bits above `width` in the top
word are kept zero, the same invariant `smt2_eval.c` uses.

## 1. Where things stand

Repo facts, from a survey of `src/c` (≈74k lines):

- **The limit.** `dvs_compile.c` rejects wide vars at :5163, :6197, :6240,
  :6476 (and all-different over >32-bit vars at :5371). `dvs_engine.c:110-136`
  falls back to `BITBLAST`; handles route any >64-bit declaration to bit-blast
  (`dvs_handle.c:166,203`). `dvs_narrow.c` already narrows wide *expressions*
  over narrow vars into ≤64-bit slices.
- **Storage scaffolding already exists, unused.** `Variable` has tiers: tier-0
  ≤32 bits inline `int32 lo/hi`; tier-1 33–64 bits `WideBounds64` in the pool;
  tier-2 >64 bits `WideBoundsN {n_limbs; lo limbs; hi limbs}` (unsigned,
  sign in flags) read by `var_lo_wide/var_hi_wide` (`dvs_ctx.h:880-892`).
  `_init_tier2` is "currently unreachable, kept deliberately".
  `TRAIL_VALUE_WIDE` and `PROP_FLAG_WIDE_WATCH` are declared "future".
  **The tier-2 layout is already words-in-a-pool: it matches `DvsBv` minus the
  header.**
- **The search side is all `int64_t`.** `Literal {var_id; is_lb; pad[3];
  int64_t bound}` (`dvs_lcg.h:41`), `TrailEntry.old_value`, `HoleEntry.value`,
  `KbRec {mask,val}`, `phase_save`/`keep_val`/`box_val`/`enum_vals`,
  `DiffRel.c`, the value-selector callback. ≈1,100 call sites read or tighten
  bounds (`var_lo64/var_hi64/ctx_tighten_*`): `dvs_prop_templates.c` 617,
  `dvs_search.c` 139, `dvs_explain.c` 98, `dvs_placement.c` 83,
  `dvs_compile.c` 60, rest scattered.
- **Specialisation is already per width, by hand.** Propagators come as `_32`
  and `_64` variants (LE/LT/EQ/NE/Add/Mul/Div/Mod/Neg; BAND/BOR/SHL/Concat/
  BvBin etc. are `_64` only). No macro templating.
- **Multi-word arithmetic already in the tree:** `smt2/smt2_eval.c:191-390` —
  add, not, neg, sub, mul (`_mul64`), `_udivrem`, shifts, extend, u/s compare
  on little-endian `uint64_t` limbs, top bits kept zero. Arena-allocated,
  static functions. Also `dvs_i128.h`: `__int128` fast path + portable/MSVC
  path (`DVS_NO_INT128` forces the portable one for testing on Linux).
  Wide literal parsing/printing (`dvs_text.c:1352-1392`), `ExprConstWide`,
  `dvs_builder_expr_const_wide`, `dvs_bbsolver_value_wide`, handle-path word
  I/O — the problem-description side is already wide.
- **Constraints on the choice:** core is C11 (`project(dv_solve C)`); C++ is
  only enabled for the optional CaDiCaL backend. Release wheels are built with
  MSVC (x64): no VLAs, no `__int128`. Project license Apache-2.0.

## 2. Library options

Requirement: permissive license; C (not C++) for the core; **runtime** width;
modular two's-complement bit-vector semantics (Verilog/SMT-LIB: wrap at
`width`, signed and unsigned div/rem/compare/shift); operates on
**caller-provided word arrays**, so it fits `DvsBv` (stack ≤64, arena above)
without per-value heap allocation. That last point rules out most bignum
libraries regardless of license.

| Option | License | Lang | Width | BV semantics | Storage | Fit |
|---|---|---|---|---|---|---|
| **A. In-house `dvs_bv`** (seeded from `smt2_eval.c`) | Apache-2.0 (ours) | C11 | runtime | yes, by construction | caller `uint64_t[]` | **exact** |
| B. Yices `bv_constants.c` | BSD-3-Clause (since Yices 2.8.0) | C | runtime | yes | caller `uint32_t*` | good algorithms; 32-bit words, GMP glue to strip |
| C. Boolector `btorbv.c` (non-GMP path) | MIT | C | runtime | yes | own struct, `uint32_t bits[]`, MSB-first, `BtorMemMgr` | fork-able; archived repo, layout mismatch |
| D. LLVM `APInt` | Apache-2.0 WITH LLVM-exception | C++17 | runtime | yes (ideal API) | inline ≤64, heap above | C++, ~1 day to unhook from LLVM Support; best **design reference** (its `tc*` word helpers) |
| E. ckormanyos `wide-integer` | BSL-1.0 | C++14 header | compile-time | yes | inline | C++, compile-time width |
| F. Boost `cpp_int` (`unchecked` fixed) | BSL-1.0 | C++14 header | compile-time (or arbitrary, heap) | yes when fixed | inline | C++, heavy |
| G. intx | Apache-2.0 | C++20 | compile-time | unsigned only | inline | no |
| H. LibTomMath | Unlicense | C | runtime | no (sign/magnitude) | heap per value, 60-bit digits | no |
| I. imath | MIT | C | runtime | no (sign/magnitude) | heap per value | no |
| J. Z3 internal mpn/mpz | MIT | C++ | runtime | no (bignum) | Z3 allocators | no |

Ruled out on license: GMP / mini-gmp (LGPL/GPL, per requirement), Verilator
`VL_*_W` (LGPL-3.0 OR Artistic-2.0 — right semantics, wrong license), STP
`constantbv` (file header LGPL-2.0+, although STP itself is MIT), cvc5 (GMP or
CLN). Ruled out on toolchain: C23 `_BitInt(N)` — compile-time width only and
no MSVC support. Bitwuzla's `BitVector` (MIT) requires GMP above 64 bits.

Notes:

- **What other solvers do.** Yices: own `uint32_t` word arrays plus a separate
  `bv64_constants` fast path for ≤64 bits — the same split proposed here.
  Boolector: own `uint32_t` array (GMP optional). Bitwuzla: `uint64_t` inline
  ≤64, GMP above. Nobody uses a general bignum for BV constants without a
  masking layer.
- **No independent benchmarks** of these at 128–1024 bits were found; at those
  sizes all of them are simple carry loops, and the cost that matters is
  allocation and dispatch, not the inner loop.
- **The amount of code is small.** The op set is: add/sub/neg, and/or/xor/not,
  shl/lshr/ashr (by a value), mul truncated to width (schoolbook, only the low
  `n` words), udiv/urem (Knuth Algorithm D, as in Hacker's Delight
  `divmnu64.c`), sdiv/srem/smod via sign fix-up, u/s compare, zext/sext,
  extract/concat, popcount/clz, from/to `int64`, from/to text. Roughly
  600–900 lines of C plus tests. `smt2_eval.c` already has most of it.
- **Portability primitives** needed: 64×64→128 multiply, add-with-carry,
  128/64 divide. `dvs_i128.h` already provides the `__int128` and portable
  versions; MSVC x64 has `_umul128`, `_addcarry_u64`, `_udiv128` (VS2019+),
  ARM64 MSVC has `__umulh` but no `_udiv128` (portable fallback needed).

### Recommendation: A, with B and D as references

Write `src/c/dvs_bv.{h,c}`: functions over `(uint64_t *r, const uint64_t *a,
const uint64_t *b, uint32_t width)` (mpn-style, caller-owned storage), with
`DvsBv` as a thin header on top. Start by moving the limb kernels out of
`smt2_eval.c` (making them non-static, array-based rather than arena-based)
so the SMT2 evaluator and the solver share one tested implementation. Use
Yices `bv_constants.c` and APInt's `tc*` routines as algorithm references
(Knuth D and signed division edge cases); if code is copied rather than
consulted, record it in a NOTICE (BSD-3 needs the copyright notice; MIT
likewise). Test against Python ints in a randomized differential test at
widths {1, 63, 64, 65, 127, 128, 129, 200, 1024}, under both `__int128` and
`DVS_NO_INT128`.

Why not fork B or C: both use 32-bit words (and Boolector is MSB-first), so
every hand-off to the solver's 64-bit tier-1 data and to `WideBoundsN` would
need conversion, and the fork would be most of the work anyway.

## 3. Engine structure: one flow or two?

The question is whether ≤64-bit problems must pay anything for wide support.

**Option 1 — two builds of the CDCL flow** (wide-capable and wide-incapable,
e.g. by compiling `dvs_search.c`/`dvs_explain.c`/... twice with a macro for
the value type). Zero cost for narrow problems by construction, but doubles
the object code of the core, and every macro-templated site must still be
written width-generically. With ≈1,100 bound-access sites this is the
largest change and the hardest to keep correct.

**Option 2 — one flow, wide handled by tag (recommended to prototype first).**
Keep `int64_t` as the inline representation everywhere and make wide values
*out-of-line*:

- `Literal` has 3 pad bytes: one becomes a `LIT_WIDE` flag, and for a wide
  literal `bound` holds a pool offset to a `DvsBv` instead of the value. Size
  stays 16 bytes. Narrow literals are untouched.
- `TrailEntry` already has `value_size`; `TRAIL_VALUE_WIDE` makes
  `old_value` a pool offset. Same 32 bytes.
- `Variable` tier-2 is already pool-based (`WideBoundsN`).
- Propagators follow the existing pattern: add `_W` variants next to `_32`
  and `_64`, chosen **at compile time** per constraint from operand widths.
  The fire functions for narrow constraints do not change at all; there is no
  per-operation width test in the hot path.
- Generic code that reads bounds (`dvs_search.c`, `dvs_explain.c`, LCG,
  placement, shave/reach) gets a branch on the variable's tier where it
  touches values. For narrow problems that branch is always the same way and
  well predicted; the risk is code size/inlining, not the branch itself.

The narrow fast path costs one predictable branch at the generic sites and
nothing in the propagators. Wide-specific code is confined to `_W` propagators,
`dvs_bv`, and the tier-2 arms of the accessors.

**Option 3 — `DvsBv` everywhere** (all values become `DvsBv`, with
`if (width <= 64)` inside every operation). Simplest to write, but it widens
`Literal`/`TrailEntry`/explanations and adds a width test to every operation;
it is the option most likely to show up in benchmarks.

### Benchmark plan (to decide between 1 and 2 with data)

The decision rests on the cost of Option 2's extra branches for narrow
problems, so measure that before writing wide propagators:

1. **Prototype the tag only.** Add `LIT_WIDE`/`TRAIL_VALUE_WIDE` handling and
   the tier branches in the generic accessors, with no `_W` propagators.
   Narrow behaviour must be bit-identical (same decisions, same solutions for
   a fixed seed) — check that first.
2. **A/B** against the current HEAD with the existing harnesses:
   `python3 -m tests.perf.collect --suites calib,sat-core,rand-core` plus
   `tests/perf` `ab_compare`, and `bench/simbench` (Release build, serial) on
   `arith/wide_add_64`, `arith/mul_div_64`, `hard/unique_64`. Also
   `bench_inproc`/`bench_vlt_replay` for the Verilator path.
3. **Threshold:** if the narrow slowdown is within noise (say <2% geomean,
   no single case >5%), take Option 2. If not, look at where (perf annotate),
   and only then consider Option 1 for the hot files.
4. **Micro-benchmark `dvs_bv`** separately: ns/op at 65, 128, 256, 1024 bits,
   with `__int128` and `DVS_NO_INT128`, and vs. `smt2_eval.c`'s current
   arena-based code.

## 4. Scope if we go ahead (Option A + Option 2)

Rough order; each step testable on its own.

1. `dvs_bv` library + differential tests (Python-int oracle), MSVC build.
2. Tag prototype + narrow A/B benchmark (above). Decision point.
3. Enable tier-2 in compile (`_init_tier2`), wide literals/trail/explanations,
   `var_lo_wide`/`var_hi_wide` tightening.
4. `_W` propagators, starting with what wide vars are used for in practice
   (EQ/NE/LE/LT with constants, slices/concat, bitwise, add/sub; then mul,
   div/mod, shifts). Until a `_W` propagator exists for an operator, compile
   keeps returning `UNSUPPORTED_WIDTH` and the engine falls back to bit-blast
   as today — so this can land operator by operator.
5. Value selection / decisions for wide vars (random value in `[lo, hi]` over
   words; `phase_save`/`keep_val` arms), known-bits (`KbRec` is one word;
   wide vars need per-word masks or a pool record).
6. Public API: `dvs_solver_get_value_wide`/`pin_var_wide`; ctypes in
   `lib.py`. The handle path is already wide.
7. Analysis (`dvs_analysis.c`): once CDCL handles wide vars, the per-variable
   fallback in `analysis.py` (`_split_wide`) can be narrowed to the operators
   still unsupported.

Open questions:

- Do wide vars in practice need search (CDCL decisions on 128-bit bounds) or
  mostly equality/slicing that the narrowing pass could split into 64-bit
  pieces? A survey of the simbench/fw-hdl wide cases would size step 4.
- Should known-bits become the primary domain for wide vars (bounds on a
  1024-bit hash value say little)? Bit-blast already wins on hash-like
  constraints; CDCL on wide vars may be worth it mainly for ranges/slices.
- `w[1]` trailing-array idiom: fine under GCC/Clang defaults and MSVC, but
  `-fstrict-flex-arrays=2/3` (GCC 13+/Clang 16+) and `_FORTIFY_SOURCE`/UBSan
  bounds checks treat `w[1]` as a real one-element array. Either never enable
  those, or have the kernels take a `uint64_t *` (obtained once from `w`)
  rather than indexing `v->w[i]`, so the stack case and the heap case share
  code without tripping bounds checks. (A C11 flexible array member `w[]`
  would be conforming but has no storage when declared on the stack, which
  defeats the purpose.)
