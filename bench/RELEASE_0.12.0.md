# dv-solve 0.12.0: release notes for the maintainer

Draft, written 2027-01-01. On top of 0.11.0. **Not released yet:** the version in
`src/dv_solve/__version__.py` is still 0.11.0, and the number 0.12.0 is provisional.

## Summary

- The last three of the reported GitHub issues (#3, #4, #5) are fixed. Two of them
  were wrong answers.
- No change to the C or Python API, or to the problem image format (still 9).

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

Issues #2 (64-bit unsigned comparison), #6 (pin against a soft constraint) and #7
(`dist` with `$countones`), and the `$countones` half of #5, were already fixed
in 0.10.0. They now have regression tests.

## What users must know

- A problem that relied on one of the wrong answers above changes its result:
  an unsat can become sat, and the reverse for a problem with no variables.

## Known wrong answers, not fixed

All are in `docs/solver_bug_backlog.md`, and 0.10.0 has them too.

- **B107:** a range test whose computed limit is wider than the value, such as
  `x inside {[y : y+8-1]}` on bytes with `int` constants, can be unsat when there
  is a solution. Written as two comparisons it is right.
- **B145:** `expr_sum` with a variable result is wrong when its 64-bit bounds
  overflow.
- **B144:** a soft `expr_sum` or soft `$countones` is ignored.

## Tests

- `tests/unit/test_github_issues.py`: each issue's own example and variants.
- `tests/unit/test_backlog_recheck.py`: nine older backlog entries, rechecked. The
  B107 cases are expected failures.
- `test_cast_sweep` in `tests/unit/test_sv_width_semantics.py`: random casts
  against the reference evaluator.

## Releasing

Set `BASE` in `src/dv_solve/__version__.py`, then follow "Releasing" in
`bench/RELEASE_0.11.0.md` with the new number.
