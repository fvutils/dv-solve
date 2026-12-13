# Analysis results format (version 1)

The file `dvs-analyze` writes: what dv-solve found out about the *space* of
one constraint problem -- reachable ranges, independent groups, solution
counts, which constraints can hold or fail. It is layer 4 ("analysis
results") of the shared formats in the rand-coverage analysis-engine design.
The JSON Schema is `src/dv_solve/schemas/analysis-results-v1.schema.json`; an
example is under `docs/analysis/examples/`.

## Rules

- **Sound.** A reported range or interval contains every value the variable
  takes in any solution. A value, segment or constraint outcome reported
  unreachable really is. When a budget runs out the result is wider
  (`over`) or `unknown`, never wrong.
- **Precision** on every result: `exact` (what is reported is the true
  answer), `over` (a sound superset; for a count, an upper bound) or
  `unknown` (nothing could be established; the other fields of that result
  are absent or must not be used).
- **Unknown keys are ignored.** Readers skip keys they do not know, so later
  versions can add fields (cells, masses, witnesses, cores, call sites)
  without a version bump. A change in the meaning of an existing key bumps
  `version`.
- **Integers.** A value is a JSON integer when its magnitude is below 2^53,
  and a decimal string (`"18446744073709551615"`) otherwise. Readers accept
  both forms everywhere a value appears. Signed variables report signed
  values (`-128`), unsigned ones unsigned.
- **Staleness.** `problemHash` is the sha256 of the canonical text form
  (the problem parsed and written again by `dvs_problem_write_text`), as
  `"sha256:<hex>"`. A reader that holds the problem recomputes it and
  ignores the results, with a warning, if it differs.

## Top level

| key | type | meaning |
|---|---|---|
| `format` | `"dv-solve-analysis"` | fixed |
| `version` | `1` | format version |
| `problemHash` | string | `"sha256:<hex>"` of the canonical text form |
| `tool` | `{name, version}` | e.g. `{"name": "dv-solve", "version": "0.7.0"}` |
| `budget` | object | limits the analyses ran under (below) |
| `vars` | array | one entry per random variable (below) |
| `groups` | array | independent groups (below) |
| `constraints` | array | constraint-level reachability (below) |
| `count` | count | solutions of the whole problem |

`budget`: `{maxRestarts, timeLimitMs, segments, enumLimit}` -- each optional;
`maxRestarts`/`timeLimitMs` per solver call, `segments` the N equal
sub-ranges asked for, `enumLimit` the largest group counted by enumeration.

The top level describes one problem (one call site). A file for many call
sites is a later extension: `callsites: [{id, problemHash, vars, groups,
constraints, count}]`, each entry with the same keys as a version-1 top
level.

## `vars[]`

| key | type | meaning |
|---|---|---|
| `name` | string | the text-form name (bars and escapes removed) |
| `id` | integer | variable id in the problem |
| `width` | integer | bits |
| `signed` | bool | |
| `lo`, `hi` | value | reachable range, inclusive; absent if `unknown` |
| `precision` | precision | of `lo`/`hi` |
| `mode` | `"hull"`\|`"shave"`\|`"exact"` | how `lo`/`hi` were found |
| `intervals` | `[[lo, hi], ...]` | optional: sorted, disjoint reachable ranges (segments merged), inclusive |
| `intervalsPrecision` | precision | of `intervals`: `exact` when every segment was decided, `over` when some came back unknown (kept as reachable) |
| `values` | `[v, ...]` | optional: every reachable value, for small domains; `exact` only |
| `knownBits` | `{mask, value}` | optional: bits fixed in every solution (mask bit 1 = known), from propagation; values as above, unsigned |
| `group` | integer | index into `groups` |
| `count` | count | optional: number of distinct values the variable takes |
| `reason` | string | optional, with `unknown`: why. `"wide"`: the variable is over 64 bits, or linked to one (see below) |

`intervals` are only as fine as the segments asked for: a segment is kept
if *some* value in it is reachable, so a gap narrower than a segment is not
shown. With `intervalsPrecision: exact`, every listed interval's end
segments hold a solution, and every dropped segment holds none.

State (non-random) variables are not listed in `vars`; results hold for
any state value (the union over states), which is sound.

**Variables over 64 bits.** The range analyses take variables up to 64
bits. A wider variable, and every variable and constraint linked to it
(through constraints, other items, or shared `%N` nodes, transitively), is
reported `unknown` with `reason: "wide"`: such variables have no `group`,
such constraints no `canHold`/`canFail`, and the problem `count` is
`unknown`. Everything else is analysed as usual. That is exact because the
two parts share no variable, once a bit-blast check shows the wide part has
a solution. If that check finds none, the problem is UNSAT (`count` 0, and
every other constraint `canHold`/`canFail` false). If it cannot decide (the
wide part has a `unique` or `source`, or the engine gives up), the rest is
reported as an upper bound: `exact` becomes `over`, and claims that
something is reachable (`canHold`/`canFail` true, `reachable` cells) are
dropped.

## `groups[]`

| key | type | meaning |
|---|---|---|
| `vars` | `[name, ...]` | random variables that share constraints, transitively |
| `constraints` | `[id, ...]` | constraints over those variables |
| `count` | count | solutions of this group alone |

Variables in different groups are independent: any solution of one group
combines with any solution of another.

## `constraints[]`

| key | type | meaning |
|---|---|---|
| `id` | string | `"c<id>"` from the text form's `(id N)`, else `"#<k>"`, the k-th constraint in text order |
| `soft` | bool | |
| `file`, `line`, `source` | | optional, from the text form's metadata |
| `canHold` | bool | some solution of the other hard constraints satisfies it |
| `canFail` | bool | some solution of the other hard constraints violates it; `false` means it is implied (redundant) |
| `precision` | precision | `exact`, or `unknown` (then `canHold`/`canFail` are absent or individually missing) |
| `reason` | string | optional, with `unknown`: `"wide"` when the constraint reads a variable over 64 bits, or one linked to it |

"The other hard constraints" means: all hard constraints except this one;
soft constraints are left out. A hard constraint with `canHold: false`
makes the problem UNSAT. A soft constraint with `canHold: false` is never
honoured.

## `count`

`{value?, log2?, precision}`: `value` the number of solutions (a value as
above), `log2` its base-2 logarithm when it is too large to be useful
exactly. At least one of the two is present unless `precision` is
`unknown`. `over` means an upper bound. The problem count is the product of
the group counts (precision: the weakest of them).

Reserved, not produced yet: count precision `lower` (a lower bound) and
precision `approx` (an estimate with no bound). Readers that meet them treat
the count as not exact.

## `crosses[]`

Optional. The joint domain of 2-3 variables, for binning a coverage cross
when constraints link them. One entry per cross asked for (or per linked
pair found).

| key | type | meaning |
|---|---|---|
| `vars` | `[name, ...]` | 2 or 3 variables; the order of `cells[].bins` |
| `coupled` | bool | optional: some `derived` range is strictly tighter than the per-variable ranges imply |
| `edges` | `{name: [e0, ..., ek]}` | per variable, sorted; bin `i` is `[e_i, e_{i+1} - 1]` (so `ek` is the variable's `hi` + 1) |
| `nSamples` | integer | optional: draws in the sampling pass that `hits` count |
| `cells` | array | one per bin combination (below) |
| `forbidden` | array | unreachable cells, compressed (below) |
| `derived` | array | ranges of `x+y` / `y-x` (below) |

Edges come from the constraints' constants and from exact breakpoints
(bounds of one variable with the other held to a bin), never from samples,
so they do not move between runs or under unrelated constraint edits.

`cells[]`: `{bins, status, witness?, count?, countPrecision?, hits?,
blockingConstraints?}`.

- `bins`: one bin index per variable, in `vars` order.
- `status`: `reachable` (a solution of all hard constraints has these
  variables in this cell; `witness` gives their values), `unreachable`
  (no solution does: the constraints and the cell are UNSAT) or `unknown`
  (the budget ran out). `reachable` says only that *some* value in the cell
  is reachable, never that every one is.
- `count` / `countPrecision`: solutions with the variables in this cell,
  when the group is small enough to enumerate (`exact`).
- `hits`: how many of the `nSamples` draws fell in this cell. This is the
  sampler's distribution, not a uniform one.
- `blockingConstraints`: reserved (constraint ids that make the cell
  unreachable); not produced yet.

An unreachable cell is a **finding** (dead intent or over-constraint) for
review. Whether to turn it into `ignore_bins` is the consumer's choice.

`forbidden[]`: `{bins: {name: [first, last]}}` -- the unreachable cells as
maximal boxes of bin indices, inclusive. A variable left out of `bins`
means every bin of it.

`derived[]`: `{expr, lo?, hi?, precision, impliedLo?, impliedHi?, on?,
off?}` -- `expr` is `"x+y"` or `"y-x"` over two of `vars`, evaluated one
bit wider than the variables (no wrap). `lo`/`hi` its reachable range;
`impliedLo`/`impliedHi` the range the per-variable ranges alone allow;
`on` the reachable border values (`lo`, `hi`), `off` the unreachable
values just outside them (`lo - 1`, `hi + 1`) that the implied range still
allows -- a test of the border hits both.

## Mapping to Verilator's `bounds.json` (design.md §5.3)

A reader for `bounds.json` can read this file with a thin adapter:

| `bounds.json` | here |
|---|---|
| `format` `"verilator-constraint-bounds"` | `format` `"dv-solve-analysis"`; accept both |
| `modelHash` | `problemHash` (hash of the dv-solve text form the fork emitted) |
| `tool` | `tool` |
| `callsites[].id` | one file per call site today (the fork's problem file name); `callsites` later |
| `callsites[].assumptions` | not produced: state is unconstrained (union over states) |
| `vars[].id` | `vars[].name` (the fork names text-form variables after SV fields) |
| `vars[].lo/hi/intervals/precision` | same keys; `heuristic` is never produced |
| `vars[].values` | `values` |
| `predicates[].canBeTrue/canBeFalse` | `constraints[].canHold/canFail`, at constraint level only; predicate (subexpression) level needs stable guard ids and is later |
| `cutPoints` | not produced |

The adapter's other job: accept a value given as a decimal string.
