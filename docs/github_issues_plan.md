# GitHub issues #2 to #7: plan and status

Reports: https://github.com/fvutils/dv-solve/issues (filed against `2f38d1d`).
Tests: `tests/unit/test_github_issues.py`. An open defect is marked
xfail(strict); the fix removes the mark. Checked at v0.10.0 (2026-12-25).

| Issue | At v0.10.0 |
|---|---|
| #2 u64 with bit 63 set against a narrower operand | resolved |
| #3 no variables: constraints ignored | **open** |
| #4 `expr_cast` false UNSAT, also a wrong model | **open** |
| #5 constant result | `$countones` resolved, `expr_sum` **open** on CDCL |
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
- [ ] **2. #3.** `_solver_compile_body`, `src/c/dvs_compile.c` (about line
  6896), returns 0 when `n_vars == 0`, before it reads any constraint. A false
  constant constraint must be unsat, as it is with one variable declared. Also
  check a constant false soft constraint (still SAT), and a variable-free
  problem on a handle (`dvs_randomize`) and through
  `dvs_solver_add_constraint`.
- [ ] **3. #5, `expr_sum` with a constant result on CDCL.** `$countones`
  already takes one; do the same for sum. Today only AUTO's move to bit-blast
  solves it, so it fails on a `dvs_solver_create()` context and with a soft
  constraint or a solve order.
- [ ] **4. Backlog.** In `docs/solver_bug_backlog.md`, B15, B17, B23, B30,
  B102, B105, B107, B108 and B110 are marked open but did not reproduce on one
  or a few cases each. For each: run the entry's own repro and close variants;
  if it holds, add a test where none exists and mark it fixed; if not, leave
  it open and say what still fails. Add entries for #3, #4 and #5. B106
  still fails: leave it open.
- [ ] **5. Finish.** Full `tests/unit` and `ctest`, compared with the same
  run on `a326dba`; list any failure that was there before.

Not in scope: B2, B3, B4, B20, B69, B106, B130, B135, B136.

## Status

Step 1 done; steps 2 to 5 are left.

Two tests fail in `tests/unit` for a reason outside this repo:
`test_e2e.py::TestE2E::test_implication_constraint[native]` and
`test_if_else_constraint[native]` (`ImplicationConstraint` of the installed
zuspec package has no `then_body`). Not yet compared with `a326dba`.
