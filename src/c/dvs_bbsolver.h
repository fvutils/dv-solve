#ifndef DVS_BBSOLVER_H
#define DVS_BBSOLVER_H

#include <stdint.h>
#include <stddef.h>

#include "dvs_alloc.h"
#include "dvs_problem.h"
#include "dvs_sat.h"

/**
 * dvs_bbsolver — bit-blast theory back-end for dv-solve.
 *
 * Phase B.0 of the bitwuzla adoption plan. Takes a dvs_problem_t (built by
 * the SMT2 frontend or via the builder API), bit-blasts each constraint to
 * AIG via dvs_bitblast, Tseitin-encodes via dvs_aig_cnf, and solves with
 * dvs_sat (kissat). On SAT, reads back integer values for each declared
 * variable.
 *
 * Single-shot, non-incremental: one dvs_bbsolver_t per check-sat call.
 *
 * Width handling: widths are inferred bottom-up from VarSpec widths and
 * operator semantics. EXPR_CONST values are sized to the surrounding
 * context (the typical SMT2 frontend lowering uses 32-bit defaults; the
 * bbsolver respects the operand width context).
 *
 * Signedness: for the operand widths in arithmetic, we use the width of
 * each operand as-is. For DVS_BIN_LT/LTE/GT/GTE the signedness comes from
 * the VarSpec of either side: if any operand traces back to a signed
 * variable, we use signed comparison (SLT). Mixed-signedness yields a
 * conservative signed comparison.
 */

#define DVS_BB_SAT      10
#define DVS_BB_UNSAT    20
#define DVS_BB_UNKNOWN  0
#define DVS_BB_ERROR    (-1)

/* Encode-phase "ready to solve" sentinel. Deliberately distinct from every
 * DVS_BB_* verdict above (esp. DVS_BB_UNKNOWN == 0): the encode step defers an
 * unsupported construct by returning DVS_BB_UNKNOWN, so "ready" must NOT also be
 * 0 or the caller would treat a deferral as success and solve the instance with
 * the unsupported (hard) constraint silently dropped — a bogus SAT. Callers
 * test `enc != DVS_BB_ENCODE_READY` to detect a defer/error and propagate it. */
#define DVS_BB_ENCODE_READY  1

typedef struct dvs_bbsolver_s dvs_bbsolver_t;

#ifdef __cplusplus
extern "C" {
#endif

/** Create a bbsolver for the given problem. `alloc` may be NULL. The SAT
 * backend is env-driven (DV_SAT_BACKEND, default kissat). */
dvs_bbsolver_t *dvs_bbsolver_new(dvs_alloc_t *alloc, dvs_problem_t *problem);

/** Create a bbsolver with an explicit backend preference: prefer_cadical -1 =
 * env-driven (as dvs_bbsolver_new), 0 = force kissat, 1 = prefer CaDiCaL (falls
 * back to kissat when CaDiCaL is not compiled in), 2 = as 1, tuned for
 * dvs_bbsolver_sample (dvs_sat_set_sampling). The cube engine uses 1 so it
 * gets retractable assumptions without the caller setting DV_SAT_BACKEND. */
dvs_bbsolver_t *dvs_bbsolver_new_backend(dvs_alloc_t *alloc,
                                         dvs_problem_t *problem,
                                         int prefer_cadical);

/** Free the bbsolver and all transient resources (AIG, SAT, bit-blaster). */
void dvs_bbsolver_free(dvs_bbsolver_t *bb);

/**
 * Bit-blast every constraint, encode CNF, run kissat.
 * `seed` perturbs the SAT search so repeated checks of the same problem can
 * return different satisfying models (0 = solver default).
 * Returns DVS_BB_SAT / DVS_BB_UNSAT / DVS_BB_UNKNOWN / DVS_BB_ERROR.
 */
int dvs_bbsolver_check(dvs_bbsolver_t *bb, uint64_t seed);

/**
 * Re-diversify an already-solved SAT instance with a fresh seed WITHOUT
 * re-solving. Re-runs only the don't-care flip-check over the cached model, so
 * repeated randomize()s of an identical problem produce different (still sound)
 * models at a fraction of a full bit-blast + SAT cost. The kept model is read
 * back via dvs_bbsolver_value / _value_wide as usual. Uses only solver-owned
 * state (AIG/CNF/vars/model) — safe even if the dvs_problem_t it was built from
 * has since been freed. Returns 0 on success, -1 if the instance is not SAT.
 */
int dvs_bbsolver_rediversify(dvs_bbsolver_t *bb, uint64_t seed);

/**
 * A new sample of an already-solved instance, for a repeated randomize() of an
 * identical problem: a fresh seeded base model, then the diversity pass.
 * dvs_bbsolver_rediversify only re-flips the one cached model, so on tightly
 * coupled problems (no single-bit flip keeps the constraints) it returns the
 * same model on every call; a new base model is what a fresh solve would give,
 * without bit-blasting again.
 *
 * The base model comes from re-running the seeded simulation when that is how
 * the last check decided, else from a new SAT instance of the same backend
 * loaded with this instance's clauses. That needs the clause log, so call
 * dvs_bbsolver_set_resample(bb, 1) before the first check. Without it, inside
 * a session scope, or when no new model is found within the solver's limits,
 * it falls back to dvs_bbsolver_rediversify. Returns 0 on success, -1 if the
 * instance is not SAT.
 */
int dvs_bbsolver_resample(dvs_bbsolver_t *bb, uint64_t seed);

/** Record the instance's clauses during the next check so that
 *  dvs_bbsolver_resample can load them into a new SAT instance. Call before
 *  dvs_bbsolver_check; costs a copy of each clause literal. */
void dvs_bbsolver_set_resample(dvs_bbsolver_t *bb, int on);

/**
 * Incremental extension: keep one live instance across solves.
 *
 * dvs_bbsolver_assert bit-blasts and asserts one more predicate (an dvs_expr_t
 * into the dvs_problem_t the solver was built from) into the running instance,
 * building/bounding any newly referenced variables; it does not solve.
 * dvs_bbsolver_resolve then re-solves, reusing the accumulated clause DB and —
 * on an incremental SAT backend (CaDiCaL) — the retained learned clauses.
 *
 * Monotonic add only: there is no scoped retraction (that needs selector
 * push/pop minted in the AIG var-id space; deliberately out of this layer).
 * This is the library foundation for incremental BMC reuse; the frontend
 * plumbing that drives it is a separate, held effort. See
 * docs/phase5_incremental_bitblast_scope.md.
 *
 * Requires an incremental SAT backend (CaDiCaL): kissat aborts on
 * add-after-solve, so on a non-incremental instance both calls return
 * DVS_BB_ERROR without touching the solver and the caller must free + rebuild
 * (the existing one-shot path). Query via dvs_sat_is_incremental if needed.
 *
 * dvs_bbsolver_assert returns 0 on success, DVS_BB_UNKNOWN for an unsupported
 * construct, or DVS_BB_ERROR on a hard error / non-incremental backend.
 * dvs_bbsolver_resolve returns DVS_BB_SAT/UNSAT/UNKNOWN/ERROR.
 */
int dvs_bbsolver_assert(dvs_bbsolver_t *bb, dvs_expr_t pred_ref);
int dvs_bbsolver_resolve(dvs_bbsolver_t *bb, uint64_t seed);

/* Like dvs_bbsolver_resolve but WITHOUT don't-care diversification: reads back
 * the solver's raw SAT assignment (seed 0). Required by the lazy array
 * refinement loop, whose array-consistency check must see the true model --
 * diversify randomizes free/don't-care bits, which include lazily-unconstrained
 * array read vars, and would produce a spurious SAT. */
int dvs_bbsolver_resolve_raw(dvs_bbsolver_t *bb);

/** Enable (default) or disable the post-solve diversity flip-check. With it
 *  off, a seeded solve returns the SAT model, with only unconstrained bits
 *  filled from the seed. */
void dvs_bbsolver_set_diversify(dvs_bbsolver_t *bb, int on);

/** Enable or disable (default) bit-parallel simulation before SAT: an
 *  exhaustive sweep of the assertions' input cone when it is small, which
 *  decides the problem, else a few hundred random assignments, which can find
 *  a model (dvs_aigsim.h). The model it finds is the first in sweep order, so
 *  leave it off where model diversity matters. */
void dvs_bbsolver_set_presim(dvs_bbsolver_t *bb, int on);

/** Point a live solver at `problem`, a re-finalized superset of the problem
 *  it was built over: every expression and variable of the old problem must
 *  sit at the same offset with the same content (the builder's append-only
 *  finalize guarantees this when nothing was rewound in between). The caller
 *  then adds the new constraints with dvs_bbsolver_assert. The solver does not
 *  own `problem`; the old one may be freed afterwards. Returns 0, or -1 when
 *  the solver blasts an SV-elaborated private copy (rebuild instead). */
int dvs_bbsolver_rebase(dvs_bbsolver_t *bb, dvs_problem_t *problem);

/** Drop memoized blasts of pool nodes at offset >= pool_off: after a reset
 *  rebuilds the problem past that offset, those offsets hold new nodes. */
int dvs_bbsolver_forget_from(dvs_bbsolver_t *bb, uint32_t pool_off);

/**
 * Session mode (docs/fw_hdl_implementation_plan.md, piece 6.1): one instance
 * serves every check-sat of an SMT-LIB session, scopes included.
 *
 * sess_begin turns a freshly built solver (incremental backend, nothing
 * encoded yet) into a session; -1 when it cannot. Then, per check-sat:
 * dvs_bbsolver_rebase onto the current problem, sess_push for each scope
 * opened since the last check (var_mark: the first variable id the scope
 * owns), sess_add for the constraints asserted since (oldest first, all at
 * the current depth) and sess_solve. sess_pop retracts the innermost scope:
 * its constraints, and its variables, whose ids the caller may reuse.
 *
 * Expression offsets must never be reused: the memo cache stays valid across
 * pops only because the builder does not reclaim its pool.
 *
 * sess_add returns 0, DVS_BB_UNKNOWN (unsupported construct) or
 * DVS_BB_ERROR; after either, the session answers only that, so rebuild.
 */
int      dvs_bbsolver_sess_begin(dvs_bbsolver_t *bb);
int      dvs_bbsolver_sess_push(dvs_bbsolver_t *bb, uint32_t var_mark);
int      dvs_bbsolver_sess_pop(dvs_bbsolver_t *bb);
uint32_t dvs_bbsolver_sess_depth(const dvs_bbsolver_t *bb);
int      dvs_bbsolver_sess_add(dvs_bbsolver_t *bb, const dvs_expr_t *roots, uint32_t n);
int      dvs_bbsolver_sess_solve(dvs_bbsolver_t *bb, uint64_t seed);

/**
 * Cube-and-conquer support (docs/cube_and_conquer_design.md, dvs_cube.[ch]).
 *
 * These split dvs_bbsolver_check's monolithic "encode then solve" into an
 * encode-once step plus repeated assumption-scoped solves over the same
 * bit-blasted instance — the substrate for search-space partitioning.
 *
 * dvs_bbsolver_prepare bit-blasts and CNF-encodes the whole problem WITHOUT
 * solving. Returns DVS_BB_ENCODE_READY when ready to solve, or DVS_BB_UNKNOWN /
 * DVS_BB_ERROR for an unsupported construct / hard error (identical verdicts to
 * _check). "Ready" is intentionally not 0 — see DVS_BB_ENCODE_READY above.
 *
 * dvs_bbsolver_is_incremental reports whether the SAT backend supports
 * retractable per-solve assumptions (CaDiCaL). Cube solving requires it; the
 * driver falls back to a single plain solve otherwise.
 *
 * dvs_bbsolver_split_lits fills `out` (up to `cap`) with candidate split
 * literals — the SAT variables backing bits of referenced problem variables —
 * and returns the count written. Each literal `v` yields two exhaustive cubes
 * {+v} and {-v}. Call after dvs_bbsolver_prepare.
 *
 * dvs_bbsolver_solve_assuming queues `lits` as assumptions (a cube), bounds the
 * search by `conflict_limit` (0 = unlimited), solves, and on SAT re-diversifies
 * so the model read back via dvs_bbsolver_value[_wide] is THIS cube's model.
 * Returns DVS_BB_SAT/UNSAT/UNKNOWN/ERROR. On the incremental backend it may be
 * called repeatedly with different cubes (assumptions retract between solves).
 */
/**
 * Draw a near-uniform model of the problem over the variables `vars`
 * (XOR-hash sampling): encode the problem once, then add random parity planes
 * over the variables' low bits, each an assumption, and solve after each; the
 * model of the last non-empty cell is the draw, with its free bits filled
 * from `seed`. Read it with dvs_bbsolver_value[_wide].
 *
 * Needs an incremental backend (dvs_bbsolver_new_backend(..., 2)); returns
 * DVS_BB_ERROR on another. Can be called again on the same solver for the
 * next draw: the problem is encoded once and the learned clauses are kept.
 * Returns DVS_BB_SAT / UNSAT / UNKNOWN / ERROR.
 */
int dvs_bbsolver_sample(dvs_bbsolver_t *bb, const uint32_t *vars,
                        uint32_t n_vars, uint64_t seed);

/** 1 once the parity planes earlier draws added outweigh the problem itself
 *  (more AIG gates than the encoded problem, plus 8192). Every solve assigns
 *  them, so draws slow down as they pile up: rebuild the solver then. */
int dvs_bbsolver_sample_stale(const dvs_bbsolver_t *bb);

/* Work this solver has done so far, as deterministic counts: clauses encoded,
 * SAT search work (dvs_sat_work, whose unit depends on the backend; *cadical
 * says which) and AIG node visits outside the SAT solver (the diversity pass,
 * simulation). For engine routing (docs/deterministic_routing_plan.md). */
void dvs_bbsolver_work(const dvs_bbsolver_t *bb, uint64_t *clauses,
                       uint64_t *sat_work, int *cadical, uint64_t *aux);

/* Expression nodes evaluated outside SAT and simulation (the samplers'
 * model checks and enumeration), a deterministic count, for the native
 * path's measured route (dvs_engine.c). */
uint64_t dvs_bbsolver_eval_work(const dvs_bbsolver_t *bb);

int dvs_bbsolver_prepare(dvs_bbsolver_t *bb, uint64_t seed);
int dvs_bbsolver_is_incremental(const dvs_bbsolver_t *bb);
/* Why the last check or solve gave no verdict, for (get-info :reason-unknown).
 * A static string; meaningful only after DVS_BB_UNKNOWN or DVS_BB_ERROR. */
const char *dvs_bbsolver_unknown_reason(const dvs_bbsolver_t *bb);
/* Whether that is a search that stopped, not a problem it could not encode. */
int dvs_bbsolver_gave_up(const dvs_bbsolver_t *bb);
uint32_t dvs_bbsolver_split_lits(dvs_bbsolver_t *bb, int32_t *out, uint32_t cap);

/**
 * Structural split (cube-and-conquer P1): fill `out` (up to `cap`) with one
 * assumption literal per disjunct of the widest surviving top-level `(or ...)`
 * constraint, and return the disjunct count. Because that `or` is asserted
 * true, the returned literals form an EXHAUSTIVE k-way cover (some disjunct
 * must hold), so a caller that tries all of them may soundly conclude UNSAT.
 * Returns 0 when there is no usable disjunction, or when the widest one has
 * more disjuncts than `cap` (a partial split would not be exhaustive). Call
 * after dvs_bbsolver_prepare.
 */
uint32_t dvs_bbsolver_or_split_lits(dvs_bbsolver_t *bb, int32_t *out, uint32_t cap);

/**
 * Cartesian structural split (cube-and-conquer P2.5): enumerate the surviving
 * top-level `(or ...)` constraints as GROUPS of disjunct assumption literals.
 * Flattened disjunct literals are written to `lits` (capacity `lits_cap`), and
 * `sizes[g]` receives the number of literals in group g; returns the group
 * count (<= `max_groups`). Only ors with arity in [2, per_group_cap] that fit
 * the buffers are emitted. Each group is individually exhaustive (its `or` is
 * asserted), so the caller's cartesian product across any subset of groups —
 * one disjunct chosen per group — is itself an EXHAUSTIVE partition: a caller
 * that proves every product cube UNSAT may soundly conclude UNSAT. This is the
 * granularity fix over dvs_bbsolver_or_split_lits (which splits only the single
 * widest or): folding K ors fixes K disjuncts per cube, shrinking each residual
 * enough that cubes actually resolve. Call after dvs_bbsolver_prepare.
 */
uint32_t dvs_bbsolver_or_groups(dvs_bbsolver_t *bb,
                                int32_t *lits, uint32_t lits_cap,
                                uint32_t *sizes, uint32_t max_groups,
                                uint32_t per_group_cap);
int dvs_bbsolver_solve_assuming(dvs_bbsolver_t *bb, const int32_t *lits,
                                uint32_t n, uint32_t conflict_limit);

/*
 * Parallel cube-and-conquer support (P2, dvs_cube.c).
 *
 * The parallel engine can't share one solver instance across threads (CaDiCaL
 * instances aren't thread-safe). Instead it clones the CNF into one private
 * solver per worker thread. These three calls make that possible:
 *
 * dvs_bbsolver_record_clauses turns on clause-DB recording on the primary
 * instance; call it BEFORE dvs_bbsolver_prepare so the whole encode (and any
 * split-literal encoding done afterwards) is captured.
 *
 * dvs_bbsolver_clause_db returns the recorded literal stream (0-terminated
 * clauses, verbatim var ids) and, via *max_var, the highest variable id — the
 * two inputs a worker needs to rebuild an identical instance with dvs_sat_add.
 * Returns NULL / *n_lits=0 if recording wasn't started or hit OOM (caller then
 * falls back to a single-threaded solve — never a wrong answer).
 *
 * dvs_bbsolver_install_worker_model reads the winning worker's model straight
 * out of its solver instance (AIG node id == SAT var id, an identity mapping)
 * into this solver's node_val buffer, so dvs_bbsolver_value[_wide] and
 * (get-value) report the parallel winner's model. Returns 0 on success. It
 * needs only the shared AIG (owned by this solver), not the worker's — the
 * worker's dvs_sat_t is read but not retained.
 */
void dvs_bbsolver_record_clauses(dvs_bbsolver_t *bb);
const int32_t *dvs_bbsolver_clause_db(dvs_bbsolver_t *bb, size_t *n_lits,
                                      int32_t *max_var);
int dvs_bbsolver_install_worker_model(dvs_bbsolver_t *bb, dvs_sat_t *worker_sat);

/**
 * Soft-aware MaxSAT serve (DSE-2). Keeps the maximal priority-respecting set of
 * the problem's soft constraints (`softs_head`), mirroring the primary engine's
 * relaxation policy: all softs kept, dropping the lowest-preference (highest
 * priority value) one per UNSAT until SAT. Creates the bbsolver(s) internally
 * (the SAT layer is non-incremental). On DVS_BB_SAT, *out_bb receives the solved
 * bbsolver — the caller reads the model via dvs_bbsolver_value[_wide] and frees
 * it with dvs_bbsolver_free. On UNSAT/UNKNOWN/ERROR, *out_bb is NULL.
 *
 * If out_keep is non-NULL it receives, on SAT, the kept-soft mask in softs_head
 * walk order (min(n_softs, keep_cap) bytes; 1 = kept-as-hard). The caller passes
 * this mask to dvs_bbsolver_set_soft_keep on each sampler bbsolver so the
 * distribution draw enforces exactly the kept softs (the model order is fixed
 * by a deterministic rebuild, so the mask stays valid across rebuilds).
 *
 * Returns DVS_BB_SAT / DVS_BB_UNSAT / DVS_BB_UNKNOWN / DVS_BB_ERROR.
 */
int dvs_bbsolver_check_maxsat(dvs_alloc_t *alloc, dvs_problem_t *problem,
                              uint64_t seed, dvs_bbsolver_t **out_bb,
                              uint8_t *out_keep, uint32_t keep_cap);

/**
 * Set the kept-soft mask on a bbsolver before dvs_bbsolver_check, so the check
 * encodes the selected softs (softs_head walk order; 1 = keep) as hard top-level
 * assertions. NULL/0 restores the legacy soft-less behavior. The array is
 * borrowed — it must outlive the check.
 */
void dvs_bbsolver_set_soft_keep(dvs_bbsolver_t *bb, const uint8_t *keep,
                                uint32_t n);

/**
 * After a SAT result, read back the integer value for variable `var_id`.
 * Returns 0 on success; sets *out_value to the model value.
 * Returns non-zero (and leaves *out_value unmodified) if the variable
 * isn't in the problem or the solver isn't in a SAT state.
 */
int dvs_bbsolver_value(dvs_bbsolver_t *bb, uint32_t var_id, int64_t *out_value);

/**
 * After a SAT result, read back the full (possibly >64-bit) model value for
 * variable `var_id` into little-endian 64-bit limbs: `limbs[0]` is bits [0,63],
 * `limbs[1]` is bits [64,127], etc. Writes `min(n_limbs, ceil(width/64))` limbs
 * and zero-fills any remaining requested limbs. The value is the raw unsigned
 * bit pattern (no sign extension across limbs — the caller applies signedness
 * from the var's declared width). Use this instead of dvs_bbsolver_value() for
 * width > 64, where the int64 reader cannot represent the value.
 * Returns 0 on success; non-zero if the variable isn't in the problem or the
 * solver isn't in a SAT state.
 */
int dvs_bbsolver_value_wide(dvs_bbsolver_t *bb, uint32_t var_id,
                            uint64_t *limbs, uint32_t n_limbs);

/** Diagnostic counters (post-solve). */
uint64_t dvs_bbsolver_num_aig_ands(const dvs_bbsolver_t *bb);
uint64_t dvs_bbsolver_num_sat_clauses(const dvs_bbsolver_t *bb);
uint64_t dvs_bbsolver_num_sat_vars(const dvs_bbsolver_t *bb);

#ifdef __cplusplus
}
#endif

#endif /* DVS_BBSOLVER_H */
