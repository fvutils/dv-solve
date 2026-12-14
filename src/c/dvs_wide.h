#ifndef DVS_WIDE_H
#define DVS_WIDE_H
/*
 * dvs_wide.h -- bounds of tier-2 (> 64-bit) variables.
 *
 * A tier-2 Variable keeps its bounds out of line, in a WideBoundsN in the
 * context pool: n_limbs little-endian lo words, then n_limbs hi words. Each
 * bound is a `width`-bit two's-complement pattern with the bits at and above
 * `width` zero (the dvs_bv convention); VAR_SIGNED says how to order them.
 *
 * Two widths are handled differently (see docs/design/wide_vars.md section 3):
 *   65..128 bits  two words, read as one dvs_u128 (unsigned __int128 when the
 *                 compiler has it, a {lo, hi} pair otherwise);
 *   > 128 bits    word loops (dvs_bv).
 *
 * Nothing in the search creates tier-2 variables yet: dvs_solver_compile
 * still returns DVS_COMPILE_UNSUPPORTED_WIDTH for them. These are the
 * storage, trail and accessor halves, exercised by tests/c/test_wide_trail.c.
 */
#include <stdint.h>
#include "dvs_ctx.h"
#include "dvs_i128.h"
#include "dvs_bv.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ------------------------------------------------------------------ */
/* dvs_u128: an unsigned 128-bit value                                  */
/* ------------------------------------------------------------------ */
#if defined(DVS_HAVE_INT128)
typedef unsigned __int128 dvs_u128;
static inline dvs_u128 dvs_u128_ld(const uint64_t *w) {
    return ((dvs_u128)w[1] << 64) | w[0];
}
static inline void dvs_u128_st(uint64_t *w, dvs_u128 v) {
    w[0] = (uint64_t)v;
    w[1] = (uint64_t)(v >> 64);
}
static inline int dvs_u128_lt(dvs_u128 a, dvs_u128 b) { return a < b; }
static inline int dvs_u128_eq(dvs_u128 a, dvs_u128 b) { return a == b; }
#else
typedef struct { uint64_t lo, hi; } dvs_u128;
static inline dvs_u128 dvs_u128_ld(const uint64_t *w) {
    dvs_u128 r; r.lo = w[0]; r.hi = w[1]; return r;
}
static inline void dvs_u128_st(uint64_t *w, dvs_u128 v) {
    w[0] = v.lo; w[1] = v.hi;
}
static inline int dvs_u128_lt(dvs_u128 a, dvs_u128 b) {
    return a.hi < b.hi || (a.hi == b.hi && a.lo < b.lo);
}
static inline int dvs_u128_eq(dvs_u128 a, dvs_u128 b) {
    return a.hi == b.hi && a.lo == b.lo;
}
#endif

/* ------------------------------------------------------------------ */
/* Tier-2 bound accessors                                               */
/* ------------------------------------------------------------------ */

/** Words per bound of a tier-2 variable: ceil(width / 64). */
static inline uint32_t var_wide_nl(const Variable *v) {
    return ((uint32_t)v->width + 63u) / 64u;
}

static inline uint64_t *var_lo_wide_mut(dvs_ctx_t *ctx, const Variable *v) {
    WideBoundsN *wn = (WideBoundsN *)dvs_spool_ptr(&ctx->pool, v->holes_offset);
    return (uint64_t *)(wn + 1);
}

static inline uint64_t *var_hi_wide_mut(dvs_ctx_t *ctx, const Variable *v) {
    WideBoundsN *wn = (WideBoundsN *)dvs_spool_ptr(&ctx->pool, v->holes_offset);
    return (uint64_t *)(wn + 1) + wn->n_limbs;
}

/** Two-word fast case (width 65..128): the bounds as dvs_u128 patterns. */
static inline dvs_u128 var_lo128(const dvs_ctx_t *ctx, const Variable *v) {
    return dvs_u128_ld(var_lo_wide(ctx, v));
}
static inline dvs_u128 var_hi128(const dvs_ctx_t *ctx, const Variable *v) {
    return dvs_u128_ld(var_hi_wide(ctx, v));
}

/** Tier-2 variable decided: lo == hi. */
static inline int var_wide_fixed(const dvs_ctx_t *ctx, const Variable *v) {
    const uint64_t *lo = var_lo_wide(ctx, v), *hi = var_hi_wide(ctx, v);
    if (v->width <= 128u) return lo[0] == hi[0] && lo[1] == hi[1];
    for (uint32_t i = 0, n = var_wide_nl(v); i < n; i++)
        if (lo[i] != hi[i]) return 0;
    return 1;
}

/** Any variable decided (lo == hi), tier-2 or not. */
static inline int var_fixed(const dvs_ctx_t *ctx, const Variable *v) {
    if (VAR_IS_TIER2(v->flags)) return var_wide_fixed(ctx, v);
    return var_lo64(ctx, v) == var_hi64(ctx, v);
}

/** hi - lo of a tier-2 variable as a w-bit pattern (the domain has this
 *  many values plus one), in `out[0..1]`. Width <= 128 only. */
static inline void var_wide_span128(const dvs_ctx_t *ctx, const Variable *v,
                                    uint64_t *out) {
    const uint64_t *lo = var_lo_wide(ctx, v), *hi = var_hi_wide(ctx, v);
    uint64_t d0 = hi[0] - lo[0];
    uint64_t d1 = hi[1] - lo[1] - (hi[0] < lo[0] ? 1u : 0u);
    uint32_t r = (uint32_t)v->width - 64u;          /* 1..64 bits in word 1 */
    if (r < 64u) d1 &= ((uint64_t)1 << r) - 1u;
    out[0] = d0; out[1] = d1;
}

/** hi - lo saturated to UINT64_MAX: the search's domain-size measure. */
static inline uint64_t var_wide_span_sat(const dvs_ctx_t *ctx, const Variable *v) {
    if (v->width > 128u) return UINT64_MAX;
    uint64_t s[2];
    var_wide_span128(ctx, v, s);
    return s[1] ? UINT64_MAX : s[0];
}

/** Pattern `a` below pattern `b` in `v`'s order (signed or unsigned). */
static inline int var_wide_lt(const Variable *v, const uint64_t *a,
                              const uint64_t *b) {
    uint32_t w = v->width;
    if (w <= 128u) {
        dvs_u128 x = dvs_u128_ld(a), y = dvs_u128_ld(b);
        if (v->flags & VAR_SIGNED) {
            /* Flip bit w-1: two's-complement order becomes unsigned order. */
            uint32_t s = w - 1u;
#if defined(DVS_HAVE_INT128)
            dvs_u128 m = (dvs_u128)1 << s;
            x ^= m; y ^= m;
#else
            if (s >= 64u) { x.hi ^= (uint64_t)1 << (s - 64u); y.hi ^= (uint64_t)1 << (s - 64u); }
            else          { x.lo ^= (uint64_t)1 << s;         y.lo ^= (uint64_t)1 << s; }
#endif
        }
        return dvs_u128_lt(x, y);
    }
    return ((v->flags & VAR_SIGNED) ? dvs_bv_scmp(a, b, w)
                                    : dvs_bv_ucmp(a, b, w)) < 0;
}

/* ------------------------------------------------------------------ */
/* Out-of-line (dvs_wide.c)                                             */
/* ------------------------------------------------------------------ */

/** Make `v` a tier-2 variable of `width` (> 64) bits, allocating its
 *  WideBoundsN in the pool. `lo`/`hi` are width-bit patterns of
 *  ceil(width/64) words; NULL means the representable minimum / maximum.
 *  Returns 0, or -1 when the pool is full. */
int dvs_var_init_wide(dvs_ctx_t *ctx, Variable *v, uint32_t width,
                      uint8_t flags, const uint64_t *lo, const uint64_t *hi);

/** Widest variable dvs_solver_compile may give the search (the int128 tier). */
#define DVS_WIDE_SEARCH_MAX 128u

/** Non-zero lets dvs_solver_compile accept 65..DVS_WIDE_SEARCH_MAX-bit
 *  variables whose constraints the wide propagators support (only
 *  unconstrained ones, so far; dvs_solver_get_value_wide reads them back).
 *  On by default; 0 restores the old DVS_COMPILE_UNSUPPORTED_WIDTH refusal
 *  of every variable wider than 64 bits. */
extern int dvs_wide_accept;
/* Item B2: split a wide var used only through limb-local selects into narrow
 * limb vars. On by default; 0 turns it off (tests). */
extern int dvs_wide_split;

/** Write one bound of a tier-2 variable (no trail entry): `is_lb` selects
 *  lo or hi. Used by backtrack and by conflict-analysis rewinds. */
void dvs_var_set_wide(dvs_ctx_t *ctx, const Variable *v, int is_lb,
                      const uint64_t *val);

/** A copy of the WideBoundsN at pool offset `off`: the new offset, or
 *  EXPR_NULL when the pool is full. */
uint32_t dvs_wide_clone(dvs_ctx_t *ctx, uint32_t off);

/** Copy the WideBoundsN at `src` over the one at `dst` (same width). */
void dvs_wide_copy(dvs_ctx_t *ctx, uint32_t dst, uint32_t src);

#ifdef __cplusplus
}
#endif

#endif /* DVS_WIDE_H */
