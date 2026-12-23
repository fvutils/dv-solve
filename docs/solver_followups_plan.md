# Solver follow-ups: plan and status

Three known weaknesses left by the constraint-refusal work
(`refusal_coverage.md`), fixed in this order. Baseline: efe3e9c.

- [x] 0. Formal suite on efe3e9c (9494 tests, `r_7d680ff935` left out): 9 fail.
      Five failed before too: `test_pathological_depth_defers_not_crashes` and
      four `bitwuzla-cache_direct_1way_bmc` cases of tier 3. Four are new, all
      in `test_popcount_recognizer.py`: `dv-solve-smt2` passes the test's 60 s
      limit. The two looked at do so only with `DV_ENGINE=cdcl`, and binaries
      from before and after the host upgrade (gcc 13 and 15) take equally long.
      The other 202 of the 207 old failures pass now, on the same solver
      sources; the test environment changed.
- [x] 1. A solve stops within about its limit. Cause confirmed by counting: the
      learnt clauses' watch lists (visits, and entries moved on insert) and the
      trail index of each conflict analysis were not counted as work. They are
      now (`DVS_LITS_PER_WORK`, `DVS_MOVES_PER_WORK`, `DVS_TRAIL_PER_WORK`,
      dvs_ctx.h). `r_7d680ff935` (three solves) returns in 11 s, the slowest
      popcount looked at in 15 s (was 34 s). Test: `tests/unit/test_solve_limit.py`
      (0.4 s of CPU; 17 s and failing on efe3e9c). Speed unchanged
      (`ab_compare.py`, all groups within noise); fixed-seed values identical.
- [x] 2. Soft constraints that clash only by search are fast again. A solve that
      relaxed records which softs it kept and under which pins; the next one
      starts from them (`_soft_kept_usable`, dvs_search.c). A handle's exported
      state carries the record. Contexts of 6/10/16/24 softs take 13/38/94/301 us
      per call with LCG (were 56/327/1121/4818), 10/32/116/541 without (were
      44/281/1575/9082), and keep the same softs. Not faster: a first call, and
      a call whose STATE values (pins) differ from the last one's. Where softs
      clash, a handle's values for a given seed differ from efe3e9c's.
      Also fixed, wrong on efe3e9c too: the last search of a relaxation could
      run out of its limit and still be reported as solved, with values that
      break hard constraints; it is a timeout now. Tests:
      `tests/unit/test_soft_kept.py` (brute force), `test_evict`.
      `ab_compare.py`: all groups within 1.5%.
- [x] 3. A shared operand is compiled once. Within one compile or add, CDCL keeps
      the variable it made for each node and width (`_node_get`, dvs_compile.c),
      and the search for common definitions keeps each node's hash and the pairs
      known equal (`CseMemo`). Bit-blast enters each node once in its walks and
      keeps node types (`_node_seen`, dvs_bbsolver.c); an evaluation that passes
      256 visits keeps its values (`bb_eval`). Eight nested 8-bit remainders took
      1.7 s and 174762 variables, now under 0.1 ms and 66; nests 64
      deep (CDCL) and 20 deep (bit-blast) compile and solve in under 50 ms. Left: clashing
      softs over deep xor nests take 3-5 s, which is search, no slower than
      efe3e9c.
      Fixed-seed values can change on CDCL where operands are shared, also inside
      a lowered remainder: in 10 of 150 random problems with shared operators and
      1 of 150 with remainders, 12 seeds each. None changed without either, none
      on bit-blast, and none of the 60 `rand_benches` streams.
      Tests: `tests/unit/test_shared_operands.py` (brute force; its deep cases
      fail on efe3e9c). Speed (`ab_compare.py`,
      both orders, both builds gcc 13.3): swizzle +2%, api -1%, fixtures -1%,
      field 0%. Two swizzle cases are over 5%: `cond_weight` +7% and `dep_range`
      +5%. They execute the same number of instructions as on efe3e9c (perf stat)
      but miss the instruction cache 13 and 6.5 times as often, so the cause is
      code placement; an earlier layout of the same CDCL code did not show it.
      Found here, wrong on efe3e9c too, and fixed in item 6: a variable set
      equal to a WIDER if-then-else or remainder was computed at the variable's
      width, so 2-bit `a == (b+1) % b` with 3-bit b accepted b=3, a=0.
- [x] 4. Final checks against efe3e9c, on the final code, gcc 13.3. Unit: 2400
      pass, 5 fail, all failing before (four in `test_doc_pages.py`, one in
      `test_discovery_paths.py`). Formal: 9357 pass, 5 fail, all among the 9 of
      item 0. ctest 57/57. AddressSanitizer: the six affected unit files, 120 s of
      `refusal_fuzz.py` and 12 deep nests, no report. `refusal_fuzz.py` (two seeds)
      and `refusal_probe.py` are clean. Speed: see item 3.
- [x] 5. The five unit and five formal failures of item 4 were not solver
      faults. Unit: the test shell set `DVS_SOLVER_PATH=<repo>/build/lib`, which
      selects a directory with no headers or SV sources; leave it unset in this
      checkout. Formal: the 4000000-level chain was killed by the batch job's
      6 GB memory cap (now 1000000 levels, 4.2 GB, which still trips the guard),
      and bitwuzla 0.9.1 does not support constant-array equality (its
      `unknown` on those four files is an xfail; a wrong verdict still fails).
- [x] 6. A variable set equal to a wider expression gets the right values (CDCL;
      all in or near `_compile_constraint`, dvs_compile.c). The expression is now
      computed at the wider of the two widths (`_def_width`), not cut to the
      variable's. That covers if-then-else, and the remainders and signed
      division that are lowered to one; `~`, `-` and concat use their direct
      propagator only where the variable is wide enough and take the general path
      otherwise. A concat with a signed part gave wrong sets too, and a variable
      no wider than the concat's low part was refused; both are fixed.
      Also fixed: in `r == (c ? K : b)` with a variable c, a constant K of 2^31 or
      more, or a negative one, was cut to 32 bits. Wrong on efe3e9c too, where it
      could give a wrong `unsat` for SMT-LIB input with `--engine=cdcl`.
      `x == {hi, lo}` over more than 64 bits, x narrower: with an expression as
      hi or a signed part, x could take a value that ignored hi's upper bits, on
      the default engine too. Now hi is computed at its own width. A 64-bit x,
      which CDCL refused for most of these, is solved as well.
      Tests: `test_narrow_definition` (100 brute-force cases, no xfail any more)
      `test_wide_concat_definition` (50 cases, 24 fail before this fix),
      and `test_large_constant_branch` (18 cases: in the problem, added later, in
      templates; 8 fail on efe3e9c) in `tests/unit/test_shared_operands.py`.
      Random comparison of `x == e` with `x <= e && x >= e` at 1 to 3 bits, and
      random programs at 3 to 64 bits, find no wrong answer of this kind. Above
      64 bits most random cases are refused, so coverage is thin there. The DPI
      calls were not run; the same C entry points were tested through Python.
      Found, not fixed, the same on efe3e9c: CDCL accepts e == K for some
      `!(K <= e && K >= e)`. Example: 3-bit signed v, e = v zero-extended to 5
      bits, K = 6 also yields v = -2; bit-blast is right.
      Also found, not fixed: bit-blast computes a negated shift amount too wide
      when the left side is wider than the amount. With 32-bit c = 0xffffffff and
      v = 100, v extended to 34 bits `>> -c` gives 0; CDCL gives 50, which is
      right (a shift amount is self-determined, so -c is 1).
- [x] 7. The tier 3 baseline test (`test_tier3_baseline.py`) excuses no wrong
      answer. Its list of 13 known dv-solve failures is gone: all of them pass.
      Only bitwuzla's `unknown` on the four constant-array files stays an xfail.
- [x] 8. Final checks of items 6 and 7, on the final code (gcc 13.3), against
      the tree as it was before item 6:
      - The full unit and formal suites, ctest (57 of 57) and the deep recursion
        file pass. `docs/refusal_fuzz.py` (seeds 910000 and 920000, 60 s each)
        finds nothing, and `docs/refusal_probe.py` prints the same as before.
      - AddressSanitizer reports nothing on the shared-operand, soft, typed-
        operator, wide bit-blast and solve-limit tests, nor on the two fuzz seeds.
      - Speed: group geomeans 1.000 to 1.016 (new/old), both run orders combined;
        no case over 5%. The highest, `t_constraint_operators` at 1.048, is 1.00
        to 1.01 when run alone in alternation, as are the three others checked
        that way. The host was shared (load about 7).
      - Fixed seeds: the 60 rand-bench streams are identical. Of 450 random
        problems per engine, bit-blast is identical; CDCL and the default engine
        differ on 2. On one, old and new values are both valid; on the other, 8
        of the 12 old values broke the constraints and none of the new do.
