/*
 * dvs_instance.c -- templates and their instances (docs/design/
 * scenario-shapes-design.md 4.2, step G1b).
 *
 * A template is a problem over its own variables 0..n-1, kept in the
 * context. An instance is a fresh presence variable `e` followed by n fresh
 * variables, with the template's constraints over them added guarded by `e`
 * (dvs_solver_add_constraint_guarded): the instance's variables are a group
 * whose presence is `e`. Instantiating copies the template's expressions
 * with each variable renumbered (dvs_tmpl_assemble) and compiles the copy;
 * nothing goes back to the caller.
 */
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "dv_solve.h"
#include "dvs_ctx.h"
#include "dvs_problem.h"
#include "dvs_tmpl.h"

typedef struct dvs_template_s {
    dvs_problem_t *img;     /* the template's own copy                  */
    size_t         size;
    uint32_t       n_vars;
} dvs_template_t;

static size_t _image_size(const dvs_problem_t *p) {
    return offsetof(dvs_problem_t, pool) + sizeof(dvs_pool_t) + (size_t)p->pool.used;
}

void dvs_instance_free(dvs_ctx_t *ctx) {
    for (uint32_t i = 0; i < ctx->n_tmpl; i++)
        dvs_ctx_free(ctx, ctx->tmpl[i].img, ctx->tmpl[i].size);
    dvs_ctx_free(ctx, ctx->tmpl, (size_t)ctx->tmpl_cap * sizeof(dvs_template_t));
    ctx->tmpl = NULL;
    ctx->n_tmpl = ctx->tmpl_cap = 0;
}

int dvs_solver_add_template(dvs_ctx_t *ctx, const dvs_problem_t *p) {
    if (!ctx || !p) return DVS_COMPILE_BAD_VAR;
    /* What a guarded add refuses, and what needs a slot or an array */
    if (p->n_softs || p->n_dists || p->n_alldiffs || p->n_arrays || p->n_foreachs
            || p->n_imports || p->n_exports || p->n_array_exports || p->n_befores)
        return DVS_COMPILE_ADD_UNSUPPORTED;
    /* Its variables are exactly 0..n-1, each declared once */
    uint32_t n = p->n_vars, seen = 0;
    for (dvs_expr_t r = n ? p->vars_head : EXPR_NULL; r != EXPR_NULL;) {
        const VarSpec *vs = POOL_PTR(p, r);
        if (vs->var_id >= n) return DVS_COMPILE_BAD_VAR;
        seen++;
        r = vs->next;
    }
    if (seen != n) return DVS_COMPILE_BAD_VAR;
    if (ctx->n_tmpl == ctx->tmpl_cap) {
        uint32_t cap = ctx->tmpl_cap ? 2u * ctx->tmpl_cap : 8u;
        dvs_template_t *t = (dvs_template_t *)dvs_ctx_resize(
            ctx, ctx->tmpl, (size_t)ctx->tmpl_cap * sizeof *t, (size_t)cap * sizeof *t);
        if (!t) return DVS_COMPILE_NOMEM;
        ctx->tmpl = t;
        ctx->tmpl_cap = cap;
    }
    size_t sz = _image_size(p);
    dvs_problem_t *img = (dvs_problem_t *)dvs_ctx_resize(ctx, NULL, 0, sz);
    if (!img) return DVS_COMPILE_NOMEM;
    memcpy(img, p, sz);
    img->pool.capacity = img->pool.used;
    ctx->tmpl[ctx->n_tmpl] = (dvs_template_t){ img, sz, n };
    return (int)ctx->n_tmpl++;
}

uint32_t dvs_template_n_vars(const dvs_ctx_t *ctx, uint32_t tid) {
    return ctx && tid < ctx->n_tmpl ? ctx->tmpl[tid].n_vars : 0;
}

/* Add the problem `b` holds to the context, guarded by `guard` unless it is
 * EXPR_NULL, and release it. */
static int _add_built(dvs_ctx_t *ctx, dvs_builder_t *b, uint32_t guard) {
    size_t sz = 0;
    dvs_problem_t *p = dvs_builder_finalize(b, &sz);
    if (!p) return DVS_COMPILE_NOMEM;
    int rc = guard == EXPR_NULL ? dvs_solver_add_constraint(ctx, p)
                                : dvs_solver_add_constraint_guarded(ctx, p, guard);
    dvs_builder_free_problem(b, p, sz);
    return rc;
}

int dvs_solver_instantiate(dvs_ctx_t *ctx, uint32_t tid, uint32_t *presence,
                           uint32_t *base) {
    if (!ctx || tid >= ctx->n_tmpl) return DVS_COMPILE_BAD_VAR;
    const dvs_template_t *t = &ctx->tmpl[tid];
    const uint32_t e = ctx->n_vars, b0 = e + 1u;
    if (t->n_vars > UINT32_MAX - b0) return DVS_COMPILE_BAD_VAR;

    /* The presence variable, on its own: the guarded add needs it declared */
    dvs_builder_t *b = dvs_builder_create(0, ctx->alloc);
    if (!b) return DVS_COMPILE_NOMEM;
    int rc = dvs_builder_add_var(b, e, 1, 0, 0, 1) == EXPR_NULL ? DVS_COMPILE_NOMEM
                                                                : _add_built(ctx, b, EXPR_NULL);
    dvs_builder_destroy(b);
    if (rc != 0) return rc;

    uint32_t *map = (uint32_t *)dvs_ctx_resize(ctx, NULL, 0,
                                               (size_t)(t->n_vars ? t->n_vars : 1) * sizeof *map);
    b = map ? dvs_builder_create(0, ctx->alloc) : NULL;
    rc = DVS_COMPILE_NOMEM;
    if (!b) goto out;
    const dvs_problem_t *p = t->img;
    for (dvs_expr_t r = t->n_vars ? p->vars_head : EXPR_NULL; r != EXPR_NULL;) {
        const VarSpec *vs = POOL_PTR(p, r);
        uint32_t j = b0 + vs->var_id;
        map[vs->var_id] = j;
        if (dvs_builder_add_var(b, j, vs->width, vs->is_signed, vs->lo, vs->hi) == EXPR_NULL
                || dvs_builder_set_var_kind(b, j, (dvs_var_kind_t)vs->kind)
                || dvs_builder_set_var_order(b, j, vs->order))
            goto out;
        r = vs->next;
    }
    uint32_t n_prios = 0;
    if (dvs_tmpl_assemble(b, p, map, NULL, 0, 0, &n_prios, NULL) != 0) goto out;
    rc = _add_built(ctx, b, e);
    if (rc == 0) {
        if (presence) *presence = e;
        if (base) *base = b0;
    }
out:
    if (b) dvs_builder_destroy(b);
    dvs_ctx_free(ctx, map, (size_t)(t->n_vars ? t->n_vars : 1) * sizeof *map);
    return rc;
}
