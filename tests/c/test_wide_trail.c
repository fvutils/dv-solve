/*
 * test_wide_trail.c -- tier-2 (> 64-bit) variable bounds: storage, the
 * representable-range defaults, the order (var_wide_lt), and trail record /
 * backtrack, at 65, 128 (two-word fast case) and 200 bits (word loops).
 *
 * Nothing compiles to a tier-2 variable yet, so the test compiles a narrow
 * problem and turns its variables into tier-2 ones with dvs_var_init_wide.
 */
#include "dv_solve.h"
#include "dvs_ctx.h"
#include "dvs_trail.h"
#include "dvs_wide.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures = 0;
#define CHECK(c) do { if (!(c)) { \
    fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #c); \
    failures++; } } while (0)

#define CTX_SIZE (1u << 20)
#define MAXW 4  /* words for 200 bits */

static int _eq(const uint64_t *a, const uint64_t *b, uint32_t width) {
    return dvs_bv_eq(a, b, width);
}

static void _run(uint32_t width) {
    dvs_builder_t *b = dvs_builder_create(0, NULL);
    for (uint32_t i = 0; i < 3; i++) dvs_builder_add_var(b, i, 8, 0, 0, 255);
    size_t sz = 0;
    dvs_problem_t *p = dvs_builder_finalize(b, &sz);
    void *buf = calloc(1, CTX_SIZE);
    dvs_block_alloc_t *ba = dvs_block_alloc_create(NULL, CTX_SIZE);
    dvs_ctx_t *ctx = dvs_solver_create(buf, CTX_SIZE, ba);
    CHECK(ctx != NULL);
    CHECK(dvs_solver_compile(ctx, p) == DVS_COMPILE_OK);

    /* var 0 unsigned, var 1 signed, both default full range; var 2 narrow. */
    Variable *u = &ctx->vars[0], *s = &ctx->vars[1], *n = &ctx->vars[2];
    CHECK(dvs_var_init_wide(ctx, u, width, 0, NULL, NULL) == 0);
    CHECK(dvs_var_init_wide(ctx, s, width, VAR_SIGNED, NULL, NULL) == 0);
    CHECK(VAR_IS_TIER2(u->flags) && VAR_IS_TIER2(s->flags));
    CHECK(var_wide_nl(u) == (width + 63) / 64);

    uint64_t zero[MAXW], ones[MAXW], smin[MAXW], smax[MAXW], m1[MAXW];
    dvs_bv_zero(zero, width);
    dvs_bv_ones(ones, width);
    dvs_bv_zero(smin, width); dvs_bv_set_bit(smin, width - 1, 1);
    dvs_bv_ones(smax, width); dvs_bv_set_bit(smax, width - 1, 0);
    dvs_bv_ones(m1, width);   /* -1 when signed */

    CHECK(_eq(var_lo_wide(ctx, u), zero, width));
    CHECK(_eq(var_hi_wide(ctx, u), ones, width));
    CHECK(_eq(var_lo_wide(ctx, s), smin, width));
    CHECK(_eq(var_hi_wide(ctx, s), smax, width));

    /* Order: unsigned 0 < ones; signed min < -1 < 0 < max. */
    CHECK(var_wide_lt(u, zero, ones) && !var_wide_lt(u, ones, zero));
    CHECK(var_wide_lt(s, smin, m1) && var_wide_lt(s, m1, zero) &&
          var_wide_lt(s, zero, smax) && !var_wide_lt(s, smax, smin));
    CHECK(!var_wide_lt(u, ones, ones));
    if (width <= 128) {
        CHECK(dvs_u128_eq(var_hi128(ctx, u), dvs_u128_ld(ones)));
        CHECK(dvs_u128_eq(var_lo128(ctx, s), dvs_u128_ld(smin)));
    }

    /* A value with bits in every word: 1 at bit 0, 63, 64, width-2. */
    uint64_t a[MAXW], c[MAXW];
    dvs_bv_zero(a, width);
    dvs_bv_set_bit(a, 0, 1); dvs_bv_set_bit(a, 63, 1);
    dvs_bv_set_bit(a, 64, 1); dvs_bv_set_bit(a, width - 2, 1);
    dvs_bv_copy(c, a, width);
    dvs_bv_set_bit(c, width - 1, 1);

    uint64_t ntc = ctx->trail_count;
    trail_push_level(ctx);                         /* mark 0 */
    CHECK(trail_record_lb_wide(ctx, 0, a) == 0);
    CHECK(trail_record_ub_wide(ctx, 1, a) == 0);
    CHECK(ctx->trail_top->value_size == TRAIL_VALUE_WIDE);
    CHECK(trail_record_lb_wide(ctx, 2, a) == -1);  /* narrow var refused */
    CHECK(trail_record_lb(ctx, 0, 5) == -1);       /* int64 path refuses tier-2 */
    CHECK(_eq(var_lo_wide(ctx, u), a, width));
    CHECK(_eq(var_hi_wide(ctx, s), a, width));

    trail_push_level(ctx);                         /* mark 1 */
    CHECK(trail_record_ub_wide(ctx, 0, c) == 0);
    CHECK(trail_record_lb_wide(ctx, 1, m1) == 0);
    CHECK(trail_record_ub(ctx, 2, 100) == 0);      /* a narrow one in between */
    CHECK(trail_record_lb_wide(ctx, 0, c) == 0);   /* twice on one var */
    CHECK(_eq(var_lo_wide(ctx, u), c, width) && _eq(var_hi_wide(ctx, u), c, width));
    CHECK(_eq(var_lo_wide(ctx, s), m1, width));

    trail_backtrack(ctx, 1);
    CHECK(_eq(var_lo_wide(ctx, u), a, width));
    CHECK(_eq(var_hi_wide(ctx, u), ones, width));
    CHECK(_eq(var_lo_wide(ctx, s), smin, width));
    CHECK(_eq(var_hi_wide(ctx, s), a, width));
    CHECK(n->hi == 255);

    trail_backtrack(ctx, 0);
    CHECK(_eq(var_lo_wide(ctx, u), zero, width));
    CHECK(_eq(var_hi_wide(ctx, s), smax, width));
    CHECK(ctx->trail_count == ntc);

    dvs_solver_destroy(ctx);
    dvs_builder_free_problem(b, p, sz);
    dvs_builder_destroy(b);
    dvs_block_alloc_destroy(ba);
    free(buf);
}

int main(void) {
    static const uint32_t widths[] = { 65, 127, 128, 129, 200 };
    for (size_t i = 0; i < sizeof widths / sizeof widths[0]; i++) _run(widths[i]);
    if (failures) { fprintf(stderr, "test_wide_trail: %d failures\n", failures); return 1; }
    printf("test_wide_trail: OK\n");
    return 0;
}
