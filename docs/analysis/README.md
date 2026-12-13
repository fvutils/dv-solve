# dvs-analyze: what a constraint problem's solution space looks like

`dvs-analyze` reads a problem in dv-solve's text form and writes a JSON file
(format `dv-solve-analysis`, version 1) that says, for that problem:

- the range each random variable can take, and the gaps inside it;
- which variables are independent of each other (groups);
- how many solutions each group, and the whole problem, has;
- for each constraint, whether it can hold and whether it can fail
  (a hard constraint that can never fail is redundant; a soft one that can
  never hold is dead).

The format is specified in [results_schema.md](results_schema.md); the
machine-checkable schema is `src/dv_solve/schemas/analysis-results-v1.schema.json`.

## Running it

```
dvs-analyze problem.dvs --segments 64 -o out.json
```

| option | meaning |
|---|---|
| `problem` | the problem file in text form; `-` reads stdin |
| `-o, --output` | output file (default: stdout) |
| `--mode hull\|shave\|exact` | how ranges are found: propagation only, propagation plus bound shaving, or bisection with solves (default `exact`) |
| `--segments N` | also report reachable intervals, splitting each range into N equal segments (default 0: none) |
| `--max-restarts N` | restart budget per solver call (0: none; default 1000) |
| `--time-limit-ms N` | time budget per solver call (0: none) |
| `--enum-limit N` | largest group counted exactly by enumeration (default 4096) |
| `--no-constraints` | skip the per-constraint can-hold / can-fail checks |
| `--cross X,Y` | report the joint domain of `X` and `Y`: bin edges, each cell reachable / unreachable / unknown, unreachable boxes, `x+y` / `y-x` ranges, sampler hits and exact counts per cell (repeatable; `--cross auto`: every pair of variables linked by a hard constraint) |
| `--samples N` | sampler draws binned into the cross cells (default 256; 0: none) |

From Python: `from dv_solve.analysis import analyze`; `analyze(text, ...)`
returns the same document as a dict (see `analyze` in
`src/dv_solve/analysis.py` for its arguments).

## How far to trust each result

Every result is sound and carries a `precision`:

- `exact`: the true answer.
- `over`: a sound superset: the true range lies inside the reported one,
  and a count is an upper bound. You get this when a budget runs out, or
  when a group is too large to enumerate.
- `unknown`: nothing could be established; ignore that result's values.

Variables over 64 bits, and whatever is linked to them, come out `unknown`
with `"reason": "wide"`; the rest of the problem is still analysed (see
"Variables over 64 bits" in [results_schema.md](results_schema.md)).

A value reported unreachable is unreachable. Intervals are only as fine as
the segments asked for: a segment is kept if any value in it is reachable,
so a gap narrower than one segment does not show.

## Example

[examples/packet.dvs](examples/packet.dvs) has `len inside {[1:512]}` with a
gap that excludes `16 <= len < 64`. With `--segments 64`, the result
[examples/packet.json](examples/packet.json) reports `len` in `[1, 512]`
(exact), and intervals `[1, 16]` and `[57, 512]`: the gap shows at the
granularity of 8 values that 64 segments give.
