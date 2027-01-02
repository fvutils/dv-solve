# dv-solve 0.11.0: release notes for the maintainer

Written 2026-12-23, updated 2026-12-30. On top of a326dba (0.10.0). The solver work
is on `main`, up to daec069. The tag `v0.11.0` publishes it (see "Releasing").

"0.10.0" below is a clean build of a326dba, and "0.11.0" is this work. Both
are Release builds, timed on the same host with one process running at a time.

## Summary

- Long sequences of dependent steps (routes through a mesh, state machines,
  header chains) solve much faster. Several cases that gave up or were killed
  now finish in under 0.1 s of solving. Recognising the chains costs some
  compile time (see "Compile time"). **This is for problems built through the
  dv-solve API. It has not been seen for constraints that come from Verilator**
  (see "Through Verilator").
- Ordinary problems run at the same speed as in 0.10.0, except for the small
  slowdowns under "Remaining slowdowns".
- On problems with variables over 32 bits, solving is about 9% faster on
  average and compiling about 3 to 5% slower (see "Wide variables").
- Every suite that can run here passes. On daec069 the GitHub tests pass on Linux
  x86_64 and arm64, macOS arm64 and Windows, and all the wheels build.
- There is no macOS Intel wheel any more.

## What is in it

- New constraint `expr_reach` (`dvs_builder_expr_reach` in C): layers of
  variables are a walk over a labelled graph. Hard or soft, on both engines.
  Variables may be up to 64 bits wide, or 63 bits in a soft one: a wider one is
  refused with an error.

- Array selects and if/else chains over constant tables, chains of them, and
  chains of alike constraints over a few small variables are recognised and
  solved as such walks. No change to the problem is needed.
- Fixed: an array select over 32- to 64-bit elements could give wrong models.
  0.10.0 gave wrong values on 116 of 720 generated wide problems; 0.11.0 on none.

- Fixed: `dvs_solver_add_reach` beside soft constraints could refuse a solvable
  problem or give a wrong UNSAT.
- `validate_model` now checks array selects.

## What users must know

- **The problem image format goes from 8 to 9.** The library that writes an
  image and the one that runs it must be rebuilt together. A problem built by a
  0.10.0 writer is refused, so rebuild whatever links the writer library.
- Values for a given seed can differ from 0.10.0's.
- **macOS on Intel is no longer supported.** 0.10.0 is the last version with a wheel
  for it. No source package is published on PyPI, so a plain `pip install dv-solve`
  on an Intel Mac stays on 0.10.0, and asking for 0.11.0 finds nothing to install.
  Wheels remain for macOS arm64, Linux x86_64 and aarch64, and Windows x64.

## Through Verilator

Eight SystemVerilog chain benches (FSM, header stack, table and mesh walks) run at
about the same speed on 0.10.0 and 0.11.0 through `dv-solve-smt2`, with
`+verilator+rand+sampler+solver` on. Nothing got slower, but the chain gains do not
show:

- Verilator declares an array logic, and dv-solve sends that to its bit-blast engine.
  The chain recognition is in the CDCL engine's compile step.
- Forcing CDCL (`--engine=cdcl`) gives no clear gain either. Why has not been traced.
- On one of the benches (a 24-step header stack) the answers barely vary: 3 distinct in
  20 calls, of 57599 solutions. 0.10.0 does the same.

The benches and the figures are on the branch `simbench-chains`, in
`docs/perf/simbench_chains_2026-12-30.md`.

## Releasing

The solver work reached `main` at daec069 through GitHub pull request 10. The tag
publishes to PyPI and cannot be undone:

```sh
cd /packets/fvutils/dv-solve-mesh
git fetch origin
git status -sb                      # main level with origin/main
git tag -a v0.11.0 -m "dv-solve 0.11.0" main
git push origin v0.11.0
git push https://github.com/fvutils/dv-solve v0.11.0
```

- **Tag:** use the final HEAD of `main`, not bd55329 ("Release 0.11.0"), because
  fixes came after it. The version is 0.11.0 in both. `origin` is the Forgejo repo,
  mirrored to GitHub within about 5 minutes; the last command does nothing if the
  mirror was faster.
- **Publishing:** tag `v0.11.0` on GitHub builds every wheel and publishes to
  PyPI, if the tag matches the version and the release authority file on
  dvkit.org names GitHub (it did on 2026-12-30). PyPI never lets a version be reused.
- **Later changes:** test them on a side branch with a pull request, then
  fast-forward `main` by pushing it to `origin`. GitHub's merge button can make a
  commit that `origin` does not have.

### What CI can prove

| Check | Runs on | Proves |
|---|---|---|
| Forgejo Test | any pushed branch | Linux x86_64: all suites and the step-checker build |
| Forgejo CI | any pushed branch | no internal host names; no new publisher |
| GitHub Test | pull request, `main` | the same suites on Linux x86_64, Linux arm64, macOS arm64; on Windows the build, a C test and the unit suite |
| GitHub Build wheels | pull request, tag | every wheel builds; published only from a tag |

One check can be red for a reason that 0.10.0 already has:

- **The nightly soundness campaign** can report a `protocol` failure:
  `ctx.pin()` sometimes refuses a legal value, and the next solve then ignores
  the pin. It turned up in 5 of about 17900 problems, and 0.10.0 does the same
  on each of them. A nightly run tries many more problems than that, so expect it
  to be red with or without this work.

The Windows unit suite was red on 0.10.0 as well: one case of
`test_tree_kinds_agree_with_the_oracle` takes minutes, over the job's 300 s limit,
which ended the whole run at 6%. That case is now a test of its own, skipped on
Windows. The first full run there (7453436) had 1966 passes and 4 failures, all in
the tests: a path written with `/`, and three uses of `problem_smt2`, which is
POSIX only.

On 0.10.0 the macOS job was also cancelled once, because GitHub had no runner
free. Rerun it if that happens.

## Rebase onto 0.10.0

| File | Conflict | Resolution |
|---|---|---|
| `dvs_search.c` (5 places) | both sides fixed stale learning after soft changes | kept 0.10.0's `_forget_learnt`, dropped our `_soft_set_changed` |
| `dvs_compile.c` | `_value_to_var` split in two; array select equality | our lookup code moved into `_value_to_var_x`; kept our 64-bit equality and 0.10.0's `_rel_note_eq` |
| `dvs_ctx.h` | new fields on both sides | kept both |
| `dvs_image.c` | enum checks and format version | kept both checks; format 9 is ours |

Three problems that merged without a conflict were found and fixed:

- `dvs_bbsolver.c`: 0.10.0 renamed a recursive helper that our code calls.
- `_factor_chains` logged wall-clock time, which 0.10.0 forbids. It now logs
  work steps.
- Reach propagation did not count toward 0.10.0's work limits. On one test
  problem a 200 ms limit stopped after 0.48 s; it now stops after 0.07 s.

## Tests

On 211ac12, the last commit that changes code: unit suite (without `test_arrange`)
2679 passed, 5 skipped, 0 failed; the other tests of `test_arrange` pass; ctest 58
of 58; formal 9396 passed, 0 failed; soundness campaign 168 problems, no failure.
It also builds with clang 18: ctest passes there too (tried on 666846f).

The table is for 28c878e, before that. One test failed there: it lists
every recursive function, and two new, bounded ones were missing. The next commit
adds them.

| Suite | Result |
|---|---|
| Unit (all but 3 files, see the end) | 2706 passed, 5 skipped, 0 failed |
| `test_arrange` tree test, one process per case | 400 of 400 cases |
| ctest | 58 of 58 |
| Formal (85 files, z3 5.5.0) | 9396 passed, 121 skipped, 12 expected failures, 0 failed |
| Learning stress, with the step checker | 26 of 26 |
| Soundness campaign, 9 short runs, 5 of them with the step checker | 2263 problems, no failure |

- The unit count includes the 50 other tests of `test_arrange`.
- The same campaign on bf1ed86 ran 3073 problems with 1 failure, the `ctx.pin()` one
  above. A longer one on 8e74ca1 ran 14848 problems: 4 `ctx.pin()` failures and one
  60 s timeout on a 64-bit multiply. 0.10.0 does the same on all five.
- About 11000 more generated problems tested the new features with wide
  variables against z3 on 8e74ca1 and 6f38d0c. They led to the two fixes in
  6f38d0c. No hard constraint was ever broken. Two faults that 0.10.0 also has
  remain: a soft array select is never enforced, and now and then a soft
  constraint that could hold is dropped.
- Most formal skips are problems with nothing for that test to check.
- With the old system z3 (4.8.12), 22 formal tests fail, on 0.10.0 as well. Use
  the z3 in `packages/python/bin`.

Package: the sdist and an x86_64 Linux wheel were built offline from bd55329
with the host compiler. In a clean environment the wheel passes
`tests/wheel_smoke.py` and `tests/unit/test_reach_node.py` (24 tests).

## Performance against 0.10.0

### The repo's own suites

| Suite | 0.10.0 | 0.11.0 | Ratio |
|---|---|---|---|
| swizzle | 1648.6 ms | 1659.1 ms | 1.006 |
| fixtures (98 files), 4 runs | 117-119 ms | 118-119 ms | 0.994-1.004 |
| api | 24.8 ms | 24.7 ms | 0.999 |
| field | | | 0.997 |
| simbench, all 116 benches, sum per call | 62.2 ms | 62.1 ms | 0.998 (geomean 1.003) |

The first four are on bf1ed86. On 28c878e swizzle is 1.010 and fixtures 1.011, with
other work running on the host. simbench is on 6f38d0c, the commit before it, with
the same quality figures as 0.10.0 on all 116; the benches that bf1ed86 speeds up
were timed again (see "Remaining slowdowns").

### Sequences (`bench/seqgen`)

First-solve time in seconds, one run each, every answer checked. Compile time
is not included. Sizes are values : steps : dead fraction.

200:48:0.7, on the code just before f27a07a. After f27a07a the three seeds were
rerun: the gains held and the other rows were equal.

| Problem | Seed 1 | Seed 2 | Seed 3 |
|---|---|---|---|
| hdr:impl | 0.802 -> 0.003 | 0.065 -> 0.013 | 0.022 -> 0.012 |
| hdr:case | 0.622 -> 0.003 | 0.111 -> 0.010 | 0.015 -> 0.008 |
| fsm:ite | 0.099 -> 0.007 | 0.051 -> 0.003 | 0.052 -> 0.003 |
| fsm:impl | 0.0062 -> 0.0063 | 0.0059 -> 0.0061 | 0.0039 -> 0.0042 |
| desc:sel | 0.134 -> 0.117 | 0.256 -> 0.257 | 0.117 -> 0.117 |
| desc:ite | 0.191 -> 0.185 | 0.132 -> 0.133 | 0.176 -> 0.174 |

1000:64, on 6f38d0c. bf1ed86 does not change which chains are found:

| Problem | 0.4, seeds 1 / 2 / 3 | 0.7, seeds 1 / 2 / 3 |
|---|---|---|
| hdr:impl | gave up at 16.6 -> 0.764 / 0.187 -> 0.312 / 0.196 -> 0.230 | 7.66 -> 0.150 / gave up at 14.0 -> 0.102 / 5.15 -> 0.253 |
| hdr:case | 0.262 -> 0.312 / 2.77 -> 0.267 / 0.221 -> 0.183 | 0.362 -> 0.074 / 21.3 -> 0.035 / 1.44 -> 0.132 |
| fsm:ite | 13.1 -> 0.096 / killed at 22 -> 0.101 / killed at 22 -> 0.064 | 0.834 -> 0.038 / 2.20 -> 0.089 / 2.48 -> 0.047 |
| fsm:impl | 2.52 -> 2.39 / 22.7 -> 25.9 / 4.71 -> 4.87 | 0.091 -> 0.096 / 0.086 -> 0.087 / 0.047 -> 0.066 |
| desc:sel | 1.86 -> 0.016 / 1.70 -> 0.019 / 1.56 -> 0.016 | 2.16 -> 0.016 / 1.91 -> 0.019 / 2.06 -> 0.016 |
| desc:ite | 0.212 -> 0.213 / 0.225 -> 0.226 / 0.225 -> 0.226 | 0.223 -> 0.237 / 0.229 -> 0.232 / 0.245 -> 0.249 |
| desc:impl | 0.406 -> 0.344 / 0.633 -> 0.645 / 1.60 -> 1.62 | 0.410 -> 0.404 / 0.692 -> 0.714 / 1.88 -> 1.94 |

- roster:impl is equal on all sizes.
- Three hdr rows are slower, by 0.04 to 0.07 s in reruns: hdr:impl 0.4 seeds 2
  and 3, and hdr:case 0.4 seed 1. The cause is the chain pass: with it off, the
  time goes back.
- fsm:impl 0.7 seed 3 was equal in four reruns. fsm:impl 0.4 seed 2 varies from
  18.9 to 26.6 s on 0.10.0 alone. 0.11.0 was the slower one in each of three
  pairs, so a few percent is possible there.

#### Compile time

The tables above leave out compile time. Compile + solve in s at 1000:64
(6f38d0c; the hdr rows are the best of four runs):

| Problem | 0.10.0 | 0.11.0 |
|---|---|---|
| fsm:ite 0.7, seeds 1 / 2 / 3 | 1.85 / 3.15 / 3.49 | 1.60 / 1.59 / 1.62 |
| hdr:impl 0.4, seeds 2 / 3 | 0.40 / 0.42 | 0.49 / 0.51 |
| hdr:case 0.4, seed 1 | 0.54 | 0.65 |
| desc:ite | 0.42 | 0.55 |

### Wide variables

720 generated problems (28c878e): array selects, if/else and implication chains,
table walks and guarded constraints, on variables of 33 to 64 bits or tied to
variables of 65 to 128 bits. They are small, mostly 5 to 150 us to compile. Every
model was checked. The second set has other seeds, 90 of its 120 new.

| 0.11.0 / 0.10.0 | First set | Second set |
|---|---|---|
| Problems with wrong values | 116 -> 0 | 113 -> 0 |
| Solve, average | 0.91x | 0.93x |
| Solve, table walks | 0.57x | 0.63x |
| Solve, chains of selects | 0.86x | 0.87x |
| Compile, average | 1.03x | 1.05x |
| Compile, implication chains | 1.09x | 1.11x |
| Compile, guarded constraints | 1.09x | 1.10x |

- The averages are geometric means. Solve times leave out the problems that
  0.10.0 gets wrong.
- Before 28c878e, implication chains took 1.2-1.4x to compile. Where a chain is
  really found, it is still about 1.3x, 5 to 6 us more. A try at fewer hash steps and
  allocations gained nothing measurable, so this is left.
- 28c878e finds the same chains as before, except for 1 in 3000 random problems, where
  an optional extra chain is no longer added. The answers are the same on all.
- Two table walks of the second set took 12.3 ms to compile instead of 0.05-0.11 ms.
  Fixed in 211ac12: both now take under 0.04 ms. An if/else chain on a 16-bit variable became a table of 65536 rows,
  because a bound on the variable was not applied until after the table was built.
  Bounds now come first, and a large table with few arms is not built. Table walks on
  33 to 64 bits, whose variables now get a table at all, solve at about 0.6x the time
  of the commit before (9 problems).
- Apart from those two, on 28c878e, the worst compile is about 2.5x (24 to 60 us).
- One problem of the second set solves 2.3 times slower (0.40 to 0.94 ms).
- One problem that 0.10.0 proved to have no solution is now given up on. Another
  went from given up to solved.
- The repo's wide corpus (116 files) is level. A set of larger generated files
  is 1.03x (measured on 6f38d0c).
- Selects and chains directly on variables over 64 bits are refused by the API in
  both versions; `dv-solve-smt2` solves them.

### Mesh routes (`bench/mesh_route`)

Default mode, one run each, on f27a07a. Solve time in s.

| Encoding | 0.10.0 | 0.11.0 |
|---|---|---|
| pin (9 instances) | cannot compile 8; wrong path on x1_c1r2l1d1 | all 9 right |
| pinite: l12, split, x3 | 2.12, 0.326, 2.11 | below 0.001 |
| pinite: p2_g2, p4_g2, p4_g4, x4 | gives up | at most 0.003 |
| const: l12, x3 | 0.076, 0.075 | 0.007, 0.006 |
| const: x4 | gives up | 0.041 |
| const: p2_g2, p4_g2, p4_g4 | gives up | gives up |

All four modes (default, lcg, fair, fair with lcg) were run on 6f38d0c, killed
after 4 to 22 s. pin and pinite are right on all 9 instances in every mode,
within 0.011 s. const p2_g2, p4_g2 and p4_g4 gain nothing: both versions solve
them only with lcg, in the same time.

The cause of 0.10.0's wrong path was not looked at.

### Slowdowns found and fixed on the way

The rebased code was at first slower than 0.10.0 on some small problems. The
chain pass was spending time on constraints that could never form a chain.

| Case | At worst | Now |
|---|---|---|
| swizzle order_chain (3 benches) | 42x | 1.00-1.01x |
| swizzle dep_range | 6.2x | 1.015x |
| implicationchain8.smt2 | 3.3x | about 1.1x |
| simbench dist.randc_enum | 2.05x | 1.05x |
| seqgen fsm:impl 200:48:0.7 seed 1 | 1.9x | 1.0x |

### Remaining slowdowns

| Case | 0.10.0 -> 0.11.0 | Cause |
|---|---|---|
| simbench control.soft_override_with | 12.6 -> 13.3 us per call, 1.06x | about half is the chain pass |
| simbench control.soft_relaxation | 15.2 -> 15.8 us, 1.04x | about half is the chain pass |
| simbench dist.dist_mixed | 53.9 -> 56.5 us, 1.05x | mostly the table and chain passes |
| simbench dist.randc_enum | 7.7 -> 8.0 us, 1.04x | not looked at |
| seqgen desc:ite 1000:64 | about 0.13 s more compile | the pass looks, finds no chain |
| wide implication chains | 1.1x compile; 1.3x, 5-6 us, where a chain is found | the chain pass |

`DVS_FC_OFF=1` in the environment turns off the general chain pass and
`DVS_TC_OFF=1` the table one. Both are internal debugging switches.

## Not run or not measured

- End-to-end simulation time against 0.10.0. The simbench figures replay
  captured solver sessions, without the simulator. The two `riscv/` capture
  benches were not run.
- On 28c878e: the full seqgen and mesh tables, and simbench. A sample of seqgen (12
  runs) and mesh `reach` is level with the commit before it. Mesh `pin` is 5-12%
  slower on two sizes, with the new chain pass on or off. On the smaller one the
  solver's hot functions run exactly the same number of instructions, so this looks
  like code placement.
- On bf1ed86 itself: seqgen, mesh routes, and the simbench benches it was not
  meant to change. It gave the same answers and chains as 6f38d0c on 3500
  generated problems.

- `test_dist_quality`, `test_e2e`, `test_partitioner`: they need scipy or
  zuspec.be, which are not installed here.
- On 211ac12: the seqgen and mesh tables, simbench and the repo's perf suites. A
  sample of 70 wide problems was timed against 0.10.0 and the commit before.
- gcc's `-Wpedantic -Wvla` finds no kind of
  non-standard code in it that 0.10.0 does not have.

## Backup branches

Three local branches keep earlier states. No released code needs them; whether
to delete them is the maintainer's choice.

- `wip-batches-1-3`: the work on 0.9.0, before the rebase.
- `pre-0.11-backup`: 1c3ee24 (release 0.9.0), where `main` was before the rebase.
- `pre-split-backup`: 90309ce, the tested history before it was split into
  tidy commits. The intermediate commits named above (910068a, f27a07a) are
  only on this branch.
