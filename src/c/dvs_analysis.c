/*
 * dvs_analysis.c -- sizing analyses over a compiled problem (dvs_analysis.h).
 */
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "dvs_analysis.h"
#include "dvs_ctx.h"
#include "dvs_kb.h"
#include "dvs_problem.h"
#include "dvs_propagator.h"
#include "dvs_search.h"
#include "dvs_shave.h"
#include "dvs_trail.h"
#include "dvs_writer.h"

/* SHAVE removes at most this many bound values over all variables. */
#define DVS_ANALYSIS_SHAVE_ITERS 100000u

/* The range a width-bit variable can hold at all (width 1..64). */
static void declared_range(uint16_t width, int is_signed, int64_t *lo, int64_t *hi) {
    if (is_signed) {
        *lo = width >= 64 ? INT64_MIN : -((int64_t)1 << (width - 1));
        *hi = width >= 64 ? INT64_MAX : ((int64_t)1 << (width - 1)) - 1;
    } else {
        *lo = 0;
        *hi = (int64_t)(width >= 64 ? UINT64_MAX : ((uint64_t)1 << width) - 1);
    }
}

/* HULL: the root domain, or the declared range under bit-blast. */
static void bounds_hull(dvs_ctx_t *ctx, uint32_t var, dvs_bounds_t *out) {
    const Variable *v = _ctx_var(ctx, var);
    out->precision = DVS_PREC_OVER;
    if (dvs_solver_engine(ctx) == DVS_ENGINE_BITBLAST) {
        declared_range(out->width, out->is_signed, &out->lo, &out->hi);
        return;
    }
    out->lo = var_lo64(ctx, v);
    out->hi = var_hi64(ctx, v);
    const KbRec *r = (ctx->kb && var < ctx->kb_cap) ? ctx->kb[var] : NULL;
    if (r) {
        uint64_t wmask = out->width >= 64 ? UINT64_MAX : ((uint64_t)1 << out->width) - 1;
        out->kb_mask = r->mask & wmask;
        out->kb_value = r->val & out->kb_mask;
    }
}

static double now_sec(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

/* The analyses describe the hard constraints only. Inside a checkpoint and
 * after a reset (which undoes this): pin each soft's assumption variable to 0,
 * on the trail so the checkpoint's restore undoes it, and hide the softs from
 * the solve, which would re-activate them (the restore brings the count back). */
static void softs_off(dvs_ctx_t *ctx) {
    for (uint32_t i = 0; i < ctx->n_assumptions; i++) {
        uint32_t av = ctx->assumption_var_ids[i];
        const Variable *v = &ctx->vars[av];
        if (var_lo64(ctx, v) != 0) trail_record_lb(ctx, av, 0);
        if (var_hi64(ctx, v) != 0) trail_record_ub(ctx, av, 0);
    }
    if (ctx->n_assumptions) {
        dvs_soft_relax_all(ctx);
        ctx->n_assumptions = 0;
        ctx->mrv_valid = 0;
    }
}

/* SHAVE: shave every variable's bounds as solve does before its search, in
 * a checkpoint, read var's range, and restore the context. Returns
 * DVS_ANALYSIS_OK or DVS_ANALYSIS_UNSAT. Bounds a timed-out shave left are
 * still sound: each value it removed was refuted. */
static int bounds_shave_mode(dvs_ctx_t *ctx, uint32_t var,
                             const dvs_analysis_opts_t *opts, dvs_bounds_t *out) {
    if (dvs_solver_engine(ctx) == DVS_ENGINE_BITBLAST) {
        bounds_hull(ctx, var, out);
        return DVS_ANALYSIS_OK;
    }
    int cp = dvs_solver_checkpoint(ctx);
    if (cp < 0) {
        bounds_hull(ctx, var, out);
        return DVS_ANALYSIS_OK;
    }
    ctx->prop_aborted  = 0;
    ctx->prop_deadline = (opts && opts->time_limit_ms > 0)
                         ? now_sec() + opts->time_limit_ms / 1000.0 : 0.0;
    int rc = DVS_ANALYSIS_OK;
    if (ctx->n_assumptions) {
        dvs_solver_reset(ctx);   /* in the scope: requeues every propagator */
        softs_off(ctx);
    }
    PropResult pr = dvs_solver_propagate(ctx);
    if (pr == PROP_OK) {
        (void)dvs_search_seal_root(ctx);
        pr = bounds_shave(ctx, DVS_ANALYSIS_SHAVE_ITERS);
    }
    if (pr == PROP_CONFLICT && !ctx->prop_aborted) {
        rc = DVS_ANALYSIS_UNSAT;
    } else {
        bounds_hull(ctx, var, out);
    }
    ctx->prop_aborted  = 0;
    ctx->prop_deadline = 0.0;
    dvs_solver_restore(ctx, (uint32_t)cp);
    return rc;
}

/* A value's position in the variable's order, as an unsigned key: signed
 * values have the sign bit flipped so key order is value order. */
static uint64_t to_key(int64_t v, int is_signed) {
    return (uint64_t)v ^ (is_signed ? (uint64_t)1 << 63 : 0);
}
static int64_t from_key(uint64_t k, int is_signed) {
    return (int64_t)(k ^ (is_signed ? (uint64_t)1 << 63 : 0));
}

/* One budgeted solve of the context, in a checkpoint, with `var op m` added
 * when op is not 0 (DVS_BIN_[US]GE / [US]LE), and `var op2 m2` when op2 is
 * not 0. On DVS_SOLVE_OK *val is var's value. The context is back at the
 * root, as before, on return. */
/* Another variable held to [lo, hi] during a probe (the staircase's x). */
typedef struct {
    uint32_t var;
    int64_t  lo, hi;
    int      is_signed;
    uint16_t width;
    int64_t  val;   /* the pinned variable's value after a SAT probe */
} probe_pin_t;

static dvs_result_t exact_probe3(dvs_ctx_t *ctx, uint32_t var, const dvs_bounds_t *b,
                                 int op, int64_t m, int op2, int64_t m2,
                                 probe_pin_t *pin,
                                 const dvs_analysis_opts_t *opts, int64_t *val) {
    int cp = dvs_solver_checkpoint(ctx);
    if (cp < 0) return DVS_SOLVE_TIMEOUT;
    dvs_result_t r = DVS_SOLVE_TIMEOUT;
    int added = 1;
    if (op || op2 || pin) {
        added = 0;
        dvs_builder_t *bl = dvs_builder_create(0, NULL);
        if (bl) {
            if (pin) {
                int ge = pin->is_signed ? DVS_BIN_SGE : DVS_BIN_UGE;
                int le = pin->is_signed ? DVS_BIN_SLE : DVS_BIN_ULE;
                dvs_builder_add_constraint(bl, dvs_builder_expr_binary(bl, (dvs_binop_t)ge,
                    dvs_builder_expr_var(bl, pin->var),
                    dvs_builder_expr_const_sized(bl, pin->lo, pin->is_signed, pin->width)));
                dvs_builder_add_constraint(bl, dvs_builder_expr_binary(bl, (dvs_binop_t)le,
                    dvs_builder_expr_var(bl, pin->var),
                    dvs_builder_expr_const_sized(bl, pin->hi, pin->is_signed, pin->width)));
            }
            if (op)
                dvs_builder_add_constraint(bl, dvs_builder_expr_binary(bl, (dvs_binop_t)op,
                    dvs_builder_expr_var(bl, var),
                    dvs_builder_expr_const_sized(bl, m, b->is_signed, b->width)));
            if (op2)
                dvs_builder_add_constraint(bl, dvs_builder_expr_binary(bl, (dvs_binop_t)op2,
                    dvs_builder_expr_var(bl, var),
                    dvs_builder_expr_const_sized(bl, m2, b->is_signed, b->width)));
            size_t sz = 0;
            dvs_problem_t *p = dvs_builder_finalize(bl, &sz);
            if (p) {
                int ac = dvs_solver_add_constraint(ctx, p);
                added = ac == DVS_COMPILE_OK;
                if (ac == DVS_COMPILE_UNSAT) r = DVS_SOLVE_UNSAT;  /* refuted at once */
                dvs_builder_free_problem(bl, p, sz);
            }
            dvs_builder_destroy(bl);
        }
    }
    if (added) {
        dvs_solve_opts_t so;
        memset(&so, 0, sizeof so);
        if (opts) {
            so.max_restarts  = opts->max_restarts;
            so.time_limit_ms = opts->time_limit_ms;
        }
        dvs_solver_reset(ctx);
        softs_off(ctx);
        r = dvs_solver_solve(ctx, &so);
        if (r == DVS_SOLVE_OK) {
            *val = dvs_solver_get_value(ctx, var);
            if (pin) pin->val = dvs_solver_get_value(ctx, pin->var);
            if (opts && opts->pool) dvs_analysis_pool_add(opts->pool, ctx);
        }
        dvs_solver_reset(ctx);
    }
    dvs_solver_restore(ctx, (uint32_t)cp);
    return r;
}

static dvs_result_t exact_probe2(dvs_ctx_t *ctx, uint32_t var, const dvs_bounds_t *b,
                                 int op, int64_t m, int op2, int64_t m2,
                                 const dvs_analysis_opts_t *opts, int64_t *val) {
    return exact_probe3(ctx, var, b, op, m, op2, m2, NULL, opts, val);
}

/* EXACT: from the SHAVE range [lo, hi], one solve for a witness w, then
 * binary searches for the max in [w, hi] (var >= m) and the min in [lo, w]
 * (var <= m); each SAT probe moves the search to its value. Any TIMEOUT
 * leaves the SHAVE range, precision OVER. */
static int exact_search(dvs_ctx_t *ctx, uint32_t var, probe_pin_t *pin,
                        const dvs_analysis_opts_t *opts, dvs_bounds_t *out);

static int bounds_exact_mode(dvs_ctx_t *ctx, uint32_t var,
                             const dvs_analysis_opts_t *opts, dvs_bounds_t *out) {
    int rc = bounds_shave_mode(ctx, var, opts, out);
    if (rc != DVS_ANALYSIS_OK) return rc;
    if (dvs_solver_engine(ctx) == DVS_ENGINE_BITBLAST) return DVS_ANALYSIS_OK;
    return exact_search(ctx, var, NULL, opts, out);
}

/* The EXACT searches inside out's [lo, hi] (OVER on entry), with `pin`
 * added to every probe when not NULL. */
static int exact_search(dvs_ctx_t *ctx, uint32_t var, probe_pin_t *pin,
                        const dvs_analysis_opts_t *opts, dvs_bounds_t *out) {
    int sg = out->is_signed;
    int ge = sg ? DVS_BIN_SGE : DVS_BIN_UGE;
    int le = sg ? DVS_BIN_SLE : DVS_BIN_ULE;
    int64_t w = 0;
    dvs_result_t r = exact_probe3(ctx, var, out, 0, 0, 0, 0, pin, opts, &w);
    out->n_solves++;
    if (r == DVS_SOLVE_UNSAT) return DVS_ANALYSIS_UNSAT;
    if (r != DVS_SOLVE_OK) return DVS_ANALYSIS_OK;
    /* Max: a feasible (a witness), max <= b. */
    uint64_t a = to_key(w, sg), b = to_key(out->hi, sg);
    while (a < b) {
        uint64_t m = a + 1 + (b - a - 1) / 2;
        int64_t v = 0;
        r = exact_probe3(ctx, var, out, ge, from_key(m, sg), 0, 0, pin, opts, &v);
        out->n_solves++;
        if (r == DVS_SOLVE_OK) a = to_key(v, sg);
        else if (r == DVS_SOLVE_UNSAT) b = m - 1;
        else return DVS_ANALYSIS_OK;
    }
    int64_t hi = from_key(a, sg);
    /* Min: c <= min, d feasible. */
    uint64_t c = to_key(out->lo, sg), d = to_key(w, sg);
    while (c < d) {
        uint64_t m = c + (d - c - 1) / 2;
        int64_t v = 0;
        r = exact_probe3(ctx, var, out, le, from_key(m, sg), 0, 0, pin, opts, &v);
        out->n_solves++;
        if (r == DVS_SOLVE_OK) d = to_key(v, sg);
        else if (r == DVS_SOLVE_UNSAT) c = m + 1;
        else return DVS_ANALYSIS_OK;
    }
    out->lo = from_key(d, sg);
    out->hi = hi;
    out->precision = DVS_PREC_EXACT;
    return DVS_ANALYSIS_OK;
}

int dvs_analysis_bounds(dvs_ctx_t *ctx, uint32_t var, int mode,
                        const dvs_analysis_opts_t *opts, dvs_bounds_t *out) {
    (void)opts;
    if (!out) return DVS_ANALYSIS_BAD_ARG;
    memset(out, 0, sizeof *out);
    out->precision = DVS_PREC_UNKNOWN;
    if (!ctx || var >= ctx->n_vars || ctx->decision_level != 0)
        return DVS_ANALYSIS_BAD_ARG;
    const Variable *v = _ctx_var(ctx, var);
    if (!(v->flags & VAR_DECLARED)) return DVS_ANALYSIS_BAD_ARG;
    out->width = v->width;
    out->is_signed = (v->flags & VAR_SIGNED) != 0;
    if (v->width > 64 || VAR_IS_TIER2(v->flags)) return DVS_ANALYSIS_WIDE;
    switch (mode) {
    case DVS_BOUNDS_HULL:
        bounds_hull(ctx, var, out);
        return DVS_ANALYSIS_OK;
    case DVS_BOUNDS_SHAVE: {
        int rc = bounds_shave_mode(ctx, var, opts, out);
        if (rc != DVS_ANALYSIS_OK) out->precision = DVS_PREC_UNKNOWN;
        return rc;
    }
    case DVS_BOUNDS_EXACT: {
        int rc = bounds_exact_mode(ctx, var, opts, out);
        if (rc != DVS_ANALYSIS_OK) out->precision = DVS_PREC_UNKNOWN;
        return rc;
    }
    default:
        return DVS_ANALYSIS_BAD_MODE;
    }
}

/* x + y or y - x of the context's current values. */
static int64_t derived_value(dvs_ctx_t *ctx, uint32_t x, uint32_t y, int kind) {
    int64_t vx = dvs_solver_get_value(ctx, x), vy = dvs_solver_get_value(ctx, y);
    return kind == DVS_DERIVED_SUM ? vx + vy : vy - vx;
}

/* As exact_probe2, for the expression of x and y at signed `width`, with
 * `expr op m` added when op is not 0. */
static dvs_result_t derived_probe(dvs_ctx_t *ctx, uint32_t x, uint32_t y, int kind,
                                  uint16_t width, int op, int64_t m,
                                  const dvs_analysis_opts_t *opts, int64_t *val) {
    int cp = dvs_solver_checkpoint(ctx);
    if (cp < 0) return DVS_SOLVE_TIMEOUT;
    dvs_result_t r = DVS_SOLVE_TIMEOUT;
    int added = 1;
    if (op) {
        added = 0;
        dvs_builder_t *bl = dvs_builder_create(0, NULL);
        if (bl) {
            dvs_expr_t ex = dvs_builder_expr_cast(bl, dvs_builder_expr_var(bl, x), width, 1);
            dvs_expr_t ey = dvs_builder_expr_cast(bl, dvs_builder_expr_var(bl, y), width, 1);
            dvs_expr_t e = kind == DVS_DERIVED_SUM
                         ? dvs_builder_expr_binary(bl, DVS_BIN_ADD, ex, ey)
                         : dvs_builder_expr_binary(bl, DVS_BIN_SUB, ey, ex);
            dvs_builder_add_constraint(bl, dvs_builder_expr_binary(bl, (dvs_binop_t)op, e,
                dvs_builder_expr_const_sized(bl, m, 1, width)));
            size_t sz = 0;
            dvs_problem_t *p = dvs_builder_finalize(bl, &sz);
            if (p) {
                int ac = dvs_solver_add_constraint(ctx, p);
                added = ac == DVS_COMPILE_OK;
                if (ac == DVS_COMPILE_UNSAT) r = DVS_SOLVE_UNSAT;
                dvs_builder_free_problem(bl, p, sz);
            }
            dvs_builder_destroy(bl);
        }
    }
    if (added) {
        dvs_solve_opts_t so;
        memset(&so, 0, sizeof so);
        if (opts) {
            so.max_restarts  = opts->max_restarts;
            so.time_limit_ms = opts->time_limit_ms;
        }
        dvs_solver_reset(ctx);
        softs_off(ctx);
        r = dvs_solver_solve(ctx, &so);
        if (r == DVS_SOLVE_OK) {
            *val = derived_value(ctx, x, y, kind);
            if (opts && opts->pool) dvs_analysis_pool_add(opts->pool, ctx);
        }
        dvs_solver_reset(ctx);
    }
    dvs_solver_restore(ctx, (uint32_t)cp);
    return r;
}

int dvs_analysis_derived(dvs_ctx_t *ctx, uint32_t x, uint32_t y, int kind,
                         const dvs_bounds_t *bx, const dvs_bounds_t *by,
                         const dvs_analysis_opts_t *opts, dvs_derived_t *out) {
    if (!out) return DVS_ANALYSIS_BAD_ARG;
    memset(out, 0, sizeof *out);
    out->precision = DVS_PREC_UNKNOWN;
    if (!ctx || !bx || !by || x == y || x >= ctx->n_vars || y >= ctx->n_vars
        || ctx->decision_level != 0
        || (kind != DVS_DERIVED_SUM && kind != DVS_DERIVED_DIFF)
        || bx->precision == DVS_PREC_UNKNOWN || by->precision == DVS_PREC_UNKNOWN)
        return DVS_ANALYSIS_BAD_ARG;
    const Variable *vx = _ctx_var(ctx, x), *vy = _ctx_var(ctx, y);
    if (!(vx->flags & VAR_DECLARED) || !(vy->flags & VAR_DECLARED))
        return DVS_ANALYSIS_BAD_ARG;
    uint32_t wx = vx->width + !(vx->flags & VAR_SIGNED);
    uint32_t wy = vy->width + !(vy->flags & VAR_SIGNED);
    uint32_t w = (wx > wy ? wx : wy) + 1;
    if (w > 64 || VAR_IS_TIER2(vx->flags) || VAR_IS_TIER2(vy->flags))
        return DVS_ANALYSIS_WIDE;
    out->width = (uint16_t)w;
    /* Each var's range, as int64 values (unsigned ones are < 2^62 here). */
    if (kind == DVS_DERIVED_SUM) {
        out->implied_lo = bx->lo + by->lo;
        out->implied_hi = bx->hi + by->hi;
    } else {
        out->implied_lo = by->lo - bx->hi;
        out->implied_hi = by->hi - bx->lo;
    }
    out->lo = out->implied_lo;
    out->hi = out->implied_hi;
    out->precision = DVS_PREC_OVER;
    if (dvs_solver_engine(ctx) == DVS_ENGINE_BITBLAST) return DVS_ANALYSIS_OK;

    int64_t wv = 0;
    dvs_result_t r = derived_probe(ctx, x, y, kind, out->width, 0, 0, opts, &wv);
    out->n_solves++;
    if (r == DVS_SOLVE_UNSAT) {
        out->precision = DVS_PREC_UNKNOWN;
        return DVS_ANALYSIS_UNSAT;
    }
    if (r != DVS_SOLVE_OK) return DVS_ANALYSIS_OK;
    /* Max: a feasible, max <= b. */
    uint64_t a = to_key(wv, 1), b = to_key(out->implied_hi, 1);
    while (a < b) {
        uint64_t m = a + 1 + (b - a - 1) / 2;
        int64_t v = 0;
        r = derived_probe(ctx, x, y, kind, out->width, DVS_BIN_SGE, from_key(m, 1), opts, &v);
        out->n_solves++;
        if (r == DVS_SOLVE_OK) a = to_key(v, 1);
        else if (r == DVS_SOLVE_UNSAT) b = m - 1;
        else return DVS_ANALYSIS_OK;
    }
    int64_t hi = from_key(a, 1);
    /* Min: c <= min, d feasible. */
    uint64_t c = to_key(out->implied_lo, 1), d = to_key(wv, 1);
    while (c < d) {
        uint64_t m = c + (d - c - 1) / 2;
        int64_t v = 0;
        r = derived_probe(ctx, x, y, kind, out->width, DVS_BIN_SLE, from_key(m, 1), opts, &v);
        out->n_solves++;
        if (r == DVS_SOLVE_OK) d = to_key(v, 1);
        else if (r == DVS_SOLVE_UNSAT) c = m + 1;
        else return DVS_ANALYSIS_OK;
    }
    out->lo = from_key(d, 1);
    out->hi = hi;
    out->precision = DVS_PREC_EXACT;
    out->coupled = bx->precision == DVS_PREC_EXACT && by->precision == DVS_PREC_EXACT
                   && (out->lo > out->implied_lo || out->hi < out->implied_hi);
    return DVS_ANALYSIS_OK;
}

static int cmp_key(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return x < y ? -1 : x > y;
}

int dvs_analysis_segments(dvs_ctx_t *ctx, uint32_t var,
                          const int64_t *cuts, uint32_t n_cuts, uint32_t n_equal,
                          const dvs_analysis_opts_t *opts, dvs_bounds_t *range,
                          dvs_segment_t *out, uint32_t cap, uint32_t *n_out) {
    dvs_bounds_t rb;
    if (n_out) *n_out = 0;
    if (!range) range = &rb;
    if (n_equal == 0) n_equal = 1;
    if (!out || !n_out || (n_cuts && !cuts) || cap < n_cuts + n_equal) {
        memset(range, 0, sizeof *range);
        range->precision = DVS_PREC_UNKNOWN;
        return DVS_ANALYSIS_BAD_ARG;
    }
    int rc = dvs_analysis_bounds(ctx, var, DVS_BOUNDS_EXACT, opts, range);
    if (rc != DVS_ANALYSIS_OK) return rc;
    int sg = range->is_signed;
    uint64_t ka = to_key(range->lo, sg), kb = to_key(range->hi, sg);

    /* Segment starts after the first, as keys in (ka, kb]. Equal pieces:
     * N = kb - ka + 1 values (maybe 2^64), piece i starts at
     * ka + i*(N/n) + min(i, N%n). */
    uint64_t *st = (uint64_t *)malloc(sizeof(uint64_t) * (n_cuts + n_equal));
    if (!st) return DVS_ANALYSIS_BAD_ARG;
    uint32_t ns = 0;
    for (uint32_t i = 0; i < n_cuts; i++) {
        uint64_t k = to_key(cuts[i], sg);
        if (k > ka && k <= kb) st[ns++] = k;
    }
    uint64_t span = kb - ka, q = span / n_equal, r = span % n_equal + 1;
    if (r == n_equal) { q++; r = 0; }
    for (uint32_t i = 1; i < n_equal; i++) {
        uint64_t k = ka + (uint64_t)i * q + (i < r ? i : r);
        if (k > ka && k <= kb) st[ns++] = k;
    }
    qsort(st, ns, sizeof st[0], cmp_key);

    int bitblast = dvs_solver_engine(ctx) == DVS_ENGINE_BITBLAST;
    int ge = sg ? DVS_BIN_SGE : DVS_BIN_UGE;
    int le = sg ? DVS_BIN_SLE : DVS_BIN_ULE;
    uint32_t n = 0;
    uint64_t lo = ka;
    for (uint32_t i = 0; i <= ns; i++) {
        if (i < ns && (st[i] == lo)) continue;   /* duplicate start */
        uint64_t hi = i < ns ? st[i] - 1 : kb;
        dvs_segment_t *s = &out[n++];
        s->lo = from_key(lo, sg);
        s->hi = from_key(hi, sg);
        s->status = DVS_SEG_UNKNOWN;
        if (!bitblast) {
            int64_t v = 0;
            dvs_result_t pr = exact_probe2(ctx, var, range, lo > ka ? ge : 0, s->lo,
                                           hi < kb ? le : 0, s->hi, opts, &v);
            range->n_solves++;
            s->status = pr == DVS_SOLVE_OK ? DVS_SEG_SAT
                      : pr == DVS_SOLVE_UNSAT ? DVS_SEG_UNSAT : DVS_SEG_UNKNOWN;
        }
        if (i < ns) lo = st[i];
    }
    free(st);
    *n_out = n;
    return DVS_ANALYSIS_OK;
}

int dvs_analysis_staircase(dvs_ctx_t *ctx, uint32_t x, uint32_t y,
                           const dvs_bounds_t *by, dvs_segment_t *xsegs, uint32_t n,
                           const dvs_analysis_opts_t *opts, dvs_bounds_t *ys) {
    if (!ctx || !by || (n && (!xsegs || !ys)) || x == y
        || x >= ctx->n_vars || y >= ctx->n_vars || ctx->decision_level != 0
        || by->precision == DVS_PREC_UNKNOWN)
        return DVS_ANALYSIS_BAD_ARG;
    const Variable *vx = _ctx_var(ctx, x), *vy = _ctx_var(ctx, y);
    if (!(vx->flags & VAR_DECLARED) || !(vy->flags & VAR_DECLARED))
        return DVS_ANALYSIS_BAD_ARG;
    if (vx->width > 64 || VAR_IS_TIER2(vx->flags)
        || vy->width > 64 || VAR_IS_TIER2(vy->flags))
        return DVS_ANALYSIS_WIDE;
    probe_pin_t pin;
    pin.var = x;
    pin.is_signed = (vx->flags & VAR_SIGNED) != 0;
    pin.width = vx->width;
    int bitblast = dvs_solver_engine(ctx) == DVS_ENGINE_BITBLAST;
    for (uint32_t i = 0; i < n; i++) {
        dvs_bounds_t *o = &ys[i];
        *o = *by;
        o->kb_mask = o->kb_value = 0;
        o->n_solves = 0;
        o->precision = DVS_PREC_OVER;
        xsegs[i].status = DVS_SEG_UNKNOWN;
        if (bitblast) continue;
        pin.lo = xsegs[i].lo;
        pin.hi = xsegs[i].hi;
        int rc = exact_search(ctx, y, &pin, opts, o);
        if (rc == DVS_ANALYSIS_UNSAT) {
            xsegs[i].status = DVS_SEG_UNSAT;
            o->precision = DVS_PREC_UNKNOWN;
        } else if (o->precision == DVS_PREC_EXACT || o->n_solves > 1) {
            /* EXACT, or the witness was found before the budget ran out. */
            xsegs[i].status = DVS_SEG_SAT;
        }
    }
    return DVS_ANALYSIS_OK;
}

/* Whether a pooled model has x in [xlo, xhi] and y in [ylo, hi]; its
 * values to *wx, *wy. */
static int pool_in_box(const dvs_analysis_pool_t *pl, uint32_t x, const probe_pin_t *px,
                       uint32_t y, const probe_pin_t *py, int64_t *wx, int64_t *wy);

int dvs_analysis_cell(dvs_ctx_t *ctx, uint32_t x, int64_t xlo, int64_t xhi,
                      uint32_t y, int64_t ylo, int64_t yhi,
                      const dvs_analysis_opts_t *opts, dvs_cell_t *out) {
    if (!ctx || !out || x == y || x >= ctx->n_vars || y >= ctx->n_vars
        || ctx->decision_level != 0)
        return DVS_ANALYSIS_BAD_ARG;
    const Variable *vx = _ctx_var(ctx, x), *vy = _ctx_var(ctx, y);
    if (!(vx->flags & VAR_DECLARED) || !(vy->flags & VAR_DECLARED))
        return DVS_ANALYSIS_BAD_ARG;
    if (vx->width > 64 || VAR_IS_TIER2(vx->flags)
        || vy->width > 64 || VAR_IS_TIER2(vy->flags))
        return DVS_ANALYSIS_WIDE;
    memset(out, 0, sizeof *out);
    out->status = DVS_SEG_UNKNOWN;
    probe_pin_t px, py;
    px.var = x; px.lo = xlo; px.hi = xhi; px.val = 0;
    px.is_signed = (vx->flags & VAR_SIGNED) != 0; px.width = vx->width;
    py.var = y; py.lo = ylo; py.hi = yhi; py.val = 0;
    py.is_signed = (vy->flags & VAR_SIGNED) != 0; py.width = vy->width;
    if (to_key(xlo, px.is_signed) > to_key(xhi, px.is_signed)
        || to_key(ylo, py.is_signed) > to_key(yhi, py.is_signed))
        return DVS_ANALYSIS_BAD_ARG;
    if (opts && pool_in_box(opts->pool, x, &px, y, &py, &out->x, &out->y)) {
        out->status = DVS_SEG_SAT;
        return DVS_ANALYSIS_OK;
    }
    if (dvs_solver_engine(ctx) == DVS_ENGINE_BITBLAST) return DVS_ANALYSIS_OK;
    dvs_bounds_t b;
    memset(&b, 0, sizeof b);
    b.is_signed = py.is_signed;
    b.width = py.width;
    int64_t v = 0;
    dvs_result_t r = exact_probe3(ctx, y, &b, py.is_signed ? DVS_BIN_SGE : DVS_BIN_UGE, ylo,
                                  py.is_signed ? DVS_BIN_SLE : DVS_BIN_ULE, yhi,
                                  &px, opts, &v);
    out->n_solves = 1;
    if (r == DVS_SOLVE_OK) {
        out->status = DVS_SEG_SAT;
        out->x = px.val;
        out->y = v;
    } else if (r == DVS_SOLVE_UNSAT) {
        out->status = DVS_SEG_UNSAT;
    }
    return DVS_ANALYSIS_OK;
}

int dvs_analysis_intervals(const dvs_segment_t *segs, uint32_t n, int is_signed,
                           dvs_segment_t *out, uint32_t *n_out) {
    uint32_t k = 0;
    int prec = DVS_PREC_EXACT;
    for (uint32_t i = 0; i < n; i++) {
        if (segs[i].status == DVS_SEG_UNSAT) continue;
        if (segs[i].status != DVS_SEG_SAT) prec = DVS_PREC_OVER;
        if (k > 0 && to_key(out[k - 1].hi, is_signed) + 1 == to_key(segs[i].lo, is_signed)) {
            out[k - 1].hi = segs[i].hi;
            if (segs[i].status != DVS_SEG_SAT) out[k - 1].status = segs[i].status;
            continue;
        }
        out[k++] = segs[i];
    }
    *n_out = k;
    return prec;
}

static uint32_t uf_find(uint32_t *rep, uint32_t x) {
    while (rep[x] != x) { rep[x] = rep[rep[x]]; x = rep[x]; }
    return x;
}

static void uf_join(uint32_t *rep, uint32_t a, uint32_t b) {
    a = uf_find(rep, a); b = uf_find(rep, b);
    if (a != b) rep[a < b ? b : a] = a < b ? a : b;
}

int dvs_analysis_groups(dvs_ctx_t *ctx, uint32_t *group_of, uint32_t n,
                        uint32_t *n_groups) {
    if (n_groups) *n_groups = 0;
    if (!ctx || !group_of || !n_groups || ctx->decision_level != 0)
        return DVS_ANALYSIS_BAD_ARG;
    const uint32_t nd = ctx->n_decl_vars;
    if (n < nd || nd > ctx->n_vars) return DVS_ANALYSIS_BAD_ARG;
    if (nd == 0) return DVS_ANALYSIS_OK;
    if (dvs_solver_engine(ctx) == DVS_ENGINE_BITBLAST) {
        for (uint32_t i = 0; i < nd; i++) group_of[i] = 0;
        *n_groups = 1;
        return DVS_ANALYSIS_OK;
    }

    /* Variables joined by a propagator, by a guard to what it guards, and
     * by an alias to its representative; aux vars join like any other. */
    const uint32_t nv = ctx->n_vars;
    uint32_t *rep = (uint32_t *)malloc((size_t)nv * sizeof(uint32_t));
    if (!rep) return DVS_ANALYSIS_BAD_ARG;
    for (uint32_t i = 0; i < nv; i++) rep[i] = i;
    const uint32_t np = ctx->n_props < ctx->n_prop_refs_capacity
                      ? ctx->n_props : ctx->n_prop_refs_capacity;
    for (uint32_t k = 0; ctx->prop_refs && k < np; k++) {
        uint32_t ref = ctx->prop_refs[k];
        if (ref == EXPR_NULL || ref == ctx->diffcycle_ref) continue;
        const Propagator *p = (const Propagator *)dvs_spool_ptr(&ctx->pool, ref);
        uint32_t w;
        const uint32_t *ids = prop_watched_vars(p, &w);
        uint32_t first = UINT32_MAX;
        for (uint32_t j = 0; j < w; j++) {
            if (ids[j] >= nv) continue;
            if (first == UINT32_MAX) first = ids[j];
            else uf_join(rep, first, ids[j]);
        }
        uint32_t g = ctx->prop_guard_vars ? ctx->prop_guard_vars[k] : EXPR_NULL;
        if (first != UINT32_MAX && g != EXPR_NULL && g < nv) uf_join(rep, first, g);
    }
    for (uint32_t i = 0; ctx->var_alias && i < nv; i++)
        if (ctx->var_alias[i] < nv) uf_join(rep, i, ctx->var_alias[i]);

    /* A root is its group's least member (uf_join keeps the smaller), so
     * a declared var's root is declared and numbered before it. */
    for (uint32_t i = 0; i < nd; i++) {
        uint32_t r = uf_find(rep, i);
        group_of[i] = r == i ? (*n_groups)++ : group_of[r];
    }
    free(rep);
    return DVS_ANALYSIS_OK;
}

/* a * b into *out; 0 if it does not fit in 64 bits. */
static int mul_fits(uint64_t a, uint64_t b, uint64_t *out) {
    if (a != 0 && b > UINT64_MAX / a) return 0;
    *out = a * b;
    return 1;
}

static void count_set(dvs_count_t *out, uint64_t v) {
    out->value = v;
    out->has_value = 1;
    out->log2 = v ? log2((double)v) : 0.0;
}

/* The values range `b` allows, at most 2^(unknown bits); OVER. */
static void range_size(const dvs_bounds_t *b, dvs_count_t *out) {
    uint64_t span = to_key(b->hi, b->is_signed) - to_key(b->lo, b->is_signed);
    int free_bits = b->width - (int)__builtin_popcountll(b->kb_mask);
    memset(out, 0, sizeof *out);
    if (free_bits < 64 && span >= ((uint64_t)1 << free_bits) - 1) {
        count_set(out, (uint64_t)1 << free_bits);
    } else if (span == UINT64_MAX) {
        out->log2 = 64.0;   /* 2^64: no 64-bit value */
    } else {
        count_set(out, span + 1);
    }
    out->precision = DVS_PREC_OVER;
}

/* dvs_solver_enumerate() of the hard constraints, the context left as it
 * was; its return value (-1 also when no checkpoint can be taken). */
static int enumerate_rows(dvs_ctx_t *ctx, const uint32_t *vars, uint32_t nv,
                          uint32_t limit, const dvs_analysis_opts_t *opts, int64_t *rows) {
    dvs_solver_reset(ctx);
    int cp = dvs_solver_checkpoint(ctx);
    if (cp < 0) return -1;
    dvs_solver_reset(ctx);
    softs_off(ctx);
    int k = dvs_solver_enumerate(ctx, nv, vars, limit, rows, 1,
                                 opts ? opts->max_restarts : 0);
    dvs_solver_restore(ctx, (uint32_t)cp);
    return k;
}

int dvs_analysis_enumerate(dvs_ctx_t *ctx, const uint32_t *vars, uint32_t nv,
                           uint32_t limit, const dvs_analysis_opts_t *opts,
                           int64_t *rows, uint32_t *n_rows) {
    if (n_rows) *n_rows = 0;
    if (!ctx || !vars || !rows || !n_rows || nv == 0 || nv > 16 ||
        ctx->decision_level != 0 || dvs_solver_engine(ctx) == DVS_ENGINE_BITBLAST)
        return DVS_ANALYSIS_BAD_ARG;
    for (uint32_t i = 0; i < nv; i++)
        if (vars[i] >= ctx->n_decl_vars) return DVS_ANALYSIS_BAD_ARG;
    int k = enumerate_rows(ctx, vars, nv, limit, opts, rows);
    if (k == -1) return DVS_ANALYSIS_BAD_ARG;
    if (k < 0) return DVS_ANALYSIS_OVER;
    *n_rows = (uint32_t)k;
    return DVS_ANALYSIS_OK;
}

int dvs_analysis_count(dvs_ctx_t *ctx, const uint32_t *group_of, uint32_t n,
                       uint32_t group, uint32_t enum_limit,
                       const dvs_analysis_opts_t *opts, dvs_count_t *out) {
    if (!out) return DVS_ANALYSIS_BAD_ARG;
    memset(out, 0, sizeof *out);
    out->precision = DVS_PREC_UNKNOWN;
    if (!ctx || !group_of || ctx->decision_level != 0 || n < ctx->n_decl_vars)
        return DVS_ANALYSIS_BAD_ARG;
    const uint32_t nd = ctx->n_decl_vars;
    uint32_t vars[16], nv = 0, members = 0;
    for (uint32_t i = 0; i < nd; i++) {
        if (group_of[i] != group) continue;
        if (nv < 16) vars[nv++] = i;
        members++;
    }
    if (members == 0) return DVS_ANALYSIS_BAD_ARG;

    /* The upper bound: the product of each member's range. */
    dvs_count_t bound, one;
    memset(&bound, 0, sizeof bound);
    count_set(&bound, 1);
    bound.precision = DVS_PREC_OVER;
    for (uint32_t i = 0; i < nd; i++) {
        if (group_of[i] != group) continue;
        dvs_bounds_t b;
        int rc = dvs_analysis_bounds(ctx, i, DVS_BOUNDS_EXACT, opts, &b);
        out->n_solves += b.n_solves;
        if (rc == DVS_ANALYSIS_UNSAT) {
            count_set(out, 0);
            out->precision = DVS_PREC_EXACT;
            return DVS_ANALYSIS_OK;
        }
        if (rc == DVS_ANALYSIS_WIDE) { bound.precision = DVS_PREC_UNKNOWN; continue; }
        if (rc != DVS_ANALYSIS_OK) return rc;
        range_size(&b, &one);
        bound.log2 += one.log2;
        bound.has_value = bound.has_value && one.has_value &&
                          mul_fits(bound.value, one.value, &bound.value);
    }

    /* Exact, by enumerating the members' distinct values. */
    if (enum_limit && members <= 16 && bound.precision != DVS_PREC_UNKNOWN &&
        dvs_solver_engine(ctx) != DVS_ENGINE_BITBLAST) {
        int64_t *rows = (int64_t *)malloc((size_t)enum_limit * nv * sizeof(int64_t));
        if (!rows) return DVS_ANALYSIS_BAD_ARG;
        int k = enumerate_rows(ctx, vars, nv, enum_limit, opts, rows);
        free(rows);
        if (k >= 0) {
            uint32_t s = out->n_solves + (uint32_t)k + 1;
            count_set(out, (uint64_t)k);
            out->precision = DVS_PREC_EXACT;
            out->n_solves = s;
            return DVS_ANALYSIS_OK;
        }
        if (k == -1) return DVS_ANALYSIS_BAD_ARG;
        out->n_solves += enum_limit;   /* about: -3 made enum_limit + 1 solves */
    }
    if (bound.precision == DVS_PREC_UNKNOWN) return DVS_ANALYSIS_OK;
    uint32_t s = out->n_solves;
    *out = bound;
    out->n_solves = s;
    return DVS_ANALYSIS_OK;
}

void dvs_analysis_count_product(const dvs_count_t *counts, uint32_t n, dvs_count_t *out) {
    memset(out, 0, sizeof *out);
    count_set(out, 1);
    out->precision = DVS_PREC_EXACT;
    for (uint32_t i = 0; i < n; i++) {
        const dvs_count_t *c = &counts[i];
        out->n_solves += c->n_solves;
        if (c->precision == DVS_PREC_EXACT && c->has_value && c->value == 0) {
            uint32_t s = out->n_solves;
            for (uint32_t j = i + 1; j < n; j++) s += counts[j].n_solves;
            memset(out, 0, sizeof *out);
            count_set(out, 0);
            out->precision = DVS_PREC_EXACT;
            out->n_solves = s;
            return;
        }
        if (c->precision > out->precision) out->precision = c->precision;
        out->log2 += c->log2;
        out->has_value = out->has_value && c->has_value &&
                         mul_fits(out->value, c->value, &out->value);
    }
    if (out->precision == DVS_PREC_UNKNOWN) {
        out->has_value = 0;
        out->value = 0;
        out->log2 = 0.0;
    }
}

/* ---- witness pool ---- */

struct dvs_analysis_pool {
    const dvs_problem_t *p;
    uint32_t n_vars, n_hard, n_soft;
    uint32_t cap, n;
    uint32_t n_solves;   /* by dvs_analysis_pool_sample */
    int64_t *vals;       /* cap rows of n_vars */
    uint8_t *truth;      /* cap rows of n_hard + n_soft: 0, 1, or 2 unknown */
};

dvs_analysis_pool_t *dvs_analysis_pool_new(const dvs_problem_t *p, uint32_t cap) {
    if (!p || !cap) return NULL;
    dvs_analysis_pool_t *pl = (dvs_analysis_pool_t *)calloc(1, sizeof *pl);
    if (!pl) return NULL;
    pl->p = p;
    pl->n_vars = p->n_vars;
    pl->n_hard = p->n_constraints;
    pl->n_soft = p->n_softs;
    pl->cap = cap;
    pl->vals  = (int64_t *)malloc((size_t)cap * (pl->n_vars ? pl->n_vars : 1) * sizeof(int64_t));
    pl->truth = (uint8_t *)malloc((size_t)cap * (pl->n_hard + pl->n_soft + 1));
    if (!pl->vals || !pl->truth) { dvs_analysis_pool_free(pl); return NULL; }
    return pl;
}

void dvs_analysis_pool_free(dvs_analysis_pool_t *pl) {
    if (!pl) return;
    free(pl->vals);
    free(pl->truth);
    free(pl);
}

/* Evaluate the n constraints of the list at head (newest first) into
 * row[0..n) in the order added. */
static void pool_eval(const dvs_ctx_t *ctx, const dvs_problem_t *p, dvs_expr_t head,
                      uint32_t n, uint8_t *row) {
    uint32_t i = n;
    for (dvs_expr_t c = head; c != EXPR_NULL && i > 0;) {
        const ConstraintSpec *cs = (const ConstraintSpec *)((const char *)&p->pool + c);
        int v = 0;
        row[--i] = dvs_expr_truth(ctx, p, cs->root, &v) != 0 ? 2 : v ? 1 : 0;
        c = cs->next;
    }
    while (i > 0) row[--i] = 2;
}

int dvs_analysis_pool_add(dvs_analysis_pool_t *pl, const dvs_ctx_t *ctx) {
    if (!pl || !ctx || pl->n >= pl->cap) return 0;
    int64_t *v = pl->vals + (size_t)pl->n * pl->n_vars;
    for (uint32_t i = 0; i < pl->n_vars; i++) v[i] = dvs_solver_get_value(ctx, i);
    for (uint32_t m = 0; m < pl->n; m++)
        if (!memcmp(pl->vals + (size_t)m * pl->n_vars, v, pl->n_vars * sizeof *v)) return 0;
    uint8_t *row = pl->truth + (size_t)pl->n * (pl->n_hard + pl->n_soft);
    pool_eval(ctx, pl->p, pl->p->constraints_head, pl->n_hard, row);
    pool_eval(ctx, pl->p, pl->p->softs_head, pl->n_soft, row + pl->n_hard);
    pl->n++;
    return 1;
}

/* Solve p n times with seeds seed, seed+1, ... (seed 0 counts as 1) on the
 * normal path, calling take(arg, ctx) after each solved draw; an UNSAT draw
 * ends the run. *solves counts the solver calls. 0 or DVS_ANALYSIS_COMPILE. */
static int sample_run(const dvs_problem_t *p, uint32_t n, uint64_t seed,
                      const dvs_analysis_opts_t *opts, uint32_t *solves,
                      void (*take)(void *, const dvs_ctx_t *), void *arg) {
    dvs_ctx_t *ctx = dvs_solver_new(NULL);
    if (!ctx) return DVS_ANALYSIS_COMPILE;
    dvs_solver_set_engine(ctx, DVS_ENGINE_CDCL);
    int c = dvs_solver_compile(ctx, (dvs_problem_t *)p);
    int rc = 0;
    if (c == DVS_COMPILE_OK) {
        for (uint32_t i = 0; i < n; i++) {
            dvs_solve_opts_t so;
            memset(&so, 0, sizeof so);
            if (opts) {
                so.max_restarts  = opts->max_restarts;
                so.time_limit_ms = opts->time_limit_ms;
            }
            so.seed = (seed ? seed : 1) + i;
            dvs_solver_reset(ctx);
            dvs_result_t r = dvs_solver_solve(ctx, &so);
            (*solves)++;
            if (r == DVS_SOLVE_OK) take(arg, ctx);
            else if (r == DVS_SOLVE_UNSAT) break;
        }
    } else if (c != DVS_COMPILE_UNSAT) {
        rc = DVS_ANALYSIS_COMPILE;
    }
    dvs_solver_free(ctx);
    return rc;
}

typedef struct { dvs_analysis_pool_t *pl; int added; } pool_take_t;

static void pool_take(void *arg, const dvs_ctx_t *ctx) {
    pool_take_t *t = (pool_take_t *)arg;
    t->added += dvs_analysis_pool_add(t->pl, ctx);
}

int dvs_analysis_pool_sample(dvs_analysis_pool_t *pl, uint32_t n, uint64_t seed,
                             const dvs_analysis_opts_t *opts) {
    if (!pl) return DVS_ANALYSIS_BAD_ARG;
    pool_take_t t = { pl, 0 };
    int rc = sample_run(pl->p, n, seed, opts, &pl->n_solves, pool_take, &t);
    return rc ? rc : t.added;
}

typedef struct {
    const uint32_t *vars;
    uint32_t n_sel, n;
    int64_t *out;
} draw_take_t;

static void draw_take(void *arg, const dvs_ctx_t *ctx) {
    draw_take_t *t = (draw_take_t *)arg;
    int64_t *row = t->out + (size_t)t->n * t->n_sel;
    for (uint32_t i = 0; i < t->n_sel; i++) row[i] = dvs_solver_get_value(ctx, t->vars[i]);
    t->n++;
}

int dvs_analysis_sample(const dvs_problem_t *p, uint32_t n, uint64_t seed,
                        const dvs_analysis_opts_t *opts, const uint32_t *vars,
                        uint32_t n_sel, int64_t *out, uint32_t *n_out) {
    if (n_out) *n_out = 0;
    if (!p || !n_out || (n && n_sel && (!vars || !out))) return DVS_ANALYSIS_BAD_ARG;
    for (uint32_t i = 0; i < n_sel; i++)
        if (vars[i] >= p->n_vars) return DVS_ANALYSIS_BAD_ARG;
    draw_take_t t = { vars, n_sel, 0, out };
    uint32_t solves = 0;
    int rc = sample_run(p, n, seed, opts, &solves, draw_take, &t);
    *n_out = t.n;
    return rc ? rc : DVS_ANALYSIS_OK;
}

uint32_t dvs_analysis_pool_size(const dvs_analysis_pool_t *pl) { return pl ? pl->n : 0; }

uint32_t dvs_analysis_pool_solves(const dvs_analysis_pool_t *pl) { return pl ? pl->n_solves : 0; }

const int64_t *dvs_analysis_pool_model(const dvs_analysis_pool_t *pl, uint32_t i) {
    return pl && i < pl->n ? pl->vals + (size_t)i * pl->n_vars : NULL;
}

static int pool_in_box(const dvs_analysis_pool_t *pl, uint32_t x, const probe_pin_t *px,
                       uint32_t y, const probe_pin_t *py, int64_t *wx, int64_t *wy) {
    if (!pl || x >= pl->n_vars || y >= pl->n_vars) return 0;
    for (uint32_t m = 0; m < pl->n; m++) {
        const int64_t *v = pl->vals + (size_t)m * pl->n_vars;
        uint64_t kx = to_key(v[x], px->is_signed), ky = to_key(v[y], py->is_signed);
        if (kx >= to_key(px->lo, px->is_signed) && kx <= to_key(px->hi, px->is_signed)
            && ky >= to_key(py->lo, py->is_signed) && ky <= to_key(py->hi, py->is_signed)) {
            *wx = v[x];
            *wy = v[y];
            return 1;
        }
    }
    return 0;
}

int dvs_analysis_pool_holds(const dvs_analysis_pool_t *pl, uint32_t i, int soft, uint32_t k) {
    if (!pl || i >= pl->n || k >= (soft ? pl->n_soft : pl->n_hard)) return -1;
    uint8_t t = pl->truth[(size_t)i * (pl->n_hard + pl->n_soft) + (soft ? pl->n_hard : 0) + k];
    return t == 2 ? -1 : t;
}

/* YES if a pooled model satisfies every hard constraint other than k (when
 * k is hard) and makes constraint k hold (want 1) or fail (want 0), so the
 * probe reach_solve would make has a solution; UNKNOWN otherwise. */
static dvs_reach_t pool_reach(const dvs_analysis_pool_t *pl, int soft, uint32_t k, int want) {
    if (!pl || pl->n_hard != pl->p->n_constraints || pl->n_soft != pl->p->n_softs)
        return DVS_REACH_UNKNOWN;
    uint32_t w = pl->n_hard + pl->n_soft;
    for (uint32_t m = 0; m < pl->n; m++) {
        const uint8_t *row = pl->truth + (size_t)m * w;
        uint32_t h = 0;
        for (; h < pl->n_hard; h++)
            if (row[h] != 1 && (soft || h != k)) break;
        if (h < pl->n_hard) continue;
        if (row[(soft ? pl->n_hard : 0) + k] == (uint8_t)want) return DVS_REACH_YES;
    }
    return DVS_REACH_UNKNOWN;
}

/* ---- constraint reachability ---- */

/* The spec of constraint k (in the order added; the lists are newest
 * first) of the list at *head with n entries, and the link that points to
 * it. ConstraintSpec and SoftSpec both start with next, root. */
static dvs_expr_t *spec_link(dvs_problem_t *q, dvs_expr_t *head, uint32_t n, uint32_t k) {
    dvs_expr_t *link = head;
    for (uint32_t i = n - 1 - k; i > 0 && *link != EXPR_NULL; i--)
        link = &((ConstraintSpec *)((char *)&q->pool + *link))->next;
    return *link == EXPR_NULL ? NULL : link;
}

/* One solve of p without constraint k and its top-level softs, with the
 * constraint (or !it) as hard. *rc is set on a compile failure. */
static dvs_reach_t reach_solve(const dvs_problem_t *p, int soft, uint32_t k, int negate,
                               const dvs_analysis_opts_t *opts,
                               dvs_constraint_reach_t *out, int *rc) {
    const uint32_t extra = 256;  /* room for a NOT node and a ConstraintSpec */
    size_t size = sizeof *p + (size_t)p->pool.used;
    dvs_problem_t *q = (dvs_problem_t *)malloc(size + extra);
    if (!q) { *rc = DVS_ANALYSIS_COMPILE; return DVS_REACH_UNKNOWN; }
    memcpy(q, p, size);
    q->pool.capacity = p->pool.used + extra;
    q->pool.overflow = 0;
    dvs_expr_t *link = soft ? spec_link(q, &q->softs_head, q->n_softs, k)
                            : spec_link(q, &q->constraints_head, q->n_constraints, k);
    dvs_reach_t r = DVS_REACH_UNKNOWN;
    if (!link) { *rc = DVS_ANALYSIS_BAD_ARG; free(q); return r; }
    ConstraintSpec *cs = (ConstraintSpec *)((char *)&q->pool + *link);
    dvs_expr_t root = cs->root;
    out->constraint_id = soft ? ((SoftSpec *)cs)->constraint_id : cs->constraint_id;
    if (!soft) { *link = cs->next; q->n_constraints--; }
    q->softs_head = EXPR_NULL;
    q->n_softs    = 0;
    dvs_expr_t e = negate ? expr_unary(q, DVS_UN_NOT, root) : root;
    if (e == EXPR_NULL || problem_add_constraint(q, e) == EXPR_NULL) {
        *rc = DVS_ANALYSIS_COMPILE;
        free(q);
        return r;
    }
    dvs_ctx_t *ctx = dvs_solver_new(NULL);
    if (!ctx) { *rc = DVS_ANALYSIS_COMPILE; free(q); return r; }
    dvs_solver_set_engine(ctx, DVS_ENGINE_CDCL);
    int c = dvs_solver_compile(ctx, q);
    if (c == DVS_COMPILE_UNSAT) {
        r = DVS_REACH_NO;
    } else if (c != DVS_COMPILE_OK) {
        *rc = DVS_ANALYSIS_COMPILE;
    } else {
        dvs_solve_opts_t so;
        memset(&so, 0, sizeof so);
        if (opts) {
            so.max_restarts  = opts->max_restarts;
            so.time_limit_ms = opts->time_limit_ms;
        }
        dvs_result_t s = dvs_solver_solve(ctx, &so);
        out->n_solves++;
        if (s == DVS_SOLVE_OK && opts && opts->pool) dvs_analysis_pool_add(opts->pool, ctx);
        r = s == DVS_SOLVE_OK ? DVS_REACH_YES : s == DVS_SOLVE_UNSAT ? DVS_REACH_NO
                                                                  : DVS_REACH_UNKNOWN;
    }
    dvs_solver_free(ctx);
    free(q);
    return r;
}

int dvs_analysis_constraint(const dvs_problem_t *p, int soft, uint32_t k,
                            const dvs_analysis_opts_t *opts,
                            dvs_constraint_reach_t *out) {
    if (!out) return DVS_ANALYSIS_BAD_ARG;
    memset(out, 0, sizeof *out);
    if (!p || k >= (soft ? p->n_softs : p->n_constraints)) return DVS_ANALYSIS_BAD_ARG;
    int rc = DVS_ANALYSIS_OK;
    const dvs_analysis_pool_t *pl = opts && opts->pool && opts->pool->p == p ? opts->pool : NULL;
    dvs_expr_t head = soft ? p->softs_head : p->constraints_head;
    uint32_t n = soft ? p->n_softs : p->n_constraints;
    dvs_expr_t *link = spec_link((dvs_problem_t *)p, &head, n, k);
    if (!link) return DVS_ANALYSIS_BAD_ARG;
    const ConstraintSpec *cs = (const ConstraintSpec *)((const char *)&p->pool + *link);
    out->constraint_id = soft ? ((const SoftSpec *)cs)->constraint_id : cs->constraint_id;
    out->can_hold = (uint8_t)pool_reach(pl, soft, k, 1);
    if (out->can_hold != DVS_REACH_YES)
        out->can_hold = (uint8_t)reach_solve(p, soft, k, 0, opts, out, &rc);
    if (rc == DVS_ANALYSIS_OK) {
        out->can_fail = (uint8_t)pool_reach(pl, soft, k, 0);
        if (out->can_fail != DVS_REACH_YES)
            out->can_fail = (uint8_t)reach_solve(p, soft, k, 1, opts, out, &rc);
    }
    if (rc != DVS_ANALYSIS_OK) out->can_hold = out->can_fail = DVS_REACH_UNKNOWN;
    return rc;
}
