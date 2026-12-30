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
| scenario.hdr_chain_large | 19 | over 55 s | 94 |
| array.table_walk_large | 851 | over 55 s | over 55 s |
| scenario.mesh_route_large | 1082 | over 55 s | over 55 s |

"Over" is a run of 30 calls, build included, stopped at that time. Every run that
finished had no failed call and no check error. VCS, Xcelium and Questa were not run.

## Findings

1. **0.11.0 is no faster than 0.10.0 here.** On identical solver sessions of the
   small benches (6 check-sats), 0.10.0 / 0.11.0 took, in ms: table_walk 138 / 151,
   fsm_walk 401 / 397, mesh_route 984 / 993, hdr_chain 2658 / 2633. The in-process
   replay (`bench_vlt_replay`, `api-cache`) is level too, and so are the large benches
   through Verilator (3 calls). So it is not a regression, but the chain gains do not
   show for constraints that come from Verilator. The cause is not known yet.
2. **dv-solve is slower than z3 on three of the small benches,** by about 85x on
   hdr_chain, and slower on the small hdr_chain and fsm_walk than on the large ones.
   The samplers differ (dv-solve's own against Verilator's), so this is not a like for
   like comparison. In process, hdr_chain takes about 260 ms on a new context and
   0.7 ms on a reused one.
3. **Verilator cannot index a non-rand array with a rand variable in a constraint:**
   it sends the solver a plain value in place of the array, and `randomize()` returns
   0 with z3 as well. The table benches use a rand array pinned to its values.
4. **xezim 0.11.3 can break a constraint:** `foreach (v[i]) (p == i) -> q == v[i]; q == 4;`
   over a constant `v` returned success with p=7, where v[7] is 0. No bench uses this form.

## Cost for the nightly

At N=200 the eight add roughly 10 minutes to each Verilator + dv-solve variant. On
xezim up to four may run into the harness's 600 s limit, about 40 minutes more. The
nightly takes about 14 minutes today and its job limit is 180.
