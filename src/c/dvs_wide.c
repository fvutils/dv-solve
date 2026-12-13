/*
 * dvs_wide.c -- tier-2 (> 64-bit) variable storage. See dvs_wide.h.
 */
#include <string.h>
#include "dvs_wide.h"
#include "dvs_lcg.h"
#include "dvs_trail.h"

void ctx_wake_var(dvs_ctx_t *ctx, uint32_t var_id);   /* dvs_propagate.c */

int dvs_wide_accept = 1;
int dvs_wide_split = 1;

int dvs_var_init_wide(dvs_ctx_t *ctx, Variable *v, uint32_t width,
                      uint8_t flags, const uint64_t *lo, const uint64_t *hi) {
    uint32_t n = (width + 63u) / 64u;
    uint32_t total = (uint32_t)sizeof(WideBoundsN) +
                     2u * n * (uint32_t)sizeof(uint64_t);
    uint32_t ref = dvs_spool_alloc(&ctx->pool, total,
                                   (uint32_t)_Alignof(WideBoundsN));
    if (ref == EXPR_NULL) return -1;

    WideBoundsN *wn = (WideBoundsN *)dvs_spool_ptr(&ctx->pool, ref);
    wn->n_limbs = n;
    wn->_pad    = 0;
    uint64_t *lo_w = (uint64_t *)(wn + 1);
    uint64_t *hi_w = lo_w + n;

    if (lo) {
        dvs_bv_copy(lo_w, lo, width);
    } else if (flags & VAR_SIGNED) {           /* 100...0 */
        dvs_bv_zero(lo_w, width);
        dvs_bv_set_bit(lo_w, width - 1u, 1);
    } else {
        dvs_bv_zero(lo_w, width);
    }
    if (hi) {
        dvs_bv_copy(hi_w, hi, width);
    } else {
        dvs_bv_ones(hi_w, width);
        if (flags & VAR_SIGNED) dvs_bv_set_bit(hi_w, width - 1u, 0);  /* 011...1 */
    }

    v->lo           = 0;
    v->hi           = 0;
    v->holes_offset = ref;
    v->width        = (uint16_t)width;
    v->flags        = (uint8_t)((flags & ~VAR_TIER1) | VAR_TIER2);
    v->_pad         = 0;
    return 0;
}

void dvs_var_set_wide(dvs_ctx_t *ctx, const Variable *v, int is_lb,
                      const uint64_t *val) {
    uint64_t *dst = is_lb ? var_lo_wide_mut(ctx, v) : var_hi_wide_mut(ctx, v);
    if (v->width <= 128u) { dst[0] = val[0]; dst[1] = val[1]; return; }
    memcpy(dst, val, var_wide_nl(v) * sizeof(uint64_t));
}

/* ------------------------------------------------------------------ */
/* Wide literals                                                        */
/* ------------------------------------------------------------------ */

static int _wlit_reserve(dvs_ctx_t *ctx, uint32_t nl) {
    if (ctx->wlit_n + nl > ctx->wlit_cap) {
        uint32_t cap = ctx->wlit_cap ? 2u * ctx->wlit_cap : 64u;
        while (cap < ctx->wlit_n + nl) cap *= 2u;
        uint64_t *p = (uint64_t *)DVS_RESIZE(ctx->alloc, ctx->wlit,
            (size_t)ctx->wlit_cap * sizeof(uint64_t), (size_t)cap * sizeof(uint64_t));
        if (!p) return -1;
        ctx->wlit = p;
        ctx->wlit_cap = cap;
    }
    return 0;
}

int64_t dvs_wide_save(dvs_ctx_t *ctx, const Variable *v, int is_lb) {
    uint32_t nl = var_wide_nl(v);
    if (_wlit_reserve(ctx, nl)) return -1;
    memcpy(ctx->wlit + ctx->wlit_n, is_lb ? var_lo_wide(ctx, v) : var_hi_wide(ctx, v),
           nl * sizeof(uint64_t));
    int64_t off = (int64_t)ctx->wlit_n;
    ctx->wlit_n += nl;
    return off;
}

int dvs_wide_lit(dvs_ctx_t *ctx, uint32_t var_id, int is_lb, int strict,
                 const uint64_t *words, Literal *out) {
    const Variable *v = &ctx->vars[var_id];
    uint32_t nl = var_wide_nl(v);
    if (_wlit_reserve(ctx, nl)) return -1;
    memcpy(ctx->wlit + ctx->wlit_n, words, nl * sizeof(uint64_t));
    out->var_id  = var_id;
    out->is_lb   = is_lb ? 1 : 0;
    out->lflags  = (uint8_t)(LIT_WIDE | (strict ? LIT_STRICT : 0));
    out->_pad[0] = out->_pad[1] = 0;
    out->bound   = (int64_t)ctx->wlit_n;
    ctx->wlit_n += nl;
    return 0;
}

int literal_wide_holds(const dvs_ctx_t *ctx, Literal lit, const uint64_t *val) {
    const Variable *v = &ctx->vars[lit.var_id];
    const uint64_t *b = literal_wide_words(ctx, lit);
    int strict = (lit.lflags & LIT_STRICT) != 0;
    if (lit.is_lb) return strict ? var_wide_lt(v, b, val) : !var_wide_lt(v, val, b);
    return strict ? var_wide_lt(v, val, b) : !var_wide_lt(v, b, val);
}

int literal_wide_is_true(const dvs_ctx_t *ctx, Literal lit) {
    const Variable *v = &ctx->vars[lit.var_id];
    return literal_wide_holds(ctx, lit, lit.is_lb ? var_lo_wide(ctx, v)
                                                  : var_hi_wide(ctx, v));
}

/* False iff its negation holds: (x >= b) is false iff hi < b. */
int literal_wide_is_false(const dvs_ctx_t *ctx, Literal lit) {
    return literal_wide_is_true(ctx, literal_negate(lit));
}

/* `a` stronger than `b`: `a` implies `b` but not the reverse, i.e. a
 * value exists where b holds and a does not. For bounds in the same
 * direction that is: a's threshold is strictly beyond b's. */
int literal_wide_stronger(const dvs_ctx_t *ctx, Literal a, Literal b) {
    if (!((a.lflags & b.lflags) & LIT_WIDE)) return 0;   /* mixed: never */
    const Variable *v = &ctx->vars[a.var_id];
    const uint64_t *x = literal_wide_words(ctx, a), *y = literal_wide_words(ctx, b);
    int sa = (a.lflags & LIT_STRICT) != 0, sb = (b.lflags & LIT_STRICT) != 0;
    if (a.is_lb) {
        /* x >= A (or > A) stronger than x >= B (or > B) */
        if (var_wide_lt(v, y, x)) return 1;             /* A > B */
        if (var_wide_lt(v, x, y)) return 0;             /* A < B */
        return sa && !sb;                               /* same words */
    }
    if (var_wide_lt(v, x, y)) return 1;
    if (var_wide_lt(v, y, x)) return 0;
    return sa && !sb;
}

/* Bound words of a strict wide literal moved to the non-strict form:
 * x > B  ==>  x >= B+1,  x < B  ==>  x <= B-1 (width-bit modular; the
 * caller detects the wrap at the representable edge). */
static void _wide_step(const Variable *v, uint64_t *w, int up) {
    uint32_t nl = var_wide_nl(v);
    for (uint32_t i = 0; i < nl; i++) {
        if (up) { if (++w[i] != 0) break; }
        else    { if (w[i]-- != 0) break; }
    }
    uint32_t r = (uint32_t)v->width & 63u;
    if (r) w[nl - 1] &= ((uint64_t)1 << r) - 1u;
}

PropResult clause_tighten_wide(dvs_ctx_t *ctx, Literal lit) {
    if (literal_wide_is_true(ctx, lit)) return PROP_OK;
    const Variable *v = &ctx->vars[lit.var_id];
    uint32_t nl = var_wide_nl(v);
    uint64_t nb[1024];                       /* width is uint16_t: <= 1024 words */
    const uint64_t *b = literal_wide_words(ctx, lit);
    memcpy(nb, b, nl * sizeof(uint64_t));
    if (lit.lflags & LIT_STRICT) {
        _wide_step(v, nb, lit.is_lb);
        /* x > max or x < min: wrapped past the edge, domain empty */
        if (lit.is_lb ? !var_wide_lt(v, b, nb) : !var_wide_lt(v, nb, b))
            return PROP_CONFLICT;
    }
    return dvs_wide_tighten(ctx, lit.var_id, lit.is_lb, nb);
}

PropResult dvs_wide_tighten(dvs_ctx_t *ctx, uint32_t var_id, int is_lb,
                            const uint64_t *val) {
    const Variable *v = &ctx->vars[var_id];
    int rc = is_lb ? trail_record_lb_wide(ctx, var_id, val)
                   : trail_record_ub_wide(ctx, var_id, val);
    if (rc != 0) return PROP_CONFLICT;
    if (var_wide_lt(v, var_hi_wide(ctx, v), var_lo_wide(ctx, v)))
        return PROP_CONFLICT;
    if (ctx->watcher_heads) ctx_wake_var(ctx, var_id);
    if (!ctx->lcg) return PROP_OK;
    LCGCtx *lcg = (LCGCtx *)ctx->lcg;
    if (!lcg->enabled) return PROP_OK;
    return is_lb ? clause_notify_lb(&lcg->clause_db, ctx, var_id, 0)
                 : clause_notify_ub(&lcg->clause_db, ctx, var_id, 0);
}

/* Is the clause (A \/ B) a tautology, A = x >= a (x > a), B = x <= b
 * (x < b) on the same tier-2 variable? It is when no value falsifies both:
 * the lowest value with B false, lo, lies above the highest with A false, hi. */
int literal_wide_taut(const dvs_ctx_t *ctx, Literal A, Literal B) {
    const Variable *v = &ctx->vars[A.var_id];
    uint32_t nl = var_wide_nl(v);
    uint64_t lo[1024], hi[1024];
    const uint64_t *a = literal_wide_words(ctx, A), *b = literal_wide_words(ctx, B);
    memcpy(lo, b, nl * sizeof(uint64_t));
    memcpy(hi, a, nl * sizeof(uint64_t));
    if (!(B.lflags & LIT_STRICT)) {          /* B false: x > b, lo = b+1 */
        _wide_step(v, lo, 1);
        if (!var_wide_lt(v, b, lo)) return 1;    /* b = max: B always true */
    }
    if (!(A.lflags & LIT_STRICT)) {          /* A false: x < a, hi = a-1 */
        _wide_step(v, hi, 0);
        if (!var_wide_lt(v, hi, a)) return 1;    /* a = min: A always true */
    }
    return var_wide_lt(v, hi, lo);
}

/* Same literal: same variable, direction, strictness and bound words. */
int literal_wide_same(const dvs_ctx_t *ctx, Literal a, Literal b) {
    if (a.var_id != b.var_id || a.is_lb != b.is_lb || a.lflags != b.lflags) return 0;
    if (!(a.lflags & LIT_WIDE)) return a.bound == b.bound;
    return memcmp(literal_wide_words(ctx, a), literal_wide_words(ctx, b),
                  var_wide_nl(&ctx->vars[a.var_id]) * sizeof(uint64_t)) == 0;
}

/* ------------------------------------------------------------------ */
/* Snapshot copies (compile's initial_vars, dvs_solver_reset)          */
/* ------------------------------------------------------------------ */

static size_t _wn_bytes(const WideBoundsN *wn) {
    return sizeof(WideBoundsN) + 2u * (size_t)wn->n_limbs * sizeof(uint64_t);
}

uint32_t dvs_wide_clone(dvs_ctx_t *ctx, uint32_t off) {
    size_t sz = _wn_bytes((const WideBoundsN *)dvs_spool_ptr(&ctx->pool, off));
    uint32_t r = dvs_spool_alloc(&ctx->pool, (uint32_t)sz,
                                 (uint32_t)_Alignof(WideBoundsN));
    if (r == EXPR_NULL) return EXPR_NULL;
    /* the pool may have moved: take both pointers after the alloc */
    memcpy(dvs_spool_ptr(&ctx->pool, r), dvs_spool_ptr(&ctx->pool, off), sz);
    return r;
}

void dvs_wide_copy(dvs_ctx_t *ctx, uint32_t dst, uint32_t src) {
    const WideBoundsN *s = (const WideBoundsN *)dvs_spool_ptr(&ctx->pool, src);
    memcpy(dvs_spool_ptr(&ctx->pool, dst), s, _wn_bytes(s));
}
