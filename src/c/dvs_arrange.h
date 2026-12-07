/**
 * dvs_arrange.h -- demands and growth over templates, in C: the
 * arrangement of dv_solve.arrange (Python), call for call, so that the
 * same inputs and seed give the same solution in either.
 *
 * Ports are numbered, not named: a template's output and input ports in
 * the order given to dvs_arrange_template() (the Python dicts' order).
 * A leaf of an offer is a fixed value or a context variable
 * (dvs_arr_leaf_t). Calls that add to the context return 0, or:
 * DVS_ARR_UNSAT (an add was unsat at once), DVS_ARR_FULL (the context
 * can hold no more), or a negative code from the context.
 *
 * Not yet: reach hulls (ranges are kept but prune nothing), level growth,
 * share.
 */
#ifndef DVS_ARRANGE_H
#define DVS_ARRANGE_H

#include <stdint.h>
#include "dv_solve.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct dvs_arrange dvs_arrange_t;

#define DVS_ARR_GROW_LEVELS 0
#define DVS_ARR_GROW_PATH   1

#define DVS_ARR_SOLVE_LIMIT  3   /**< needs more instances than the limit */
#define DVS_ARR_SOLVE_DEEPER 4   /**< no solution within max_levels levels */

#define DVS_ARR_UNSAT  (-1002)
#define DVS_ARR_FULL   (-1001)
#define DVS_ARR_NONE   UINT32_MAX

#define DVS_ARR_TABLE_MIN 16

typedef struct { uint32_t tid, port; } dvs_arr_port_t;
typedef struct { uint8_t is_value; int64_t v; } dvs_arr_leaf_t;

/** max_levels < 0: no cap. NULL for a bad growth or out of memory. */
DVS_API dvs_arrange_t *dvs_arrange_new(dvs_ctx_t *ctx, uint32_t limit, int growth,
                                       uint32_t short_restarts, int32_t max_levels);
DVS_API void dvs_arrange_free(dvs_arrange_t *a);

/** A template: `p` over its variables 0..n-1; port j's variables are
 * vars[off_j .. off_j+len[j]) with off_j the sum of the earlier lengths.
 * Returns its id (>= 0) or a negative code. */
DVS_API int dvs_arrange_template(dvs_arrange_t *a, const dvs_problem_t *p,
                                 uint32_t n_out, const uint32_t *out_len,
                                 const uint32_t *out_vars,
                                 uint32_t n_in, const uint32_t *in_len,
                                 const uint32_t *in_vars,
                                 uint32_t n_fixed, const uint32_t *fixed_vars,
                                 const int64_t *fixed_vals,
                                 uint32_t n_ranges, const uint32_t *range_vars,
                                 const int64_t *range_lo, const int64_t *range_hi);
DVS_API int dvs_arrange_candidates(dvs_arrange_t *a, uint32_t tid, uint32_t port,
                                   uint32_t n, const dvs_arr_port_t *serving);
/** Fixed offers to input `port` of `tid`: n_offers rows of the port's
 * width each. */
DVS_API int dvs_arrange_offer(dvs_arrange_t *a, uint32_t tid, uint32_t port,
                              uint32_t n_offers, const int64_t *values);
/** 1, or 0 when the pin is unsat at once; negative on error. */
DVS_API int dvs_arrange_fix(dvs_arrange_t *a, uint32_t var, int64_t value);
/** The scenario's demand; offers are n_offers rows of n_leaves leaves,
 * presence[k] the offer's presence variable or DVS_ARR_NONE (presence may
 * be NULL). Returns its index, or a negative code. */
DVS_API int dvs_arrange_demand(dvs_arrange_t *a, uint32_t n_leaves, const uint32_t *leaves,
                               uint32_t n_ext, const dvs_arr_port_t *extends,
                               int exactly_one, uint32_t n_offers,
                               const dvs_arr_leaf_t *offers, const uint32_t *presence,
                               uint32_t n_ranges, const uint32_t *range_vars,
                               const int64_t *range_lo, const int64_t *range_hi);
/** Solve, growing between solves. Returns DVS_SOLVE_OK-like codes as
 * dvs_solver_solve, or DVS_ARR_SOLVE_LIMIT / _DEEPER; negative on error. */
DVS_API int dvs_arrange_solve(dvs_arrange_t *a, const dvs_solve_opts_t *opts);
/** Context variable `var`'s value in the last solution (0 if none). */
DVS_API int64_t dvs_arrange_get_value(const dvs_arrange_t *a, uint32_t var);
DVS_API uint32_t dvs_arrange_n_instances(const dvs_arrange_t *a);
DVS_API uint32_t dvs_arrange_n_demands(const dvs_arrange_t *a);
/** What served demand `d` in the last solution: 1 an instance (*inst), 2 an
 * offer, 0 nothing (Python's supplier_of). */
DVS_API int dvs_arrange_supplier_of(const dvs_arrange_t *a, uint32_t d, uint32_t *inst);
/** Instance `i`'s template and first context variable; -1 when there is none. */
DVS_API int dvs_arrange_instance(const dvs_arrange_t *a, uint32_t i, uint32_t *tid,
                                 uint32_t *base);
/** The demand of instance `i`'s input `port`, or -1. */
DVS_API int32_t dvs_arrange_instance_input(const dvs_arrange_t *a, uint32_t i, uint32_t port);
DVS_API int dvs_arrange_full(const dvs_arrange_t *a);
DVS_API uint32_t dvs_arrange_rounds(const dvs_arrange_t *a);
/* unsat_reach: 1 when the hulls proved the scenario unsat at any depth,
 * with the demand and its excluded leaf (-1: nothing can serve it) */
DVS_API int dvs_arrange_unsat_reach(const dvs_arrange_t *a, int32_t *demand, int32_t *leaf);
DVS_API uint32_t dvs_arrange_skipped(const dvs_arrange_t *a);
/* pruned_from: -1 when no pruned levels stand */
DVS_API int32_t dvs_arrange_pruned_from(const dvs_arrange_t *a);

#ifdef __cplusplus
}
#endif
#endif
