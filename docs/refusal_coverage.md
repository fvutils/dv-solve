# Refused constraint forms: plan and status

Goal: no satisfiable problem the builder can express is refused through the
handle path (`dvs_randomize`) because of its form or width.

Measured by `docs/refusal_probe.py` (46 forms x 8 contexts x widths 16, 64, 65,
128, 200, each answer checked in Python):

    DVS_SOLVER_PATH=$PWD/build/lib python3 docs/refusal_probe.py -v

## Baseline (2026-12-21, ffc0ef8): 857 of 1840 handle cases refused

| Cause | Cases |
|---|---|
| a variable over 64 bits with a soft constraint, a dist or a randc: any form | 600 |
| typed operators (`BIN_ULT`..`BIN_LSHR`): "malformed" in an image, any width | 240 |
| all-different over variables of more than 32 bits | 17 |

## Items

- [x] A `wide_solve` (dvs_handle.c) honours soft, dist and randc
- [x] B what CDCL leaves out goes to the same path with those too
- [x] C all-different over 32 bits (CDCL to 64 bits, bit-blast above)
- [x] D typed operators in images
- [x] E validate(), docs and tests agree

## Result: 0 of 1840 refused

Still refused, on purpose: a randc variable or array element over 64 bits. A
context (`dvs_solver_compile`) without a handle still declines many forms over
64 bits; the handle solves them on bit-blast.

How the wide path draws: all softs and all drawn values (dist, randc) are tried
in one solve. On UNSAT the randc history is excluded, softs are relaxed by
priority, and the draws are settled one at a time. A dist entry the
constraints exclude is drawn again; with none left the variable takes what the
constraints allow. A dist that reads RAND values is drawn after them.

## Solver bugs found on the way

All three gave wrong answers before this work, and are fixed:

1. False UNSAT: `x inside {3}` on a full-range unsigned 64-bit variable. The
   set propagator compared bounds as signed (`_fire_in_set_64`).
2. A declared range on a variable over 64 bits was ignored on bit-blast.
3. CDCL with soft constraints, any width: clauses learnt under a soft
   constraint outlived its relaxation. That dropped satisfiable softs, gave
   false UNSATs, and restarted randc cycles early (values repeated). The
   learnt clauses are now dropped when the active set changes
   (`_forget_learnt`, dvs_search.c). Contexts were affected only with
   `use_lcg`; handles always.

Tests: `tests/unit/test_wide_draws.py` (forms, weights, cycles, priorities),
`tests/unit/test_soft_learnt.py` (bug 3).

## Status

Checked: the four Python test files of this work and `docs/refusal_fuzz.py`
(770 runs over three seed ranges, both engines, no failures), and the C test
`test_image`.

Checks against ffc0ef8, all done:

- [x] full unit suite and ctest, rerun on the final code: ctest passes, and the
      unit suite has five failures, all old. It had seven at first. Two came
      from this work and are fixed: `type_of` (dvs_tmpl.c) recursed through
      typed operators with no stack guard and walked a shared operand once per
      use, so 60 nested levels never ended; and a test in `test_wide_watch.py`
      expected all-different at 33 bits to be refused, which is now enforced.
      Five are old: four in `test_doc_pages.py` and
      `test_the_reported_incdirs_actually_hold_the_headers` need an installed
      package, and `build/lib` has no headers or SV sources
- [x] formal suite, failures compared with ffc0ef8: the same 207 tests fail on
      both, 200 of them in `test_eval_fuzz.py`. `soundness/test_regressions.py`
      passes on both except `r_7d680ff935`, which does not end on either (see
      the older bugs below)
- [x] `docs/refusal_probe.py` on the final code: 0 of 1840 refused, 0 wrong, no
      time-outs. At 200 bits the slowest forms are division and remainder: a
      call takes 0.04 to 0.2 s in most cases and up to 1.5 s. `a srem 7 == b`
      takes up to 1.3 s, in line with `a / 7 == b`, which is as fast as on
      ffc0ef8
- [x] `docs/refusal_fuzz.py` and the new tests under ASan: no memory errors.
      The fuzz reported six wrong answers, all from its own check: a plain `<`
      of two `SREM` results is a signed compare. The check is corrected.
- [x] narrow problems: same speed as ffc0ef8 (`tests/perf/ab_compare.py`: 1.000
      to 1.007 of its time). Soft constraints that hold, or that clash by
      propagation alone, also take the same time (1.00 to 1.02). Softs that
      clash only by search are slower on a handle: 1.4x with 6 softs, 2.4x with
      10, 39x with 24 (0.3 to 11 ms). ffc0ef8 was fast there because it was
      wrong (bug 3): it gave a false UNSAT on 29 to 175 of 180 calls. With
      clause learning off, where ffc0ef8 answers correctly, it takes about as
      long as the new code and keeps as many softs

Older bug, not changed: `(1 >> z) != 0` on a 32-bit `z`, built through
`SolveProblemBuilder` and solved in a context with `use_lcg=1`
(`r_7d680ff935`), runs on past its 10 s `time_limit_ms`; the test was stopped
after 9 minutes. Without clause learning the solve gives up in 0.1 s. The
SMT-LIB and scenario-protocol paths answer at once.

Older limit, not changed: CDCL compiles an operand again for each use, so
deeply nested operators that share operands grow exponentially. Nested
`e % (e + 1)` takes 6 s at 16 levels, the same on ffc0ef8. The typed operators'
lowering uses its operands several times, so they get there sooner: nested
`e urem (e + 1)` takes 1.7 s at 8 levels, and `SMOD` nested six deep fails with
an error (eight deep was killed, probably out of memory).
