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

Outstanding:

- [ ] full unit suite and ctest on this code (neither has run to the end)
- [ ] formal suite, failures compared with ffc0ef8 (earlier notes: 207 there)
- [ ] rerun `docs/refusal_probe.py` on the final code (0 refused was measured
      before bug 3 was fixed), and time `a srem 7 == b` at 200 bits alone: it
      passed the 10 s limit in contexts plain and order on a loaded machine
- [ ] `docs/refusal_fuzz.py` and the new tests under ASan
- [ ] narrow problems: same speed as ffc0ef8, also with soft constraints that
      relax (learnt clauses are now dropped there)
