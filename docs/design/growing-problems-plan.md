# Growing problems: plan and status

Design: `growing-problems-design.md`. This file is the status page. A fresh
session picks up from here.

| Step | What | Status |
|---|---|---|
| R1 | `prop_reach` in C: fire, explainer, solver-API constructor (`dvs_solver_add_reach`), Python binding (`SolveCtx.add_reach`) | done: `src/c/dvs_reach.c`; C API page |
| R2 | Harness: exhaustive small-graph cases; step-checker build passes | done in Python (`tests/unit/test_reach.py`: brute force + side constraints that force learning; clean under `build-check/`, and a broken explainer is caught 85 times). C harness rows: todo |
| R3 | Graph enumeration (`dvs_solver_enumerate`, projected) | done: `src/c/dvs_enumerate.c`, `SolveCtx.enumerate`, `tests/unit/test_enumerate.py` |
| R4 | dv-solve-level benchmark: power models as raw problems (per-step guarded encoding, with and without `prop_reach`), depth 4..32. **Decision point** | done: `bench/reach/power_chain.py`; results below. Decision: go |
| R5 | be-bc: state chains through the chain encoding; replace `_chain_probe` for state reads | done: be-bc `interp/state_chain.py` plans on `add_reach`, edges by `enumerate`; pssc `test_bc_infer_state_chain.py` |
| R6 | Hard cases, pssc `bench/infer_hard/`, and refinement | done: 9 models pass 3/3 seeds (`bench/infer_hard/run_hard.sh`) |
| G1 | Optional groups, templates, open demands (Stage A). Steps G1a-d in `scenario-shapes-design.md` §8 | G1a done |
| G4 | Buffer and stream demands on templates; retire the hidden-node tree. Steps G4a-d in `scenario-shapes-design.md` §8 | todo |
| G5 | Precedence, disjunctive and cumulative propagators | todo |
| G0b | The learn-then-plain portfolio as a solve option | todo |
| G7 | rt-eng: chains and templates from the image | todo |

## Status notes

- 2026-12-01: G1a done: `dvs_solver_add_constraint_guarded` /
  `SolveCtx.add_constraint(guard=)` (groups: members wait for presence 1,
  pinned to lo when absent; presence tried 0 first). Tests
  `tests/unit/test_add_guarded.py`; bench `bench/guarded_tree.py`; per-solve cost `bench/piece_overhead.py`. Findings
  and the piecewise-scaling requirement in `scenario-shapes-design.md` §6:
  LCG required; one context caps at 65,535 propagators (`uint16_t prop_id`),
  ~7k instances, so growth (G1c/d) and the cut points are mandatory. Next:
  G1b (templates, instantiate in C).
- 2026-12-01: G1/G4 designed in `scenario-shapes-design.md` (shapes =
  templates per inferable action type; dv-solve arranges instances to meet
  demands; bc builds actions from the scenario shape). Open questions §9.

- 2026-11-30: Design revised. The reach propagator replaces the table
  constraint as the core of state chains.
- 2026-11-30: R1, R2, R4 done. R4 (`bench/reach/power_chain.py`, 3 seeds,
  median; `steps` = per-step encoding alone at the exact horizon, `ladder` =
  `steps` growing H 4, 8, 16, ... from below, `reach` = `steps` + reach):

  | model | depth | steps | ladder | reach |
  |---|---|---|---|---|
  | 4 domains, levels 0..5 | 20 | 0.14 s | 0.27 s | 0.009 s |
  | 8 domains, levels 0..3 | 16 | 9.2 s | 9.2 s | 0.055 s |
  | 8 domains, levels 0..3 | 24 | 10.3 s | 14.5 s | 0.10 s |
  | 6 domains, levels 0..7 | 30 | 10.6 s | 11.0 s | 0.16 s |
  | 6 domains, levels 0..7 | 42 | 10.7 s | 23.8 s | 0.46 s |

  The chain-with-skips encoding alone already beats bc's probe search by two
  orders of magnitude on the report's model: bc's 32 s at depth 16 came from
  its encoding, not from the solver. On bigger state spaces only reach stays
  flat. Horizon slack (H = distance + 12) costs reach about 2x.
- 2026-11-30: R3 done. Fixed in it: the forbidding clause watched the
  projected variables as given, but a variable the compile made an alias
  (`o.d1 == i.d1`) is never assigned, so the clause never fired and the
  same row came back until the propagator table was full (300 s, then -1, on
  the per-domain power model's `d0_up`). It now watches representatives, as
  `dvs_reach.c` does, and is queued when added (`test_a_projected_alias`).
