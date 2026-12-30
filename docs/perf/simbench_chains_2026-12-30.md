# simbench chain benches: first results (2026-12-30)

Eight benches for walks through a fixed table with dead ends, the kind of problem
0.11.0 speeds up in `bench/seqgen` and `bench/mesh_route`. Those two call dv-solve
directly; these are plain SystemVerilog, so they go through a simulator.

## Results

ms per `randomize()`, N=20, seed 1. Verilator 5.055 devel (v5.054-182), xezim 0.11.3,
system z3. **Rough figures:** a shared 4-core host with two or three runs at a time.

| Bench | Verilator + dv-solve | Verilator + z3 | xezim |
|---|---|---|---|
| scenario.fsm_walk | 80 | 11 | 34 |
| scenario.hdr_chain | 678 | 8 | 4.5 |
| array.table_walk | 30 | 28 | over 50 s for the run |
| scenario.mesh_route | 199 | 17 | 595 |
| scenario.fsm_walk_large | 29 | over 55 s | over 55 s |
| scenario.hdr_chain_large | 19 (answers barely vary, see 3) | over 55 s | 94 |
| array.table_walk_large | 851 | over 55 s | over 55 s |
| scenario.mesh_route_large | 1082 | over 55 s | over 55 s |

"Over" is a run of 30 calls, build included, stopped at that time. Every run that
finished had no failed call and no check error. VCS, Xcelium and Questa were not run.

## Findings

All dv-solve runs used `+verilator+rand+sampler+solver`; each run's solver log says
`; sampler: solver`.

1. **0.11.0 is no faster than 0.10.0 here,** on the session replays, the in-process
   replay or the large benches. Verilator declares an array logic (QF_ABV), and
   dv-solve sends that to its bit-blast engine (`DV_LOG`: `route: bitblast ... logic=1`).
   The chain passes are in the CDCL compile (`dvs_compile.c`). Forcing CDCL
   (`--engine=cdcl`) does not bring the gain either: 0.10.0 / 0.11.0 took, in ms per call,
   fsm_walk 22 / 14, hdr_chain 6 / 7, fsm_walk_large 1202 / 1282, hdr_chain_large
   590 / 687 (8 calls, one run). So the chains are probably not recognised in the form
   Verilator writes them; that has not been traced.
2. **The time on the small hdr_chain is the enumerating sampler** (`_enumsamp` in
   `dvs_bbsolver.c`), by stack samples. It lists every solution for a uniform draw,
   again for each call through the pipe. With CDCL forced, hdr_chain drops from about
   540 to 7 ms and fsm_walk from 82 to 14, with 8 distinct answers in 8 calls.
   With Verilator's own sampler they take about 5 and 7 ms, but table_walk and
   mesh_route then do not finish 20 calls in 12 s.
3. **On hdr_chain_large dv-solve hardly varies its answers:** 3 distinct in 20 calls, of
   57,599 solutions, the same on 0.10.0. The enumerating sampler declines, and the
   model comes from the SAT solver. Its 19 ms is therefore not a win. fsm_walk_large
   gave 19 distinct in 20, and table_walk_large 20 in 20.
4. **Verilator cannot index a non-rand array with a rand variable in a constraint:**
   it sends the solver a plain value in place of the array, and `randomize()` returns
   0 with z3 as well. The table benches use a rand array pinned to its values.
5. **xezim 0.11.3 can break a constraint:** `foreach (v[i]) (p == i) -> q == v[i]; q == 4;`
   over a constant `v` returned success with p=7, where v[7] is 0. No bench uses this form.

## Cost for the nightly

At N=200 the eight add roughly 10 minutes to each Verilator + dv-solve variant. On
xezim up to four may run into the harness's 600 s limit, about 40 minutes more. The
nightly takes about 14 minutes today and its job limit is 180.
