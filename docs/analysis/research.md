# Prior work on domain sizing and solution counting

Survey done 2026-12-11 to check that the analysis plan (`plan.md`) uses the
most relevant prior work. Three research subagents covered (1) model counting,
(2) domain and bound estimation in CP/SAT/abstract interpretation, and (3)
hardware-verification work on constrained-random spaces. Each agent reported
checking its URLs online. I did not re-check them, and the paper years are
the agents' (a "~" year is estimated).

## Verdict

The plan's algorithms are standard and sound:

| Plan step | Equivalent in the literature |
|---|---|
| HULL | Root propagation over a product of intervals and known bits |
| SHAVE | Shaving / SAC / 3B |
| EXACT | Optimization-based bound tightening (OBBT) by binary search |
| SEGMENTS | The NVIDIA over-constraint flow (sub-range cover properties) |

The plan misses four things:

1. **It throws away witnesses.** Every SAT probe returns a full model. That
   model proves some bounds are reached, some segments are reachable, and
   some constraints can fail, all without another solve. OBBT and backbone
   algorithms rely on this. It is the cheapest large saving available.
2. **Counting is only exact or a crude upper bound.** Hashing-based
   approximate counting (ApproxMC / word-level hashing) gives (ε,δ) estimates
   and MBound lower bounds. Both use only SAT probes plus added hash
   constraints, which dv-solve can already express.
3. **It gives no sampling-distribution information.** The verification
   literature agrees that a bin can be *reachable* and still practically
   never *drawn*. Propagation/CDCL samplers are far from uniform. Reachability,
   uniform probability (count share) and sampled probability (dry-run
   histogram) are three separate facts. Blind-spot classification needs all
   three.
4. **Known bits are only those propagation finds.** Exact fixed bits are a
   backbone problem. Witness filtering plus chunked UNSAT calls solve it
   cheaply.

## Adopt into the current plan (low cost, fits existing steps)

1. **Shared witness pool per group** (B3, B4, B6, B7).
   - Keep every SAT witness from every probe.
   - A bound reached by some witness is exact with no probe, and binary
     search starts from the witnessed min/max.
   - A segment containing a witness value is SAT.
   - A witness where constraint c is false proves `canFail`; one where c is
     true proves `canHold`.
   - Sources: "trivial filtering" in Gleixner et al., *Three enhancements for
     optimization-based bound tightening*, J. Glob. Optim. 2017
     ([link](https://link.springer.com/article/10.1007/s10898-016-0450-4),
     [preprint](https://optimization-online.org/wp-content/uploads/2016/03/5356.pdf)),
     and model filtering in backbone algorithms (Janota, Lynce,
     Marques-Silva, [preprint](https://sat.inesc-id.pt/~mikolas/bb-aicom-preprint.pdf)).
2. **Witness-grow-block for segments** (B4).
   - Take a witness value v. Binary-search outward for the largest
     contiguous reachable interval around v, block it, and repeat.
   - Cost scales with #intervals × log W instead of #segments. Equal-width
     segments can still be reported as a view on top.
   - Monniaux's lazy projection by model enumeration, CAV'10
     ([pdf](http://www-verimag.imag.fr/~monniaux/biblio/Monniaux_CAV10.pdf)).
   - Caveat: "reachable interval" here means every probed value in it is
     reachable only if grown value by value. Growing with range probes
     (`lo<=x<=hi` SAT) gives the hull of reachable values, not a gap-free
     interval. Keep the precision rules in `results_schema.md` honest about
     which one is reported.
3. **Chunked backbone for known bits** (B1/B3 extension).
   - Candidates are the bits HULL leaves unknown. Drop any bit seen with
     both values in the witness pool.
   - Then ask "can any of these k bits flip?". UNSAT fixes all k in one
     call.
   - Sources: MiniBones ([github](https://github.com/MikolasJanota/minibones)),
     CadiBack SAT'23
     ([pdf](https://drops.dagstuhl.de/storage/00lipics/lipics-vol271-sat2023/LIPIcs.SAT.2023.3/LIPIcs.SAT.2023.3.pdf)).
4. **Box-partition count bounds** (B6, replaces the product-of-ranges bound).
   - Split a group's space into boxes using the segment machinery.
   - Upper bound: sum the sizes of the boxes that are not UNSAT.
   - Lower bound: sum the sizes of boxes that are wholly valid, shown by
     UNSAT of (box ∧ ¬constraints).
   - Both bounds tighten as the budget grows. This adds a `lower` count.
   - Source: qCoral, which uses interval propagation to make boxes and then
     samples within each box
     ([pdf](https://ntrs.nasa.gov/api/citations/20150000116/downloads/20150000116.pdf)).
5. **Simulation-first pruning** (B4).
   - Run a short sampling pass first and mark every segment it hits SAT.
   - SAT-check only the rest.
   - NVIDIA reported about 2× faster turnaround with this on a 15K-variable
     generator: Ouyang et al., *Discover Over-Constraints by Leveraging
     Formal Tool*
     ([pdf](https://dvcon-proceedings.org/wp-content/uploads/1053-Discover-Over-Constraints-by-Leveraging-Formal-Tool.pdf)).
     That is the closest prior art to this whole plan.

## Later work (outside this plan's scope; schema should leave room)

6. **Approximate (ε,δ) counting with word-level hashing**, done natively on
   dv-solve probes.
   - Hash: `(a·x+b) mod p < cell`, a linear constraint dv-solve can already
     express. Watch for overflow on 64-bit variables.
   - Count each cell with bounded enumeration.
   - MBound gives a cheap probabilistic lower bound from the same code.
   - Sources:
     - ApproxMC ([github](https://github.com/meelgroup/approxmc))
     - SMTApproxMC, word-level hashing, AAAI'16 ([arXiv](https://arxiv.org/abs/1511.07663))
     - pact, projected bit-vector counting on cvc5, DAC'25
       ([github](https://github.com/meelgroup/pact), [arXiv](https://arxiv.org/abs/2507.18612))
     - MBound, AAAI'06 ([pdf](https://www.cs.cornell.edu/~sabhar/publications/xorCountingAAAI06.pdf))
   - The plan currently excludes this ("No hashing-based approximate
     counting"). It is the main thing to add next. It needs a new precision
     value (`approx`, with ε and δ).
7. **Sampling dry-run histograms per bin/interval.**
   - Report `p_sampled` (with n and a confidence interval), `p_uniform =
     count/group_count`, `skew`, and `expected_draws_to_hit`.
   - Evidence that sampling is non-uniform:
     - Kitchen & Kuehlmann show that interval-propagation sampling skews
       values by more than 10× even on y1+y2≤101 (thesis,
       [pdf](https://escholarship.org/content/qt6gp3z1t0/qt6gp3z1t0_noSplash_6015bd575ee998ff1061aeb1ae201de9.pdf)).
     - The PyVSC/dv-solve post reports that relational constraints are still
       non-uniform
       ([blog](https://bitsbytesgates.com/blog/revisiting-pyvsc-where-we-stand/)).
   - The schema already reserves sampling dry-runs for later. The fields
     above are what to put there.
8. **Weighted counts and `solve…before` semantics.**
   - Yuan et al. weight each BDD node bottom-up, and a value's probability
     is then a ratio of weights. *A Framework for Constrained Functional
     Verification*, ICCAD'03
     ([pdf](https://www.cs.york.ac.uk/rts/docs/SIGDA-Compendium-1994-2004/papers/2003/iccad03/pdffiles/03a_2.pdf)).
   - Rich (Mentor, DVCon) shows that under `solve x before y`, x is uniform
     over the values it can take, while plain SV semantics are uniform over
     solutions
     ([pdf](https://dvcon-proceedings.org/wp-content/uploads/systemverilog-constraints-appreciating-what-you-forgot-in-school-to-get-better-results.pdf)).
   - So the *intended* per-value probability can be computed exactly from
     per-value counts plus the ordering. A dry run then measures how far the
     solver departs from it.
9. **Per-bin explanation of unreachability** (minimal unsatisfiable core
   over constraint ids). NVIDIA's Systematic Constraint Relaxation (DVCon US
   2022 best paper,
   [link](https://dvcon-proceedings.org/document/systematic-constraint-relaxation-scr-hunting-for-over-constrained-stimulus-us-paper/))
   and the Ouyang flow both treat this as the useful output. It needs the
   UNSAT-core work that `plan.md` defers.
10. **Coverage-driven `dist` suggestions.** Per-bin solution mass gives the
    weights that equalize the bins (Teplitsky, Metodi, Azaria, *Coverage
    Driven Distribution*, Cadence, DVCon
    [pdf](https://dvcon-proceedings.org/wp-content/uploads/coverage-driven-distribution-of-constrained-random-stimuli.pdf);
    GuidedSampler FMCAD'19
    [pdf](https://people.eecs.berkeley.edu/~ksen/papers/guidedsampler.pdf)).
    The schema should emit an `exclude`/`illegal` hint for unreachable bins.
    Questa CoverCheck does the same (Mahmoud, DVCon
    [pdf](https://dvcon-proceedings.org/wp-content/uploads/static-checking-for-correctness-of-functional-coverage-models-paper.pdf)).
11. **Cross-bin reachability and mass** for multi-variable coverpoints
    (Ouyang).

## Smaller refinements (worth considering, not urgent)

- **EXACT by MSB-first bit search instead of binary search (OBV-BS).**
  - Same worst case of W calls.
  - It skips any bit the current model already satisfies.
  - It needs only assumptions, not checkpoint/restore.
  - Signed variables go through an "attractor".
  - Nadel & Ryvchin, TACAS'16
    ([link](https://link.springer.com/chapter/10.1007/978-3-662-49674-9_53));
    pseudocode in Trentin & Sebastiani ([arXiv](https://arxiv.org/pdf/1905.02838)).
  - The witness pool gets most of the same benefit with no new code path.
- **CID (constructive interval disjunction)** between HULL and SHAVE.
  - Slice one variable and propagate each slice.
  - Take the hull over *all* variables.
  - A failed slice is a proven hole, so segments get cheap gaps.
  - No SAT calls. Trombettoni & Chabert, CP'07
    ([pdf](https://www.lirmm.fr/~trombetton/publis/cid_cp_2007.pdf)).
- **Cheaper, tighter HULL.**
  - Reduce interval and known-bits information against each other until
    nothing changes.
  - The eBPF tnum domain is proven sound and optimal for add/sub
    (Vishwanathan et al., CGO'22, [arXiv](https://arxiv.org/abs/2105.05398)).
  - Wrapped intervals handle mixed signedness (Navas et al., APLAS'12,
    [pdf](https://jorgenavas.github.io/papers/wrapped-intervals-aplas12.pdf)).
  - Strided intervals handle `x % 4 == 0`.
- **Exact counters as a test oracle.**
  - Ganak is exact projected #SAT, MIT licensed. It won MCC 2024 and 2025
    ([github](https://github.com/meelgroup/ganak)).
  - Bit-blast a group and count it with Ganak, to check counts beyond what
    brute force reaches.
  - It is a dev/test tool, not a runtime dependency.
- **Purely linear groups.**
  - Counting lattice points is exact: barvinok
    ([site](https://barvinok.sourceforge.io/)). It is GPL and needs NTL, so
    it can only be optional.
  - Ge & Biere CP'24 give volume-based upper/lower bounds
    ([pdf](https://drops.dagstuhl.de/storage/00lipics/lipics-vol307-cp2024/LIPIcs.CP.2024.13/LIPIcs.CP.2024.13.pdf)).
  - Only worth it if real problems turn out to be mostly linear.

## Not worth it

- **Octagons or polyhedra for bounds:** EXACT already captures relational
  precision with SAT.
- **General quantifier elimination** (Omega test, Cooper's method): it
  covers only linear arithmetic and can blow up exponentially.
- **Belief propagation / EMBP / counting-based-search densities** used as
  bounds:
  - They are unsound and may not converge.
  - Their only valid use would be as a cheap `estimate`, and dry-run
    histograms do that job better.
- **Full all-SAT enumeration** past the small-group case.
- **sharpSAT-TD / d4 / DPMC:** Ganak beats them.
- **ABC, LattE:** academic code, GPL, and LattE is unmaintained.
- **BDD counting as the main engine:** it blows up on arithmetic.
  Enumeration already covers tiny groups.

## Suggested schema headroom (`results_schema.md`)

- Precision: add `approx` (with `epsilon`, `delta`) next to
  `exact|over|unknown`.
- Counts: add an optional `lower` bound next to `value`/`log2`.
- Per interval: optional `count`, and later `pUniform`, `pSampled`,
  `nSamples`.
- Per unreachable interval or bin: reserve `blockingConstraints`.

Unknown keys are already ignored, so none of this needs to be in v1. But the
names should be chosen now so v1 consumers don't collide with them.

## Multi-variable (joint) domains for crosses

Added 2026-12-11 after a second round of research: two agents, one on joint
domain approximation and one on how verification handles crosses of
correlated variables.

**The problem.** When constraints link variables (`x < y`, `addr + len <=
LIMIT`, `mode == A -> len inside {...}`), crossing per-variable bins that were
chosen independently gives cells that can never be hit, or are tiny. Under
`x <= y`, the SV cross `with` filter drops 120 of 256 cells for 4-bit
variables (AMIQ example). We need:

- per-variable bin edges that suit a cross;
- reachability of each cross cell;
- (mostly estimated) mass of each cell.

### Soundness caveat: other variables

A cross cell B over (x, y) is *wholly feasible* only if ∀(x,y)∈B ∃z C holds,
where z is every other variable. That is a ∀∃ query, and one UNSAT check of
`B ∧ ¬C` does not answer it. What one SAT check *does* give soundly:

- `C ∧ B` UNSAT: the cell is **proven unreachable**, so emit `ignore_bins`.
- `C ∧ B` SAT, or a sampled solution falls in B: the cell is **reachable**,
  with a witness. This is exactly the question a coverage cross asks.
- Budget runs out: **unknown**.

So cells carry `unreachable | reachable | unknown`, not inner/outer. Full
inner pavings in the style of SIVIA (Jaulin & Walter,
[pdf](https://www.ensta-bretagne.fr/jaulin/paper_automatica93.pdf)) are only
cheap when C, after shaving, mentions just x and y.

### Prior art

- **IBM cross-product coverage.** A coverage model consists of attributes,
  values and **restrictions**, i.e. illegal combinations.
  - Grinwald et al. DAC'98, summarised in
    [US6356858](https://patents.google.com/patent/US6356858B1/en).
  - Lachish, Marcus, Ur, Ziv, *Hole Analysis for Functional Coverage Data*,
    DAC'02 ([pdf](https://www.cecs.uci.edu/~papers/compendium94-03/papers/2002/dac02/pdffiles/50_2.pdf)):
    - Restrictions are "the part of the model most difficult to define
      correctly".
    - Values can be grouped into named **partitions**.
    - Holes are reported as **projected subspaces** (`<v,*,*>`) rather than
      as lists of cells.
  - No IBM work *infers* restrictions automatically. They are written by
    hand and corrected from hole data. Inferring them is the gap dv-solve
    can fill.
  - Fine & Ziv, DAC'03
    ([pdf](https://citeseerx.ist.psu.edu/document?repid=rep1&type=pdf&doi=99eaaf84804f31eefbd78a5b42450efc84e8f9fb)):
    a Bayesian network estimates the probability of each cell, the closest
    prior art for cell mass.
- **NVIDIA NVRO** ([pdf](https://dvcon-proceedings.org/wp-content/uploads/1053-Discover-Over-Constraints-by-Leveraging-Formal-Tool.pdf)):
  - Constraints become a formal model.
  - Sub-ranges are covered by divide and conquer, with simulation pre-marking
    what was already hit.
  - It reports unreachable cross bins. The paper notes that its
    single-variable report "can only report the reachability of single
    variable states". That is the same gap the user raised.
- **Generating `ignore_bins` from constraints.**
  - Verification Gentleman calls `randomize(null)` for each (i, j)
    ([blog](https://blog.verificationgentleman.com/2015/05/23/keeping-constraints-and-covergroups-in-sync.html)),
    the same check per cell that dv-solve can do natively.
  - Questa CoverCheck proves bins unreachable formally.
  - UCIS 1.0 has a per-item "formally unreachable" flag
    ([spec](https://www.accellera.org/images/downloads/standards/ucis/UCIS_Version_1.0_Final_June-2012.pdf)).
- **Combinatorial testing with constraints.** Infeasible tuples leave the
  coverage goal and are kept as **minimum forbidden tuples**.
  - ACTS, Yu et al. ICST'15
    ([NIST](https://www.nist.gov/publications/constraint-handling-combinatorial-test-generation-using-forbidden-tuples)).
  - CASA ([Springer](https://link.springer.com/article/10.1007/s10664-010-9135-7)).
- **Domain testing.** White & Cohen, TSE'80
  ([S2](https://www.semanticscholar.org/paper/A-Domain-Strategy-for-Computer-Program-Testing-White-Cohen/51054bbefb44626a685523d892c542fc10510f35))
  put test points ON and just OFF each linear constraint *border*. For
  linked variables the interesting values lie on `y - x = 0/1` or
  `addr + len = LIMIT/LIMIT-1`, which per-variable edge bins miss.
- **Joint-shape methods** (from CP, abstract interpretation and probabilistic
  symbolic execution):
  - Staircase / slicing: the exact y-range within each x-segment. Sources:
    CID ([CP'07](https://link.springer.com/chapter/10.1007/978-3-540-74970-7_45))
    and qCoral boxes ([FSE'15](https://www.mateusborges.com/pdf/2015-fse.pdf)).
  - Template polyhedra / octagons computed by optimising fixed directions
    (Sankaranarayanan et al.
    [VMCAI'05](https://link.springer.com/chapter/10.1007/978-3-540-30579-8_2)).
  - Fourier–Motzkin / Omega projection and barvinok chambers, which are
    exact for linear groups but broken by bit operations and wraparound.
  - Database multidimensional histograms: MHIST
    ([VLDB'97](https://www.vldb.org/conf/1997/P486.PDF)), V-optimal
    ([VLDB'98](https://www.vldb.org/conf/1998/p275.pdf)) and STHoles. These
    supply split rules for refining cells.
- **Gaps.** No published method automatically chooses cross bin edges from
  constraints, derives coverpoints from them, or infers restrictions. Items
  2–4 below are new work, not established practice.

### Proposed approach (ranked)

1. **Per-cell status with witnesses, sampled first.**
   - Draw n solutions with dv-solve's own sampler and mark every cell they
     hit as `reachable`.
   - Run one budgeted SAT check of `C ∧ cell` only on cells no sample hit:
     UNSAT gives `unreachable` (`ignore_bins`), a timeout gives `unknown`.
   - Cost is at most #cells probes, and in practice far fewer.
   - Report unreachable regions compressed, as projected subspaces or
     minimal forbidden tuples (Lachish; ACTS). Emit a `with (...)`
     expression when the region is a simple relation.
2. **Bin edges from constraint borders, not equal splits.**
   - Edges come from the cut points already planned (constants compared
     against), plus breakpoints of the **staircase**: per x-segment, the
     exact (or propagation-only) bounds of y.
   - Snap equal-mass edges, i.e. quantiles of the samples, to those
     breakpoints so that most cells are wholly in or wholly out.
   - The staircase reuses EXACT bounds under a temporary `x ∈ segment`
     constraint. An empty slice is a whole column of unreachable cells.
3. **Coupling detection by "octagon by probes".**
   - Run the existing EXACT binary search on derived expressions `x+y` and
     `y−x`, at a wider width so they cannot overflow. That is about 4 extra
     optimisations per pair.
   - A tight bound on `y−x` (e.g. `x < y` gives `y−x ≥ 1`) or on `x+y`
     signals a linear link.
   - For such links, suggest a **derived coverpoint** (`y−x`,
     `addr+len`) with ON/OFF bins at the border (White & Cohen), instead of
     or alongside the raw cross.
   - This revises "octagons not worth it" above: octagons don't pay for
     bounds, but they do as a cheap coupling and shape signal.
4. **Conditional crosses for implications.**
   - For `mode == A -> len inside {...}`, bin `len` *per condition value*,
     not globally.
   - This is Ammann & Offutt's "can only combine with" restriction type
     ([slides](https://www.cs.cornell.edu/courses/cs5154/2021sp/resources/InputSpacePartitioning.pdf)).
   - It needs the guard / predicate ids that `plan.md` defers.
5. **Cell mass (estimate).**
   - Per-cell sample counts give the estimate.
   - Zero hits in n samples bounds p < 3/n at 95% confidence (rule of three),
     with Clopper–Pearson for the exact interval. That means "rare", not
     "unreachable", so step 1's SAT check decides.
   - Where a group is small, exact per-cell counts come from enumeration.
     Hashing-based counting (item 6 above) applies per cell once it exists.
6. **Adaptive quadtree refinement** (SIVIA-style, with propagation as a free
   contractor), budgeted. Use it only to resolve `unknown` cells left after
   steps 1–2, or for fine-resolution reachability maps.

**Not worth it here:**
- inner pavings when other variables are present (a ∀∃ query);
- barvinok as a dependency;
- polyhedra fixed-point domains;
- CAD;
- the convex hull of samples as a shape (holes make it misleading);
- overlapping-bucket histograms such as GENHIST (coverage bins must be
  disjoint).

### Schema headroom for crosses

Add a top-level `crosses` array. Per entry:

- `vars`, and the per-var `edges` used;
- `cells`: `{bins:[i,j], status: reachable|unreachable|unknown,
  witness?, count?, pSampled?, nSamples?}`;
- `forbidden`: compressed unreachable subspaces;
- `suggestedDerived`: e.g. `{expr: "y-x", lo, hi, precision}` from the
  octagon probes.

Rows for unreachable cells map onto UCIS's formally-unreachable flag and
onto SV `ignore_bins`/`illegal_bins`.

## Assessment: why is cross binning from constraints uncovered?

Written 2026-12-12. Is the gap there because the capability is useless,
because it is hard, or for some other reason? Mostly the last.

**It is not technically hard.** For 2–3 variables, every piece already
exists: per-cell SAT checks, exact bounds per slice, and min/max of a derived
expression. For pairs the cost is O(#cells + #segments·log W) probes. NVIDIA
built the formal version of this (NVRO). Commercial vendors patent nearby
ideas (Cadence US8904321, Synopsys US11983474). So the industry treats it as
engineering, and academia sees it as an application of known techniques, not
a result. That explains much of the empty literature on its own.

**Methodology argues against it.** The standard view is that coverage must
be *independent* of the generator. Coverage encodes the verification plan;
constraints encode what the generator can do.

- Coverage derived from constraints is circular. It measures the generator
  against itself.
- Applied naively, it does harm. Auto-emitting `ignore_bins` for
  unreachable cells hides exactly the over-constraint bugs coverage exists to
  find. Hole analysis relies on independence: a covered "illegal" cell signals
  a bug.
- This is probably the main reason vendors don't offer it as functional
  coverage.

The Verilator design (`design.md` "constraints capture intent") answers this
by *not* calling it functional coverage. It is stimulus-quality coverage:
does the generator exercise the distinctions its own author wrote down? Dead
cells are reported as constraint bugs, never silently excluded. That framing
holds up. But it makes three demands on this work:

- Unreachable cells must be findings, not exclusions.
- The result says nothing about whether the *design* is verified.
- Bins should come from the constraint *structure* (constants, borders,
  guards), not just from the shape of the space. Edges based purely on
  quantiles or mass measure only the sampler's own distribution. Bins that
  are equal-mass under the sampler are all hit at the same rate by
  construction.

**Practical obstacles are where the real difficulty lies.**

1. **Pair selection.** n variables give n²/2 pairs, and most crosses are
   noise. Users reject auto-generated coverage that bloats the database and
   closure effort. Restricting to pairs that share a constraint, plus
   coupling detection, is necessary. Ranking pairs by importance is
   unsolved.
2. **Bin stability.** Auto-generated edges move when constraints change.
   That breaks merging coverage across regressions and comparing it over
   time. Edges from constants are stable; edges from exact breakpoints shift
   when a bound shifts; edges from sample quantiles change between seeds.
   The tool needs a stable rule for naming and choosing edges, and design.md
   already requires ids stable across re-Verilation.
3. **Interpretation.** A reachable cell with tiny mass, an unknown cell, and
   a derived coverpoint `y−x` the user never wrote all need explaining. The
   literature consistently values the explanation (witness, unsat core,
   compressed subspace) above the raw map.
4. **Many variables in a cross.** Above 2–3 variables the cell count explodes
   and the ∀∃ limit bites. Pairwise is the right default, and design.md
   already limits L3 crosses to k=2.

**Where it is clearly useful:**

- Finding over-constraint: NVIDIA reports real bugs from cross bins over a
  15K-variable generator.
- Finding blind spots: a cell that is reachable but never hit gets a witness
  as a directed seed.
- Avoiding obviously broken auto-bins: under `x < y`, per-variable bins
  leave about half the cross cells dead.
- Suggesting derived coverpoints (`addr+len` near `LIMIT`) that capture
  boundary behaviour the per-variable bins miss. This is arguably the most
  valuable *new* output, and the least established.

**Verdict.** The capability is uncovered mainly because (a) the classic
coverage doctrine rejects coverage derived from constraints, (b) it is too
incremental to publish and is kept proprietary in industry, and (c) its real
costs are noise, stability and explanation, not the algorithms. It is worth
building as a diagnostic under the stimulus-quality framing, with the rules
in `plan.md` Phase C: findings not exclusions, stable edges, pairwise by
default. Measure its value on real Verilator-dumped problems (how many dead
cells, how many derived coverpoints, how many of them are true findings)
before growing it.
