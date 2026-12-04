/*
 * dvs_enumerate.c -- every distinct projection of a problem's solutions.
 *
 * Solve, record the projected values, forbid them (a clause of `x != v`
 * disjuncts, one per projected variable), and solve again until there is no
 * solution. The forbidding clauses are propagators added inside a
 * checkpoint, so the context is left as it was found. A state-chain planner
 * builds a writer's transition relation this way: its input pinned, its
 * outputs projected (docs/design/growing-problems-design.md 4.3).
 */
#include <stdint.h>
#include <string.h>
#include "dvs_propagator.h"
#include "dvs_ctx.h"
#include "dvs_search.h"
#include "dvs_writer.h"
#include "dv_solve.h"

int dvs_solver_enumerate(dvs_ctx_t *ctx, uint32_t n_proj, const uint32_t *proj,
                         uint32_t max_sols, int64_t *out, uint64_t seed,
                         uint32_t max_restarts) {
    if (!ctx || n_proj == 0 || n_proj > MAX_DISJ_CLAUSES || !proj || (max_sols && !out))
        return -1;
    for (uint32_t i = 0; i < n_proj; i++)
        if (proj[i] >= ctx->n_vars) return -1;
    int cp = dvs_solver_checkpoint(ctx);
    if (cp < 0) return -1;
    /* The clause watches each variable's representative: an alias
     * (`o.d1 == i.d1` compiles to one) is never assigned, so a clause on it
     * never fires and the same row came back until the propagator table was
     * full. */
    uint32_t rep[MAX_DISJ_CLAUSES];
    for (uint32_t i = 0; i < n_proj; i++) {
        uint32_t id = proj[i];
        if (ctx->var_alias) while (ctx->var_alias[id] != id) id = ctx->var_alias[id];
        rep[i] = id;
    }
    uint32_t ops[MAX_DISJ_CLAUSES];
    for (uint32_t i = 0; i < n_proj; i++) ops[i] = DVS_BIN_NEQ;
    int64_t vals[MAX_DISJ_CLAUSES];
    int count = 0;
    for (;;) {
        dvs_solve_opts_t o;
        memset(&o, 0, sizeof o);
        o.seed = seed;
        o.use_lcg = 1;
        o.max_restarts = max_restarts;
        dvs_result_t rc = dvs_solver_solve(ctx, &o);
        if (rc == DVS_SOLVE_UNSAT) break;
        if (rc != DVS_SOLVE_OK) { count = -2; break; }
        if ((uint32_t)count >= max_sols) { count = -3; break; }
        for (uint32_t i = 0; i < n_proj; i++) {
            vals[i] = dvs_solver_get_value(ctx, proj[i]);
            out[(size_t)count * n_proj + i] = vals[i];
        }
        count++;
        dvs_search_discard(ctx);
        ctx->problem_fp = 0;
        ctx->wmemo_epoch++;
        uint32_t ref = prop_add_disj_clause(ctx, n_proj, rep, ops, vals, 1, NULL);
        if (ref == EXPR_NULL) {
            count = -1;
            break;
        }
        prop_enqueue(ctx, ref);   /* the pins may fix every one already */
        if (dvs_solver_propagate(ctx) == PROP_CONFLICT) {
            if (ctx->prop_aborted) { ctx->prop_aborted = 0; continue; }
            break;
        }
    }
    dvs_solver_restore(ctx, (uint32_t)cp);
    return count;
}
