/*
 * The compile gate for wide (65..128-bit) variables (wide_vars.md, item 4.2).
 *
 * With dvs_wide_accept off (on by default since 4.3b) every problem with a variable wider
 * than 64 bits is refused with DVS_COMPILE_UNSUPPORTED_WIDTH, as before.
 * With it on, dvs_solver_compile makes such a variable tier-2 (full declared
 * range); compares with a constant (== < <= > >=) narrow its bounds (item
 * 4.4). It refuses the whole problem when any other constraint names it,
 * when it is wider than 128 bits, or when an incremental add declares it.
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

enum { NONE, NARROW_ONLY, NARROW_HARD, WIDE_LT, WIDE_EQ_WIDE, WIDE_IN_ITE };

/* var 0: `w`-bit wide var (signed if `sgn`), var 1: 100-bit, var 2: 8-bit.
 * var 3: 8-bit. `shape` picks the constraints. Compiles into a new context; returns the
 * code and leaves the context in *out (caller frees). */
static int _compile(uint16_t w, int sgn, int shape, dvs_ctx_t **out) {
    dvs_builder_t *b = dvs_builder_create(0, NULL);
    dvs_builder_add_var(b, 0, w, sgn, 0, INT64_MAX);
    dvs_builder_add_var(b, 1, 100, 0, 0, INT64_MAX);
    dvs_builder_add_var(b, 2, 8, 0, 0, 255);
    dvs_builder_add_var(b, 3, 8, 0, 0, 255);
    switch (shape) {
    case NARROW_ONLY:
        dvs_builder_add_constraint(b, BIN(b, DVS_BIN_LT, V(b, 2), K(b, 5)));
        break;
    case NARROW_HARD:   /* (v2 * v3) % 7 == 3 && v2 + v3 > 300: conflicts */
        dvs_builder_add_constraint(b, BIN(b, DVS_BIN_EQ,
            BIN(b, DVS_BIN_MOD, BIN(b, DVS_BIN_MUL, V(b, 2), V(b, 3)), K(b, 7)),
            K(b, 3)));
        dvs_builder_add_constraint(b, BIN(b, DVS_BIN_GT,
            BIN(b, DVS_BIN_ADD, V(b, 2), V(b, 3)), K(b, 300)));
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

/* Solve an unconstrained `w`-bit var 0 (plus the 100-bit var 1 and the 8-bit
 * var 2) under seed 0 and seeds 1..200, resetting between solves. Each solve
 * must fix every variable to a value inside its width; the top word of var 0
 * must take many distinct values, and the same seed must give the same value. */
static void _solve_many(uint16_t w, int sgn, int shape) {
    dvs_ctx_t *ctx = NULL;
    CHECK(_compile(w, sgn, shape, &ctx) == DVS_COMPILE_OK);
    const Variable *v0 = &ctx->vars[0], *v1 = &ctx->vars[1], *v2 = &ctx->vars[2];
    const Variable *v3 = &ctx->vars[3];
    uint64_t topmask = (w >= 128) ? UINT64_MAX : ((1ULL << (w - 64)) - 1);
    uint64_t tops[201]; int ntop = 0, nlow = 0;
    uint64_t lows[201];
    uint64_t first[2] = {0, 0};
    for (int s = 0; s <= 200; s++) {
        dvs_solve_opts_t o = {0};
        o.seed = (uint64_t)s;
        /* Vary the search paths: plain, fair, fair+seq, canonical. */
        if (s % 4 == 1) o.fair_pick = 1;
        if (s % 4 == 2) { o.fair_pick = 1; o.seq_pick = 1; }
        if (s % 4 == 3) o.canonical = 1;
        dvs_result_t r = dvs_solver_solve(ctx, &o);
        CHECK(r == DVS_SOLVE_OK);
        if (r != DVS_SOLVE_OK) { dvs_solver_reset(ctx); continue; }
        /* Values through the API: split vars (item B2) keep no tier-2
         * bounds; unsplit ones must be fixed. */
        uint64_t lo[2] = {0, 0}, l1[2] = {0, 0};
        CHECK(dvs_solver_get_value_wide(ctx, 0, lo, 2) == 0);
        CHECK(dvs_solver_get_value_wide(ctx, 1, l1, 2) == 0);
        if (VAR_IS_TIER2(v0->flags)) {
            const uint64_t *wl = var_lo_wide_mut(ctx, v0), *wh = var_hi_wide_mut(ctx, v0);
            CHECK(wl[0] == wh[0] && wl[1] == wh[1] && wl[0] == lo[0] && wl[1] == lo[1]);
        }
        if (VAR_IS_TIER2(v1->flags)) {
            const uint64_t *wl = var_lo_wide_mut(ctx, v1), *wh = var_hi_wide_mut(ctx, v1);
            CHECK(wl[0] == wh[0] && wl[1] == wh[1]);
        }
        CHECK((lo[1] & ~topmask) == 0);
        CHECK((l1[1] >> 36) == 0);
        uint64_t g[3] = {9, 9, 9};
        CHECK(dvs_solver_get_value_wide(ctx, 0, g, 3) == 0);
        CHECK(g[0] == lo[0] && g[1] == lo[1] && g[2] == 0);
        CHECK((uint64_t)dvs_solver_get_value(ctx, 0) == lo[0]);
        CHECK(dvs_solver_get_value_wide(ctx, 2, g, 2) == 0);
        CHECK(g[0] == (uint64_t)var_lo64(ctx, v2) && g[1] == 0);
        CHECK(var_lo64(ctx, v2) == var_hi64(ctx, v2) && var_lo64(ctx, v2) <= 255);
        CHECK(var_lo64(ctx, v3) == var_hi64(ctx, v3) && var_lo64(ctx, v3) <= 255);
        if (shape == NARROW_HARD) {
            int64_t a = var_lo64(ctx, v2), c = var_lo64(ctx, v3);
            /* Either expression width (8-bit or wider) must hold. */
            CHECK((a * c) % 7 == 3 || ((a * c) & 255) % 7 == 3);
            CHECK(a + c > 300 || ((a + c) & 255) > 44);
        }
        if (s == 1) { first[0] = lo[0]; first[1] = lo[1]; }
        int seen = 0;
        for (int i = 0; i < ntop; i++) if (tops[i] == lo[1]) { seen = 1; break; }
        if (!seen) tops[ntop++] = lo[1];
        seen = 0;
        for (int i = 0; i < nlow; i++) if (lows[i] == lo[0]) { seen = 1; break; }
        if (!seen) lows[nlow++] = lo[0];
        dvs_solver_reset(ctx);
    }
    /* 65 bits: the top word is one bit, both values must show up. */
    if (w == 65) CHECK(ntop == 2);
    else CHECK(ntop > 150);
    CHECK(nlow > 150);
    /* Reset, then the same seed again: the same value. */
    {
        dvs_solve_opts_t o = {0};
        o.seed = 1;
        o.fair_pick = 1;
        CHECK(dvs_solver_solve(ctx, &o) == DVS_SOLVE_OK);
        uint64_t lo[2] = {0, 0};
        CHECK(dvs_solver_get_value_wide(ctx, 0, lo, 2) == 0);
        CHECK(lo[0] == first[0] && lo[1] == first[1]);
    }
    dvs_solver_free(ctx);
}

#ifdef __SIZEOF_INT128__
typedef unsigned __int128 u128;
typedef __int128 s128;

/* Constraint i of a compare test: var 0 OP K, K given as a w-bit pattern,
 * `kw` its width (0: a plain constant from k64), `ks` its signedness,
 * `flip`: written K OP var 0. */
typedef struct { dvs_binop_t op; u128 k; int64_t k64; uint32_t kw; int ks, flip; } Cmp;

/* Var 0 is `w` bits (signed if sgn) with the compares in `c`; solve over 60
 * seeds and check every value satisfies them (in var 0's order). Returns
 * the compile code; *n_distinct gets the distinct values seen. */
static int _cmp_solve(uint16_t w, int sgn, const Cmp *c, int nc, int *n_distinct) {
    dvs_builder_t *b = dvs_builder_create(0, NULL);
    dvs_builder_add_var(b, 0, w, sgn, sgn ? INT64_MIN : 0, INT64_MAX);
    dvs_builder_add_var(b, 1, 8, 0, 0, 255);
    dvs_builder_add_constraint(b, BIN(b, DVS_BIN_LT, V(b, 1), K(b, 9)));
    for (int i = 0; i < nc; i++) {
        dvs_expr_t k;
        if (c[i].kw) {
            uint64_t l[2] = { (uint64_t)c[i].k, (uint64_t)(c[i].k >> 64) };
            k = dvs_builder_expr_const_wide(b, 2, l, c[i].kw, (uint8_t)c[i].ks);
        } else {
            k = dvs_builder_expr_const(b, c[i].k64, (uint8_t)c[i].ks);
        }
        dvs_builder_add_constraint(b, c[i].flip ? BIN(b, c[i].op, k, V(b, 0))
                                                : BIN(b, c[i].op, V(b, 0), k));
    }
    size_t sz = 0;
    dvs_problem_t *p = dvs_builder_finalize(b, &sz);
    dvs_ctx_t *ctx = dvs_solver_new(NULL);
    int rc = dvs_solver_compile(ctx, p);
    dvs_builder_free_problem(b, p, sz);
    dvs_builder_destroy(b);
    u128 mask = w >= 128 ? ~(u128)0 : (((u128)1 << w) - 1);
    u128 seen[60]; int ns = 0;
    for (int s = 0; rc == DVS_COMPILE_OK && s < 60; s++) {
        dvs_solve_opts_t o = {0};
        o.seed = (uint64_t)s;
        if (s % 3 == 1) o.fair_pick = 1;
        if (s % 3 == 2) o.canonical = 1;
        if (s % 2) o.use_lcg = 1;  /* LCG is turned off for wide vars */
        dvs_result_t r = dvs_solver_solve(ctx, &o);
        if (r != DVS_SOLVE_OK) { rc = 1000 + (int)r; break; }
        uint64_t g[2];
        CHECK(dvs_solver_get_value_wide(ctx, 0, g, 2) == 0);
        u128 x = ((u128)g[1] << 64) | g[0];
        CHECK((x & ~mask) == 0);
        for (int i = 0; i < nc; i++) {
            u128 k;
            if (c[i].kw) {
                k = c[i].k & (c[i].kw >= 128 ? ~(u128)0 : (((u128)1 << c[i].kw) - 1));
                if (c[i].ks && sgn && c[i].kw < 128 && ((k >> (c[i].kw - 1)) & 1))
                    k |= ~(u128)0 << c[i].kw;
            } else {
                k = c[i].ks && sgn ? (u128)(s128)c[i].k64 : (u128)(uint64_t)c[i].k64;
            }
            k &= mask;
            /* compare in var 0's order: flip the sign bit when signed */
            u128 sb = sgn ? (u128)1 << (w - 1) : 0;
            u128 a = x ^ sb, bk = k ^ sb;
            if (c[i].flip) { u128 t = a; a = bk; bk = t; }
            int ok = 0;
            switch (c[i].op) {
            case DVS_BIN_EQ:  ok = a == bk; break;
            case DVS_BIN_LT:  ok = a <  bk; break;
            case DVS_BIN_LTE: ok = a <= bk; break;
            case DVS_BIN_GT:  ok = a >  bk; break;
            case DVS_BIN_GTE: ok = a >= bk; break;
            case DVS_BIN_NEQ: ok = a != bk; break;
            default: break;
            }
            if (!ok) {
                fprintf(stderr, "w=%u sgn=%d seed=%d cmp %d violated: x=%016llx%016llx\n",
                        w, sgn, s, i, (unsigned long long)(x >> 64),
                        (unsigned long long)x);
                failures++;
            }
        }
        int dup = 0;
        for (int j = 0; j < ns; j++) if (seen[j] == x) dup = 1;
        if (!dup) seen[ns++] = x;
        dvs_solver_reset(ctx);
    }
    dvs_solver_free(ctx);
    if (n_distinct) *n_distinct = ns;
    return rc;
}

static void _cmp_tests(void) {
    const u128 K70 = ((u128)1 << 70) + 5;
    int nd = 0;
    /* each operator, both sides, unsigned 100-bit, wide constant */
    dvs_binop_t ops[] = { DVS_BIN_LT, DVS_BIN_LTE, DVS_BIN_GT, DVS_BIN_GTE, DVS_BIN_EQ };
    for (int i = 0; i < 5; i++)
        for (int f = 0; f < 2; f++) {
            Cmp c = { ops[i], K70, 0, 100, 0, f };
            CHECK(_cmp_solve(100, 0, &c, 1, &nd) == DVS_COMPILE_OK);
            CHECK(nd >= (ops[i] == DVS_BIN_EQ ? 1 : 30));
        }
    /* a narrow window over the top word: K70 < x <= K70 + 8 */
    {
        Cmp c[2] = { { DVS_BIN_GT, K70, 0, 100, 0, 0 }, { DVS_BIN_LTE, K70 + 8, 0, 100, 0, 0 } };
        CHECK(_cmp_solve(100, 0, c, 2, &nd) == DVS_COMPILE_OK);
        CHECK(nd == 8);
    }
    /* 128-bit unsigned under a plain constant; 65-bit at the top edge */
    {
        Cmp c = { DVS_BIN_LT, 0, 5, 0, 0, 0 };
        CHECK(_cmp_solve(128, 0, &c, 1, &nd) == DVS_COMPILE_OK && nd == 5);
        Cmp d = { DVS_BIN_GTE, ((u128)1 << 65) - 3, 0, 65, 0, 0 };
        CHECK(_cmp_solve(65, 0, &d, 1, &nd) == DVS_COMPILE_OK && nd == 3);
    }
    /* signed: x < -5 (plain signed constant), x >= -2^100 (wide signed) */
    {
        Cmp c[2] = { { DVS_BIN_LT, 0, -5, 0, 1, 0 },
                     { DVS_BIN_GTE, (u128)(-((s128)1 << 100)), 0, 128, 1, 0 } };
        CHECK(_cmp_solve(128, 1, c, 2, &nd) == DVS_COMPILE_OK && nd >= 30);
        Cmp d = { DVS_BIN_GT, 0, -3, 0, 1, 1 };     /* -3 > x, 72-bit */
        CHECK(_cmp_solve(72, 1, &d, 1, &nd) == DVS_COMPILE_OK && nd >= 30);
    }
    /* empty: x < 0 unsigned; x > max; x == K and x != ... (contradiction) */
    {
        Cmp c = { DVS_BIN_LT, 0, 0, 0, 0, 0 };
        CHECK(_cmp_solve(100, 0, &c, 1, &nd) != DVS_COMPILE_OK);
        Cmp d = { DVS_BIN_GT, ((u128)1 << 100) - 1, 0, 100, 0, 0 };
        CHECK(_cmp_solve(100, 0, &d, 1, &nd) != DVS_COMPILE_OK);
        Cmp e[2] = { { DVS_BIN_EQ, K70, 0, 100, 0, 0 }, { DVS_BIN_GT, K70, 0, 100, 0, 0 } };
        CHECK(_cmp_solve(100, 0, e, 2, &nd) != DVS_COMPILE_OK);
    }
    /* refused: a signed var under an unsigned compare; a constant wider than
     * the var */
    {
        Cmp c = { DVS_BIN_LT, K70, 0, 100, 0, 0 };
        CHECK(_cmp_solve(100, 1, &c, 1, &nd) == DVS_COMPILE_UNSUPPORTED_WIDTH);
        Cmp d = { DVS_BIN_LT, K70, 0, 120, 0, 0 };
        CHECK(_cmp_solve(100, 0, &d, 1, &nd) == DVS_COMPILE_UNSUPPORTED_WIDTH);
    }
    /* != (item 4.4b): window [K, K+3] minus K, K+1, K+3 leaves K+2; minus
     * the ends (either side of the compare) leaves K+1, K+2; a lone != is
     * random; x == K and x != K is unsat; signed window across zero */
    {
        Cmp a[5] = { { DVS_BIN_GTE, K70, 0, 100, 0, 0 },
                     { DVS_BIN_LTE, K70 + 3, 0, 100, 0, 0 },
                     { DVS_BIN_NEQ, K70, 0, 100, 0, 0 },
                     { DVS_BIN_NEQ, K70 + 1, 0, 100, 0, 1 },
                     { DVS_BIN_NEQ, K70 + 3, 0, 100, 0, 0 } };
        CHECK(_cmp_solve(100, 0, a, 5, &nd) == DVS_COMPILE_OK && nd == 1);
        CHECK(_cmp_solve(100, 0, a, 3, &nd) == DVS_COMPILE_OK && nd == 3);
        Cmp b[4] = { a[0], a[1], a[2], a[4] };
        CHECK(_cmp_solve(100, 0, b, 4, &nd) == DVS_COMPILE_OK && nd == 2);
        CHECK(_cmp_solve(128, 0, &a[2], 1, &nd) == DVS_COMPILE_OK && nd > 50);
        Cmp e[2] = { { DVS_BIN_EQ, K70, 0, 100, 0, 0 }, a[2] };
        CHECK(_cmp_solve(100, 0, e, 2, &nd) != DVS_COMPILE_OK);
        Cmp s[4] = { { DVS_BIN_GTE, 0, -1, 0, 1, 0 },
                     { DVS_BIN_LTE, 0, 1, 0, 1, 0 },
                     { DVS_BIN_NEQ, 0, -1, 0, 1, 0 },
                     { DVS_BIN_NEQ, 0, 0, 0, 1, 1 } };
        CHECK(_cmp_solve(70, 1, s, 4, &nd) == DVS_COMPILE_OK && nd == 1);
    }
}

/* Var-var compares (item 4.5). Vars 0 and 1 are `w` bits (signed if sgn),
 * each limited to [base, base + span] (base a w-bit pattern, compared in
 * their order); constraint i is `var l[i] OP var r[i]`. Solves 60 seeds and
 * checks every pair; returns the compile code, or 1000 + the solve result
 * when a solve does not succeed. *n_distinct gets the distinct pairs. */
typedef struct { dvs_binop_t op; int l, r; } VV;
static int _vv_solve(uint16_t w, int sgn, u128 base, int span,
                     const VV *c, int nc, int *n_distinct) {
    u128 mask = w >= 128 ? ~(u128)0 : (((u128)1 << w) - 1);
    u128 top = (base + (u128)span) & mask;
    dvs_builder_t *b = dvs_builder_create(0, NULL);
    dvs_builder_add_var(b, 0, w, sgn, sgn ? INT64_MIN : 0, INT64_MAX);
    dvs_builder_add_var(b, 1, w, sgn, sgn ? INT64_MIN : 0, INT64_MAX);
    for (uint32_t v = 0; v < 2; v++) {
        uint64_t lb[2] = { (uint64_t)base, (uint64_t)(base >> 64) };
        uint64_t ub[2] = { (uint64_t)top, (uint64_t)(top >> 64) };
        dvs_builder_add_constraint(b, BIN(b, DVS_BIN_GTE, V(b, v),
            dvs_builder_expr_const_wide(b, 2, lb, w, (uint8_t)sgn)));
        dvs_builder_add_constraint(b, BIN(b, DVS_BIN_LTE, V(b, v),
            dvs_builder_expr_const_wide(b, 2, ub, w, (uint8_t)sgn)));
    }
    for (int i = 0; i < nc; i++)
        dvs_builder_add_constraint(b, BIN(b, c[i].op, V(b, (uint32_t)c[i].l),
                                          V(b, (uint32_t)c[i].r)));
    size_t sz = 0;
    dvs_problem_t *p = dvs_builder_finalize(b, &sz);
    dvs_ctx_t *ctx = dvs_solver_new(NULL);
    int rc = dvs_solver_compile(ctx, p);
    dvs_builder_free_problem(b, p, sz);
    dvs_builder_destroy(b);
    u128 sb = sgn ? (u128)1 << (w - 1) : 0;
    u128 seen[60]; int ns = 0;
    for (int s = 0; rc == DVS_COMPILE_OK && s < 60; s++) {
        dvs_solve_opts_t o = {0};
        o.seed = (uint64_t)s;
        if (s % 3 == 1) o.fair_pick = 1;
        if (s % 3 == 2) o.canonical = 1;
        if (s % 2) o.use_lcg = 1;
        dvs_result_t r = dvs_solver_solve(ctx, &o);
        if (r != DVS_SOLVE_OK) { rc = 1000 + (int)r; break; }
        u128 x[2];
        for (uint32_t v = 0; v < 2; v++) {
            uint64_t g[2];
            CHECK(dvs_solver_get_value_wide(ctx, v, g, 2) == 0);
            x[v] = ((u128)g[1] << 64) | g[0];
            CHECK((x[v] & ~mask) == 0);
            CHECK(((x[v] ^ sb) >= (base ^ sb)) && ((x[v] ^ sb) <= (top ^ sb)));
        }
        for (int i = 0; i < nc; i++) {
            u128 a = x[c[i].l] ^ sb, bk = x[c[i].r] ^ sb;
            int ok = 0;
            switch (c[i].op) {
            case DVS_BIN_EQ:  ok = a == bk; break;
            case DVS_BIN_LT:  ok = a <  bk; break;
            case DVS_BIN_LTE: ok = a <= bk; break;
            case DVS_BIN_GT:  ok = a >  bk; break;
            case DVS_BIN_GTE: ok = a >= bk; break;
            case DVS_BIN_NEQ: ok = a != bk; break;
            default: break;
            }
            if (!ok) {
                fprintf(stderr, "vv w=%u sgn=%d seed=%d cmp %d violated\n", w, sgn, s, i);
                failures++;
            }
        }
        u128 key = ((x[0] - base) & 0xffff) | (((x[1] - base) & 0xffff) << 16);
        int dup = 0;
        for (int j = 0; j < ns; j++) if (seen[j] == key) dup = 1;
        if (!dup) seen[ns++] = key;
        dvs_solver_reset(ctx);
    }
    dvs_solver_free(ctx);
    if (n_distinct) *n_distinct = ns;
    return rc;
}

static void _vv_tests(void) {
    const u128 B = ((u128)1 << 90) + 7;
    int nd = 0;
    /* window of 4 values each: x < y has 6 pairs, x <= y 10, == 4, != 12 */
    { VV c = { DVS_BIN_LT, 0, 1 };
      CHECK(_vv_solve(100, 0, B, 3, &c, 1, &nd) == DVS_COMPILE_OK && nd == 6); }
    { VV c = { DVS_BIN_GTE, 1, 0 };
      CHECK(_vv_solve(100, 0, B, 3, &c, 1, &nd) == DVS_COMPILE_OK && nd == 10); }
    { VV c = { DVS_BIN_EQ, 0, 1 };
      CHECK(_vv_solve(128, 0, B, 3, &c, 1, &nd) == DVS_COMPILE_OK && nd == 4); }
    { VV c = { DVS_BIN_NEQ, 1, 0 };
      CHECK(_vv_solve(100, 0, B, 3, &c, 1, &nd) == DVS_COMPILE_OK && nd == 12); }
    /* window of 2: x != y forces both ends, two pairs */
    { VV c = { DVS_BIN_NEQ, 0, 1 };
      CHECK(_vv_solve(65, 0, B & (((u128)1 << 65) - 1), 1, &c, 1, &nd) == DVS_COMPILE_OK
            && nd == 2); }
    /* signed, window across zero: -2..1 */
    { VV c[2] = { { DVS_BIN_GT, 0, 1 }, { DVS_BIN_NEQ, 0, 1 } };
      u128 m2 = (((u128)1 << 72) - 1) - 1;    /* -2 as 72 bits */
      CHECK(_vv_solve(72, 1, m2, 3, c, 2, &nd) == DVS_COMPILE_OK && nd == 6); }
    /* x < y at the top of the unsigned range: x = max-1, y = max */
    { VV c = { DVS_BIN_LT, 0, 1 };
      CHECK(_vv_solve(128, 0, ~(u128)0 - 1, 1, &c, 1, &nd) == DVS_COMPILE_OK && nd == 1); }
    /* unsat: x < y and y < x; x < x */
    { VV c[2] = { { DVS_BIN_LT, 0, 1 }, { DVS_BIN_LT, 1, 0 } };
      /* the offset pass (item C1) now refutes this cycle at compile time */
      int rc = _vv_solve(100, 0, B, 3, c, 2, &nd);
      CHECK(rc == 1000 + DVS_SOLVE_UNSAT || (rc != DVS_COMPILE_OK && rc < 1000)); }
    { VV c = { DVS_BIN_LT, 0, 0 };
      int rc = _vv_solve(100, 0, B, 3, &c, 1, &nd);
      CHECK(rc != DVS_COMPILE_OK); }
    { VV c = { DVS_BIN_LTE, 1, 1 };
      CHECK(_vv_solve(100, 0, B, 3, &c, 1, &nd) == DVS_COMPILE_OK && nd == 16); }
}

/* Wide add/sub (item 4.6). Var 0 = r, var 1 = a, var 2 = b, all `w` bits
 * (signed if sgn). Var v is limited to [lo[v], lo[v] + span[v]] (w-bit
 * patterns, in their order) when span[v] >= 0, else free. The constraint
 * is r == a + b (a - b when sub); with bk set, b is that constant (kw bits,
 * signed if ks) instead of var 2; flip writes it `a OP b == r`. Solves 60
 * seeds and checks r == (a OP b) mod 2^w; returns the compile code or 1000 +
 * the solve result; *n_distinct gets the distinct (r, a, b) seen. */
typedef struct { int sub, flip, bk; u128 k; uint32_t kw; int ks; } AR;
static int _ar_solve(uint16_t w, int sgn, const u128 *lo, const int *span,
                     const AR *c, int *n_distinct) {
    u128 mask = w >= 128 ? ~(u128)0 : (((u128)1 << w) - 1);
    u128 sb = sgn ? (u128)1 << (w - 1) : 0;
    dvs_builder_t *b = dvs_builder_create(0, NULL);
    for (uint32_t v = 0; v < 3; v++)
        dvs_builder_add_var(b, v, w, sgn, sgn ? INT64_MIN : 0, INT64_MAX);
    for (uint32_t v = 0; v < 3; v++) {
        if (span[v] < 0) continue;
        u128 top = (lo[v] + (u128)span[v]) & mask;
        uint64_t lb[2] = { (uint64_t)lo[v], (uint64_t)(lo[v] >> 64) };
        uint64_t ub[2] = { (uint64_t)top, (uint64_t)(top >> 64) };
        dvs_builder_add_constraint(b, BIN(b, DVS_BIN_GTE, V(b, v),
            dvs_builder_expr_const_wide(b, 2, lb, w, (uint8_t)sgn)));
        dvs_builder_add_constraint(b, BIN(b, DVS_BIN_LTE, V(b, v),
            dvs_builder_expr_const_wide(b, 2, ub, w, (uint8_t)sgn)));
    }
    dvs_expr_t be = V(b, 2);
    u128 kv = 0;
    if (c->bk) {
        uint64_t l[2] = { (uint64_t)c->k, (uint64_t)(c->k >> 64) };
        be = dvs_builder_expr_const_wide(b, (c->kw + 63) / 64, l, c->kw, (uint8_t)c->ks);
        kv = c->k & (c->kw >= 128 ? ~(u128)0 : (((u128)1 << c->kw) - 1));
        if (c->ks && sgn && c->kw < 128 && ((kv >> (c->kw - 1)) & 1))
            kv |= ~(u128)0 << c->kw;
        kv &= mask;
    }
    dvs_expr_t e = BIN(b, c->sub ? DVS_BIN_SUB : DVS_BIN_ADD, V(b, 1), be);
    dvs_builder_add_constraint(b, c->flip ? BIN(b, DVS_BIN_EQ, e, V(b, 0))
                                          : BIN(b, DVS_BIN_EQ, V(b, 0), e));
    size_t sz = 0;
    dvs_problem_t *p = dvs_builder_finalize(b, &sz);
    dvs_ctx_t *ctx = dvs_solver_new(NULL);
    int rc = dvs_solver_compile(ctx, p);
    dvs_builder_free_problem(b, p, sz);
    dvs_builder_destroy(b);
    u128 seen[60]; int ns = 0;
    for (int s = 0; rc == DVS_COMPILE_OK && s < 60; s++) {
        dvs_solve_opts_t o = {0};
        o.seed = (uint64_t)s;
        if (s % 3 == 1) o.fair_pick = 1;
        if (s % 3 == 2) o.canonical = 1;
        if (s % 2) o.use_lcg = 1;
        dvs_result_t r = dvs_solver_solve(ctx, &o);
        if (r != DVS_SOLVE_OK) { rc = 1000 + (int)r; break; }
        u128 x[3];
        for (uint32_t v = 0; v < 3; v++) {
            uint64_t g[2];
            CHECK(dvs_solver_get_value_wide(ctx, v, g, 2) == 0);
            x[v] = ((u128)g[1] << 64) | g[0];
            CHECK((x[v] & ~mask) == 0);
            if (span[v] >= 0) {
                u128 top = (lo[v] + (u128)span[v]) & mask;
                CHECK(((x[v] ^ sb) >= (lo[v] ^ sb)) && ((x[v] ^ sb) <= (top ^ sb)));
            }
        }
        u128 bv = c->bk ? kv : x[2];
        u128 want = (c->sub ? x[1] - bv : x[1] + bv) & mask;
        if (x[0] != want) {
            fprintf(stderr, "arith w=%u sgn=%d sub=%d seed=%d: r != a op b\n",
                    w, sgn, c->sub, s);
            failures++;
        }
        u128 key = (x[0] & 0xff) | ((x[1] & 0xff) << 8) | ((bv & 0xff) << 16);
        int dup = 0;
        for (int j = 0; j < ns; j++) if (seen[j] == key) dup = 1;
        if (!dup) seen[ns++] = key;
        dvs_solver_reset(ctx);
    }
    dvs_solver_free(ctx);
    if (n_distinct) *n_distinct = ns;
    return rc;
}

static void _ar_tests(void) {
    const u128 B = ((u128)1 << 90) + 7;
    const u128 M128 = ~(u128)0, M72 = ((u128)1 << 72) - 1;
    int nd = 0;
    /* r == a + b, a and b 4 values each: 16 triples (sums of 1 << 90 + ...) */
    { u128 lo[3] = { 0, B, B }; int sp[3] = { -1, 3, 3 }; AR c = { 0, 0, 0, 0, 0, 0 };
      CHECK(_ar_solve(100, 0, lo, sp, &c, &nd) == DVS_COMPILE_OK && nd == 16); }
    /* a - b == r (flipped), 100-bit */
    { u128 lo[3] = { 0, B, B }; int sp[3] = { -1, 3, 3 }; AR c = { 1, 1, 0, 0, 0, 0 };
      CHECK(_ar_solve(100, 0, lo, sp, &c, &nd) == DVS_COMPILE_OK && nd == 16); }
    /* wrap at 128 bits: a in [max-1, max], b in [0, 3] */
    { u128 lo[3] = { 0, M128 - 1, 0 }; int sp[3] = { -1, 1, 3 }; AR c = { 0, 0, 0, 0, 0, 0 };
      CHECK(_ar_solve(128, 0, lo, sp, &c, &nd) == DVS_COMPILE_OK && nd == 8); }
    /* sub below zero, unsigned 100-bit: a in [0, 1], b in [1, 3] */
    { u128 lo[3] = { 0, 0, 1 }; int sp[3] = { -1, 1, 2 }; AR c = { 1, 0, 0, 0, 0, 0 };
      CHECK(_ar_solve(100, 0, lo, sp, &c, &nd) == DVS_COMPILE_OK && nd == 6); }
    /* signed 72-bit across zero: a, b in [-2, 1] */
    { u128 lo[3] = { 0, M72 - 1, M72 - 1 }; int sp[3] = { -1, 3, 3 };
      AR c = { 1, 0, 0, 0, 0, 0 };
      CHECK(_ar_solve(72, 1, lo, sp, &c, &nd) == DVS_COMPILE_OK && nd == 16);
      c.sub = 0;
      CHECK(_ar_solve(72, 1, lo, sp, &c, &nd) == DVS_COMPILE_OK && nd == 16); }
    /* backward: r fixed, a 4 values, b free: b = r - a (4 triples) */
    { u128 R = ((u128)1 << 99) + 3;
      u128 lo[3] = { R, B, 0 }; int sp[3] = { 0, 3, -1 }; AR c = { 0, 0, 0, 0, 0, 0 };
      CHECK(_ar_solve(100, 0, lo, sp, &c, &nd) == DVS_COMPILE_OK && nd == 4);
      c.sub = 1;
      CHECK(_ar_solve(100, 0, lo, sp, &c, &nd) == DVS_COMPILE_OK && nd == 4); }
    /* constant b: a + K, a - (-1) signed (plain constant), wrap */
    { u128 lo[3] = { 0, B, 0 }; int sp[3] = { -1, 3, -1 };
      AR c = { 0, 1, 1, ((u128)1 << 80) + 1, 100, 0 };
      CHECK(_ar_solve(100, 0, lo, sp, &c, &nd) == DVS_COMPILE_OK && nd == 4);
      u128 lo2[3] = { 0, M128 - 1, 0 }; int sp2[3] = { -1, 1, -1 };
      AR d = { 0, 0, 1, 5, 8, 0 };
      CHECK(_ar_solve(128, 0, lo2, sp2, &d, &nd) == DVS_COMPILE_OK && nd == 2);
      u128 lo3[3] = { 0, M72 - 1, 0 };
      AR e = { 1, 0, 1, 0xff, 8, 1 };     /* -1 as a signed 8-bit constant */
      CHECK(_ar_solve(72, 1, lo3, sp, &e, &nd) == DVS_COMPILE_OK && nd == 4); }
    /* constant b and r fixed to a value no a reaches: unsat */
    { u128 lo[3] = { 0, B, 0 }; int sp[3] = { 0, 3, -1 };
      AR c = { 0, 0, 1, 10, 8, 0 };
      int rc = _ar_solve(100, 0, lo, sp, &c, &nd);
      CHECK(rc != DVS_COMPILE_OK); }
    /* all free: r == a + b over 128 bits solves and spreads */
    { u128 lo[3] = { 0, 0, 0 }; int sp[3] = { -1, -1, -1 }; AR c = { 0, 0, 0, 0, 0, 0 };
      CHECK(_ar_solve(128, 1, lo, sp, &c, &nd) == DVS_COMPILE_OK && nd > 40); }
}
#else
static void _cmp_tests(void) {}
static void _vv_tests(void) {}
static void _ar_tests(void) {}
#endif

int main(void) {
    /* Off: unchanged. */
    dvs_wide_accept = 0;
    CHECK(_try(128, 0, NONE) == DVS_COMPILE_UNSUPPORTED_WIDTH);
    CHECK(_try(65, 0, NARROW_ONLY) == DVS_COMPILE_UNSUPPORTED_WIDTH);

    dvs_wide_accept = 1;

    /* Unconstrained wide variables are split into 64-bit limb vars by
     * default (item B2): the slot holds limb 0, unsigned 64-bit. */
    {
        dvs_ctx_t *ctx = NULL;
        CHECK(_compile(128, 0, NARROW_ONLY, &ctx) == DVS_COMPILE_OK);
        CHECK(ctx->n_wide_split == 2);
        CHECK(!VAR_IS_TIER2(ctx->vars[0].flags) && ctx->vars[0].width == 64);
        for (uint32_t i = 0; i < ctx->n_wide_split; i++) {
            const DvsWideSplit *ws = &ctx->wide_split[i];
            CHECK(ws->var == 0 ? (ws->width == 128 && ws->n_limbs == 2)
                               : (ws->var == 1 && ws->width == 100 && ws->n_limbs == 2));
        }
        dvs_solver_free(ctx);
    }

    /* Without the split: tier-2 with the full range. */
    dvs_wide_split = 0;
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
    dvs_wide_split = 1;

    /* Unconstrained wide variables solve: fixed, in range, spread out. */
    _solve_many(65, 0, NONE);
    _solve_many(65, 1, NONE);
    _solve_many(100, 0, NONE);
    _solve_many(100, 1, NONE);
    _solve_many(128, 0, NONE);
    _solve_many(128, 1, NONE);
    _solve_many(100, 0, NARROW_HARD);
    _solve_many(128, 1, NARROW_HARD);

    /* A wide variable compared with a constant (item 4.4). */
    CHECK(_try(128, 0, WIDE_LT) == DVS_COMPILE_OK);
    _cmp_tests();

    /* Two wide variables compared (item 4.5): one width and sign only. */
    CHECK(_try(100, 0, WIDE_EQ_WIDE) == DVS_COMPILE_OK);
    _vv_tests();

    /* Wide add/sub, modulo 2^width (item 4.6). */
    _ar_tests();

    /* Other constraints naming a wide variable: refused. */
    CHECK(_try(70, 0, WIDE_EQ_WIDE) == DVS_COMPILE_UNSUPPORTED_WIDTH);
    CHECK(_try(100, 1, WIDE_EQ_WIDE) == DVS_COMPILE_UNSUPPORTED_WIDTH);
    CHECK(_try(70, 0, WIDE_IN_ITE) == DVS_COMPILE_UNSUPPORTED_WIDTH);

    /* Wider than the int128 tier: split into limbs when unconstrained
     * (item B2), else refused. */
    CHECK(_try(129, 0, NONE) == DVS_COMPILE_OK);
    dvs_wide_split = 0;
    CHECK(_try(129, 0, NONE) == DVS_COMPILE_UNSUPPORTED_WIDTH);
    dvs_wide_split = 1;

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

    dvs_wide_accept = 1;
    if (failures) { fprintf(stderr, "%d failure(s)\n", failures); return 1; }
    printf("test_wide_gate: ok\n");
    return 0;
}
