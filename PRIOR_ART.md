# Prior art for mesh_route

A short literature survey for the routing benchmark (see README.md for the
problem and HANDOFF.md for solver results).

In short, mesh_route has the same structure as **detailed routing on a
routing-resource graph** (FPGA/CGRA) and as **routing and wavelength
assignment** (optical networks). In both, paths go through a fixed graph of
tiles, switches and lanes, and different nets or wavelengths may not share an
arc. Constraint programming (CP) has standard techniques for the slot-indexed
chain: `regular`/`mdd` over the unrolled graph, and reachability propagators.
The NoC literature covers routing rules for partitioned meshes but not solver
encodings. I found no published work that generates constrained-random paths
with a constraint solver for verification.

## 1. FPGA and CGRA routing on a resource graph (closest match)

- G.-J. Nam, K. Sakallah, R. Rutenbar, "A new FPGA detailed routing approach
  via search-based Boolean satisfiability", IEEE TCAD 21(6), 2002.
  <https://users.ece.cmu.edu/~rutenbar/pdf/rutenbar-sattranscad02.pdf>
  Encodes FPGA detailed routing as SAT and solves all nets together. The
  model is island-style: tiles, switch blocks and tracks, which correspond to
  our tiles, switches and lanes. It can prove a layout unroutable.
  Earlier version: <https://users.ece.cmu.edu/~rutenbar/pdf/rutenbar-satisfpga99.pdf>
- G.-J. Nam, F. Aloul, K. Sakallah, R. Rutenbar, "A comparative study of two
  Boolean formulations of FPGA detailed routing constraints", IEEE Trans.
  Computers 53(6), 2004. <https://dl.acm.org/doi/abs/10.1109/TC.2004.1>
  Compares two encodings:
  - track-based: per-net, per-resource choice variables, similar to our
    per-slot `hops[p][i]`;
  - route-based: candidate routes enumerated up front, and the solver picks
    one per net.

  The route-based encoding was easier to solve and scaled better. This is
  relevant to the `member` encoding.
- S. A. Chin, J. Anderson et al., "CGRA-ME: a unified framework for CGRA
  modelling and exploration", ASAP 2017.
  <https://janders.eecg.toronto.edu/pdfs/CGRA_ME_ASAP2017.pdf>
  Maps onto a modulo routing-resource graph with an ILP. The ILP's rule is
  "a used node has at least one used fanout", plus a constraint that blocks
  self-reinforcing routing loops.
- M. Walker, J. Anderson, "Generic connectivity-based CGRA mapping via integer
  linear programming", FCCM 2019. <https://arxiv.org/pdf/1901.11129>
  Reports that mapping times are "seemingly random" (seconds to hours on
  slightly changed inputs), which resembles our give-up behaviour. Shrinks the
  ILP by contracting routing-only nodes.
- C. Donovick et al., "Agile SMT-based mapping for CGRAs with restricted
  routing networks", ReConFig 2019.
  <http://theory.stanford.edu/~barrett/pubs/DMB+19.pdf>
  Its SMT encoding beat the ILP and was much better without fanout. Our
  paths have no fanout.

## 2. Routing and wavelength assignment (arc-disjoint groups)

In RWA, two paths with the same wavelength may not share a link. Our
`group` is the wavelength, and "no arc shared by paths in different groups" is
the clash constraint (used with the opposite sense, but encoded the same way).

- B. Jaumard, C. Meyer, B. Thiongane, "Routing and wavelength assignment in
  optical networks" (survey of ILP formulations).
  <https://hal.science/hal-01062321/document>
- H. Simonis, "A hybrid constraint model for the routing and wavelength
  assignment problem", CP 2009, LNCS 5732.
  <https://link.springer.com/chapter/10.1007/978-3-642-04244-7_11>
  The reference CP model for RWA.
- Q. D. Pham, Y. Deville, P. Van Hentenryck, "LS(Graph): a constraint-based
  local search for constraint optimization on trees and paths", Constraints,
  2012. <https://link.springer.com/article/10.1007/s10601-012-9124-0>
  Covers edge-disjoint paths and RWA with delay side constraints.

These models usually state disjointness per arc, either as capacity 1 or as
alldifferent over the groups using that arc. That makes them linear in
arcs x paths, unlike our pairwise O(paths^2 * len^2) form (see HANDOFF item 4).

## 3. CP propagation for path chains (HANDOFF items 1-3)

- `regular` / `mdd` / `cost_regular` / `cost_mdd` (MiniZinc extensional
  globals). <https://docs.minizinc.dev/en/stable/lib-globals-extensional.html>
  Treat `hops[p][0..len-2]` as a word: the automaton state is the current
  port, the symbol is the arc, and a padding symbol is used after the sink.
  `regular` then gives full domain consistency over the whole chain in
  O(len * arcs). That covers the `first` and `reach` hints and the successor
  table constraint in one global. `cost_regular` also covers the soft
  shortest-path preference. Original constraint: G. Pesant, "A regular
  language membership constraint for finite sequences of variables", CP 2004.
- JaCoP PR #97 (native `mdd`): <https://github.com/radsz/jacop/pull/97>
  Shows native vs decomposed propagation: 0.82 s against 11.3 s on the same
  model.
- K. Francis, P. Stuckey, "Explaining circuit propagation", Constraints, 2014.
  <https://people.eng.unimelb.edu.au/pstuckey/papers/explainingcircuit.pdf>
  The successor-variable alternative (`circuit`/`path`): one variable per
  node instead of per slot.
- L. Quesada, P. Van Roy, Y. Deville, "Speeding up constrained path solvers
  with a reachability propagator", 2005.
  <https://webperso.info.ucl.ac.be/~pvr/rr2005-07.pdf>
  Thesis: <https://webperso.info.ucl.ac.be/~pvr/LuisThesis.pdf>
  Prunes with reachability, cut nodes, bridges and dominators. This is a
  stronger version of the BFS pruning in `--hints reach`. Also gives
  reachability-based branching heuristics.

## 4. NoC routing on partitioned meshes

These papers cover the routing function rather than the solver. The closest
to our partition ownership and `--split` are the convex-partition and region
routing papers.

- J. Flich et al., "Region-based routing: a mechanism to support efficient
  routing algorithms in NoCs", IEEE TVLSI 2009 / NOCS 2007.
  <https://www.researchgate.net/publication/224396294_Region-Based_Routing_A_Mechanism_to_Support_Efficient_Routing_Algorithms_in_NoCs>
- J. Flich, J. Duato et al., "Efficient implementation of distributed routing
  algorithms for NoCs" (LBDR), IET CDT.
  <https://www.researchgate.net/publication/224575960_Efficient_implementation_of_distributed_routing_algorithms_for_NoCs>
- F. Sem-Jacobsen et al., "An efficient, low-cost routing framework for
  convex mesh partitions to support virtualization", ACM TECS 2013.
  <https://www.researchgate.net/publication/262395973_An_Efficient_Low-Cost_Routing_Framework_for_Convex_Mesh_Partitions_to_Support_Virtualization>
- "Generalized fault-tolerance topology generation for application specific
  NoCs", IEEE TCAD. <https://arxiv.org/pdf/1908.00165>
  Allocates paths with an ILP: edge-disjoint paths, latency bounds and link
  capacity. It routes one flow at a time because the full ILP doesn't scale.
- D. Singh, "Optimal and heuristic approaches to disjoint path routing"
  (tutorial). <https://dipsingh.github.io/Disjoint-Path-Routing/>
  Covers the edge-variable ILP for disjoint paths and Suurballe's algorithm.
- M. H. Cho, M. Lis et al., "Path-based, randomized, oblivious, minimal
  routing" (PROM). <https://people.csail.mit.edu/devadas/pubs/prom.pdf>
  Each switch picks a random next hop among moves that keep the path minimal.
  It is a ready-made sampler for random minimal paths.

## 5. Constrained-random stimulus and path sampling

- Y. Naveh et al., "Constraint-based random stimuli generation for hardware
  verification" (IBM Genesys), AAAI 2006.
  <https://cdn.aaai.org/AAAI/2006/AAAI06-287.pdf>
  Argues that stimulus constraints need a specialized solver.
- N. Kitchen, A. Kuehlmann, "Stimulus generation for constrained random
  simulation", ICCAD 2007. <https://dl.acm.org/doi/10.5555/1326073.1326127>
  Uses a Markov-chain Monte Carlo hybrid solver for mixed Boolean/integer
  constraints, aiming for both speed and a good distribution of solutions.
- G. Rote, "Estimating the number of nodes and paths in a DAG by following a
  random path". <https://arxiv.org/pdf/2610.38586>
- T. R. Hoens, "Counting and sampling paths in graphs", RIT thesis, 2008.
  <https://repository.rit.edu/cgi/viewcontent.cgi?article=1666&context=theses>

Count-then-sample gives exactly uniform paths of bounded length:
1. Unroll the graph by slot.
2. Count completions per (node, slot), working backwards from the end.
3. Sample forward from the start, weighting each next arc by its count.

This counts walks; walks that revisit a port need separate handling. The
unrolled graph is the same one `regular`/`mdd` uses, so a solver that
supports `mdd` natively could also sample uniformly from it.

## What this suggests for dv-solve

- HANDOFF items 1-3 (constants, element propagation, chain propagation)
  amount to recognizing the per-slot chain as `regular`/`mdd` over the
  unrolled routing graph. That is established CP technique.
- HANDOFF item 4: state disjointness per arc (capacity or alldifferent over
  groups), as RWA and FPGA routing models do, instead of pairwise over slots.
- README question 3: `a in graph` is a table constraint. The route-based
  results of Nam et al. suggest also offering per-path candidate-route
  selection as an encoding.
