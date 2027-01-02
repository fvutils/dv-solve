# dv-solve 0.12.0: release notes for the maintainer

Draft, written 2027-01-01. On top of 0.11.0. **Not released yet:** the version in
`src/dv_solve/__version__.py` is still 0.11.0, and the number 0.12.0 is provisional.

## Summary

- The last three of the reported GitHub issues (#3, #4, #5) are fixed. Two of them
  were wrong answers.
- New C calls say why a `randomize()` failed: which constraints conflict, and
  what range the rest leave a variable. The problem image format is still 9.
- Soft sums, soft `$countones` and other soft constraints that were silently
  ignored now count, and seven more wrong answers are fixed.

## New in the C API

Only additions; the Python API is unchanged.

- `dvs_explain_unsat`, and `dvs_explain_unsat_parts` for several objects solved
  together: the separate conflicts behind a `DVS_RANDOMIZE_UNSAT`, as constraint
  ids. Ids count the calls of `dvs_builder_add_constraint` from 1;
  `dvs_handle_n_constraints` gives how many there are.
- `dvs_explain_range`: the values some of the constraints leave a variable.
- `DVS_RANDOMIZE_GAVE_UP` (-5): the search ran out of its budget. That was
  `DVS_RANDOMIZE_ERROR` (-1) before.
- `DVS_HAS_EXPLAIN` is defined when `dv_solve.h` has all of these.

## Fixed

- **#4, wrong answers: a cast lost its width inside a larger expression.**
  `cast(a + b, 8) == 4` with `a >= 10` on two bytes was reported unsolvable, and
  related cases returned a model that breaks the constraint. Casts and typed
  division now keep their own width wherever they are used.
- **Shift amounts had the same fault**, found while fixing #4: a computed amount
  could lose its wrap (`x >> (a + b)`, bit-blast engine) or its sign
  (`x << (s / -3)`, both engines).
- **#3, wrong answer: a problem with no variables ignored its constraints.** A
  false constant constraint is now unsat when it is compiled, added later or
  solved through a handle. A soft one is dropped.
- **#5: `expr_sum` with a constant result did not compile on the CDCL engine.** It
  does now. If the summands' magnitudes add up to 2^62 or more, CDCL still reports
  it as not compiled; the default engine choice solves it by bit-blasting.

- **Soft constraints ignored (B144):** a soft or guarded sum, `$countones`,
  `$clog2` or array select, and a soft expression over 64 bits, could be left
  out without a word.
- **Sums over 64-bit variables (B145, B147):** `r == a + b`, or a sum with an
  unsigned 64-bit term, could be unsat when there is a solution.
- **Conditions (B146, B148):** a negative value, or an unsigned 64-bit one, used
  as a condition could be read wrongly.
- **B149:** `x != K` was not enforced for an unsigned 64-bit `x` and K >= 2^63.
- **B150:** a `dist` entry with a bound or weight over 64 bits was never drawn.
- A signed `dist` or comparison at the end of the variable's range did not compile.

Faster: a tight range over an add of bit slices (10 s to 26 us a call in the
worst case seen), and an expression written more than once, which is now compiled
once.

Issues #2 (64-bit unsigned comparison), #6 (pin against a soft constraint) and #7
(`dist` with `$countones`), and the `$countones` half of #5, were already fixed
in 0.10.0. They now have regression tests.

## What users must know

- A problem that relied on one of the wrong answers above changes its result:
  an unsat can become sat, and the reverse for a problem with no variables.
- Code that tests for `DVS_RANDOMIZE_ERROR` to catch a search that gave up must
  also test for `DVS_RANDOMIZE_GAVE_UP`.
- A problem that holds the same expression twice may draw other values for a
  seed than 0.11.0 did.

## Known wrong answer, not fixed

It is in `docs/solver_bug_backlog.md`, and 0.10.0 has it too.

- **B107:** a range test whose computed limit is wider than the value, such as
  `x inside {[y : y+8-1]}` on bytes with `int` constants, can be unsat when there
  is a solution. Written as two comparisons it is right.

## Tests

- `tests/unit/test_github_issues.py`: each issue's own example and variants.
- `tests/unit/test_backlog_recheck.py`: nine older backlog entries, rechecked. The
  B107 cases are expected failures.
- `tests/c/test_explain.c`, `tests/c/test_constraint_ids.c`: the new calls.
- `tests/unit/test_cdcl_guarded_forms.py`, `tests/unit/test_dist_wide_entries.py`:
  soft and guarded forms and wide `dist` entries, against brute force.
- `test_cast_sweep` in `tests/unit/test_sv_width_semantics.py`: random casts
  against the reference evaluator.

## Releasing

Set `BASE` in `src/dv_solve/__version__.py`, then follow "Releasing" in
`bench/RELEASE_0.11.0.md` with the new number.
