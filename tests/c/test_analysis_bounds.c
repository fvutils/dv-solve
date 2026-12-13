#include <math.h>
/*
 * test_analysis_bounds.c -- dvs_analysis_bounds() against brute force.
 *
 * Each case is a small problem in the text form and the same constraints as
 * a C predicate. Every assignment of the (4-bit) variables is tried with the
 * predicate; the true min/max of each variable must lie inside its HULL
 * range (HULL is an over-approximation), and every solution must agree with
 * the known bits. SHAVE must be as sound and lie within HULL, and leave the
 * context as it found it (HULL unchanged, a solve still finds a solution).
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dvs_builder.h"
#include "dv_solve.h"
#include "dvs_analysis.h"

static int g_fail, g_checks;

#define CHECK(c, what) do { g_checks++; if (!(c)) { g_fail++; \
    fprintf(stderr, "%s:%d: FAIL: %s\n", __FILE__, __LINE__, what); } } while (0)

/* A context that compiled `text` on CDCL, or NULL. */
static dvs_ctx_t *compile(const char *text, int *rc) {
    dvs_builder_t *b = dvs_builder_create(0, NULL);
    size_t size = 0;
    char why[256] = "";
    dvs_problem_t *p = dvs_problem_parse_text(b, text, strlen(text), &size, NULL, why,
                                              sizeof why);
    if (!p) fprintf(stderr, "parse: %s\n", why);
    dvs_ctx_t *ctx = p ? dvs_solver_new(NULL) : NULL;
    *rc = -100;
    if (ctx) {
        dvs_solver_set_engine(ctx, DVS_ENGINE_CDCL);
        *rc = dvs_solver_compile(ctx, p);
    }
    if (p) dvs_builder_free_problem(b, p, size);
    dvs_builder_destroy(b);
    return ctx;
}

typedef int (*pred_t)(const int64_t *x);

typedef struct {
    const char *name;
    const char *text;
    uint32_t    n;          /* variables, ids 0..n-1, all 4 bits */
    int         is_signed;  /* all signed (s4) or all unsigned (u4) */
    pred_t      pred;
} case_t;

static int p_lt5(const int64_t *x) { return x[0] < 5; }
static int p_sum(const int64_t *x) { return x[0] + x[1] == 7 && x[0] > 2; }
static int p_band(const int64_t *x) { return x[0] > -3 && x[0] < 2 && x[1] >= x[0]; }
static int p_mod(const int64_t *x) { return x[0] % 4 == 1 && x[0] != x[1] && x[1] <= 3; }
static int p_and(const int64_t *x) { return (x[0] & 3) == 1 && (x[0] | x[1]) == 13; }
static int p_impl(const int64_t *x) { return (x[0] < 8 || x[1] == 0) && x[1] > x[2]; }
static int p_or(const int64_t *x) { return (x[0] == 3 || x[0] == 9) && x[0] + x[1] == 12; }
static int p_lt6(const int64_t *x) { return x[0] < 6 && x[1] < 6; }
static int p_sum7(const int64_t *x) { return x[0] + x[1] == 7; }
static int p_sum9(const int64_t *x) { return x[0] + x[1] < 9 && x[2] <= 3; }

static const case_t g_cases[] = {
    {"lt5", "(dvs 1 (var x u4) (hard (< x 5)))", 1, 0, p_lt5},
    {"sum", "(dvs 1 (var x u4) (var y u4) (hard (== (+ x y) 7)) (hard (> x 2)))",
     2, 0, p_sum},
    {"band", "(dvs 1 (var x s4) (var y s4) (hard (> x -3)) (hard (< x 2))"
             " (hard (>= y x)))", 2, 1, p_band},
    {"mod", "(dvs 1 (var x u4) (var y u4) (hard (== (% x 4) 1)) (hard (!= x y))"
            " (hard (<= y 3)))", 2, 0, p_mod},
    {"impl", "(dvs 1 (var x u4) (var y u4) (var z u4)"
             " (hard (|| (< x 8) (== y 0))) (hard (> y z)))", 3, 0, p_impl},
    {"and", "(dvs 1 (var x u4) (var y u4) (hard (== (& x 3) 1)) (hard (== (| x y) 13)))",
     2, 0, p_and},
    {"or", "(dvs 1 (var x u4) (var y u4) (hard (|| (== x 3) (== x 9)))"
           " (hard (== (+ x y) 12)))", 2, 0, p_or},
    /* Softs do not narrow: pred is the hard constraints alone. */
    {"soft", "(dvs 1 (var x u4) (hard (< x 5)) (soft (> x 3)))", 1, 0, p_lt5},
    {"soft-unsat", "(dvs 1 (var x u4) (hard (< x 5)) (soft (> x 8)))", 1, 0, p_lt5},
    {"soft-two", "(dvs 1 (var x u4) (var y u4) (hard (== (+ x y) 7)) (hard (> x 2))"
                 " (soft (== x 5)) (soft (> y 3)))", 2, 0, p_sum},
    /* `!=` softs at the domain ends (their compile-time tightening must not
     * survive softs-off), and many softs at once, some contradicting: all
     * assumption vars pinned to 0 together must not narrow anything. */
    {"soft-ne", "(dvs 1 (var x u4) (hard (< x 5)) (soft (!= x 4)) (soft (!= x 0)))",
     1, 0, p_lt5},
    {"soft-ne-pair", "(dvs 1 (var x u4) (var y u4) (hard (< x 6)) (hard (< y 6))"
                     " (soft (!= x y)) (soft (!= x 5)) (soft (!= y 0)) (soft (== x y)))",
     2, 0, p_lt6},
    {"soft-clash", "(dvs 1 (var x u4) (var y u4) (hard (== (+ x y) 7)) (soft (> x 6))"
                   " (soft (< x 1)) (soft (== y 3)) (soft (!= y 3)))", 2, 0, p_sum7},
    {"soft-many", "(dvs 1 (var x u4) (var y u4) (var z u4) (hard (< (+ x y) 9))"
                  " (hard (<= z 3)) (soft (!= x 0)) (soft (!= x 8)) (soft (!= y 0))"
                  " (soft (!= z 3)) (soft (!= z 0)) (soft (> x 6)) (soft (> y 6)))",
     3, 0, p_sum9},
};

/* Is value v (sign as c) in the bitmap `seen`? */
static int seen_has(uint32_t seen, int64_t v) { return (seen >> ((uint64_t)v & 15)) & 1; }

/* Segments of variable i: one value per segment matches brute force
 * exactly; coarser splits (equal parts and cuts) are SAT exactly when some
 * seen value is in them; the merged intervals cover the seen values. */
static void check_segments(const case_t *c, dvs_ctx_t *ctx, uint32_t i, uint32_t seen) {
    char what[160];
    static const int64_t cuts_u[] = {5, 2, 99, 5, 11};   /* 99: outside */
    static const int64_t cuts_s[] = {0, -5, 3, 0};
    static const uint32_t neq[] = {16, 3, 1, 0, 2};
    for (uint32_t t = 0; t < sizeof neq / sizeof neq[0]; t++) {
        const int64_t *cuts = t >= 3 ? (c->is_signed ? cuts_s : cuts_u) : NULL;
        uint32_t nc = !cuts ? 0 : c->is_signed ? 4 : 5;
        dvs_segment_t seg[32];
        dvs_bounds_t rg;
        uint32_t n = 99;
        int r = dvs_analysis_segments(ctx, i, cuts, nc, neq[t], NULL, &rg, seg, 32, &n);
        snprintf(what, sizeof what, "%s v%u t%u: segments ok", c->name, i, t);
        CHECK(r == DVS_ANALYSIS_OK && n >= 1 && rg.precision == DVS_PREC_EXACT
              && rg.n_solves >= n, what);
        if (r != DVS_ANALYSIS_OK) continue;
        snprintf(what, sizeof what, "%s v%u t%u: segments tile [%lld, %lld]", c->name, i, t,
                 (long long)rg.lo, (long long)rg.hi);
        int tile = seg[0].lo == rg.lo && seg[n - 1].hi == rg.hi;
        for (uint32_t k = 0; k < n; k++) {
            tile = tile && seg[k].lo <= seg[k].hi;
            if (k > 0) tile = tile && seg[k].lo == seg[k - 1].hi + 1;
        }
        CHECK(tile, what);
        uint32_t expect_n = neq[t] == 16 ? (uint32_t)(rg.hi - rg.lo + 1) : n;
        snprintf(what, sizeof what, "%s v%u t%u: %u segments", c->name, i, t, n);
        CHECK(n == expect_n, what);
        for (uint32_t k = 0; k < n; k++) {
            int has = 0;
            for (int64_t v = seg[k].lo; v <= seg[k].hi; v++) has |= seen_has(seen, v);
            snprintf(what, sizeof what, "%s v%u t%u: [%lld, %lld] status %u, brute %d",
                     c->name, i, t, (long long)seg[k].lo, (long long)seg[k].hi,
                     seg[k].status, has);
            CHECK(seg[k].status == (has ? DVS_SEG_SAT : DVS_SEG_UNSAT), what);
        }
        if (cuts) {
            for (uint32_t k = 0; k < nc; k++) {
                if (cuts[k] <= rg.lo || cuts[k] > rg.hi) continue;
                int starts = 0;
                for (uint32_t j = 0; j < n; j++) starts |= seg[j].lo == cuts[k];
                snprintf(what, sizeof what, "%s v%u t%u: cut %lld starts a segment",
                         c->name, i, t, (long long)cuts[k]);
                CHECK(starts, what);
            }
        }
        uint32_t ni = 0;
        int prec = dvs_analysis_intervals(seg, n, c->is_signed, seg, &ni);
        int ok = prec == DVS_PREC_EXACT && ni >= 1;
        for (uint32_t k = 0; k < ni; k++) {
            ok = ok && seg[k].status == DVS_SEG_SAT;
            if (neq[t] == 16)   /* one-value segments: interval ends are solutions */
                ok = ok && seen_has(seen, seg[k].lo) && seen_has(seen, seg[k].hi);
            if (k > 0) ok = ok && seg[k].lo > seg[k - 1].hi + 1;
        }
        for (int64_t v = rg.lo; v <= rg.hi; v++) {
            int in = 0;
            for (uint32_t k = 0; k < ni; k++) in |= v >= seg[k].lo && v <= seg[k].hi;
            ok = ok && (!seen_has(seen, v) || in);
            if (neq[t] == 16) ok = ok && in == seen_has(seen, v);
        }
        snprintf(what, sizeof what, "%s v%u t%u: %u intervals cover the solutions",
                 c->name, i, t, ni);
        CHECK(ok, what);
    }
}

static void run_case(const case_t *c) {
    char what[128];
    int rc;
    dvs_ctx_t *ctx = compile(c->text, &rc);
    snprintf(what, sizeof what, "%s: compiles", c->name);
    CHECK(ctx && rc == DVS_COMPILE_OK, what);
    if (!ctx || rc != DVS_COMPILE_OK) { if (ctx) dvs_solver_free(ctx); return; }

    int64_t mn[3], mx[3], x[3];
    uint64_t and_all[3], or_all[3];
    uint32_t seen[3] = {0, 0, 0};   /* bit (value & 15): value in a solution */
    int any = 0;
    uint32_t total = 1u << (4 * c->n);
    for (uint32_t a = 0; a < total; a++) {
        for (uint32_t i = 0; i < c->n; i++) {
            int64_t u = (a >> (4 * i)) & 15;
            x[i] = c->is_signed && u >= 8 ? u - 16 : u;
        }
        if (!c->pred(x)) continue;
        for (uint32_t i = 0; i < c->n; i++) {
            uint64_t bits = (uint64_t)x[i] & 15;
            seen[i] |= 1u << bits;
            if (!any) { mn[i] = mx[i] = x[i]; and_all[i] = or_all[i] = bits; continue; }
            if (x[i] < mn[i]) mn[i] = x[i];
            if (x[i] > mx[i]) mx[i] = x[i];
            and_all[i] &= bits;
            or_all[i] |= bits;
        }
        any = 1;
    }
    snprintf(what, sizeof what, "%s: has a solution", c->name);
    CHECK(any, what);

    dvs_bounds_t hull[3];
    static const int modes[] = {DVS_BOUNDS_HULL, DVS_BOUNDS_SHAVE, DVS_BOUNDS_EXACT,
                                DVS_BOUNDS_HULL};
    static const char *mname[] = {"HULL", "SHAVE", "EXACT", "HULL again"};
    for (int m = 0; any && m < 4; m++) {
        for (uint32_t i = 0; i < c->n; i++) {
            dvs_bounds_t b;
            int r = dvs_analysis_bounds(ctx, i, modes[m], NULL, &b);
            snprintf(what, sizeof what, "%s v%u: %s ok", c->name, i, mname[m]);
            CHECK(r == DVS_ANALYSIS_OK && b.precision
                  == (modes[m] == DVS_BOUNDS_EXACT ? DVS_PREC_EXACT : DVS_PREC_OVER), what);
            snprintf(what, sizeof what, "%s v%u: width/sign", c->name, i);
            CHECK(b.width == 4 && b.is_signed == c->is_signed, what);
            snprintf(what, sizeof what, "%s v%u: %s lo %lld <= min %lld", c->name, i,
                     mname[m], (long long)b.lo, (long long)mn[i]);
            CHECK(b.lo <= mn[i], what);
            snprintf(what, sizeof what, "%s v%u: %s hi %lld >= max %lld", c->name, i,
                     mname[m], (long long)b.hi, (long long)mx[i]);
            CHECK(b.hi >= mx[i], what);
            /* Known bits: a bit known 1 is 1 in every solution, known 0 is 0. */
            uint64_t k1 = b.kb_mask & b.kb_value, k0 = b.kb_mask & ~b.kb_value;
            snprintf(what, sizeof what, "%s v%u: known bits hold", c->name, i);
            CHECK((k1 & ~and_all[i]) == 0 && (k0 & or_all[i]) == 0
                  && (b.kb_mask & ~15ull) == 0, what);
            if (m == 0) { hull[i] = b; continue; }
            snprintf(what, sizeof what, "%s v%u: %s [%lld, %lld] within HULL [%lld, %lld]",
                     c->name, i, mname[m], (long long)b.lo, (long long)b.hi,
                     (long long)hull[i].lo, (long long)hull[i].hi);
            CHECK(b.lo >= hull[i].lo && b.hi <= hull[i].hi, what);
            if (modes[m] == DVS_BOUNDS_EXACT) {
                snprintf(what, sizeof what, "%s v%u: EXACT [%lld, %lld] is [%lld, %lld]",
                         c->name, i, (long long)b.lo, (long long)b.hi,
                         (long long)mn[i], (long long)mx[i]);
                CHECK(b.lo == mn[i] && b.hi == mx[i] && b.n_solves > 0, what);
            }
            if (m == 3) {
                snprintf(what, sizeof what, "%s v%u: HULL unchanged by SHAVE/EXACT", c->name, i);
                CHECK(b.lo == hull[i].lo && b.hi == hull[i].hi, what);
            }
        }
    }
    for (uint32_t i = 0; any && i < c->n; i++) check_segments(c, ctx, i, seen[i]);
    /* A solve after the analyses still finds a solution. */
    if (any) {
        dvs_solve_opts_t so;
        memset(&so, 0, sizeof so);
        so.seed = 1;
        snprintf(what, sizeof what, "%s: solve after SHAVE/EXACT", c->name);
        int r = dvs_solver_solve(ctx, &so);
        CHECK(r == DVS_SOLVE_OK, what);
        if (r == DVS_SOLVE_OK) {
            for (uint32_t i = 0; i < c->n; i++) {
                int64_t v = dvs_solver_get_value(ctx, i);
                x[i] = c->is_signed ? v : (v & 15);
            }
            snprintf(what, sizeof what, "%s: solution holds", c->name);
            CHECK(c->pred(x), what);
        }
    }
    dvs_solver_free(ctx);
}

/* Propagation narrows: x < 5 over u4 leaves at most [0, 4]. */
static void test_narrows(void) {
    int rc;
    dvs_ctx_t *ctx = compile("(dvs 1 (var x u4) (hard (< x 5)))", &rc);
    dvs_bounds_t b;
    CHECK(ctx && rc == 0 && dvs_analysis_bounds(ctx, 0, DVS_BOUNDS_HULL, NULL, &b) == 0
          && b.lo == 0 && b.hi == 4, "lt5: HULL is [0, 4]");
    dvs_segment_t seg[4];
    uint32_t n = 9;
    int64_t cut = 2;
    CHECK(dvs_analysis_segments(ctx, 0, &cut, 1, 4, NULL, NULL, seg, 4, &n)
          == DVS_ANALYSIS_BAD_ARG && n == 0, "errors: segments cap too small");
    if (ctx) dvs_solver_free(ctx);
}

/* Segments over a full 64-bit range: equal parts do not overflow, and a
 * one-value gap cut out by two cuts is UNSAT. */
static void test_segments_wide(void) {
    int rc;
    dvs_ctx_t *ctx = compile("(dvs 1 (var y u64) (hard (!= y 7)))", &rc);
    CHECK(ctx && rc == DVS_COMPILE_OK, "seg wide: compiles");
    if (!ctx || rc != DVS_COMPILE_OK) { if (ctx) dvs_solver_free(ctx); return; }
    int64_t cuts[] = {8, 7};
    dvs_segment_t seg[8];
    dvs_bounds_t rg;
    uint32_t n = 0;
    int r = dvs_analysis_segments(ctx, 0, cuts, 2, 3, NULL, &rg, seg, 8, &n);
    CHECK(r == DVS_ANALYSIS_OK && n == 5, "seg wide: 5 segments");
    if (r == DVS_ANALYSIS_OK && n == 5) {
        CHECK(seg[0].lo == 0 && seg[0].hi == 6 && seg[0].status == DVS_SEG_SAT,
              "seg wide: [0, 6] sat");
        CHECK(seg[1].lo == 7 && seg[1].hi == 7 && seg[1].status == DVS_SEG_UNSAT,
              "seg wide: [7, 7] unsat");
        /* 2^64 values in 3 parts: 6148914691236517206, ...205, ...205. */
        CHECK((uint64_t)seg[3].lo == 6148914691236517206ull
              && (uint64_t)seg[4].lo == 12297829382473034411ull
              && (uint64_t)seg[4].hi == UINT64_MAX, "seg wide: equal parts");
        int sat = 1;
        for (uint32_t k = 2; k < 5; k++) sat = sat && seg[k].status == DVS_SEG_SAT;
        CHECK(sat, "seg wide: other parts sat");
        uint32_t ni = 0;
        CHECK(dvs_analysis_intervals(seg, n, 0, seg, &ni) == DVS_PREC_EXACT && ni == 2
              && seg[0].hi == 6 && seg[1].lo == 8 && (uint64_t)seg[1].hi == UINT64_MAX,
              "seg wide: intervals [0,6] [8,max]");
    }
    dvs_solver_free(ctx);
}

/* A disjunction propagation does not narrow by: shaving refutes x = 15,
 * 14, ... one by one down to 9, and 0, 1, 2 up to 3. Also an UNSAT one. */
static void test_shave_tighter(void) {
    int rc;
    dvs_ctx_t *ctx = compile("(dvs 1 (var x u4) (var y u4) (hard (|| (== x 3) (== x 9)))"
                             " (hard (< y x)))", &rc);
    dvs_bounds_t h, s;
    CHECK(ctx && rc == 0, "or: compiles");
    if (!ctx || rc) { if (ctx) dvs_solver_free(ctx); return; }
    CHECK(dvs_analysis_bounds(ctx, 0, DVS_BOUNDS_HULL, NULL, &h) == 0, "or: HULL");
    CHECK(dvs_analysis_bounds(ctx, 0, DVS_BOUNDS_SHAVE, NULL, &s) == 0, "or: SHAVE");
    printf("or: HULL [%lld, %lld], SHAVE [%lld, %lld]\n", (long long)h.lo,
           (long long)h.hi, (long long)s.lo, (long long)s.hi);
    CHECK(s.lo == 3 && s.hi == 9, "or: SHAVE is [3, 9]");
    CHECK(h.hi - h.lo > s.hi - s.lo, "or: SHAVE strictly tighter than HULL");
    CHECK(dvs_analysis_bounds(ctx, 1, DVS_BOUNDS_EXACT, NULL, &s) == 0
          && s.precision == DVS_PREC_EXACT && s.lo == 0 && s.hi == 8, "or: EXACT y is [0, 8]");
    dvs_solver_free(ctx);

    dvs_analysis_opts_t o = {0, 1000};
    ctx = compile("(dvs 1 (var x u4) (hard (|| (== x 3) (== x 9))) (hard (> x 3))"
                  " (hard (< x 9)))", &rc);
    CHECK(ctx && rc == 0, "or-unsat: compiles");
    if (ctx && rc == 0)
        CHECK(dvs_analysis_bounds(ctx, 0, DVS_BOUNDS_SHAVE, &o, &s) == DVS_ANALYSIS_UNSAT
              && s.precision == DVS_PREC_UNKNOWN, "or-unsat: SHAVE says UNSAT");
    if (ctx && rc == 0)
        CHECK(dvs_analysis_bounds(ctx, 0, DVS_BOUNDS_EXACT, &o, &s) == DVS_ANALYSIS_UNSAT
              && s.precision == DVS_PREC_UNKNOWN, "or-unsat: EXACT says UNSAT");
    if (ctx) dvs_solver_free(ctx);
}

/* A 40-bit and a 64-bit unsigned variable: tier-1 bounds read back. */
static void test_wide64(void) {
    int rc;
    dvs_ctx_t *ctx = compile("(dvs 1 (var x u40) (var y u64)"
                             " (hard (<= x 1000)) (hard (>= y x)))", &rc);
    dvs_bounds_t b;
    CHECK(ctx && rc == 0, "wide64: compiles");
    if (!ctx || rc) { if (ctx) dvs_solver_free(ctx); return; }
    CHECK(dvs_analysis_bounds(ctx, 0, DVS_BOUNDS_HULL, NULL, &b) == 0 && b.width == 40
          && !b.is_signed && b.lo == 0 && b.hi >= 1000 && b.hi <= ((int64_t)1 << 40) - 1,
          "wide64: x in [0, >=1000]");
    CHECK(dvs_analysis_bounds(ctx, 1, DVS_BOUNDS_HULL, NULL, &b) == 0 && b.width == 64
          && (uint64_t)b.hi == UINT64_MAX, "wide64: y up to 2^64-1 (unsigned pattern)");
    dvs_solver_free(ctx);

    /* EXACT over u64 with `y >= x`: the compare propagator moves y's bounds
     * into x's order (2^64-1 of the u64 is not -1 to the u40), so pinning x
     * keeps y's range up to 2^64-1. */
    ctx = compile("(dvs 1 (var x u40) (var y u64) (hard (<= x 1000)) (hard (>= y x)))", &rc);
    CHECK(ctx && rc == 0, "wide64 exact ge: compiles");
    if (!ctx || rc) { if (ctx) dvs_solver_free(ctx); return; }
    CHECK(dvs_analysis_bounds(ctx, 0, DVS_BOUNDS_EXACT, NULL, &b) == 0
          && b.precision == DVS_PREC_EXACT && b.lo == 0 && b.hi == 1000,
          "wide64 ge: EXACT x [0, 1000]");
    CHECK(dvs_analysis_bounds(ctx, 1, DVS_BOUNDS_EXACT, NULL, &b) == 0
          && b.precision == DVS_PREC_EXACT && b.lo == 0 && (uint64_t)b.hi == UINT64_MAX,
          "wide64 ge: EXACT y [0, 2^64-1]");
    CHECK(dvs_analysis_bounds(ctx, 0, DVS_BOUNDS_SHAVE, NULL, &b) == 0 && b.lo == 0
          && b.hi == 1000, "wide64 ge: SHAVE x [0, 1000]");
    dvs_solver_free(ctx);

    /* And against a constant. */
    ctx = compile("(dvs 1 (var x u40) (var y u64) (hard (<= x 1000)) (hard (> y 100)))", &rc);
    CHECK(ctx && rc == 0, "wide64 exact: compiles");
    if (!ctx || rc) { if (ctx) dvs_solver_free(ctx); return; }
    CHECK(dvs_analysis_bounds(ctx, 0, DVS_BOUNDS_EXACT, NULL, &b) == 0
          && b.precision == DVS_PREC_EXACT && b.lo == 0 && b.hi == 1000, "wide64: EXACT x [0, 1000]");
    CHECK(dvs_analysis_bounds(ctx, 1, DVS_BOUNDS_EXACT, NULL, &b) == 0
          && b.precision == DVS_PREC_EXACT && b.lo == 101 && (uint64_t)b.hi == UINT64_MAX,
          "wide64: EXACT y [101, 2^64-1]");
    printf("wide64: EXACT y took %u solves\n", b.n_solves);
    dvs_solver_free(ctx);

    /* Signed 40- and 64-bit: the binary search compares signed. */
    ctx = compile("(dvs 1 (var z s40) (var w s64) (hard (> z -5000)) (hard (< z 77))"
                  " (hard (< w (* z 3))))", &rc);
    CHECK(ctx && rc == 0, "signed wide: compiles");
    if (!ctx || rc) { if (ctx) dvs_solver_free(ctx); return; }
    CHECK(dvs_analysis_bounds(ctx, 0, DVS_BOUNDS_EXACT, NULL, &b) == 0
          && b.precision == DVS_PREC_EXACT && b.is_signed && b.lo == -4999 && b.hi == 76,
          "signed wide: EXACT z [-4999, 76]");
    CHECK(dvs_analysis_bounds(ctx, 1, DVS_BOUNDS_EXACT, NULL, &b) == 0
          && b.precision == DVS_PREC_EXACT && b.lo == INT64_MIN && b.hi == 227,
          "signed wide: EXACT w [INT64_MIN, 227]");
    printf("signed wide: w [%lld, %lld], %u solves\n", (long long)b.lo, (long long)b.hi,
           b.n_solves);
    dvs_solver_free(ctx);
}

static void test_errors(void) {
    int rc;
    dvs_ctx_t *ctx = compile("(dvs 1 (var x u4) (hard (< x 5)))", &rc);
    dvs_bounds_t b;
    CHECK(dvs_analysis_bounds(ctx, 7, DVS_BOUNDS_HULL, NULL, &b) == DVS_ANALYSIS_BAD_ARG
          && b.precision == DVS_PREC_UNKNOWN, "errors: var out of range");
    CHECK(dvs_analysis_bounds(ctx, 0, 99, NULL, &b) == DVS_ANALYSIS_BAD_MODE,
          "errors: unknown mode");
    CHECK(dvs_analysis_bounds(NULL, 0, DVS_BOUNDS_HULL, NULL, &b) == DVS_ANALYSIS_BAD_ARG,
          "errors: NULL ctx");
    CHECK(dvs_analysis_bounds(ctx, 0, DVS_BOUNDS_HULL, NULL, NULL) == DVS_ANALYSIS_BAD_ARG,
          "errors: NULL out");
    if (ctx) dvs_solver_free(ctx);
}

/* Groups: variables joined by constraints, through aux vars and guards;
 * an unconstrained variable is a group of its own. */
static void check_groups(const char *text, uint32_t nd, const uint32_t *expect,
                         uint32_t expect_n, const char *what) {
    int rc;
    dvs_ctx_t *ctx = compile(text, &rc);
    CHECK(ctx && rc == DVS_COMPILE_OK, what);
    if (!ctx) return;
    uint32_t g[8], ng = 99;
    CHECK(dvs_analysis_groups(ctx, g, nd - 1, &ng) == DVS_ANALYSIS_BAD_ARG && ng == 0,
          what);
    int r = dvs_analysis_groups(ctx, g, 8, &ng);
    int same = r == DVS_ANALYSIS_OK && ng == expect_n;
    for (uint32_t i = 0; same && i < nd; i++) same = g[i] == expect[i];
    CHECK(same, what);
    dvs_solver_free(ctx);
}

static void test_groups(void) {
    static const uint32_t g1[] = {0, 0, 1, 1, 2};
    check_groups("(dvs 1 (var a u4) (var b u4) (var c u4) (var d u4) (var e u4)"
                 " (hard (== (+ a b) 7)) (hard (< c 5)) (hard (!= d c)))",
                 5, g1, 3, "groups: sum / ne / free");
    static const uint32_t g2[] = {0, 1, 0, 2, 1};
    check_groups("(dvs 1 (var a u8) (var b u8) (var c u8) (var d u8) (var e u8)"
                 " (hard (== (* a (+ c 1)) 12)) (hard (|| (< b 3) (> e 9))))",
                 5, g2, 3, "groups: aux vars and a disjunction");
    static const uint32_t g3[] = {0, 0, 0, 0};
    check_groups("(dvs 1 (var a u4) (var b u4) (var c u4) (var d u4)"
                 " (hard (< a b)) (hard (< c d)) (hard (!= (& b c) 0)))",
                 4, g3, 1, "groups: chain joins all");
}

/* The problem's count, via groups and dvs_analysis_count_product(). */
static int count_all(dvs_ctx_t *ctx, uint32_t enum_limit, dvs_count_t *total,
                     dvs_count_t *per, uint32_t *n_groups) {
    uint32_t g[16];
    dvs_count_t c[16];
    if (dvs_analysis_groups(ctx, g, 16, n_groups) != DVS_ANALYSIS_OK) return -1;
    for (uint32_t k = 0; k < *n_groups; k++)
        if (dvs_analysis_count(ctx, g, 16, k, enum_limit, NULL, &c[k]) != DVS_ANALYSIS_OK)
            return -1;
    if (per) memcpy(per, c, *n_groups * sizeof c[0]);
    dvs_analysis_count_product(c, *n_groups, total);
    return 0;
}

static void test_counts_cases(void) {
    char what[128];
    for (size_t i = 0; i < sizeof g_cases / sizeof g_cases[0]; i++) {
        const case_t *c = &g_cases[i];
        int rc;
        dvs_ctx_t *ctx = compile(c->text, &rc);
        if (!ctx) continue;
        uint64_t want = 0;
        int64_t x[3];
        for (uint32_t a = 0; a < (1u << (4 * c->n)); a++) {
            for (uint32_t j = 0; j < c->n; j++) {
                int64_t u = (a >> (4 * j)) & 15;
                x[j] = c->is_signed && u >= 8 ? u - 16 : u;
            }
            want += c->pred(x) != 0;
        }
        dvs_count_t t;
        uint32_t ng;
        snprintf(what, sizeof what, "%s: count exact", c->name);
        CHECK(count_all(ctx, 4096, &t, NULL, &ng) == 0 && t.precision == DVS_PREC_EXACT &&
              t.has_value && t.value == want, what);
        snprintf(what, sizeof what, "%s: count bound", c->name);
        CHECK(count_all(ctx, 0, &t, NULL, &ng) == 0 && t.precision == DVS_PREC_OVER &&
              t.has_value && t.value >= want && t.value <= (1u << (4 * c->n)), what);
        snprintf(what, sizeof what, "%s: count limit too small", c->name);
        /* The limit is per group: only a one-group problem must pass it. */
        if (want > 1 && ng == 1)
            CHECK(count_all(ctx, (uint32_t)want - 1, &t, NULL, &ng) == 0 &&
                  t.precision == DVS_PREC_OVER && t.value >= want, what);
        dvs_solver_free(ctx);
    }
}

static void test_counts(void) {
    test_counts_cases();
    int rc;
    dvs_count_t t, per[4];
    uint32_t ng;
    /* x: 5 exact; y free u8: 256 by enumeration, or a bound of 256. */
    dvs_ctx_t *ctx = compile("(dvs 1 (var x u4) (var y u8) (var z s4)"
                             " (hard (< x 5)) (hard (!= z 0)))", &rc);
    CHECK(ctx && count_all(ctx, 300, &t, per, &ng) == 0 && ng == 3 &&
          per[0].value == 5 && per[1].value == 256 && per[2].value == 15 &&
          t.precision == DVS_PREC_EXACT && t.value == 5 * 256 * 15 &&
          fabs(t.log2 - log2(5.0 * 256 * 15)) < 1e-9, "count: three groups exact");
    CHECK(ctx && count_all(ctx, 100, &t, per, &ng) == 0 && per[0].value == 5 &&
          per[1].precision == DVS_PREC_OVER && per[1].value == 256 &&
          per[2].precision == DVS_PREC_EXACT && t.precision == DVS_PREC_OVER &&
          t.value == 5 * 256 * 15, "count: free u8 over the limit is a bound");
    uint32_t g[3] = {0, 1, 2};
    CHECK(ctx && dvs_analysis_count(ctx, g, 3, 3, 10, NULL, &t) == DVS_ANALYSIS_BAD_ARG &&
          t.precision == DVS_PREC_UNKNOWN, "count: empty group");
    CHECK(ctx && dvs_analysis_count(ctx, g, 2, 0, 10, NULL, &t) == DVS_ANALYSIS_BAD_ARG,
          "count: group_of too short");
    if (ctx) dvs_solver_free(ctx);
    /* Two free u64: 2^128, log2 only. */
    ctx = compile("(dvs 1 (var a u64) (var b s64) (var c u8) (hard (> c 3)))", &rc);
    CHECK(ctx && count_all(ctx, 10, &t, per, &ng) == 0 && ng == 3 &&
          !per[0].has_value && per[0].log2 == 64.0 && t.precision == DVS_PREC_OVER &&
          !t.has_value && fabs(t.log2 - (128.0 + log2(252.0))) < 1e-9,
          "count: wide free vars give log2 only");
    if (ctx) dvs_solver_free(ctx);
    /* No solution: every group, and the product, is an exact 0. */
    ctx = compile("(dvs 1 (var a u4) (var b u4) (var c u4) (hard (> a b)) (hard (> b a))"
                  " (hard (< c 3)))", &rc);
    CHECK(ctx && count_all(ctx, 10, &t, per, &ng) == 0 && t.precision == DVS_PREC_EXACT &&
          t.has_value && t.value == 0, "count: unsat is 0");
    if (ctx) dvs_solver_free(ctx);
    /* Product: an exact 0 wins over an unknown; unknown otherwise wins. */
    dvs_count_t in[2];
    memset(in, 0, sizeof in);
    in[0].precision = DVS_PREC_UNKNOWN;
    in[1].precision = DVS_PREC_EXACT; in[1].has_value = 1;
    dvs_analysis_count_product(in, 2, &t);
    CHECK(t.precision == DVS_PREC_EXACT && t.value == 0 && t.has_value, "product: 0 wins");
    in[1].value = 3;
    dvs_analysis_count_product(in, 2, &t);
    CHECK(t.precision == DVS_PREC_UNKNOWN && !t.has_value, "product: unknown");
}

/* reach of constraint k of `text`; returns dvs_analysis_constraint's rc. */
static int reach(const char *text, int soft, uint32_t k, dvs_constraint_reach_t *r,
                 uint32_t *n_hard, uint32_t *n_soft) {
    dvs_builder_t *b = dvs_builder_create(0, NULL);
    size_t size = 0;
    char why[256] = "";
    dvs_problem_t *p = dvs_problem_parse_text(b, text, strlen(text), &size, NULL, why,
                                              sizeof why);
    int rc = -100;
    if (!p) fprintf(stderr, "parse: %s\n", why);
    else {
        if (n_hard) *n_hard = p->n_constraints;
        if (n_soft) *n_soft = p->n_softs;
        rc = dvs_analysis_constraint(p, soft, k, NULL, r);
        dvs_builder_free_problem(b, p, size);
    }
    dvs_builder_destroy(b);
    return rc;
}

#define YES DVS_REACH_YES
#define NO  DVS_REACH_NO

static void test_reach(void) {
    char what[128];
    dvs_constraint_reach_t r;
    /* A single hard constraint: can hold iff it has a solution, can fail
     * iff some assignment violates it. */
    for (size_t i = 0; i < sizeof g_cases / sizeof g_cases[0]; i++) {
        const case_t *c = &g_cases[i];
        uint32_t nh = 0, ns = 0;
        if (reach(c->text, 0, 0, &r, &nh, &ns) != 0) continue;
        uint64_t want = 0, all = 1ull << (4 * c->n);
        int64_t x[3];
        for (uint32_t a = 0; a < all; a++) {
            for (uint32_t j = 0; j < c->n; j++) {
                int64_t u = (a >> (4 * j)) & 15;
                x[j] = c->is_signed && u >= 8 ? u - 16 : u;
            }
            want += c->pred(x) != 0;
        }
        /* Any problem: with a solution, every hard constraint can hold. */
        for (uint32_t k = 0; k < nh; k++) {
            snprintf(what, sizeof what, "%s: reach c%u", c->name, k);
            CHECK(reach(c->text, 0, k, &r, NULL, NULL) == 0 && r.can_hold != DVS_REACH_UNKNOWN &&
                  (!want || r.can_hold == YES), what);
        }
        if (nh != 1 || ns != 0) continue;
        snprintf(what, sizeof what, "%s: reach", c->name);
        CHECK(r.can_hold == (want ? YES : NO) && r.can_fail == (want < all ? YES : NO) &&
              r.n_solves >= 1, what);
    }
    const char *t1 = "(dvs 1 (var x u4) (var y u4) (hard (< x 5)) (hard (< x 10) (id 7))"
                     " (hard (== y 3)) (soft (> x 8)) (soft (== y 3)))";
    uint32_t nh = 0, ns = 0;
    CHECK(reach(t1, 0, 0, &r, &nh, &ns) == 0 && nh == 3 && ns == 2 &&
          r.can_hold == YES && r.can_fail == YES, "reach: x<5 can fail");
    CHECK(reach(t1, 0, 1, &r, NULL, NULL) == 0 && r.can_hold == YES && r.can_fail == NO &&
          r.constraint_id == 7, "reach: x<10 redundant, id 7");
    CHECK(reach(t1, 0, 2, &r, NULL, NULL) == 0 && r.can_hold == YES && r.can_fail == YES,
          "reach: y==3");
    CHECK(reach(t1, 1, 0, &r, NULL, NULL) == 0 && r.can_hold == NO && r.can_fail == YES,
          "reach: soft x>8 never holds");
    CHECK(reach(t1, 1, 1, &r, NULL, NULL) == 0 && r.can_hold == YES && r.can_fail == NO,
          "reach: soft y==3 always holds");
    CHECK(reach(t1, 0, 3, &r, NULL, NULL) == DVS_ANALYSIS_BAD_ARG &&
          r.can_hold == DVS_REACH_UNKNOWN, "reach: k out of range");
    CHECK(reach(t1, 1, 2, &r, NULL, NULL) == DVS_ANALYSIS_BAD_ARG, "reach: soft k out of range");
    /* Contradicting hards: each cannot hold against the other. */
    const char *t2 = "(dvs 1 (var x s4) (hard (< x -3)) (hard (> x 5)))";
    CHECK(reach(t2, 0, 0, &r, NULL, NULL) == 0 && r.can_hold == NO && r.can_fail == YES,
          "reach: x<-3 vs x>5");
    CHECK(reach(t2, 0, 1, &r, NULL, NULL) == 0 && r.can_hold == NO && r.can_fail == YES,
          "reach: x>5 vs x<-3");
    /* The others unsat by themselves: both NO. */
    const char *t3 = "(dvs 1 (var x u4) (var y u4) (hard (< y 2)) (hard (> y 3))"
                     " (hard (== x 1)))";
    CHECK(reach(t3, 0, 2, &r, NULL, NULL) == 0 && r.can_hold == NO && r.can_fail == NO,
          "reach: others unsat");
    /* Non-boolean constraint: `x` means x != 0. */
    const char *t4 = "(dvs 1 (var x u4) (hard (> x 0)) (hard x))";
    CHECK(reach(t4, 0, 1, &r, NULL, NULL) == 0 && r.can_hold == YES && r.can_fail == NO,
          "reach: x implied by x>0");
    CHECK(dvs_analysis_constraint(NULL, 0, 0, NULL, &r) == DVS_ANALYSIS_BAD_ARG,
          "reach: NULL problem");
}

/* With a witness pool: the same answers as without, from fewer solves
 * (counting the pool's own draws), and SAT probes of the bounds fill it. */
static void test_pool(void) {
    const char *t1 = "(dvs 1 (var x u4) (var y u4) (hard (< x 5)) (hard (< x 10) (id 7))"
                     " (hard (== y 3)) (hard (!= x 2)) (soft (> x 8)) (soft (== y 3))"
                     " (soft (< x 3)))";
    dvs_builder_t *b = dvs_builder_create(0, NULL);
    size_t size = 0;
    char why[256] = "";
    dvs_problem_t *p = dvs_problem_parse_text(b, t1, strlen(t1), &size, NULL, why, sizeof why);
    CHECK(p != NULL, "pool: parse");
    if (!p) { dvs_builder_destroy(b); return; }
    dvs_analysis_opts_t o;
    memset(&o, 0, sizeof o);
    o.pool = dvs_analysis_pool_new(p, 64);
    CHECK(o.pool && dvs_analysis_pool_size(o.pool) == 0, "pool: new");
    CHECK(dvs_analysis_pool_sample(o.pool, 2, 1, &o) >= 1 &&
          dvs_analysis_pool_solves(o.pool) == 2, "pool: sample");
    /* Every sampled model satisfies the hards; holds() agrees with x, y. */
    int ok = 1;
    for (uint32_t i = 0; i < dvs_analysis_pool_size(o.pool); i++) {
        const int64_t *v = dvs_analysis_pool_model(o.pool, i);
        ok &= v[0] < 5 && v[0] != 2 && v[1] == 3;
        for (uint32_t k = 0; k < 4; k++) ok &= dvs_analysis_pool_holds(o.pool, i, 0, k) == 1;
        ok &= dvs_analysis_pool_holds(o.pool, i, 1, 2) == (v[0] < 3);
    }
    CHECK(ok, "pool: models satisfy the hards");
    CHECK(dvs_analysis_pool_model(o.pool, 9999) == NULL &&
          dvs_analysis_pool_holds(o.pool, 0, 1, 3) == -1, "pool: out of range");
    uint32_t with = dvs_analysis_pool_solves(o.pool), without = 0;
    for (int soft = 0; soft < 2; soft++) {
        for (uint32_t k = 0; k < (soft ? p->n_softs : p->n_constraints); k++) {
            dvs_constraint_reach_t r0, r1;
            char what[64];
            snprintf(what, sizeof what, "pool: same answer %s %u", soft ? "soft" : "hard", k);
            CHECK(dvs_analysis_constraint(p, soft, k, NULL, &r0) == 0 &&
                  dvs_analysis_constraint(p, soft, k, &o, &r1) == 0 &&
                  r0.can_hold == r1.can_hold && r0.can_fail == r1.can_fail &&
                  r0.constraint_id == r1.constraint_id, what);
            without += r0.n_solves;
            with += r1.n_solves;
        }
    }
    fprintf(stderr, "pool: %u solves with the pool, %u without\n", with, without);
    CHECK(with < without, "pool: fewer solves");
    /* Hard can_hold needs no solve once one model of the hards is pooled
     * (and !(x<10) is refuted by compile). */
    dvs_constraint_reach_t r;
    CHECK(dvs_analysis_constraint(p, 0, 1, &o, &r) == 0 && r.can_hold == YES &&
          r.can_fail == NO && r.n_solves == 0, "pool: no solve for a redundant hard");
    dvs_analysis_pool_free(o.pool);

    /* Bounds probes add their models (no softs: SHAVE treats them as hard). */
    const char *t2 = "(dvs 1 (var x u4) (var y u4) (hard (< x 5)) (hard (== y 3)))";
    size_t size2 = 0;
    dvs_problem_t *p2 = dvs_problem_parse_text(b, t2, strlen(t2), &size2, NULL, why, sizeof why);
    o.pool = p2 ? dvs_analysis_pool_new(p2, 64) : NULL;
    dvs_ctx_t *ctx = dvs_solver_new(NULL);
    dvs_solver_set_engine(ctx, DVS_ENGINE_CDCL);
    CHECK(o.pool && dvs_solver_compile(ctx, p2) == DVS_COMPILE_OK, "pool: compile");
    dvs_bounds_t bx;
    CHECK(dvs_analysis_bounds(ctx, 0, DVS_BOUNDS_EXACT, &o, &bx) == 0 && bx.lo == 0 &&
          bx.hi == 4 && dvs_analysis_pool_size(o.pool) >= 2, "pool: filled by bounds");
    dvs_solver_free(ctx);
    dvs_analysis_pool_free(o.pool);
    if (p2) dvs_builder_free_problem(b, p2, size2);
    CHECK(dvs_analysis_pool_new(NULL, 4) == NULL && dvs_analysis_pool_new(p, 0) == NULL,
          "pool: bad args");
    dvs_builder_free_problem(b, p, size);
    dvs_builder_destroy(b);
}

/* After the analyses the context solves with its softs, as before. */
static void test_softs_kept(void) {
    int rc;
    dvs_ctx_t *ctx = compile("(dvs 1 (var x u4) (var y u4) (hard (< x 5)) (hard (< y 9))"
                             " (soft (> x 3)) (soft (> y 20)))", &rc);
    CHECK(ctx && rc == 0, "softs kept: compiles");
    if (!ctx) return;
    dvs_bounds_t b;
    dvs_segment_t seg[4];
    uint32_t n;
    CHECK(dvs_analysis_bounds(ctx, 0, DVS_BOUNDS_EXACT, NULL, &b) == 0
          && b.lo == 0 && b.hi == 4, "softs kept: EXACT x is [0, 4]");
    CHECK(dvs_analysis_segments(ctx, 1, NULL, 0, 2, NULL, NULL, seg, 4, &n) == 0 && n == 2,
          "softs kept: segments");
    for (int i = 0; i < 3; i++) {
        dvs_solve_opts_t so;
        memset(&so, 0, sizeof so);
        so.seed = (uint64_t)i + 1;
        dvs_solver_reset(ctx);
        CHECK(dvs_solver_solve(ctx, &so) == DVS_SOLVE_OK
              && dvs_solver_get_value(ctx, 0) == 4, "softs kept: solve keeps x > 3");
    }
    dvs_solver_free(ctx);
}

/* x+y and y-x of every pair of every case against brute force over the hards. */
static void test_derived_cases(void) {
    char what[160];
    for (size_t ci = 0; ci < sizeof g_cases / sizeof g_cases[0]; ci++) {
        const case_t *c = &g_cases[ci];
        if (c->n < 2) continue;
        int rc;
        dvs_ctx_t *ctx = compile(c->text, &rc);
        if (!ctx) continue;
        dvs_bounds_t be[3], bs[3];
        for (uint32_t i = 0; i < c->n; i++) {
            dvs_analysis_bounds(ctx, i, DVS_BOUNDS_EXACT, NULL, &be[i]);
            dvs_analysis_bounds(ctx, i, DVS_BOUNDS_SHAVE, NULL, &bs[i]);
        }
        for (uint32_t i = 0; i < c->n; i++)
        for (uint32_t j = i + 1; j < c->n; j++)
        for (int kind = 0; kind < 2; kind++) {
            int64_t x[3], mn = INT64_MAX, mx = INT64_MIN;
            for (uint32_t a = 0; a < (1u << (4 * c->n)); a++) {
                for (uint32_t k = 0; k < c->n; k++) {
                    int64_t u = (a >> (4 * k)) & 15;
                    x[k] = c->is_signed && u >= 8 ? u - 16 : u;
                }
                if (!c->pred(x)) continue;
                int64_t e = kind == DVS_DERIVED_SUM ? x[i] + x[j] : x[j] - x[i];
                if (e < mn) mn = e;
                if (e > mx) mx = e;
            }
            int64_t ilo = kind == DVS_DERIVED_SUM ? be[i].lo + be[j].lo : be[j].lo - be[i].hi;
            int64_t ihi = kind == DVS_DERIVED_SUM ? be[i].hi + be[j].hi : be[j].hi - be[i].lo;
            dvs_derived_t d;
            int r = dvs_analysis_derived(ctx, i, j, kind, &be[i], &be[j], NULL, &d);
            snprintf(what, sizeof what, "%s v%u,v%u %s: [%lld, %lld] want [%lld, %lld]",
                     c->name, i, j, kind ? "y-x" : "x+y", (long long)d.lo, (long long)d.hi,
                     (long long)mn, (long long)mx);
            CHECK(r == DVS_ANALYSIS_OK && d.precision == DVS_PREC_EXACT &&
                  d.lo == mn && d.hi == mx && d.n_solves > 0, what);
            snprintf(what, sizeof what, "%s v%u,v%u %s: implied, width, coupled",
                     c->name, i, j, kind ? "y-x" : "x+y");
            CHECK(d.implied_lo == ilo && d.implied_hi == ihi &&
                  d.width == (c->is_signed ? 5 : 6) &&
                  d.coupled == (mn > ilo || mx < ihi), what);
            /* From the looser SHAVE ranges: same answer, coupling not claimed. */
            r = dvs_analysis_derived(ctx, i, j, kind, &bs[i], &bs[j], NULL, &d);
            snprintf(what, sizeof what, "%s v%u,v%u %s: from SHAVE",
                     c->name, i, j, kind ? "y-x" : "x+y");
            CHECK(r == DVS_ANALYSIS_OK && d.precision == DVS_PREC_EXACT &&
                  d.lo == mn && d.hi == mx && !d.coupled, what);
        }
        dvs_solver_free(ctx);
    }
}

/* Mixed signs, a width that would pass 64 bits, bad arguments. */
static void test_derived_misc(void) {
    int rc;
    dvs_ctx_t *ctx = compile("(dvs 1 (var x u4) (var y s4) (hard (== (+ x y) 3)))", &rc);
    CHECK(ctx && rc == DVS_COMPILE_OK, "mixed: compiles");
    if (ctx) {
        dvs_bounds_t bx, by;
        dvs_analysis_bounds(ctx, 0, DVS_BOUNDS_EXACT, NULL, &bx);
        dvs_analysis_bounds(ctx, 1, DVS_BOUNDS_EXACT, NULL, &by);
        /* Brute force: x in 0..15, y = 3 - x in -8..7 -> x in 0..11. */
        dvs_derived_t d;
        int r = dvs_analysis_derived(ctx, 0, 1, DVS_DERIVED_SUM, &bx, &by, NULL, &d);
        CHECK(r == DVS_ANALYSIS_OK && d.precision == DVS_PREC_EXACT && d.lo == 3 &&
              d.hi == 3 && d.width == 6 && d.coupled, "mixed: x+y == 3");
        r = dvs_analysis_derived(ctx, 0, 1, DVS_DERIVED_DIFF, &bx, &by, NULL, &d);
        CHECK(r == DVS_ANALYSIS_OK && d.precision == DVS_PREC_EXACT && d.lo == -19 &&
              d.hi == 3, "mixed: y-x in [-19, 3]");
        CHECK(dvs_analysis_derived(ctx, 0, 0, 0, &bx, &by, NULL, &d) == DVS_ANALYSIS_BAD_ARG,
              "derived: x == y");
        CHECK(dvs_analysis_derived(ctx, 0, 1, 2, &bx, &by, NULL, &d) == DVS_ANALYSIS_BAD_ARG,
              "derived: bad kind");
        CHECK(dvs_analysis_derived(ctx, 0, 1, 0, NULL, &by, NULL, &d) == DVS_ANALYSIS_BAD_ARG,
              "derived: NULL bounds");
        dvs_solver_free(ctx);
    }
    ctx = compile("(dvs 1 (var x u63) (var y u4) (hard (< y x)))", &rc);
    if (ctx) {
        dvs_bounds_t bx, by;
        dvs_analysis_bounds(ctx, 0, DVS_BOUNDS_HULL, NULL, &bx);
        dvs_analysis_bounds(ctx, 1, DVS_BOUNDS_HULL, NULL, &by);
        dvs_derived_t d;
        CHECK(dvs_analysis_derived(ctx, 0, 1, 0, &bx, &by, NULL, &d) == DVS_ANALYSIS_WIDE &&
              d.precision == DVS_PREC_UNKNOWN, "derived: u63 is too wide");
        dvs_solver_free(ctx);
    }
    /* 32 bits: y - x == 1 exactly, evaluated at 33 bits. */
    ctx = compile("(dvs 1 (var x s32) (var y s32) (hard (> x 0)) (hard (< x 100))"
                  " (hard (== y (+ x 1))))", &rc);
    CHECK(ctx && rc == DVS_COMPILE_OK, "s32: compiles");
    if (ctx) {
        dvs_bounds_t bx, by;
        dvs_analysis_bounds(ctx, 0, DVS_BOUNDS_EXACT, NULL, &bx);
        dvs_analysis_bounds(ctx, 1, DVS_BOUNDS_EXACT, NULL, &by);
        dvs_derived_t d;
        int r = dvs_analysis_derived(ctx, 0, 1, DVS_DERIVED_DIFF, &bx, &by, NULL, &d);
        CHECK(r == DVS_ANALYSIS_OK && d.width == 33 && d.precision == DVS_PREC_EXACT &&
              d.lo == 1 && d.hi == 1 && d.coupled, "s32: y-x == 1");
        r = dvs_analysis_derived(ctx, 0, 1, DVS_DERIVED_SUM, &bx, &by, NULL, &d);
        CHECK(r == DVS_ANALYSIS_OK && d.precision == DVS_PREC_EXACT &&
              d.lo == 3 && d.hi == 199 && !d.coupled, "s32: x+y in [3, 199], as implied");
        /* A budget too small to finish: the implied range, OVER. */
        dvs_analysis_opts_t o;
        memset(&o, 0, sizeof o);
        o.max_restarts = 1;
        o.time_limit_ms = 1;
        r = dvs_analysis_derived(ctx, 0, 1, DVS_DERIVED_SUM, &bx, &by, &o, &d);
        CHECK(r == DVS_ANALYSIS_OK && (d.precision == DVS_PREC_OVER
              ? d.lo == d.implied_lo && d.hi == d.implied_hi : d.lo == 3 && d.hi == 199),
              "s32: budgeted x+y is sound");
        dvs_solver_free(ctx);
    }
}

/* The staircase of every ordered pair of every case, over x-segments of 3
 * values covering the whole 4-bit domain, against brute force. */
static void test_staircase_cases(void) {
    char what[160];
    for (size_t ci = 0; ci < sizeof g_cases / sizeof g_cases[0]; ci++) {
        const case_t *c = &g_cases[ci];
        if (c->n < 2) continue;
        int rc;
        dvs_ctx_t *ctx = compile(c->text, &rc);
        if (!ctx) continue;
        dvs_bounds_t be[3];
        for (uint32_t i = 0; i < c->n; i++)
            dvs_analysis_bounds(ctx, i, DVS_BOUNDS_EXACT, NULL, &be[i]);
        int64_t d0 = c->is_signed ? -8 : 0;
        for (uint32_t i = 0; i < c->n; i++)
        for (uint32_t j = 0; j < c->n; j++) {
            if (i == j) continue;
            dvs_segment_t xs[6];
            dvs_bounds_t ys[6];
            uint32_t ns = 0;
            for (int64_t lo = d0; lo < d0 + 16; lo += 3, ns++) {
                xs[ns].lo = lo;
                xs[ns].hi = lo + 2 < d0 + 15 ? lo + 2 : d0 + 15;
            }
            int r = dvs_analysis_staircase(ctx, i, j, &be[j], xs, ns, NULL, ys);
            snprintf(what, sizeof what, "%s v%u,v%u staircase rc", c->name, i, j);
            CHECK(r == DVS_ANALYSIS_OK, what);
            for (uint32_t s = 0; s < ns; s++) {
                int64_t x[3], mn = INT64_MAX, mx = INT64_MIN;
                for (uint32_t a = 0; a < (1u << (4 * c->n)); a++) {
                    for (uint32_t k = 0; k < c->n; k++) {
                        int64_t u = (a >> (4 * k)) & 15;
                        x[k] = c->is_signed && u >= 8 ? u - 16 : u;
                    }
                    if (x[i] < xs[s].lo || x[i] > xs[s].hi || !c->pred(x)) continue;
                    if (x[j] < mn) mn = x[j];
                    if (x[j] > mx) mx = x[j];
                }
                snprintf(what, sizeof what,
                         "%s v%u in [%lld, %lld] -> v%u: st %u [%lld, %lld] want [%lld, %lld]",
                         c->name, i, (long long)xs[s].lo, (long long)xs[s].hi, j,
                         xs[s].status, (long long)ys[s].lo, (long long)ys[s].hi,
                         (long long)mn, (long long)mx);
                if (mn > mx)
                    CHECK(xs[s].status == DVS_SEG_UNSAT &&
                          ys[s].precision == DVS_PREC_UNKNOWN, what);
                else
                    CHECK(xs[s].status == DVS_SEG_SAT && ys[s].precision == DVS_PREC_EXACT &&
                          ys[s].lo == mn && ys[s].hi == mx && ys[s].n_solves > 0, what);
            }
        }
        dvs_solver_free(ctx);
    }
}

/* Staircase arguments, and the pool it feeds. */
static void test_staircase_misc(void) {
    const char *t = "(dvs 1 (var x u4) (var y u4) (hard (== (+ x y) 7)))";
    int rc;
    dvs_ctx_t *ctx = compile(t, &rc);
    dvs_builder_t *b = dvs_builder_create(0, NULL);
    size_t size = 0;
    char why[256] = "";
    dvs_problem_t *p = dvs_problem_parse_text(b, t, strlen(t), &size, NULL, why, sizeof why);
    CHECK(ctx != NULL && p != NULL, "staircase misc compiles");
    if (!ctx || !p) return;
    dvs_bounds_t by;
    dvs_analysis_bounds(ctx, 1, DVS_BOUNDS_EXACT, NULL, &by);
    dvs_segment_t xs[2] = {{0, 3, 9}, {8, 15, 9}};
    dvs_bounds_t ys[2];
    CHECK(dvs_analysis_staircase(ctx, 0, 0, &by, xs, 2, NULL, ys) == DVS_ANALYSIS_BAD_ARG,
          "staircase x == y");
    CHECK(dvs_analysis_staircase(ctx, 0, 5, &by, xs, 2, NULL, ys) == DVS_ANALYSIS_BAD_ARG,
          "staircase bad y");
    CHECK(dvs_analysis_staircase(ctx, 0, 1, &by, xs, 0, NULL, NULL) == DVS_ANALYSIS_OK,
          "staircase no segments");
    dvs_analysis_pool_t *pl = dvs_analysis_pool_new(p, 64);
    dvs_analysis_opts_t o;
    memset(&o, 0, sizeof o);
    o.pool = pl;
    CHECK(dvs_analysis_staircase(ctx, 0, 1, &by, xs, 2, &o, ys) == DVS_ANALYSIS_OK,
          "staircase with pool");
    CHECK(xs[0].status == DVS_SEG_SAT && ys[0].lo == 4 && ys[0].hi == 7,
          "staircase x in [0,3] -> y in [4,7]");
    CHECK(xs[1].status == DVS_SEG_UNSAT, "staircase x in [8,15] unreachable");
    CHECK(pl && dvs_analysis_pool_size(pl) > 0, "staircase feeds the pool");
    dvs_analysis_pool_free(pl);
    dvs_solver_free(ctx);
    dvs_builder_free_problem(b, p, size);
    dvs_builder_destroy(b);
}

/* Cell checks (plan C5) on boxes of 4x4 values against brute force; the
 * witness must lie in the box and satisfy the case. */
static void test_cell_cases(void) {
    char what[200];
    for (size_t ci = 0; ci < sizeof g_cases / sizeof g_cases[0]; ci++) {
        const case_t *c = &g_cases[ci];
        if (c->n < 2) continue;
        int rc;
        dvs_ctx_t *ctx = compile(c->text, &rc);
        if (!ctx) continue;
        int64_t d0 = c->is_signed ? -8 : 0;
        for (uint32_t i = 0; i < c->n; i++)
        for (uint32_t j = 0; j < c->n; j++) {
            if (i == j) continue;
            for (int64_t xl = d0; xl < d0 + 16; xl += 4)
            for (int64_t yl = d0; yl < d0 + 16; yl += 4) {
                dvs_cell_t cell;
                int r = dvs_analysis_cell(ctx, i, xl, xl + 3, j, yl, yl + 3, NULL, &cell);
                int any = 0;
                int64_t x[3];
                for (uint32_t a = 0; a < (1u << (4 * c->n)) && !any; a++) {
                    for (uint32_t k = 0; k < c->n; k++) {
                        int64_t u = (a >> (4 * k)) & 15;
                        x[k] = c->is_signed && u >= 8 ? u - 16 : u;
                    }
                    any = x[i] >= xl && x[i] <= xl + 3 && x[j] >= yl && x[j] <= yl + 3
                          && c->pred(x);
                }
                snprintf(what, sizeof what, "%s v%u in [%lld,+3] v%u in [%lld,+3]: rc %d st %u want %d",
                         c->name, i, (long long)xl, j, (long long)yl, r, cell.status, any);
                CHECK(r == DVS_ANALYSIS_OK && cell.status == (any ? DVS_SEG_SAT : DVS_SEG_UNSAT),
                      what);
                if (r == DVS_ANALYSIS_OK && cell.status == DVS_SEG_SAT)
                    CHECK(cell.x >= xl && cell.x <= xl + 3 && cell.y >= yl && cell.y <= yl + 3,
                          what);
            }
        }
        dvs_solver_free(ctx);
    }
}

/* Cell arguments, and the pool: a pooled witness answers without a solve. */
static void test_cell_misc(void) {
    const char *t = "(dvs 1 (var x u4) (var y u4) (hard (== (+ x y) 7)))";
    int rc;
    dvs_ctx_t *ctx = compile(t, &rc);
    dvs_builder_t *b = dvs_builder_create(0, NULL);
    size_t size = 0;
    char why[256] = "";
    dvs_problem_t *p = dvs_problem_parse_text(b, t, strlen(t), &size, NULL, why, sizeof why);
    CHECK(ctx != NULL && p != NULL, "cell misc compiles");
    if (!ctx || !p) return;
    dvs_cell_t cell;
    CHECK(dvs_analysis_cell(ctx, 0, 0, 3, 0, 0, 3, NULL, &cell) == DVS_ANALYSIS_BAD_ARG,
          "cell x == y");
    CHECK(dvs_analysis_cell(ctx, 0, 0, 3, 5, 0, 3, NULL, &cell) == DVS_ANALYSIS_BAD_ARG,
          "cell bad y");
    CHECK(dvs_analysis_cell(ctx, 0, 3, 0, 1, 0, 3, NULL, &cell) == DVS_ANALYSIS_BAD_ARG,
          "cell empty box");
    dvs_analysis_pool_t *pl = dvs_analysis_pool_new(p, 64);
    dvs_analysis_opts_t o;
    memset(&o, 0, sizeof o);
    o.pool = pl;
    CHECK(dvs_analysis_cell(ctx, 0, 0, 3, 1, 4, 7, &o, &cell) == DVS_ANALYSIS_OK
          && cell.status == DVS_SEG_SAT && cell.n_solves == 1 && cell.x + cell.y == 7,
          "cell solved, witness");
    CHECK(pl && dvs_analysis_pool_size(pl) == 1, "cell feeds the pool");
    CHECK(dvs_analysis_cell(ctx, 0, 0, 7, 1, 0, 7, &o, &cell) == DVS_ANALYSIS_OK
          && cell.status == DVS_SEG_SAT && cell.n_solves == 0 && cell.x + cell.y == 7,
          "cell answered from the pool");
    CHECK(dvs_analysis_cell(ctx, 0, 8, 15, 1, 0, 15, &o, &cell) == DVS_ANALYSIS_OK
          && cell.status == DVS_SEG_UNSAT && cell.n_solves == 1, "cell unreachable");
    dvs_analysis_pool_free(pl);
    dvs_solver_free(ctx);
    dvs_builder_free_problem(b, p, size);
    dvs_builder_destroy(b);
}

/* Sampling keeps every draw (duplicates too), deterministically per seed. */
static void test_sample(void) {
    const char *t = "(dvs 1 (var x u4) (var y u4) (hard (== (+ x y) 7)))";
    dvs_builder_t *b = dvs_builder_create(0, NULL);
    size_t size = 0;
    char why[256] = "";
    dvs_problem_t *p = dvs_problem_parse_text(b, t, strlen(t), &size, NULL, why, sizeof why);
    CHECK(p != NULL, "sample: parse");
    if (!p) { dvs_builder_destroy(b); return; }
    uint32_t vars[2] = { 1, 0 }, n1 = 0, n2 = 0;
    int64_t a[100], c[100];
    CHECK(dvs_analysis_sample(p, 50, 3, NULL, vars, 2, a, &n1) == DVS_ANALYSIS_OK
          && n1 == 50, "sample: 50 draws kept");
    int ok = 1;
    for (uint32_t i = 0; i < n1; i++) ok &= ((a[2 * i] + a[2 * i + 1]) & 15) == 7;
    CHECK(ok, "sample: draws satisfy the hards");
    CHECK(dvs_analysis_sample(p, 50, 3, NULL, vars, 2, c, &n2) == DVS_ANALYSIS_OK
          && n2 == n1 && !memcmp(a, c, sizeof a), "sample: deterministic");
    vars[0] = 9;
    CHECK(dvs_analysis_sample(p, 5, 3, NULL, vars, 2, a, &n1) == DVS_ANALYSIS_BAD_ARG
          && n1 == 0, "sample: bad var");
    CHECK(dvs_analysis_sample(NULL, 5, 3, NULL, vars, 2, a, &n1) == DVS_ANALYSIS_BAD_ARG,
          "sample: NULL problem");
    dvs_builder_free_problem(b, p, size);
    dvs_builder_destroy(b);
}

/* Enumeration lists each distinct solution once; over the limit is OVER. */
static void test_enumerate(void) {
    int rc;
    dvs_ctx_t *ctx = compile("(dvs 1 (var x u4) (var y u4) (var z u2) (hard (== (+ x y) 7))"
                             " (hard (< x 3)) (soft (== z 1)))", &rc);
    CHECK(ctx != NULL, "enumerate compiles");
    if (!ctx) return;
    uint32_t vars[3] = { 0, 1, 2 }, n = 99;
    int64_t rows[64 * 3];
    CHECK(dvs_analysis_enumerate(ctx, vars, 3, 64, NULL, rows, &n) == DVS_ANALYSIS_OK
          && n == 12, "enumerate: 3 x values times 4 z values (soft ignored)");
    int ok = 1;
    for (uint32_t i = 0; i < n; i++) ok &= rows[3 * i] < 3 && rows[3 * i] + rows[3 * i + 1] == 7;
    CHECK(ok, "enumerate: rows satisfy the hards");
    CHECK(dvs_analysis_enumerate(ctx, vars, 2, 64, NULL, rows, &n) == DVS_ANALYSIS_OK
          && n == 3, "enumerate: projected rows are distinct");
    CHECK(dvs_analysis_enumerate(ctx, vars, 3, 5, NULL, rows, &n) == DVS_ANALYSIS_OVER
          && n == 0, "enumerate: over the limit");
    vars[0] = 7;
    CHECK(dvs_analysis_enumerate(ctx, vars, 3, 64, NULL, rows, &n) == DVS_ANALYSIS_BAD_ARG,
          "enumerate: bad var");
    dvs_solver_free(ctx);
}

int main(void) {
    for (size_t i = 0; i < sizeof g_cases / sizeof g_cases[0]; i++) run_case(&g_cases[i]);
    test_narrows();
    test_shave_tighter();
    test_wide64();
    test_errors();
    test_segments_wide();
    test_groups();
    test_counts();
    test_reach();
    test_pool();
    test_softs_kept();
    test_derived_cases();
    test_derived_misc();
    test_staircase_cases();
    test_staircase_misc();
    test_cell_cases();
    test_cell_misc();
    test_sample();
    test_enumerate();
    printf("test_analysis_bounds: %d/%d checks passed\n", g_checks - g_fail, g_checks);
    return g_fail ? 1 : 0;
}
