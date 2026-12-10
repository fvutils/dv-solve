/* Check known bits across propagation and backtracking.
 *
 * Fire a bitwise propagator on an outer box, then narrow the bounds at a
 * second trail level and fire it again. A conflict is sound only if the
 * box contains no solutions. Otherwise the new bounds must contain every
 * solution in the box. Backtracking must restore the original record
 * pointers.
 *
 * Try every signed and unsigned 3-bit outer box, sample 6-bit boxes, and
 * check small 64-bit domains near the signed and unsigned limits. Sample
 * one inner box after each successful first firing.
 * See docs/soundness_coverage_plan.md (P1).
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "dv_solve.h"
#include "dvs_block_alloc.h"
#include "dvs_ctx.h"
#include "dvs_kb.h"
#include "dvs_lcg.h"
#include "dvs_problem.h"
#include "dvs_propagator.h"
#include "dvs_rng.h"
#include "dvs_trail.h"

#define MAXV 3

enum { KOP_AND, KOP_OR, KOP_XOR, KOP_NOT };

typedef struct {
    const char *name;
    int      op;
    int      nv;           /* 3 (r, a, b) or 2 (r, a) */
    uint8_t  width;
    uint8_t  sgn;
    uint32_t samples;      /* 0: every outer box; else this many random ones */
    int      custom;       /* use dlo/dhi as the declared domains */
    int64_t  dlo[MAXV], dhi[MAXV];
} KCase;

static const KCase CASES[] = {
    { "band w3 u", KOP_AND, 3, 3, 0, 0 },
    { "band w3 s", KOP_AND, 3, 3, 1, 0 },
    { "bor w3 u",  KOP_OR,  3, 3, 0, 0 },
    { "bor w3 s",  KOP_OR,  3, 3, 1, 0 },
    { "bxor w3 u", KOP_XOR, 3, 3, 0, 0 },
    { "bxor w3 s", KOP_XOR, 3, 3, 1, 0 },
    { "bnot w3 u", KOP_NOT, 2, 3, 0, 0 },
    { "bnot w3 s", KOP_NOT, 2, 3, 1, 0 },
    /* Sample 6-bit outer boxes. */
    { "band w6 u", KOP_AND, 3, 6, 0, 20000 },
    { "bor w6 u",  KOP_OR,  3, 6, 0, 20000 },
    { "bxor w6 u", KOP_XOR, 3, 6, 0, 20000 },
    /* Use small intervals so we can enumerate solutions near the 64-bit
     * signed and unsigned limits. */
    { "band u64 @2^63", KOP_AND, 3, 64, 0, 0, 1,
      { INT64_MAX - 2, INT64_MAX - 2, INT64_MAX - 2 },
      { INT64_MIN + 2, INT64_MIN + 2, INT64_MIN + 2 } },
    { "bxor u64 @top",  KOP_XOR, 3, 64, 0, 0, 1,
      { -4, -4, 0 }, { -1, -1, 3 } },
    { "bor u64 @top",   KOP_OR,  3, 64, 0, 0, 1,
      { -4, -4, -8 }, { -1, -1, -5 } },
    { "bnot u64 @2^63", KOP_NOT, 2, 64, 0, 0, 1,
      { INT64_MAX - 2, INT64_MAX - 2 }, { INT64_MIN + 2, INT64_MIN + 2 } },
    { "band s64 @min",  KOP_AND, 3, 64, 1, 0, 1,
      { INT64_MIN, INT64_MIN, INT64_MIN }, { INT64_MIN + 3, INT64_MIN + 3, INT64_MIN + 3 } },
    /* For these operand ranges, a ^ b is always in [-4, -1]. */
    { "bxor s64 @min/max", KOP_XOR, 3, 64, 1, 0, 1,
      { -4, INT64_MAX - 3, INT64_MIN }, { -1, INT64_MAX, INT64_MIN + 3 } },
};

static int n_err, n_seq, n_rec_checked, n_noexpl, n_conflicts;

/* Use a fixed seed so the sampled boxes are reproducible. */
static uint64_t rnd(void) {
    static uint64_t key;
    static uint32_t k;
    if (!key) key = dvs_rng_key(1, 0);
    return dvs_rng_draw(key, k++);
}

static uint64_t wmask(uint8_t w) { return w >= 64 ? ~(uint64_t)0 : (((uint64_t)1 << w) - 1); }

/* Value order: unsigned 64-bit variables order their patterns as unsigned,
 * every other variable as int64 (mirrors the harness in test_prop_exhaustive). */
static int u64case(const KCase *c) { return c->width >= 64 && !c->sgn; }
static uint64_t vkey(const KCase *c, int64_t v) {
    return u64case(c) ? (uint64_t)v : ((uint64_t)v ^ ((uint64_t)1 << 63));
}
/* +1 on the bit pattern is the next value in either order. */
static int64_t vsucc(int64_t v) { return (int64_t)((uint64_t)v + 1); }

static int64_t vmin(const KCase *c, int i) {
    if (c->custom) return c->dlo[i];
    return c->sgn ? -((int64_t)1 << (c->width - 1)) : 0;
}
static int64_t vmax(const KCase *c, int i) {
    if (c->custom) return c->dhi[i];
    return c->sgn ? ((int64_t)1 << (c->width - 1)) - 1
                  : ((int64_t)1 << c->width) - 1;
}

/* r = a op b in the variable's declared representation: the w-bit pattern,
 * sign-extended for a signed variable. */
static int64_t opres(const KCase *c, int64_t a, int64_t b) {
    int64_t r = c->op == KOP_AND ? (a & b)
              : c->op == KOP_OR  ? (a | b)
              : c->op == KOP_XOR ? (a ^ b) : ~a;
    uint64_t wm = wmask(c->width), u = (uint64_t)r & wm;
    if (c->sgn && c->width < 64 && (u >> (c->width - 1)) & 1) u |= ~wm;
    return (int64_t)u;
}

static int in_range(const KCase *c, int64_t v, int64_t lo, int64_t hi) {
    return vkey(c, v) >= vkey(c, lo) && vkey(c, v) <= vkey(c, hi);
}

/* Enumerate the operand values and compute r for each combination.
 * Count solutions in [bl, bh]. When nl and nh are supplied, report
 * any solution outside the new bounds. */
static int64_t scan_box(const KCase *c, const int64_t *bl, const int64_t *bh,
                        const int64_t *nl, const int64_t *nh,
                        int *errs, int max_report) {
    int64_t nsol = 0;
    int64_t a = bl[1];
    for (;;) {
        int64_t b = c->nv == 3 ? bl[2] : 0;
        for (;;) {
            int64_t v[MAXV];
            v[0] = opres(c, a, b); v[1] = a; v[2] = b;
            if (in_range(c, v[0], bl[0], bh[0])) {
                nsol++;
                if (nl) {
                    for (int i = 0; i < c->nv; i++)
                        if (!in_range(c, v[i], nl[i], nh[i])) {
                            if ((*errs)++ < max_report) {
                                printf("FAIL %s: pruned solution (", c->name);
                                for (int j = 0; j < c->nv; j++)
                                    printf("%s%lld", j ? "," : "", (long long)v[j]);
                                printf(") from box");
                                for (int j = 0; j < c->nv; j++)
                                    printf(" [%lld,%lld]", (long long)bl[j], (long long)bh[j]);
                                printf("\n");
                            }
                            break;
                        }
                }
            }
            if (c->nv < 3 || b == bh[2]) break;
            b = vsucc(b);
        }
        if (a == bh[1]) break;
        a = vsucc(a);
    }
    return nsol;
}

static int lit_holds(const KCase *c, const Literal *l, const int64_t *v) {
    return l->is_lb ? vkey(c, v[l->var_id]) >= vkey(c, l->bound)
                    : vkey(c, v[l->var_id]) <= vkey(c, l->bound);
}

/* Check the mask and value, then verify that the current bounds imply
 * each grounding literal. Otherwise a false literal could exclude every
 * solution from the check below. Over the full declared domains, every
 * solution satisfying the literals must match the record's known bits. */
static void check_record(const KCase *c, dvs_ctx_t *ctx, uint32_t vi,
                         int *errs, int max_report) {
    const KbRec *r = ctx->kb[vi];
    const Literal *lits; uint32_t n;
    uint64_t wm = wmask(c->width);
    if (kb_lits(ctx, vi, &lits, &n) != 0) {
        /* Each variable contributes at most one lower and one upper bound.
         * With at most three variables, six literals suffice. */
        n_noexpl++;
        if ((*errs)++ < max_report)
            printf("FAIL %s: v%u record is unexplainable (KB_NOEXPL)\n",
                   c->name, vi);
        return;
    }
    if ((r->val & ~r->mask) || (r->mask & ~wm)) {
        if ((*errs)++ < max_report)
            printf("FAIL %s: v%u record invariant: mask=%llx val=%llx\n", c->name,
                   vi, (unsigned long long)r->mask, (unsigned long long)r->val);
        return;
    }
    for (uint32_t j = 0; j < n; j++) {
        if (lits[j].var_id >= (uint32_t)c->nv) {
            if ((*errs)++ < max_report)
                printf("FAIL %s: v%u record cites unknown v%u\n", c->name, vi,
                       lits[j].var_id);
            return;
        }
        uint64_t bk = vkey(c, lits[j].bound);
        uint64_t cur = lits[j].is_lb
            ? vkey(c, var_lo64(ctx, &ctx->vars[lits[j].var_id]))
            : vkey(c, var_hi64(ctx, &ctx->vars[lits[j].var_id]));
        if (lits[j].is_lb ? cur < bk : cur > bk) {
            if ((*errs)++ < max_report)
                printf("FAIL %s: v%u record cites v%u%s%lld, which the current"
                       " bounds do not imply\n", c->name, vi, lits[j].var_id,
                       lits[j].is_lb ? ">=" : "<=", (long long)lits[j].bound);
            return;
        }
    }
    int64_t a = vmin(c, 1);
    for (;;) {
        int64_t b = c->nv == 3 ? vmin(c, 2) : 0;
        for (;;) {
            int64_t v[MAXV];
            v[0] = opres(c, a, b); v[1] = a; v[2] = b;
            if (in_range(c, v[0], vmin(c, 0), vmax(c, 0))) {
                int ok = 1;
                for (uint32_t j = 0; j < n && ok; j++)
                    ok = lit_holds(c, &lits[j], v);
                if (ok && (((uint64_t)v[vi] & r->mask) != r->val)) {
                    if ((*errs)++ < max_report) {
                        printf("FAIL %s: v%u record mask=%llx val=%llx wrong on"
                               " solution (", c->name, vi,
                               (unsigned long long)r->mask, (unsigned long long)r->val);
                        for (int j = 0; j < c->nv; j++)
                            printf("%s%lld", j ? "," : "", (long long)v[j]);
                        printf(") satisfying");
                        for (uint32_t j = 0; j < n; j++)
                            printf(" v%u%s%lld", lits[j].var_id,
                                   lits[j].is_lb ? ">=" : "<=", (long long)lits[j].bound);
                        printf("\n");
                    }
                    return;
                }
            }
            if (c->nv < 3 || b == vmax(c, 2)) break;
            b = vsucc(b);
        }
        if (a == vmax(c, 1)) break;
        a = vsucc(a);
    }
    n_rec_checked++;
}

static void drain(dvs_ctx_t *ctx, Propagator *p) {
    ctx->queue.non_empty_mask = 0;
    for (int q = 0; q < 16; q++)
        ctx->queue.heads[q] = ctx->queue.tails[q] = EXPR_NULL;
    p->flags &= (uint8_t)~(PROP_FLAG_IN_QUEUE | PROP_FLAG_ENTAILED);
}

static PropResult fire(dvs_ctx_t *ctx, Propagator *p, uint32_t ref) {
    PropResult r;
    drain(ctx, p);
    ctx->current_prop_ref = ref;
    r = p->fire(p, ctx);
    ctx->current_prop_ref = EXPR_NULL;
    return r;
}

static int set_box(const KCase *c, dvs_ctx_t *ctx, const int64_t *bl, const int64_t *bh) {
    for (int i = 0; i < c->nv; i++)
        if (ctx_tighten_lb64(ctx, (uint32_t)i, bl[i]) != PROP_OK ||
            ctx_tighten_ub64(ctx, (uint32_t)i, bh[i]) != PROP_OK)
            return 0;
    return 1;
}

static int bounds_of(const KCase *c, dvs_ctx_t *ctx, int64_t *nl, int64_t *nh) {
    int empty = 0;
    for (int i = 0; i < c->nv; i++) {
        nl[i] = var_lo64(ctx, &ctx->vars[i]);
        nh[i] = var_hi64(ctx, &ctx->vars[i]);
        if (vkey(c, nl[i]) > vkey(c, nh[i])) empty = 1;
    }
    return empty;
}

/* One sequence: outer box, fire, sub-box on a deeper level, fire, backtrack. */
static void run_sequence(const KCase *c, dvs_ctx_t *ctx, Propagator *p,
                         uint32_t ref, const int64_t *bl, const int64_t *bh,
                         int *errs, int max_report) {
    int64_t nl[MAXV], nh[MAXV];
    KbRec *lv1[MAXV];
    n_seq++;

    trail_push_level(ctx);
    if (!set_box(c, ctx, bl, bh)) { trail_backtrack(ctx, 0); return; }

    PropResult r = fire(ctx, p, ref);
    int empty = bounds_of(c, ctx, nl, nh);
    if (r == PROP_CONFLICT || empty) {
        n_conflicts++;
        int64_t nsol = scan_box(c, bl, bh, NULL, NULL, errs, max_report);
        if (nsol > 0 && (*errs)++ < max_report)
            printf("FAIL %s: conflict on a box with %lld solutions\n",
                   c->name, (long long)nsol);
        trail_backtrack(ctx, 0);
        return;
    }
    scan_box(c, bl, bh, nl, nh, errs, max_report);
    for (int i = 0; i < c->nv; i++) {
        if (ctx->kb[i]) check_record(c, ctx, (uint32_t)i, errs, max_report);
        lv1[i] = ctx->kb[i];
    }

    /* Sub-box within the post-fire bounds, one level deeper. */
    trail_push_level(ctx);
    int64_t sl[MAXV], sh[MAXV];
    for (int i = 0; i < c->nv; i++) {
        uint64_t klo = vkey(c, nl[i]), khi = vkey(c, nh[i]);
        uint64_t span = khi - klo + 1;   /* 0 means 2^64, as in dvs_rng_below */
        uint64_t a = klo + dvs_rng_below(rnd(), span);
        uint64_t b, d, shape = dvs_rng_below(rnd(), 10);
        if (shape < 3) b = a;
        else if (shape < 7) { d = dvs_rng_below(rnd(), 4); b = khi - a < d ? khi : a + d; }
        else b = klo + dvs_rng_below(rnd(), span);
        if (b > khi) b = khi;
        if (b < a) { uint64_t t = a; a = b; b = t; }
        sl[i] = (int64_t)(u64case(c) ? a : (a ^ ((uint64_t)1 << 63)));
        sh[i] = (int64_t)(u64case(c) ? b : (b ^ ((uint64_t)1 << 63)));
    }
    if (set_box(c, ctx, sl, sh)) {
        r = fire(ctx, p, ref);
        empty = bounds_of(c, ctx, nl, nh);
        if (r == PROP_CONFLICT || empty) {
            n_conflicts++;
            int64_t nsol = scan_box(c, sl, sh, NULL, NULL, errs, max_report);
            if (nsol > 0 && (*errs)++ < max_report)
                printf("FAIL %s: conflict on a sub-box with %lld solutions\n",
                       c->name, (long long)nsol);
        } else {
            scan_box(c, sl, sh, nl, nh, errs, max_report);
            for (int i = 0; i < c->nv; i++)
                if (ctx->kb[i] != lv1[i])
                    check_record(c, ctx, (uint32_t)i, errs, max_report);
        }
    }

    /* The trail must restore the records of the outer level, then the root's. */
    trail_backtrack(ctx, 1);
    for (int i = 0; i < c->nv; i++)
        if (ctx->kb[i] != lv1[i] && (*errs)++ < max_report)
            printf("FAIL %s: backtrack did not restore v%u's record\n", c->name, i);
    trail_backtrack(ctx, 0);
    for (int i = 0; i < c->nv; i++)
        if (ctx->kb[i] != NULL && (*errs)++ < max_report)
            printf("FAIL %s: v%u's record survived backtracking to the root\n",
                   c->name, i);
}

static void run_case(const KCase *c) {
    static uint8_t ctx_buf[1 << 20], sp_buf[1 << 16];
    dvs_block_alloc_t *ba = dvs_block_alloc_create(NULL, 1 << 20);
    dvs_problem_t *sp = solve_problem_init(sp_buf, sizeof sp_buf);
    for (int i = 0; i < c->nv; i++)
        problem_add_var(sp, (uint32_t)i, c->width, c->sgn, vmin(c, i), vmax(c, i));
    dvs_ctx_t *ctx = dvs_solver_create(ctx_buf, sizeof ctx_buf, ba);
    if (!ctx || dvs_solver_compile(ctx, sp) < 0) {
        printf("FAIL %s: setup\n", c->name); n_err++; goto done;
    }
    uint32_t ref = c->op == KOP_AND ? prop_add_bounds_band_64(ctx, 0, 1, 2, 0)
                 : c->op == KOP_OR  ? prop_add_bounds_bor_64(ctx, 0, 1, 2, 0)
                 : c->op == KOP_XOR ? prop_add_bounds_bxor_64(ctx, 0, 1, 2, 0)
                 :                    prop_add_bounds_bnot_64(ctx, 0, 1, 0);
    if (ref == EXPR_NULL) { printf("FAIL %s: add\n", c->name); n_err++; goto done; }
    if (!kb_enabled(ctx)) { printf("skip %s: known bits off\n", c->name); goto done; }
    Propagator *p = (Propagator *)dvs_spool_ptr(&ctx->pool, ref);
    int errs = 0, max_report = 4;

    int64_t bl[MAXV], bh[MAXV];
    if (c->samples) {
        for (uint32_t s = 0; s < c->samples; s++) {
            for (int i = 0; i < c->nv; i++) {
                uint64_t klo = vkey(c, vmin(c, i)), khi = vkey(c, vmax(c, i));
                uint64_t span = khi - klo + 1;
                uint64_t a = klo + dvs_rng_below(rnd(), span);
                uint64_t b, d, shape = dvs_rng_below(rnd(), 10);
                if (shape < 3) b = a;
                else if (shape < 7) { d = dvs_rng_below(rnd(), 4); b = khi - a < d ? khi : a + d; }
                else b = klo + dvs_rng_below(rnd(), span);
                if (b > khi) b = khi;
                if (b < a) { uint64_t t = a; a = b; b = t; }
                bl[i] = (int64_t)(u64case(c) ? a : (a ^ ((uint64_t)1 << 63)));
                bh[i] = (int64_t)(u64case(c) ? b : (b ^ ((uint64_t)1 << 63)));
            }
            run_sequence(c, ctx, p, ref, bl, bh, &errs, max_report);
        }
    } else {
        /* Every box: per variable, every interval [l, h] of its domain. */
        for (int i = 0; i < c->nv; i++) bl[i] = bh[i] = vmin(c, i);
        for (;;) {
            run_sequence(c, ctx, p, ref, bl, bh, &errs, max_report);
            int i = 0;
            for (; i < c->nv; i++) {
                if (bh[i] != vmax(c, i)) { bh[i] = vsucc(bh[i]); break; }
                if (bl[i] != vmax(c, i)) { bl[i] = vsucc(bl[i]); bh[i] = bl[i]; break; }
                bl[i] = bh[i] = vmin(c, i);
            }
            if (i == c->nv) break;
        }
    }
    if (errs) { printf("     %s: %d failures\n", c->name, errs); n_err++; }
    else printf("ok   %s\n", c->name);
done:
    if (ctx) dvs_solver_destroy(ctx);
    dvs_block_alloc_destroy(ba);
}

int main(int argc, char **argv) {
    const char *e = getenv("DVS_KB");
    if (e && e[0] == '0') { printf("skipped: DVS_KB=0\n"); return 0; }
    for (size_t i = 0; i < sizeof CASES / sizeof CASES[0]; i++)
        if (argc < 2 || strstr(CASES[i].name, argv[1]))
            run_case(&CASES[i]);
    printf("%d failing cases; %d sequences, %d conflicts; %d records checked,"
           " %d unexplainable\n", n_err, n_seq, n_conflicts, n_rec_checked, n_noexpl);
    if (argc < 2 && n_rec_checked == 0) {
        /* Guard against a passing run that checked no records. */
        printf("FAIL: no known-bits record was ever stored\n");
        return 1;
    }
    return n_err ? 1 : 0;
}
