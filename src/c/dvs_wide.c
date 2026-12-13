/*
 * dvs_wide.c -- tier-2 (> 64-bit) variable storage. See dvs_wide.h.
 */
#include <string.h>
#include "dvs_wide.h"
#include "dvs_lcg.h"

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

int dvs_wide_lit(dvs_ctx_t *ctx, uint32_t var_id, int is_lb, int strict,
                 const uint64_t *words, Literal *out) {
    const Variable *v = &ctx->vars[var_id];
    uint32_t nl = var_wide_nl(v);
    if (ctx->wlit_n + nl > ctx->wlit_cap) {
        uint32_t cap = ctx->wlit_cap ? 2u * ctx->wlit_cap : 64u;
        while (cap < ctx->wlit_n + nl) cap *= 2u;
        uint64_t *p = (uint64_t *)DVS_RESIZE(ctx->alloc, ctx->wlit,
            (size_t)ctx->wlit_cap * sizeof(uint64_t), (size_t)cap * sizeof(uint64_t));
        if (!p) return -1;
        ctx->wlit = p;
        ctx->wlit_cap = cap;
    }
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
