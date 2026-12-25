# GitHub issues #2 to #7: plan and status

Reports: https://github.com/fvutils/dv-solve/issues (filed against `2f38d1d`).
Tests: `tests/unit/test_github_issues.py`. Checked at v0.10.0 (2026-12-25).

| Issue | At v0.10.0 |
|---|---|
| #2 u64 with bit 63 set against a narrower operand | resolved |
| #3 no variables: constraints ignored | fixed on this branch |
| #4 `expr_cast` false UNSAT, also a wrong model | fixed on this branch |
| #5 constant result | `$countones` resolved, `expr_sum` fixed on this branch |
| #6 pin against a soft constraint | resolved |
| #7 `dist` with `$countones` | resolved |

## Setup

    cmake -S . -B build -DCMAKE_BUILD_TYPE=Release > build.log 2>&1
    cmake --build build -j16 >> build.log 2>&1
    packages/python/bin/python -m pytest -q -p no:cacheprovider tests/unit/test_github_issues.py

The tests import `src/dv_solve`, which loads the library from `build/lib`.
Rebuild after every C change.

## Steps

- [x] **1. #4, wrong answers, first.** `_conv` in `src/c/dvs_sv.c` now casts
  a node that can wrap (`_may_wrap`) when it moves to a wider context, so casts
  and typed division keep their own width. Shift amounts had the same loss
  (`x >> (a + b)` on bit-blast, `x << (s / -3)` on both engines) and are fixed
  too. `test_cast_sweep` in `test_sv_width_semantics.py` checks random casts
  against the reference evaluator.
- [x] **2. #3.** `_solver_compile_body` (`src/c/dvs_compile.c`) no longer
  returns early when `n_vars == 0`: a false constant constraint is unsat when
  compiled, added later or solved through a handle, and is dropped when soft.
- [x] **3. #5, `expr_sum` with a constant result on CDCL.** The constant
  becomes a one-value variable (`_sum_const_var` in `src/c/dvs_compile.c`), as
  for `$countones`. Summands whose magnitudes add up to 2^62 or more are left
  uncompiled (CDCL reports it, AUTO bit-blasts), as the propagator works in
  int64.
- [x] **4. Backlog.** In `docs/solver_bug_backlog.md`, B15, B17, B23, B30,
  B102, B105, B107, B108 and B110 are marked open but did not reproduce on one
  or a few cases each. For each: run the entry's own repro and close variants;
  if it holds, add a test where none exists and mark it fixed; if not, leave
  it open and say what still fails. Add entries for #3, #4 and #5. B106
  still fails: leave it open.
- [x] **5. Finish.** Full `tests/unit` and `ctest`, compared with the same
  run on `a326dba`; list any failure that was there before.

Not in scope: B2, B3, B4, B20, B69, B106, B130, B135, B136.

## Status

All steps done.

Step 4: B15, B17, B23, B30, B102 and B105 are fixed. B108 and B110 are fixed on
AUTO and still open on the CDCL engine. B107 is open and worse than recorded: it
compiles now, but a computed element wider than the value is a wrong answer
(`x inside {[y : y+8-1]}` on bytes with `int` constants), in 0.10.0 too.
#3, #4 and #5 are B137 to B139; the two faults below are B140 and B141.

Found on the way, not part of #5 and not fixed here:

- A soft `expr_sum` or `$countones` (any result) is ignored: the gated compile
  has no form for them, and only an add to a live context reports it.
- `expr_sum` with a *variable* result is wrong on CDCL when 64-bit bounds
  overflow int64: `r == a + b` on full-range u64 or s64 variables with `r == 5`
  is unsat, and u64 `a == b == 2^63` gives `r == 0`.

Step 5: full `tests/unit` and `ctest`, run here and on `a326dba` with the same
Python packages. `ctest` passes on both (57 of 57). Two unit tests fail on both,
for a reason outside this repo:
`test_e2e.py::TestE2E::test_implication_constraint[native]` and
`test_if_else_constraint[native]` (`ImplicationConstraint` of the installed
zuspec package has no `then_body`).

`test_guard_wake_scaling.py::test_large_select_is_not_quadratic` has a
wall-clock limit (0.5 s, about 0.17 s alone) and can miss it when other test
runs load the machine. It did once here (0.54 s) and once on `a326dba`; it
passes alone on both, and both execute the same number of instructions on it.
