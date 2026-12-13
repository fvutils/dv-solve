/*
 * The compile gate for wide (65..128-bit) variables (wide_vars.md, item 4.2).
 *
 * With dvs_wide_accept off (the default) every problem with a variable wider
 * than 64 bits is refused with DVS_COMPILE_UNSUPPORTED_WIDTH, as before.
 * With it on, dvs_solver_compile makes such a variable tier-2 (full declared
 * range) when nothing constrains it, and refuses the whole problem when a
 * constraint names it (no wide constraint is supported yet), when it is wider
 * than 128 bits, or when an incremental add declares it.
 */
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>

#include "dv_solve.h"
#include "dvs_wide.h"

static int failures = 0;
#define CHECK(c) do { if (!(c)) { \
    fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #c); \
    failures++; } } while (0)

static dvs_expr_t V(dvs_builder_t *b, uint32_t id) { return dvs_builder_expr_var(b, id); }
static dvs_expr_t K(dvs_builder_t *b, int64_t v) { return dvs_builder_expr_const(b, v, 0); }
static dvs_expr_t BIN(dvs_builder_t *b, dvs_binop_t op, dvs_expr_t l, dvs_expr_t r) {
    return dvs_builder_expr_binary(b, op, l, r);
}

enum { NONE, NARROW_ONLY, WIDE_LT, WIDE_EQ_WIDE, WIDE_IN_ITE };

/* var 0: `w`-bit wide var (signed if `sgn`), var 1: 100-bit, var 2: 8-bit.
 * `shape` picks the constraints. Compiles into a new context; returns the
 * code and leaves the context in *out (caller frees). */
static int _compile(uint16_t w, int sgn, int shape, dvs_ctx_t **out) {
    dvs_builder_t *b = dvs_builder_create(0, NULL);
    dvs_builder_add_var(b, 0, w, sgn, 0, INT64_MAX);
    dvs_builder_add_var(b, 1, 100, 0, 0, INT64_MAX);
    dvs_builder_add_var(b, 2, 8, 0, 0, 255);
    switch (shape) {
    case NARROW_ONLY:
        dvs_builder_add_constraint(b, BIN(b, DVS_BIN_LT, V(b, 2), K(b, 5)));
        break;
    case WIDE_LT:
        dvs_builder_add_constraint(b, BIN(b, DVS_BIN_LT, V(b, 0), K(b, 5)));
        break;
    case WIDE_EQ_WIDE:
        dvs_builder_add_constraint(b, BIN(b, DVS_BIN_EQ, V(b, 1), V(b, 0)));
        break;
    case WIDE_IN_ITE:   /* buried: (v2 < 5) || (v1 < 7) */
        dvs_builder_add_constraint(b, BIN(b, DVS_BIN_OR,
            BIN(b, DVS_BIN_LT, V(b, 2), K(b, 5)),
            BIN(b, DVS_BIN_LT, V(b, 1), K(b, 7))));
        break;
    default: break;
    }
    size_t sz = 0;
    dvs_problem_t *p = dvs_builder_finalize(b, &sz);
    dvs_ctx_t *ctx = dvs_solver_new(NULL);
    int rc = dvs_solver_compile(ctx, p);
    dvs_builder_free_problem(b, p, sz);
    dvs_builder_destroy(b);
    *out = ctx;
    return rc;
}

static int _try(uint16_t w, int sgn, int shape) {
    dvs_ctx_t *ctx = NULL;
    int rc = _compile(w, sgn, shape, &ctx);
    dvs_solver_free(ctx);
    return rc;
}

int main(void) {
    /* Off: unchanged. */
    dvs_wide_accept = 0;
    CHECK(_try(128, 0, NONE) == DVS_COMPILE_UNSUPPORTED_WIDTH);
    CHECK(_try(65, 0, NARROW_ONLY) == DVS_COMPILE_UNSUPPORTED_WIDTH);

    dvs_wide_accept = 1;

    /* Unconstrained wide variables compile, as tier-2 with the full range. */
    {
        dvs_ctx_t *ctx = NULL;
        CHECK(_compile(128, 0, NARROW_ONLY, &ctx) == DVS_COMPILE_OK);
        const Variable *v0 = &ctx->vars[0], *v1 = &ctx->vars[1];
        CHECK(VAR_IS_TIER2(v0->flags) && v0->width == 128);
        CHECK(VAR_IS_TIER2(v1->flags) && v1->width == 100);
        CHECK(!VAR_IS_TIER2(ctx->vars[2].flags));
        const uint64_t *lo = var_lo_wide_mut(ctx, v0), *hi = var_hi_wide_mut(ctx, v0);
        CHECK(lo[0] == 0 && lo[1] == 0);
        CHECK(hi[0] == UINT64_MAX && hi[1] == UINT64_MAX);
        lo = var_lo_wide_mut(ctx, v1); hi = var_hi_wide_mut(ctx, v1);
        CHECK(lo[0] == 0 && lo[1] == 0);
        CHECK(hi[0] == UINT64_MAX && hi[1] == (1ULL << 36) - 1);
        dvs_solver_free(ctx);
    }
    {
        dvs_ctx_t *ctx = NULL;
        CHECK(_compile(65, 1, NONE, &ctx) == DVS_COMPILE_OK);
        const Variable *v0 = &ctx->vars[0];
        const uint64_t *lo = var_lo_wide_mut(ctx, v0), *hi = var_hi_wide_mut(ctx, v0);
        CHECK(VAR_IS_TIER2(v0->flags) && (v0->flags & VAR_SIGNED));
        CHECK(lo[0] == 0 && lo[1] == 1);              /* -2^64 */
        CHECK(hi[0] == UINT64_MAX && hi[1] == 0);     /* 2^64 - 1 */
        dvs_solver_free(ctx);
    }

    /* Any constraint naming a wide variable: refused (none supported yet). */
    CHECK(_try(128, 0, WIDE_LT) == DVS_COMPILE_UNSUPPORTED_WIDTH);
    CHECK(_try(100, 0, WIDE_EQ_WIDE) == DVS_COMPILE_UNSUPPORTED_WIDTH);
    CHECK(_try(70, 0, WIDE_IN_ITE) == DVS_COMPILE_UNSUPPORTED_WIDTH);

    /* Wider than the int128 tier: refused even unconstrained. */
    CHECK(_try(129, 0, NONE) == DVS_COMPILE_UNSUPPORTED_WIDTH);

    /* An incremental add declaring a wide variable: still refused. */
    {
        dvs_ctx_t *ctx = NULL;
        CHECK(_compile(80, 0, NARROW_ONLY, &ctx) == DVS_COMPILE_OK);
        uint32_t m = dvs_solver_n_vars(ctx);
        dvs_builder_t *ab = dvs_builder_create(0, NULL);
        dvs_builder_add_var(ab, m, 65, 0, 0, INT64_MAX);
        size_t asz = 0;
        dvs_problem_t *ap = dvs_builder_finalize(ab, &asz);
        CHECK(dvs_solver_add_constraint(ctx, ap) == DVS_COMPILE_UNSUPPORTED_WIDTH);
        CHECK(dvs_solver_n_vars(ctx) == m);
        dvs_builder_free_problem(ab, ap, asz);
        dvs_builder_destroy(ab);
        dvs_solver_free(ctx);
    }

    dvs_wide_accept = 0;
    if (failures) { fprintf(stderr, "%d failure(s)\n", failures); return 1; }
    printf("test_wide_gate: ok\n");
    return 0;
}
