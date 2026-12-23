# dv-solve 0.11.0: release notes for the maintainer

Written 2026-12-23. Everything is in local commits on `main`, on top of
a326dba (0.10.0). Nothing has been pushed, tagged or published.

"0.10.0" below is a clean build of a326dba, and "0.11.0" is this branch. Both
are Release builds, timed on the same host with one process running at a time.

## Summary

- Long sequences of dependent steps (routes through a mesh, state machines,
  header chains) solve much faster. Several cases that gave up or were killed
  now finish in under 0.1 s of solving. Recognising the chains costs some
  compile time (see "Compile time").
- Ordinary problems run at the same speed as in 0.10.0, except for the small
  slowdowns under "Remaining slowdowns".
- The suites that can run here pass, apart from one test that also stalls on
  0.10.0 (see "Not run or not measured"). New C code has only been compiled by the
  Linux host compiler: check CI on the other platforms before tagging.

## What is in it

- New constraint `expr_reach` (`dvs_builder_expr_reach` in C): layers of
  variables are a walk over a labelled graph. Hard or soft, on both engines.
- Array selects and if/else chains over constant tables, chains of them, and
  chains of alike constraints over a few small variables are recognised and
  solved as such walks. No change to the problem is needed.
- Fixed: an array select over 32- to 64-bit elements could give wrong models.
- Fixed: `dvs_solver_add_reach` beside soft constraints could refuse a solvable
  problem or give a wrong UNSAT.
- `validate_model` now checks array selects.

## What users must know

- **The problem image format goes from 8 to 9.** The library that writes an
  image and the one that runs it must be rebuilt together. A problem built by a
  0.10.0 writer is refused, so rebuild whatever links the writer library.
- Values for a given seed can differ from 0.10.0's.

## Push and tag

The commits are the 8 from e3adb4b to bd55329 ("Release 0.11.0"), plus the one
that adds this file. Tag the **final HEAD** of `main`, not bd55329. The version
in `src/dv_solve/__version__.py` is 0.11.0 in both.

```sh
cd /packets/fvutils/dv-solve-mesh
git status --short                  # only mesh_route_bench_2026-12-15{,.tar.gz}
git fetch origin
git log --oneline main..origin/main # must print nothing
git push origin main
# wait for CI on main to pass on every platform, then:
git tag -a v0.11.0 -m "dv-solve 0.11.0" main
git push origin v0.11.0
```

- `origin` is a private Forgejo host, but the PyPI publish
  job is a GitHub workflow (`.github/workflows/wheels.yml`). This clone has no
  GitHub remote, and **how commits and tags get from `origin` to GitHub is not
  known here**. If nothing mirrors them, push `main` and the tag to GitHub too.
- When tag `v0.11.0` reaches GitHub, the workflow builds every wheel and then
  publishes to PyPI. It first checks that the tag matches the version, and that
  `https://dvkit.org/.well-known/release-authority.json` names GitHub as the
  release path for this repo. PyPI never lets a version be reused.
- On GitHub, `test.yml` runs on a push to `main` and covers Linux, macOS and
  Windows. `wheels.yml` can be started by hand (`workflow_dispatch`) on `main`;
  that builds the wheels without publishing.
- Local tags stop at v0.9.0. Whether v0.10.0 was tagged on a remote was not
  checked.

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

Run on 90309ce, the last commit before the work was split into the current
commits. After it, only comments, docs, example files and the version changed.

| Suite | Result |
|---|---|
| Unit | 2504 passed, 5 skipped, 1 failed; the failure is fixed (below) |
| Soft and learning unit files | 83 passed |
| ctest | 58 of 58 |
| Formal (85 files, z3 5.5.0) | 9396 passed, 117 skipped, 12 expected failures, 0 failed |

- The unit failure was `test_stack_recursion`: a new recursive function,
  `_fc_vals`, was missing from its list of bounded ones. Its depth is capped at
  64, so it was added. That file then passed; the whole suite was not rerun.
- After the release commits, `test_table_reach`, `test_factor_chains`,
  `test_soft_lcg`, `test_doc_pages` and `test_analysis_cli` were rerun: passed.
- The reasons for the formal suite's skips were not looked at.
- With the old system z3 (4.8.12), 22 formal tests fail, on 0.10.0 as well. Use
  the z3 in `packages/python/bin`.

Package: the sdist and an x86_64 Linux wheel were built offline from bd55329
with the host compiler. In a clean environment the wheel passes
`tests/wheel_smoke.py` and `tests/unit/test_reach_node.py` (24 tests).

## Performance against 0.10.0

### The repo's own suites (final code)

| Suite | 0.10.0 | 0.11.0 | Ratio |
|---|---|---|---|
| swizzle | 1710.8 ms | 1713.3 ms | 1.001 |
| fixtures (98 files) | 133.0 ms | 135.7 ms | 1.020 |
| api | 25.3 ms | 25.3 ms | 0.998 |
| field | | | 1.000 |
| simbench, 35 benches, sum per call | 1145 us | 1159 us | 1.012 (geomean 1.010) |

The worst fixture was 1.11x (`t_constraint_unsat`, 0.48 to 0.53 ms). All 116
simbench sessions were replayed on the code just before the last change to the
chain pass (f27a07a): geomean 1.005, with the same quality figures on all 116.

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

1000:64, measured earlier (910068a). Four rows of 0.4 seed 2 (hdr:impl,
hdr:case, desc:sel, desc:ite) were rerun after the next changes to the chain
pass, with similar results. **None were rerun after the last one, f27a07a**:

| Problem | 0.4, seeds 1 / 2 / 3 | 0.7, seeds 1 / 2 / 3 |
|---|---|---|
| hdr:impl | gave up at 26 -> 0.68 / 0.166 -> 0.228 / 0.150 -> 0.194 | 7.53 -> 0.118 / gave up at 13.5 -> 0.064 / 4.50 -> 0.208 |
| hdr:case | 0.239 -> 0.291 / 2.56 -> 0.25 / 0.200 -> 0.168 | 0.300 -> 0.064 / 18.0 -> 0.026 / 1.32 -> 0.126 |
| fsm:ite | 11.2 -> 0.081 / killed at 42 -> 0.069 / killed at 22 -> 0.074 | 0.651 -> 0.026 / 1.95 -> 0.068 / 2.04 -> 0.029 |
| fsm:impl | 1.87 -> 1.97 / 17.3 -> 17.5 / 4.58 -> 4.31 | 0.064 -> 0.065 / 0.065 -> 0.062 / 0.042 -> 0.041 |
| desc:sel | 1.68 -> 0.015 / 1.62 -> 0.019 / 1.69 -> 0.016 | 1.66 -> 0.015 / 1.61 -> 0.019 / 1.73 -> 0.016 |
| desc:ite | 0.208 -> 0.207 / 0.223 -> 0.223 / 0.223 -> 0.228 | 0.206 -> 0.209 / 0.223 -> 0.224 / 0.225 -> 0.226 |
| desc:impl | 0.314 -> 0.326 / 0.591 -> 0.594 / 1.62 -> 1.66 | 0.305 -> 0.309 / 0.601 -> 0.627 / 1.59 -> 1.58 |

- roster:impl is equal on all sizes.
- Three hdr rows are slower, by 0.04 to 0.06 s. For hdr:impl 0.4 seed 2 this
  looks like a lucky solver seed: in 0.11.0 with the chain pass off, that seed
  takes 0.22 s and four others 0.66 to 1.67 s; with it on, all five take 0.26
  to 0.46 s. The other two were not looked at.

#### Compile time

The tables above leave out compile time. Compile + solve in s at 1000:64
(910068a, one run each):

| Problem | 0.10.0 | 0.11.0 |
|---|---|---|
| fsm:ite 0.4, seed 1 | 12.1 | 1.50 |
| fsm:ite 0.7, seeds 1 / 2 / 3 | 1.49 / 2.82 / 2.93 | 1.47 / 1.50 / 1.49 |
| hdr:impl 0.4, seeds 2 / 3 | 0.33 / 0.32 | 0.67 / 0.64 |
| hdr:case 0.4, seeds 1 / 3 | 0.47 / 0.42 | 0.75 / 0.62 |
| desc:ite 0.4, seeds 1 / 2 / 3 | 0.40 / 0.42 / 0.43 | 0.73 / 0.73 / 0.74 |

Later changes cut the work of the chain pass. desc:ite 0.4 seed 2 then took
0.58 s against 0.47 s in 0.10.0. For hdr:impl 0.4 seed 2 the pass itself takes
about 17 ms. The other rows were not measured again.

### Mesh routes (`bench/mesh_route`)

Default mode, final code, one run each, killed after 4 s. Solve time in s.

| Encoding | 0.10.0 | 0.11.0 |
|---|---|---|
| pin (9 instances) | cannot compile 8; wrong path on x1_c1r2l1d1 | all 9 right |
| pinite: l12, split, x3 | 2.12, 0.326, 2.11 | below 0.001 |
| pinite: p2_g2, p4_g2, p4_g4, x4 | gives up | at most 0.003 |
| const: l12, x3 | 0.076, 0.075 | 0.007, 0.006 |
| const: x4 | gives up | 0.041 |
| const: p2_g2, p4_g2, p4_g4 | gives up | gives up |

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
| simbench control.soft_override_with | 12.4 -> 13.7 us per call, about 1.1x | not looked at |
| simbench control.soft_relaxation | 15.0 -> 16.2 us, 1.08x | not looked at |
| simbench rand_mode | 3.6 -> 3.9 us, 1.08x | runs spread 3.6-5.1 us, may be noise |
| seqgen desc:ite 1000:64 | about 60 ms more compile than with the chain pass off | the pass looks, finds no chain |

`DVS_FC_OFF=1` in the environment turns off the general chain pass and
`DVS_TC_OFF=1` the table one. Both are internal debugging switches.

## Not run or not measured

- End-to-end simulation time against 0.10.0. The simbench figures replay
  captured solver sessions, without the simulator. The two `riscv/` capture
  benches were not run.
- After the last change to the chain pass (f27a07a): seqgen 1000:64, the other
  81 simbench benches, and mesh routes in the lcg and fair modes.
- `test_arrange`: one test, `test_tree_kinds_agree_with_the_oracle`, does not
  finish, on 0.10.0 either. The file was left out of the final run; its other
  tests passed earlier on the merged code.
- `test_dist_quality`, `test_e2e`, `test_partitioner`: they need scipy or
  zuspec.be, which are not installed here.
- Wheels for manylinux, aarch64, macOS and Windows. The new C code has not been
  compiled with clang or MSVC.

## Backup branches

Three local branches keep earlier states. No released code needs them; whether
to delete them is the maintainer's choice.

- `wip-batches-1-3`: the work on 0.9.0, before the rebase.
- `pre-0.11-backup`: 1c3ee24 (release 0.9.0), where `main` was before the rebase.
- `pre-split-backup`: 90309ce, the tested history before it was split into
  tidy commits. The intermediate commits named above (910068a, f27a07a) are
  only on this branch.
