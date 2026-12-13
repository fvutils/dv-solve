/*
 * test_wide_trail.c -- tier-2 (> 64-bit) variable bounds: storage, the
 * representable-range defaults, the order (var_wide_lt), and trail record /
 * backtrack, wide literals (truth, negation, strictness), at 65, 128 (two-word fast case) and 200 bits (word loops).
 *
 * Nothing compiles to a tier-2 variable yet, so the test compiles a narrow
 * problem and turns its variables into tier-2 ones with dvs_var_init_wide.
 */
#include "dv_solve.h"
#include "dvs_ctx.h"
#include "dvs_trail.h"
#include "dvs_wide.h"
#include "dvs_lcg.h"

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

    /* A value with bits in every word: 1 at bit 0, 63, 64 (below the
     * top bit), width-2; c adds the top bit. */
    uint64_t a[MAXW], c[MAXW];
    dvs_bv_zero(a, width);
    dvs_bv_set_bit(a, 0, 1); dvs_bv_set_bit(a, 63, 1);
    if (64 < width - 1) dvs_bv_set_bit(a, 64, 1);   /* not the top bit */
    dvs_bv_set_bit(a, width - 2, 1);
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

    /* Wide literals, with u in [a, ones] and s in [smin, a]. */
    Literal L;
#define LIT(var, lb, st, w) (dvs_wide_lit(ctx, (var), (lb), (st), (w), &L) == 0 ? L : L)
    Literal u_ge_a = LIT(0, 1, 0, a), u_gt_a = LIT(0, 1, 1, a);
    Literal u_le_a = LIT(0, 0, 0, a), u_ge_c = LIT(0, 1, 0, c);
    Literal s_le_a = LIT(1, 0, 0, a), s_lt_a = LIT(1, 0, 1, a);
    Literal s_gt_a = LIT(1, 1, 1, a), s_ge_c = LIT(1, 1, 0, c);
#undef LIT
    CHECK(u_ge_a.lflags == LIT_WIDE && u_gt_a.lflags == (LIT_WIDE | LIT_STRICT));
    CHECK(_eq(literal_wide_words(ctx, u_ge_c), c, width));
    CHECK(literal_is_true(ctx, u_ge_a) && !literal_is_false(ctx, u_ge_a));
    CHECK(!literal_is_true(ctx, u_gt_a) && !literal_is_false(ctx, u_gt_a));
    CHECK(!literal_is_true(ctx, u_le_a) && !literal_is_false(ctx, u_le_a));
    CHECK(!literal_is_true(ctx, u_ge_c) && !literal_is_false(ctx, u_ge_c));
    CHECK(literal_is_true(ctx, s_le_a) && !literal_is_false(ctx, s_le_a));
    CHECK(!literal_is_true(ctx, s_lt_a) && !literal_is_false(ctx, s_lt_a));
    CHECK(!literal_is_true(ctx, s_gt_a) && literal_is_false(ctx, s_gt_a));
    CHECK(!literal_is_true(ctx, s_ge_c) && !literal_is_false(ctx, s_ge_c));
    /* Negation: same words, other direction, strictness toggled. */
    Literal ng = literal_negate(u_ge_a);                /* u < a */
    CHECK(ng.is_lb == 0 && ng.lflags == (LIT_WIDE | LIT_STRICT) && ng.bound == u_ge_a.bound);
    CHECK(literal_is_false(ctx, ng) && !literal_is_true(ctx, ng));
    Literal nn = literal_negate(ng);
    CHECK(memcmp(&nn, &u_ge_a, sizeof nn) == 0);
    CHECK(literal_is_true(ctx, literal_negate(s_gt_a)));   /* s <= a */
    CHECK(watch_key_wide(u_ge_a) != watch_key_wide(ng));
    /* holds at a given pattern, as conflict analysis asks of old bounds */
    CHECK(literal_wide_holds(ctx, u_ge_a, a) && !literal_wide_holds(ctx, u_gt_a, a));
    CHECK(literal_wide_holds(ctx, u_gt_a, c) && !literal_wide_holds(ctx, u_ge_c, a));
    CHECK(literal_wide_holds(ctx, s_lt_a, smin) && !literal_wide_holds(ctx, s_lt_a, a));
    /* stronger: u >= c beats u >= a; u > a beats u >= a; not the reverse */
    CHECK(literal_wide_stronger(ctx, u_ge_c, u_ge_a) && !literal_wide_stronger(ctx, u_ge_a, u_ge_c));
    CHECK(literal_wide_stronger(ctx, u_gt_a, u_ge_a) && !literal_wide_stronger(ctx, u_ge_a, u_gt_a));
    CHECK(literal_wide_stronger(ctx, s_lt_a, s_le_a) && !literal_wide_stronger(ctx, s_le_a, s_lt_a));
    uint32_t wl_n = ctx->wlit_n;

    trail_push_level(ctx);                         /* mark 1 */
    CHECK(trail_record_ub_wide(ctx, 0, c) == 0);
    CHECK(trail_record_lb_wide(ctx, 1, m1) == 0);
    CHECK(trail_record_ub(ctx, 2, 100) == 0);      /* a narrow one in between */
    CHECK(trail_record_lb_wide(ctx, 0, c) == 0);   /* twice on one var */
    CHECK(_eq(var_lo_wide(ctx, u), c, width) && _eq(var_hi_wide(ctx, u), c, width));
    CHECK(_eq(var_lo_wide(ctx, s), m1, width));
    CHECK(literal_is_true(ctx, u_ge_c) && literal_is_false(ctx, u_gt_a) == 0);
    CHECK(literal_is_false(ctx, u_le_a) && literal_is_true(ctx, u_gt_a));

    trail_backtrack(ctx, 1);
    CHECK(_eq(var_lo_wide(ctx, u), a, width));
    CHECK(_eq(var_hi_wide(ctx, u), ones, width));
    CHECK(_eq(var_lo_wide(ctx, s), smin, width));
    CHECK(_eq(var_hi_wide(ctx, s), a, width));
    CHECK(n->hi == 255);
    /* Literals survive the backtrack; truth follows the restored bounds. */
    CHECK(ctx->wlit_n == wl_n && _eq(literal_wide_words(ctx, u_ge_a), a, width));
    CHECK(literal_is_true(ctx, u_ge_a) && !literal_is_true(ctx, u_ge_c));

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

/* Clauses over wide literals: a narrow event makes a wide literal unit
 * (_check_clause -> clause_tighten_wide), a wide event wakes a wide watch
 * list (_check_watch_wide), a strict bound past the edge is a conflict,
 * and backtrack undoes all of it. */
static void _clauses(uint32_t width) {
    dvs_builder_t *b = dvs_builder_create(0, NULL);
    for (uint32_t i = 0; i < 3; i++) dvs_builder_add_var(b, i, 8, 0, 0, 255);
    size_t sz = 0;
    dvs_problem_t *p = dvs_builder_finalize(b, &sz);
    void *buf = calloc(1, CTX_SIZE);
    dvs_block_alloc_t *ba = dvs_block_alloc_create(NULL, CTX_SIZE);
    dvs_ctx_t *ctx = dvs_solver_create(buf, CTX_SIZE, ba);
    CHECK(ctx != NULL);
    CHECK(dvs_solver_compile(ctx, p) == DVS_COMPILE_OK);
    Variable *u = &ctx->vars[0], *w = &ctx->vars[1];
    CHECK(dvs_var_init_wide(ctx, u, width, 0, NULL, NULL) == 0);
    CHECK(dvs_var_init_wide(ctx, w, width, 0, NULL, NULL) == 0);
    LCGCtx *lcg = (LCGCtx *)calloc(1, sizeof(LCGCtx));
    CHECK(lcg_init(lcg, 3) == 0);
    lcg->enabled = 1;
    ctx->lcg = lcg;                       /* freed by dvs_solver_destroy */
    uint32_t ntc = ctx->trail_count;

    uint64_t a[MAXW], a1[MAXW], bb[MAXW], bb1[MAXW], zero[MAXW], ones[MAXW];
    dvs_bv_zero(a, width);  a[0] = 5;  a[1] = 1;      /* 2^64 + 5 */
    dvs_bv_zero(a1, width); a1[0] = 6; a1[1] = 1;
    dvs_bv_zero(bb, width); bb[0] = 15; bb[1] = 1;
    dvs_bv_zero(bb1, width); bb1[0] = 16; bb1[1] = 1;
    dvs_bv_zero(zero, width);
    dvs_bv_ones(ones, width);
    Literal L, n_ge = { 0 }, n_le = { 0 };
#define LIT(var, lb, st, w) (dvs_wide_lit(ctx, (var), (lb), (st), (w), &L) == 0 ? L : L)
    n_ge.var_id = 2; n_ge.is_lb = 1; n_ge.bound = 200;
    n_le.var_id = 2; n_le.is_lb = 0; n_le.bound = 50;

    /* C1: u > A  \/  n >= 200 */
    Literal c1[2] = { LIT(0, 1, 1, a), n_ge };
    /* C2: u <= B  \/  w >= A */
    Literal c2[2] = { LIT(0, 0, 0, bb), LIT(1, 1, 0, a) };
    /* C3: w < A  \/  n <= 50 */
    Literal c3[2] = { LIT(1, 0, 1, a), n_le };
    CHECK(clause_db_add(&lcg->clause_db, 2, c1, 2) != UINT32_MAX);
    CHECK(clause_db_add(&lcg->clause_db, 2, c2, 2) != UINT32_MAX);
    CHECK(clause_db_add(&lcg->clause_db, 2, c3, 2) != UINT32_MAX);

    /* n <= 100 falsifies n >= 200: C1 unit, u >= A+1 */
    CHECK(ctx_tighten_ub64(ctx, 2, 100) == PROP_OK);
    CHECK(_eq(var_lo_wide(ctx, u), a1, width));
    CHECK(_eq(var_lo_wide(ctx, w), zero, width));
    /* u > B (unit of a one-literal clause) falsifies u <= B: C2 unit, w >= A */
    Literal c4[1] = { LIT(0, 1, 1, bb) };
    uint32_t ci4 = clause_db_add(&lcg->clause_db, 1, c4, 1);
    CHECK(ci4 != UINT32_MAX);
    CHECK(clause_propagate_one(&lcg->clause_db, ctx, ci4) == PROP_OK);
    CHECK(_eq(var_lo_wide(ctx, u), bb1, width));
    CHECK(_eq(var_lo_wide(ctx, w), a, width));
    CHECK(literal_is_false(ctx, c3[0]));
    /* n >= 60 falsifies n <= 50: C3 all false, conflict */
    CHECK(ctx_tighten_lb64(ctx, 2, 60) == PROP_CONFLICT);
    CHECK(lcg->clause_db.in_notify == 0 && lcg->clause_db.n_pend == 0);
    /* x > max empties the domain */
    CHECK(clause_tighten_wide(ctx, LIT(1, 1, 1, ones)) == PROP_CONFLICT);
    CHECK(clause_tighten_wide(ctx, LIT(1, 0, 1, zero)) == PROP_CONFLICT);

#undef LIT
    trail_backtrack(ctx, 0);
    CHECK(ctx->trail_count == ntc);
    CHECK(_eq(var_lo_wide(ctx, u), zero, width));
    CHECK(_eq(var_lo_wide(ctx, w), zero, width));
    CHECK(ctx->vars[2].hi == 255 && ctx->vars[2].lo == 0);

    dvs_solver_destroy(ctx);
    dvs_builder_free_problem(b, p, sz);
    dvs_builder_destroy(b);
    dvs_block_alloc_destroy(ba);
    free(buf);
}

int main(void) {
    static const uint32_t widths[] = { 65, 127, 128, 129, 200 };
    for (size_t i = 0; i < sizeof widths / sizeof widths[0]; i++) { _run(widths[i]); _clauses(widths[i]); }
    if (failures) { fprintf(stderr, "test_wide_trail: %d failures\n", failures); return 1; }
    printf("test_wide_trail: OK\n");
    return 0;
}
