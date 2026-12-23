#ifndef DVS_SEARCH_H
#define DVS_SEARCH_H

#include <stdint.h>
#include "dv_solve.h"  /* dvs_ctx_t, dvs_result_t, dvs_solve_opts_t */

#ifdef __cplusplus
extern "C" {
#endif


/* ------------------------------------------------------------------ */
/* DecisionRecord                                                      */
/*                                                                     */
/* One entry per active decision level.  decisions[L] records what    */
/* was decided when entering level L+1.                               */
/* ------------------------------------------------------------------ */
typedef struct {
    uint32_t var_id;        /* variable assigned at this decision      */
    int64_t  tried_value;   /* value tried (used on backtrack)         */
    uint8_t  is_split;      /* 1 = this level is a reversible domain split
                             *     (two-way branch that excludes tried_value)
                             *     rather than a plain value decision       */
    uint8_t  upper_first;   /* for a split: 1 = the upper half (tried_value,
                             *     dhi] was explored first, 0 = the lower half
                             *     [dlo, tried_value). Chosen at random,
                             *     size-weighted, in diversity mode so the
                             *     search does not always descend toward the
                             *     domain minimum (see _split_upper_first).  */
    uint8_t  second_phase;  /* for a split: 1 = the first half is exhausted
                             *     and the second half is being explored     */
    uint8_t  bound;         /* 0: a value decision (x == tried_value);
                             * 1: a bound decision x <= tried_value;
                             * 2: a bound decision x >= tried_value
                             *    (clause learning on a wide domain; see
                             *    _bound_decision)                        */
    uint8_t  _dec_pad[4];
} DecisionRecord;

/* Why a solve returned DVS_SOLVE_TIMEOUT. Diagnostic only; never affects the
 * verdict (DVS_SOLVE_TIMEOUT always means "unknown", i.e. correct-or-unknown). */
#define DVS_BAIL_NONE          0   /* not a timeout, or reason not recorded  */
#define DVS_BAIL_STEPS         1   /* decision steps ran out (ctx->steps)   */
#define DVS_BAIL_MAX_DEPTH     2   /* decision_level hit ctx->max_depth      */
/* 3 was a wall-clock budget; nothing in a solve reads the clock now. */
#define DVS_BAIL_MAX_RESTARTS  4   /* restart budget exhausted               */
#define DVS_BAIL_PROPAGATION   5   /* one propagation ran past the trail cap
                                    * (ctx->prop_aborted, B61)                */
#define DVS_BAIL_THRASH        6   /* an earlier solve of this problem gave
                                    * up, and this one passed the work cap
                                    * that set (ctx->thrash_limit)           */
#define DVS_BAIL_WORK          7   /* the work budget for this solve ran out:
                                    * ctx->work_budget, time_limit_ms or the
                                    * default (converted to work)            */
#define DVS_BAIL_TRAIL         8   /* the search's trail passed its memory cap
                                    * (DVS_TRAIL_TOTAL_CAP, dvs_propagate.c):
                                    * too large to search, not a crawl       */

const char *dvs_solver_bail_reason_str(const dvs_ctx_t *ctx);

/* Thrash memory across contexts (see _solver_solve): compile seeds a new
 * context from what earlier contexts of the same problem learnt. */
void dvs_thrash_recall(dvs_ctx_t *ctx, uint64_t problem_fp);


/* ------------------------------------------------------------------ */
/* DistMeta -- compiled distribution metadata for a single variable   */
/*                                                                     */
/* Stored in the static pool; dist_offsets[var_id] points here.       */
/* n_entries DistMetaEntry values follow immediately after the struct. */
/* ------------------------------------------------------------------ */

typedef struct {
    int64_t  lo;           /* range lower bound                      */
    int64_t  hi;           /* range upper bound                      */
    uint64_t cum_weight;   /* cumulative effective weight up to and including this entry */
    uint32_t weight;       /* raw weight                             */
    uint8_t  is_per_value; /* 1 = per-value (:=), 0 = per-range (:/)*/
    uint8_t  _dmpad[3];
} DistMetaEntry;

typedef struct {
    uint32_t n_entries;
    uint32_t _pad;
    /* DistMetaEntry entries[n_entries] follow immediately */
} DistMeta;

/* A distribution record of a problem that has one read per call. */
typedef struct {
    dvs_expr_t spec;      /* its DistSpec, in the problem              */
    uint32_t   var;       /* its variable (alias resolved)             */
    uint32_t   dm;        /* its DistMeta, in the context's pool       */
    uint32_t   reads;     /* the RAND variables it reads: n_reads ids at
                           * this pool offset (0: none, read at the root) */
    uint32_t   n_reads;
} DistDyn;

/* Evaluate the distributions of `var` that read RAND variables (DistDyn
 * n_reads), now that the earlier solve-order stages are decided: set its
 * dist_offsets slot as dvs_solver_eval_dists() sets the others. No-op for
 * any other variable. */
void dvs_dist_refresh(dvs_ctx_t *ctx, uint32_t var);

/* Before a solve, after the STATE pins: give each variable the distribution
 * of its first-added record whose guard holds, its entries evaluated over
 * the pins; none (or one whose weights add up to 0): no distribution. `sp`
 * is the compiled problem, or a copy with its offsets (dvs_handle.c). */
void dvs_solver_eval_dists(dvs_ctx_t *ctx, const dvs_problem_t *sp);

/* ------------------------------------------------------------------ */
/* HoleEntry -- linked list node for excluded values (randc support)   */
/*                                                                     */
/* Stored in the pool; var_holes_head[var_id] is the pool offset of  */
/* the first entry (0 = none). Values are kept sorted ascending.      */
/* The links are pointers: pool memory never moves, and a walk is a   */
/* pointer chase, where decoding an offset per hop doubled its cost.  */
/* ------------------------------------------------------------------ */

typedef struct HoleEntry {
    int64_t           value;  /* excluded value                        */
    struct HoleEntry *next;   /* next entry, or NULL                   */
    uint32_t          self;   /* its own pool offset (restore uses it) */
    uint32_t          _hpad;
} HoleEntry;

/* Add `value` to var_id's hole list (allocated in the pool). 0 on success,
 * 1 if already present, -1 on allocation failure. */
int dvs_search_insert_hole(dvs_ctx_t *ctx, uint32_t var_id, int64_t value);

/* ------------------------------------------------------------------ */
/* API                                                                 */
/* ------------------------------------------------------------------ */

/**
 * Set the RNG seed for the next solve.
 */
void dvs_solver_set_seed(dvs_ctx_t *ctx, uint64_t seed);

/**
 * Create ctx's clause-learning state (the LCG) if it has none yet.
 * @return 0, or -1 when it could not be made.
 */
int dvs_search_lcg_open(dvs_ctx_t *ctx);

/**
 * dvs_solver_reset(), keeping what was learnt under the pins, for a caller
 * that pins the very same values again before the next solve: the clauses
 * that dropped a pin as a root literal hold again once it is back.
 */
void dvs_search_reset_same_pins(dvs_ctx_t *ctx);

/**
 * What a context carries from one seeded solve to the next besides its
 * learnt clauses: the box tier's probe verdict, the enumeration tier's state
 * and list, the multiply-count maximum, the softs kept. Each is settled by the first solves
 * (at their roots), so a context compiled afresh decides them otherwise; a
 * handle's eviction sidecar carries them (dvs_handle_export_state).
 * Writes nothing unless `cap` holds it all; returns the number of words.
 */
size_t dvs_search_export_tiers(const dvs_ctx_t *ctx, int64_t *buf, size_t cap);
/** Load what dvs_search_export_tiers gave for a context of the same problem.
 *  0, or -1 (malformed, or out of memory). */
int dvs_search_import_tiers(dvs_ctx_t *ctx, const int64_t *buf, size_t n);

/**
 * Whether a soft constraint's assumption is still active after solve.
 * Assumption indices run in REVERSE order of addition (the soft list is
 * prepended): index 0 is the soft constraint added last.
 * @return 1 if active (constraint was satisfied), 0 if relaxed, -1 on error.
 */
int dvs_solver_soft_active(const dvs_ctx_t *ctx, uint32_t assumption_idx);

/* Seal the current state as the search's root: ctx->search_base becomes the
 * current decision level, the level arrays get room for a search above it,
 * and the level's mark is set to the trail as it is now. Returns the level.
 * Solve calls it before shaving; dvs_analysis_bounds (SHAVE) too. */
uint32_t dvs_search_seal_root(dvs_ctx_t *ctx);

/* Undo what the last solve's search left above its root (ctx->search_sealed):
 * the caller's state as it was when that solve started. A no-op otherwise. */
void dvs_search_discard(dvs_ctx_t *ctx);

/**
 * Batch solve: reset + solve + read values, repeated n_solves times.
 *
 * Keeps the entire loop in C to avoid per-solve FFI overhead.
 * Seeds are base_seed, base_seed+1, ..., base_seed+n_solves-1.
 *
 * @param out  Output matrix: n_solves * n_vars int64 values (row-major).
 *             Only the first n_ok rows are filled.
 * @return Number of successful solves (n_ok).
 */
int dvs_solver_solve_n(dvs_ctx_t *ctx, uint32_t n_solves,
                   uint32_t n_vars, const uint32_t *var_ids,
                   int64_t *out,
                   uint64_t base_seed,
                   uint32_t max_shave_iters);


/**
 * Bulk-create array element variables.
 *
 * Creates n_elems variables with IDs [elem_var_base .. elem_var_base+n_elems-1],
 * all with the same width, signedness, and initial bounds. This is more
 * efficient than building an auxiliary dvs_problem_t for the common
 * "add N identical element variables" pattern. The ids must be new:
 * elem_var_base >= dvs_solver_n_vars(ctx).
 *
 * @return 0 on success, -1 on capacity overflow, DVS_COMPILE_BAD_VAR if an
 *         id is taken.
 */
int dvs_solver_add_array_vars(dvs_ctx_t *ctx,
                          uint32_t elem_var_base,
                          uint32_t n_elems,
                          uint8_t  width,
                          uint8_t  is_signed,
                          int64_t  lo,
                          int64_t  hi);

#ifdef __cplusplus
}
#endif

#endif /* DVS_SEARCH_H */
