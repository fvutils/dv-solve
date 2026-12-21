/*
 * dvs_analysis.h -- what a compiled problem's solution space looks like.
 *
 * Sizing analyses over a context that has compiled a problem
 * (dvs_solver_compile() returned DVS_COMPILE_OK): the range each variable
 * can take, and how sure the answer is. The results feed the
 * analysis-results file (docs/analysis/results_schema.md); the JSON is
 * written by the Python side.
 *
 * Call before the first solve or after dvs_solver_reset(): the analyses
 * read the root (decision level 0) domains.
 */
#ifndef DVS_ANALYSIS_H
#define DVS_ANALYSIS_H

#include <stdint.h>
#include "dvs_api.h"
#include "dv_solve.h"

#ifdef __cplusplus
extern "C" {
#endif

/** How hard dvs_analysis_bounds() works for a range. */
typedef enum {
    DVS_BOUNDS_HULL  = 0,  /* the domain root propagation left; no search  */
    DVS_BOUNDS_SHAVE = 1,  /* HULL, then the bounds shaved (B2)            */
    DVS_BOUNDS_EXACT = 2   /* the true min/max, by budgeted solves (B3)    */
} dvs_bounds_mode_t;

/** How a result relates to the truth (results_schema.md "precision"). */
typedef enum {
    DVS_PREC_EXACT   = 0,  /* equal to the truth                           */
    DVS_PREC_OVER    = 1,  /* contains the truth (sound, maybe loose)      */
    DVS_PREC_UNKNOWN = 2   /* nothing is claimed; the values are not set   */
} dvs_precision_t;

/** A witness pool (dvs_analysis_pool_new). */
typedef struct dvs_analysis_pool dvs_analysis_pool_t;

/** Budget for the analyses that solve. Zero-initialize; 0 = no limit. */
typedef struct {
    uint32_t max_restarts;   /* per solver call (deterministic)            */
    uint32_t time_limit_ms;  /* per solver call: work, in ms of the
                              * reference machine (deterministic)          */
    /* Optional witness pool: every SAT probe's model is added to it, and
     * dvs_analysis_constraint() answers from it where it can. A context
     * passed with it must be compiled from the pool's problem. */
    dvs_analysis_pool_t *pool;
} dvs_analysis_opts_t;

/** The range of one variable. */
typedef struct {
    /* Inclusive range. A signed variable's values as int64_t; an unsigned
     * one's as the bit pattern of a uint64_t (cast to read). */
    int64_t  lo;
    int64_t  hi;
    /* Bits that hold the same value in every solution: mask bit 1 = known,
     * value the known bits (0 outside mask). Bit i is bit i of the
     * variable; bits at and above width are 0 in both. */
    uint64_t kb_mask;
    uint64_t kb_value;
    uint16_t width;
    uint8_t  is_signed;
    uint8_t  precision;      /* dvs_precision_t, of lo/hi                  */
    uint32_t n_solves;       /* solver calls made                          */
} dvs_bounds_t;

/* dvs_analysis_bounds() return codes. */
#define DVS_ANALYSIS_OK           0
#define DVS_ANALYSIS_BAD_ARG    (-1)  /* NULL, var out of range or not a
                                       * declared variable, context not
                                       * compiled or not at the root       */
#define DVS_ANALYSIS_BAD_MODE   (-2)  /* mode not known or not built yet  */
#define DVS_ANALYSIS_WIDE       (-3)  /* the variable is wider than 64 bits:
                                       * out->width/is_signed are set,
                                       * precision is UNKNOWN              */
#define DVS_ANALYSIS_UNSAT      (-4)  /* SHAVE or EXACT proved the problem
                                       * has no solution; precision is
                                       * UNKNOWN                           */

/**
 * The range of variable `var` (its id in the compiled problem).
 *
 * HULL reads the domain compile's root propagation left, plus the known
 * bits when that domain is on (DVS_KB); precision OVER. On a context that
 * solves by bit-blast (no propagation domains) it is the declared range.
 *
 * SHAVE also shaves every variable's bounds as solve does before its search
 * (refuting each end value by propagation, until none is refuted), inside
 * a checkpoint that is restored before returning; precision OVER, within
 * HULL. Only opts->time_limit_ms applies; when it runs out the bounds
 * shaved so far are returned (still sound). Returns DVS_ANALYSIS_UNSAT when
 * the shave refutes every value of some variable.
 *
 * EXACT starts from the SHAVE range and finds the true min and max: one
 * solve for a witness value, then a binary search on each bound, each probe
 * a solve with `var >= m` (or `<= m`) added inside a checkpoint (signed or
 * unsigned compare, as the variable is); a SAT probe moves the search to
 * the value it found. At most about width+1 solves per bound, each under
 * opts->max_restarts and opts->time_limit_ms; out->n_solves counts them.
 * Precision EXACT; if any solve runs out of budget, the SHAVE range with
 * precision OVER. The context is restored, but dvs_solver_reset() is
 * called around each solve, so pins made before the call are dropped. On a
 * bit-blast context it is the declared range, OVER.
 *
 * @param opts  Budget for SHAVE/EXACT; NULL for no limit. Unused by HULL.
 * @return DVS_ANALYSIS_OK or one of the codes above; `out` is written
 *         whenever `out` is not NULL.
 */
DVS_API int dvs_analysis_bounds(dvs_ctx_t *ctx, uint32_t var, int mode,
                                const dvs_analysis_opts_t *opts, dvs_bounds_t *out);

/** Which expression of a pair dvs_analysis_derived() ranges. */
typedef enum {
    DVS_DERIVED_SUM  = 0,  /* x + y */
    DVS_DERIVED_DIFF = 1   /* y - x */
} dvs_derived_kind_t;

/** The range of x+y or y-x over the solutions (plan C3). */
typedef struct {
    int64_t  lo;          /* inclusive reachable range, signed            */
    int64_t  hi;
    int64_t  implied_lo;  /* the range the per-variable ranges alone allow */
    int64_t  implied_hi;
    uint16_t width;       /* signed width it is evaluated at (no wrap)    */
    uint8_t  precision;   /* dvs_precision_t, of lo/hi                     */
    uint8_t  coupled;     /* EXACT, both per-variable ranges EXACT, and
                           * [lo, hi] strictly inside the implied range    */
    uint32_t n_solves;    /* solver calls made                             */
} dvs_derived_t;

/**
 * EXACT min/max of `x + y` (DVS_DERIVED_SUM) or `y - x` (DVS_DERIVED_DIFF),
 * evaluated signed at width = max(wx + !sx, wy + !sy) + 1 bits so it cannot
 * wrap. `bx`/`by` are the variables' ranges from dvs_analysis_bounds() (any
 * mode); the search runs inside the range they imply, as EXACT bounds does
 * for a variable: one witness solve, then a binary search per end, each
 * probe a solve with `expr >= m` (or `<= m`) added inside a checkpoint,
 * hard constraints only. SAT models go to opts->pool. If a solve runs out
 * of budget, or on a bit-blast context, the implied range, OVER.
 *
 * @return DVS_ANALYSIS_OK, BAD_ARG (also x == y or a bad kind), WIDE (the
 *         width would pass 64 bits; precision UNKNOWN) or UNSAT.
 */
DVS_API int dvs_analysis_derived(dvs_ctx_t *ctx, uint32_t x, uint32_t y, int kind,
                                 const dvs_bounds_t *bx, const dvs_bounds_t *by,
                                 const dvs_analysis_opts_t *opts, dvs_derived_t *out);

/** What one segment's solve found. */
typedef enum {
    DVS_SEG_SAT     = 0,  /* some solution has the variable in the segment  */
    DVS_SEG_UNSAT   = 1,  /* no solution does                               */
    DVS_SEG_UNKNOWN = 2   /* the solve ran out of budget (or bit-blast)     */
} dvs_seg_status_t;

/** An inclusive sub-range of a variable (values as in dvs_bounds_t). */
typedef struct {
    int64_t lo;
    int64_t hi;
    uint8_t status;       /* dvs_seg_status_t                               */
} dvs_segment_t;

/**
 * Which parts of variable `var`'s range hold a solution (results_schema.md
 * "intervals").
 *
 * The range is dvs_analysis_bounds(..., DVS_BOUNDS_EXACT, ...) (the SHAVE
 * range, OVER, if that ran out of budget), written to `range` when not
 * NULL. It is split into `n_equal` sub-ranges of equal size (0 counts as
 * 1; the first ones are one value larger when the size does not divide),
 * and also at each of `cuts`: a cut c starts a new segment at value c
 * (cuts outside the range, or equal to its lo, are ignored; order and
 * duplicates do not matter). Each segment, in value order, gets one solve
 * with `lo <= var <= hi` added in a checkpoint, under opts; its status is
 * that solve's answer. range->n_solves counts every solve. Pins made
 * before the call are dropped, as for EXACT. On a bit-blast context every
 * segment is UNKNOWN.
 *
 * @param out    at least n_cuts + max(n_equal, 1) entries (`cap`).
 * @param n_out  the number of segments written.
 * @return DVS_ANALYSIS_OK, or a dvs_analysis_bounds() code (BAD_ARG also
 *         when cap is too small); *n_out is 0 unless OK.
 */
DVS_API int dvs_analysis_segments(dvs_ctx_t *ctx, uint32_t var,
                                  const int64_t *cuts, uint32_t n_cuts, uint32_t n_equal,
                                  const dvs_analysis_opts_t *opts, dvs_bounds_t *range,
                                  dvs_segment_t *out, uint32_t cap, uint32_t *n_out);

/**
 * The staircase of y over x (plan C4): for each x-segment xsegs[i] (lo/hi
 * inclusive, values as in dvs_bounds_t; e.g. from dvs_analysis_segments()),
 * the EXACT range of y over the solutions with lo <= x <= hi, written to
 * ys[i]. Each is searched as EXACT bounds does, inside `by` (y's range from
 * dvs_analysis_bounds()), with the segment added to every probe; hard
 * constraints only, SAT models to opts->pool, ys[i].n_solves counts the
 * solves. xsegs[i].status is written: UNSAT (no solution has x in the
 * segment; ys[i] precision UNKNOWN), SAT (ys[i] EXACT, or OVER if the
 * budget ran out after a witness) or UNKNOWN (ys[i] is `by`, OVER). On a
 * bit-blast context every segment is UNKNOWN. Pins made before the call
 * are dropped, as for EXACT.
 *
 * @return DVS_ANALYSIS_OK, BAD_ARG (also x == y) or WIDE.
 */
DVS_API int dvs_analysis_staircase(dvs_ctx_t *ctx, uint32_t x, uint32_t y,
                                   const dvs_bounds_t *by, dvs_segment_t *xsegs, uint32_t n,
                                   const dvs_analysis_opts_t *opts, dvs_bounds_t *ys);

/** One answer of dvs_analysis_cell(). */
typedef struct {
    uint8_t  status;      /* dvs_seg_status_t: SAT, UNSAT or UNKNOWN          */
    int64_t  x, y;        /* when SAT: a solution's x and y (a witness)       */
    uint32_t n_solves;    /* 0 when the witness came from opts->pool          */
} dvs_cell_t;

/**
 * Whether some solution has xlo <= x <= xhi and ylo <= y <= yhi (plan C5;
 * values as in dvs_bounds_t, compared in each variable's order). A model in
 * opts->pool inside the box answers SAT at once; otherwise one budgeted
 * solve, hard constraints only, its model to opts->pool. UNKNOWN when the
 * budget runs out, and on a bit-blast context without a pooled witness.
 *
 * @return DVS_ANALYSIS_OK, BAD_ARG (also x == y or an empty box) or WIDE.
 */
DVS_API int dvs_analysis_cell(dvs_ctx_t *ctx, uint32_t x, int64_t xlo, int64_t xhi,
                              uint32_t y, int64_t ylo, int64_t yhi,
                              const dvs_analysis_opts_t *opts, dvs_cell_t *out);

/**
 * Merge segments from dvs_analysis_segments() into intervals: UNSAT ones
 * are dropped, and touching SAT/UNKNOWN ones joined (an interval's status
 * is UNKNOWN if any part was). `out` may be `segs` (in place); it needs n
 * entries.
 *
 * Intervals over-approximate the values solutions take: a segment is kept
 * whole when any value in it is reachable, so a gap narrower than a
 * segment does not show, and an UNKNOWN segment is kept as reachable.
 *
 * @return DVS_PREC_EXACT when every segment was decided (each dropped one
 *         holds no solution, each kept one holds some), else DVS_PREC_OVER.
 */
DVS_API int dvs_analysis_intervals(const dvs_segment_t *segs, uint32_t n, int is_signed,
                                   dvs_segment_t *out, uint32_t *n_out);

/**
 * Split the declared variables into independent groups (results_schema.md
 * "groups"): two variables share a group when a propagator reads both, or
 * links them through variables the compiler made (aux vars, which join
 * groups like any other but get no entry), a guard, or an alias.
 * Variables in different groups are independent; groups may be coarser
 * than the problem's true split (a constraint that propagation fixed at
 * the root still joins its variables, and so does a state variable).
 *
 * `group_of[v]` for each declared variable v in [0, n_decl_vars) receives
 * its group, numbered 0.. in order of each group's first variable; an
 * unconstrained variable is a group of its own. On a bit-blast context all
 * declared variables are one group.
 *
 * @param n        entries in group_of; at least the declared variable count.
 * @param n_groups the number of groups.
 * @return DVS_ANALYSIS_OK, or DVS_ANALYSIS_BAD_ARG (NULL, n too small, not
 *         at the root, or out of memory).
 */
DVS_API int dvs_analysis_groups(dvs_ctx_t *ctx, uint32_t *group_of, uint32_t n,
                                uint32_t *n_groups);

/** A number of solutions (results_schema.md "count"). */
typedef struct {
    uint64_t value;      /* the count, when has_value                       */
    double   log2;       /* log2 of the count when it is > 0, else 0        */
    uint8_t  has_value;  /* value is set: the count fits in 64 bits         */
    uint8_t  precision;  /* dvs_precision_t: EXACT, OVER (an upper bound),
                          * or UNKNOWN (value and log2 not set)             */
    uint32_t n_solves;   /* solver calls made (about, after enumeration
                          * gave up)                                        */
} dvs_count_t;

/**
 * The number of solutions of group `group` (from dvs_analysis_groups(),
 * whose `group_of` and its length `n` are passed here): the distinct
 * values its declared variables take together over the problem's
 * solutions. Groups are independent, so this is the group's count on its
 * own -- unless the problem has no solution, when every group's is 0.
 *
 * First each member's EXACT range (dvs_analysis_bounds()), whose sizes
 * multiply to an upper bound (a range is also cut to 2^(bits not known)).
 * Then, for a group of at most 16 declared variables and enum_limit > 0,
 * dvs_solver_enumerate() of the members, up to enum_limit rows: the exact
 * count if it finishes, else the bound, precision OVER. A group with a
 * variable over 64 bits is UNKNOWN; a bit-blast context gives the bound.
 * opts->max_restarts applies to every solve; opts->time_limit_ms to the
 * range solves only. Pins made before the call are dropped, as for EXACT.
 *
 * @param enum_limit  most solutions to enumerate; 0 = never enumerate.
 * @return DVS_ANALYSIS_OK (with an UNSAT problem: count 0, EXACT), or
 *         DVS_ANALYSIS_BAD_ARG (NULL, n too small, no variable in `group`,
 *         not at the root, out of memory). `out` is written if not NULL.
 */
DVS_API int dvs_analysis_count(dvs_ctx_t *ctx, const uint32_t *group_of, uint32_t n,
                               uint32_t group, uint32_t enum_limit,
                               const dvs_analysis_opts_t *opts, dvs_count_t *out);

/**
 * The problem's count from its groups' counts: their product, with the
 * weakest precision of them; an EXACT 0 in any group makes it an EXACT 0.
 * log2 is the sum; value is set only when every group's is and the product
 * fits in 64 bits. n_solves is the sum.
 */
DVS_API void dvs_analysis_count_product(const dvs_count_t *counts, uint32_t n,
                                        dvs_count_t *out);

/** One answer of dvs_analysis_constraint(). */
typedef enum {
    DVS_REACH_UNKNOWN = 0,  /* the solve ran out of budget                  */
    DVS_REACH_YES     = 1,
    DVS_REACH_NO      = 2
} dvs_reach_t;

/** Whether a constraint can hold and can fail (results_schema.md
 *  "constraints"). */
typedef struct {
    uint8_t  can_hold;       /* dvs_reach_t                                 */
    uint8_t  can_fail;       /* dvs_reach_t; NO: implied (redundant)        */
    uint32_t constraint_id;  /* its constraint_id in the problem            */
    uint32_t n_solves;       /* solver calls made                           */
} dvs_constraint_reach_t;

/* dvs_analysis_enumerate() also returns: */
#define DVS_ANALYSIS_OVER       (-6)  /* more rows than the limit, or a
                                       * solve gave up                     */

/**
 * Every distinct value of vars[0..nv) (1 to 16 declared variables, at most
 * 63 bits) over the solutions of the hard constraints, as
 * dvs_analysis_count() enumerates them: up to `limit` rows of nv values in
 * `rows`, *n_rows of them. Enumerate a whole group to count its solutions
 * by the values of some members (plan C6). opts->max_restarts applies to
 * every solve. Pins made before the call are dropped.
 *
 * @return DVS_ANALYSIS_OK, DVS_ANALYSIS_OVER (*n_rows 0), or BAD_ARG (NULL,
 *         a bad var, not at the root, a bit-blast context, no memory).
 */
DVS_API int dvs_analysis_enumerate(dvs_ctx_t *ctx, const uint32_t *vars, uint32_t nv,
                                   uint32_t limit, const dvs_analysis_opts_t *opts,
                                   int64_t *rows, uint32_t *n_rows);

/* dvs_analysis_constraint() also returns: */
#define DVS_ANALYSIS_COMPILE    (-5)  /* the problem without the constraint
                                       * does not compile on CDCL, or out
                                       * of memory                         */

/**
 * Whether constraint `k` of problem `p` can hold and can fail against the
 * other HARD constraints: the k-th top-level hard constraint in the order
 * they were added (the text form's order), or with `soft` the k-th soft
 * one. Constraints in foreach bodies are not counted.
 *
 * It works on the problem, not a compiled context, since a context cannot
 * drop a hard constraint: for each answer it compiles (CDCL) a copy of `p`
 * without constraint k and without any top-level soft constraint, with the
 * constraint (can_hold) or its negation `!` (can_fail) added as hard, and
 * solves once within `opts` (NULL: no limit). With opts->pool, an answer
 * is YES without a solve when a pooled model satisfies every other hard
 * constraint and makes the constraint hold (can_hold) or fail (can_fail);
 * each solve's model is added to the pool. Distributions, all-different
 * and foreach constraints stay. When the other hard constraints have no
 * solution both answers are NO. `p` is not changed.
 *
 * @return  DVS_ANALYSIS_OK; DVS_ANALYSIS_BAD_ARG for NULL or `k` out of
 *          range; DVS_ANALYSIS_COMPILE (answers UNKNOWN).
 */
DVS_API int dvs_analysis_constraint(const dvs_problem_t *p, int soft, uint32_t k,
                                    const dvs_analysis_opts_t *opts,
                                    dvs_constraint_reach_t *out);

/* ---- witness pool (plan C2) ----
 *
 * A bounded set of full solutions of a problem's hard constraints, shared by
 * the analyses of one run through dvs_analysis_opts_t.pool. Each model keeps
 * every variable's value and, evaluated when it is added, whether each
 * top-level hard and soft constraint holds on it (dvs_expr_truth; a
 * constraint it cannot evaluate counts as unknown). Models come from SAT
 * probes (which may violate the one constraint they negate) and from
 * dvs_analysis_pool_sample(). Duplicates are dropped; when full, new models
 * are dropped. A model only ever proves YES answers.
 */

/** A pool of up to `cap` models of `p`, which must outlive it. NULL when out
 *  of memory or for a NULL `p` or zero `cap`. */
DVS_API dvs_analysis_pool_t *dvs_analysis_pool_new(const dvs_problem_t *p, uint32_t cap);
DVS_API void dvs_analysis_pool_free(dvs_analysis_pool_t *pool);

/** Add the current solution of `ctx` (compiled from the pool's problem, after
 *  DVS_SOLVE_OK). 1 if added, 0 if a duplicate or the pool is full. */
DVS_API int dvs_analysis_pool_add(dvs_analysis_pool_t *pool, const dvs_ctx_t *ctx);

/**
 * Add up to `n` draws of the normal solve path (hard and soft constraints,
 * CDCL engine) with seeds seed, seed+1, ... (seed 0 counts as 1), within
 * `opts` per solve (its pool is ignored). Deterministic for the same seed.
 *
 * @return  The number of models added, or DVS_ANALYSIS_COMPILE.
 */
DVS_API int dvs_analysis_pool_sample(dvs_analysis_pool_t *pool, uint32_t n, uint64_t seed,
                                     const dvs_analysis_opts_t *opts);

/**
 * Draw `n` solutions of `p` as dvs_analysis_pool_sample() does (same seeds,
 * same solve path, so the default sampler's distribution) and keep every
 * one, duplicates included: for estimating how often values occur (plan C6).
 * Each draw that solves appends the values of vars[0..n_sel) to `out`
 * (room for n * n_sel values); draws that time out are skipped and an
 * UNSAT draw ends the run. `*n_out` is the number of draws kept.
 *
 * @return  DVS_ANALYSIS_OK, BAD_ARG (NULL or a var out of range), or
 *          DVS_ANALYSIS_COMPILE.
 */
DVS_API int dvs_analysis_sample(const dvs_problem_t *p, uint32_t n, uint64_t seed,
                                const dvs_analysis_opts_t *opts, const uint32_t *vars,
                                uint32_t n_sel, int64_t *out, uint32_t *n_out);

/** The number of models held. */
DVS_API uint32_t dvs_analysis_pool_size(const dvs_analysis_pool_t *pool);

/** Solver calls dvs_analysis_pool_sample() made. */
DVS_API uint32_t dvs_analysis_pool_solves(const dvs_analysis_pool_t *pool);

/** Model i's values, indexed by variable id (n_vars of the problem); NULL
 *  when i is out of range. Read as for dvs_solver_get_value(). */
DVS_API const int64_t *dvs_analysis_pool_model(const dvs_analysis_pool_t *pool, uint32_t i);

/** Whether constraint k (as for dvs_analysis_constraint()) holds on model i:
 *  1, 0, or -1 when it could not be evaluated or is out of range. */
DVS_API int dvs_analysis_pool_holds(const dvs_analysis_pool_t *pool, uint32_t i,
                                    int soft, uint32_t k);

#ifdef __cplusplus
}
#endif

#endif /* DVS_ANALYSIS_H */
