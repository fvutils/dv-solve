#include <stdint.h>
#include <string.h>
#include <stdlib.h>
#include "dvs_kb.h"
#include "dvs_numth.h"
#include "dvs_propagator.h"
#include "dvs_ctx.h"
#include "dvs_lcg.h"
#include "dvs_explain.h"
#include "dvs_i128.h"
#include "dvs_linprobe.h"
#include "dvs_diffcycle.h"
#include "dvs_relate.h"
#include "dvs_wide.h"

/* ------------------------------------------------------------------ */
/* Helpers                                                             */
/* ------------------------------------------------------------------ */

#define PROP_WS(p) ((PropWatchSect *)((char *)(p) + sizeof(Propagator)))


/* ------------------------------------------------------------------ *
 * Overflow-safe interval arithmetic for the width-64 bounds templates.
 *
 * The _32 templates compute their intervals in int64 over int32-tier operands,
 * so nothing can overflow and a negative intermediate (a sum propagator's
 * `r.lo - b.hi`, say) is correctly read as "below the domain" by the sign-aware
 * var_b_* comparators. Neither holds at width 64:
 *
 *   - `a.hi + b.hi` on two int64 bounds is signed overflow, which is undefined
 *     behaviour and in practice wraps to a small or negative number;
 *   - an UNSIGNED width-64 variable stores its bounds as uint64 BIT PATTERNS,
 *     so var_b_lt compares them unsigned (dvs_ctx.h) -- and a negative
 *     intermediate like -1 is then read as 2^64-1, i.e. a bound above every
 *     value in the domain, which empties it.
 *
 * Either one fabricates a conflict on a satisfiable problem, and a fabricated
 * conflict at width 64 reads to a user as "my constraints contradict each
 * other". The rule below is the conservative one: SKIPPING a tightening is
 * always sound -- it costs propagation, and the search still has to satisfy
 * the constraint some other way -- so anything the int64 arithmetic cannot be
 * trusted to have computed is simply not applied.
 * ------------------------------------------------------------------ */

/** Does this variable's stored bound denote a value outside int64?
 *
 * True only for an unsigned variable of width >= 64 holding a pattern at or
 * above 2^63. Signed interval arithmetic on such a bound is meaningless. */
static inline int _bound_beyond_i64(const Variable *v, int64_t b) {
    return !(v->flags & VAR_SIGNED) && v->width >= 64 && b < 0;
}

/* Exact values of width-64 bounds, for FEASIBILITY checks.
 *
 * Declining a tightening (above) is sound only while something still enforces
 * the relation. For r = a + b nothing else does: once a and b are fixed with a
 * true sum outside int64, every tightening of r is declined and search is free
 * to pick any r -- a model that violates the constraint, reported as DVS_SOLVE_OK.
 * The check below closes that: it compares the operand sum interval against r
 * in exact arithmetic and reports a conflict when they cannot meet. A conflict
 * computed this way is never fabricated, because nothing is rounded.
 *
 * A bound's true value lies in [-2^63, 2^64), and a sum of two in
 * [-2^64, 2^65), so a 128-bit two's-complement pair holds every case. Kept as
 * a struct rather than __int128 for MSVC. */
typedef struct { int64_t hi; uint64_t lo; } DvsI128;

static inline DvsI128 _true_bound(const Variable *v, int64_t b) {
    DvsI128 r;
    r.lo = (uint64_t)b;
    r.hi = (_bound_beyond_i64(v, b) || b >= 0) ? 0 : -1;
    return r;
}

static inline DvsI128 _i128_add(DvsI128 a, DvsI128 b) {
    DvsI128 r;
    r.lo = a.lo + b.lo;
    r.hi = (int64_t)((uint64_t)a.hi + (uint64_t)b.hi + (r.lo < a.lo ? 1u : 0u));
    return r;
}

/** a < b */
static inline int _i128_lt(DvsI128 a, DvsI128 b) {
    return a.hi != b.hi ? a.hi < b.hi : a.lo < b.lo;
}

/** Can `v` be stored as a bound of `t` and mean what it says? */
static inline int _bound_in_repr(const Variable *t, int64_t v) {
    if (t->flags & VAR_SIGNED)
        return v >= var_repr_min(t) && v <= var_repr_max(t);
    if (v < 0) return 0;                 /* negative: below an unsigned domain */
    if (t->width >= 64) return 1;        /* every non-negative int64 fits */
    return v <= var_repr_max(t);
}

/** a + b, reporting whether the true sum fits int64. @return 1 if it does. */
static inline int _i64_add_chk(int64_t a, int64_t b, int64_t *out) {
#if defined(__GNUC__) || defined(__clang__)
    return !__builtin_add_overflow(a, b, out);
#else
    if ((b > 0 && a > INT64_MAX - b) || (b < 0 && a < INT64_MIN - b)) return 0;
    *out = a + b;
    return 1;
#endif
}

/** a - b, reporting whether the true difference fits int64. */
static inline int _i64_sub_chk(int64_t a, int64_t b, int64_t *out) {
#if defined(__GNUC__) || defined(__clang__)
    return !__builtin_sub_overflow(a, b, out);
#else
    if ((b < 0 && a > INT64_MAX + b) || (b > 0 && a < INT64_MIN + b)) return 0;
    *out = a - b;
    return 1;
#endif
}

/** Apply a computed lower bound, or decline if it cannot be trusted.
 *  `ok` is the success flag from the _i64_*_chk that produced `v`. */
static inline PropResult _tighten_lb_safe(dvs_ctx_t *ctx, uint32_t vid,
                                           int64_t v, int ok) {
    if (!ok) return PROP_OK;
    if (!_bound_in_repr(&ctx->vars[vid], v)) return PROP_OK;
    return ctx_tighten_lb64(ctx, vid, v);
}

/** Apply a computed upper bound, or decline if it cannot be trusted. */
static inline PropResult _tighten_ub_safe(dvs_ctx_t *ctx, uint32_t vid,
                                           int64_t v, int ok) {
    if (!ok) return PROP_OK;
    if (!_bound_in_repr(&ctx->vars[vid], v)) return PROP_OK;
    return ctx_tighten_ub64(ctx, vid, v);
}

static int32_t i32_min(int32_t a, int32_t b) { return a < b ? a : b; }
static int32_t i32_max(int32_t a, int32_t b) { return a > b ? a : b; }
static int64_t i64_min(int64_t a, int64_t b) { return a < b ? a : b; }
static int64_t i64_max(int64_t a, int64_t b) { return a > b ? a : b; }

/* SystemVerilog (truncated) signed division / remainder. b must be != 0.
 *   q = trunc(a/b)        (truncate toward zero, NOT floor)
 *   r = a - b*q           (remainder takes the sign of the dividend a)
 * C99's '/' and '%' already truncate toward zero and give r the sign of a,
 * so these are thin wrappers that exist to document intent and to keep the
 * propagator/validator semantics provably identical.
 *
 * b == -1 is special-cased: INT64_MIN / -1 (and INT64_MIN % -1) traps with
 * SIGFPE on x86 -- a signed 64-bit variable whose domain reaches INT64_MIN,
 * divided by -1, crashed the whole process. The quotient 2^63 is not
 * representable; it wraps to INT64_MIN (the 64-bit 2's-complement result),
 * and the remainder is always 0. */
static int64_t sv_sdiv64(int64_t a, int64_t b) {
    if (b == -1) return (int64_t)(0u - (uint64_t)a);
    return a / b;
}
static int64_t sv_smod64(int64_t a, int64_t b) {
    if (b == -1) return 0;
    return a % b;
}

/* Wrap a value into a w-bit 2's-complement signed domain. Used for the one
 * overflowing signed-division case (INT_MIN / -1), where the true quotient
 * exceeds the result width and SV truncates it back into range. */
static int64_t sv_wrap_signed(int64_t v, uint32_t w) {
    if (w == 0 || w >= 64) return v;
    uint64_t m = ((uint64_t)1 << w) - 1;
    uint64_t u = (uint64_t)v & m;
    if (u & ((uint64_t)1 << (w - 1))) u |= ~m;
    return (int64_t)u;
}

/* Does signed value v fit in a w-bit signed domain (no truncation)? */
static int sv_fits_signed(int64_t v, uint32_t w) {
    if (w == 0 || w >= 64) return 1;
    int64_t lo = -((int64_t)1 << (w - 1));
    int64_t hi =  ((int64_t)1 << (w - 1)) - 1;
    return v >= lo && v <= hi;
}

/* ------------------------------------------------------------------ */
/* Common constructor helpers                                          */
/* ------------------------------------------------------------------ */

/* Register this propagator into the watcher chain for var_id at slot i. */
static void _register_watcher(dvs_ctx_t *ctx, uint32_t prop_ref,
                               uint32_t var_id, uint32_t slot) {
    PropWatchSect *ws = PROP_WS(
        (Propagator *)dvs_spool_ptr(&ctx->pool, prop_ref));
    ws->next_watchers[slot]     = ctx->watcher_heads[var_id];
    ctx->watcher_heads[var_id]  = prop_ref;
}

/* Allocate a propagator block of `size` bytes from the static pool,
   fill the header fields, fill the PropWatchSect, and enqueue it.
   Returns pool offset or EXPR_NULL. */
static uint32_t _alloc_prop(dvs_ctx_t *ctx,
                             PropResult (*fire)(Propagator *, dvs_ctx_t *),
                             uint8_t priority,
                             uint32_t n_watches, const uint32_t *var_ids,
                             uint32_t total_bytes) {
    if (dvs_ctx_room_prop(ctx) != 0) return EXPR_NULL;  /* prop_refs slot */
    uint32_t ref = dvs_spool_alloc(&ctx->pool, total_bytes, 8u);
    if (ref == EXPR_NULL) return EXPR_NULL;

    Propagator *p    = (Propagator *)dvs_spool_ptr(&ctx->pool, ref);
    memset(p, 0, total_bytes);

    p->fire       = fire;
    p->queue_next = EXPR_NULL;
    p->prop_id    = ctx->n_props++;
    p->priority   = priority;
    p->flags      = 0;

    PropWatchSect *ws = PROP_WS(p);
    ws->n_watches = n_watches;
    for (uint32_t i = 0; i < n_watches; i++) {
        ws->var_ids[i]      = var_ids[i];
        ws->next_watchers[i] = EXPR_NULL;
    }
    for (uint32_t i = 0; i < n_watches; i++) {
        _register_watcher(ctx, ref, var_ids[i], i);
    }

    prop_enqueue(ctx, ref);

    /* Record prop ref for checkpoint/restore */
    if (ctx->prop_refs && p->prop_id < ctx->n_prop_refs_capacity)
        ctx->prop_refs[p->prop_id] = ref;

    return ref;
}

/* ------------------------------------------------------------------ */
/* BoundsLE_32:  x ≤ y                                                */
/*   ws.var_ids[0] = x, ws.var_ids[1] = y                            */
/* ------------------------------------------------------------------ */

static PropResult _fire_bounds_le_32(Propagator *self, dvs_ctx_t *ctx) {
    PropWatchSect *ws  = PROP_WS(self);
    uint32_t       xid = ws->var_ids[0];
    uint32_t       yid = ws->var_ids[1];
    Variable      *x   = &ctx->vars[xid];
    Variable      *y   = &ctx->vars[yid];

    PropResult r;
    if ((r = ctx_tighten_ub32(ctx, xid, y->hi)) != PROP_OK) return r;
    if ((r = ctx_tighten_lb32(ctx, yid, x->lo)) != PROP_OK) return r;

    if (x->hi <= y->lo) return PROP_ENTAILED;
    return PROP_OK;
}

uint32_t prop_add_bounds_le_32(dvs_ctx_t *ctx, uint32_t x_id, uint32_t y_id,
                                uint8_t priority) {
    uint32_t ids[2] = { x_id, y_id };
    return _alloc_prop(ctx, _fire_bounds_le_32, priority, 2, ids,
                       sizeof(BoundsLE_32_t));
}

/* ------------------------------------------------------------------ */
/* BoundsLT_32:  x < y                                                */
/* ------------------------------------------------------------------ */

static PropResult _fire_bounds_lt_32(Propagator *self, dvs_ctx_t *ctx) {
    PropWatchSect *ws  = PROP_WS(self);
    uint32_t       xid = ws->var_ids[0];
    uint32_t       yid = ws->var_ids[1];
    /* x < x has no solution. Left to the bound updates it climbs one value
     * per round, which at 31+ bits never ends and exhausts memory (B61). */
    if (xid == yid) return PROP_CONFLICT;
    Variable      *x   = &ctx->vars[xid];
    Variable      *y   = &ctx->vars[yid];

    PropResult r;
    /* x < INT32_MIN / INT32_MAX < y are unsatisfiable; `y->hi - 1` and
     * `x->lo + 1` would wrap to a no-op bound instead of failing. */
    if (y->hi == INT32_MIN || x->lo == INT32_MAX) return PROP_CONFLICT;
    if ((r = ctx_tighten_ub32(ctx, xid, y->hi - 1)) != PROP_OK) return r;
    if ((r = ctx_tighten_lb32(ctx, yid, x->lo + 1)) != PROP_OK) return r;

    if (x->hi < y->lo) return PROP_ENTAILED;
    return PROP_OK;
}

uint32_t prop_add_bounds_lt_32(dvs_ctx_t *ctx, uint32_t x_id, uint32_t y_id,
                                uint8_t priority) {
    uint32_t ids[2] = { x_id, y_id };
    return _alloc_prop(ctx, _fire_bounds_lt_32, priority, 2, ids,
                       sizeof(BoundsLT_32_t));
}

/* ------------------------------------------------------------------ */
/* BoundsEQ_32:  x == y                                               */
/* ------------------------------------------------------------------ */

static PropResult _fire_bounds_eq_32(Propagator *self, dvs_ctx_t *ctx) {
    PropWatchSect *ws  = PROP_WS(self);
    uint32_t       xid = ws->var_ids[0];
    uint32_t       yid = ws->var_ids[1];
    Variable      *x   = &ctx->vars[xid];
    Variable      *y   = &ctx->vars[yid];

    PropResult r;
    int32_t lo = i32_max(x->lo, y->lo);
    int32_t hi = i32_min(x->hi, y->hi);
    if (lo > hi) return PROP_CONFLICT;

    if ((r = ctx_tighten_lb32(ctx, xid, lo)) != PROP_OK) return r;
    if ((r = ctx_tighten_ub32(ctx, xid, hi)) != PROP_OK) return r;
    if ((r = ctx_tighten_lb32(ctx, yid, lo)) != PROP_OK) return r;
    if ((r = ctx_tighten_ub32(ctx, yid, hi)) != PROP_OK) return r;

    if (x->lo == x->hi && y->lo == y->hi) return PROP_ENTAILED;
    return PROP_OK;
}

uint32_t prop_add_bounds_eq_32(dvs_ctx_t *ctx, uint32_t x_id, uint32_t y_id,
                                uint8_t priority) {
    uint32_t ids[2] = { x_id, y_id };
    return _alloc_prop(ctx, _fire_bounds_eq_32, priority, 2, ids,
                       sizeof(BoundsEQ_32_t));
}

/* ------------------------------------------------------------------ */
/* BoundsNE_32:  x != y  (singleton-only propagation)                */
/* ------------------------------------------------------------------ */

static PropResult _fire_bounds_ne_32(Propagator *self, dvs_ctx_t *ctx) {
    PropWatchSect *ws  = PROP_WS(self);
    uint32_t       xid = ws->var_ids[0];
    uint32_t       yid = ws->var_ids[1];
    if (xid == yid) return PROP_CONFLICT;   /* x != x: see _fire_bounds_lt_32 */
    Variable      *x   = &ctx->vars[xid];
    Variable      *y   = &ctx->vars[yid];

    PropResult r;
    /* `v + 1` / `v - 1` overflow at the int32 extremes: excluding INT32_MAX
     * from the bottom of a domain computed a new lower bound of INT32_MIN, a
     * no-op, so `y != INT32_MAX` with y pinned to INT32_MAX was accepted (a
     * wrong sat). A domain whose lo is INT32_MAX (or hi is INT32_MIN) is the
     * singleton {v}, so excluding v empties it. */
    /* if x is singleton, remove from y */
    if (x->lo == x->hi) {
        int32_t v = x->lo;
        if (y->lo == v) {
            if (v == INT32_MAX) return PROP_CONFLICT;
            if ((r = ctx_tighten_lb32(ctx, yid, v + 1)) != PROP_OK) return r;
        } else if (y->hi == v) {
            if (v == INT32_MIN) return PROP_CONFLICT;
            if ((r = ctx_tighten_ub32(ctx, yid, v - 1)) != PROP_OK) return r;
        }
    }
    /* if y is singleton, remove from x */
    if (y->lo == y->hi) {
        int32_t v = y->lo;
        if (x->lo == v) {
            if (v == INT32_MAX) return PROP_CONFLICT;
            if ((r = ctx_tighten_lb32(ctx, xid, v + 1)) != PROP_OK) return r;
        } else if (x->hi == v) {
            if (v == INT32_MIN) return PROP_CONFLICT;
            if ((r = ctx_tighten_ub32(ctx, xid, v - 1)) != PROP_OK) return r;
        }
    }
    /* entailed if domains don't overlap */
    if (x->hi < y->lo || y->hi < x->lo) return PROP_ENTAILED;
    return PROP_OK;
}

uint32_t prop_add_bounds_ne_32(dvs_ctx_t *ctx, uint32_t x_id, uint32_t y_id,
                                uint8_t priority) {
    /* Auto-promote when either side is tier-1: the 32-bit fire reads the int32
     * lo/hi fields, which are 0/0 on a tier-1 var -- it then saw `x != 0` over
     * a 64-bit x as a fixed 0 == 0 and reported a conflict (wrong unsat). Same
     * choke-point approach as prop_add_reification_32. */
    if (!VAR_IS_TIER0(ctx->vars[x_id].flags) ||
        !VAR_IS_TIER0(ctx->vars[y_id].flags))
        return prop_add_bounds_ne_64(ctx, x_id, y_id, priority);
    uint32_t ids[2] = { x_id, y_id };
    return _alloc_prop(ctx, _fire_bounds_ne_32, priority, 2, ids,
                       sizeof(BoundsNE_32_t));
}

/* ------------------------------------------------------------------ */
/* BoundsAdd_32:  r = a + b                                           */
/*   var_ids[0]=r, var_ids[1]=a, var_ids[2]=b                        */
/* ------------------------------------------------------------------ */

static PropResult _fire_bounds_add_32(Propagator *self, dvs_ctx_t *ctx) {
    PropWatchSect *ws  = PROP_WS(self);
    uint32_t       rid = ws->var_ids[0];
    uint32_t       aid = ws->var_ids[1];
    uint32_t       bid = ws->var_ids[2];
    Variable      *r   = &ctx->vars[rid];
    Variable      *a   = &ctx->vars[aid];
    Variable      *b   = &ctx->vars[bid];

    PropResult res;
    /* Use 64-bit intermediate arithmetic to avoid int32 overflow when
     * summing large unsigned 32-bit bounds (e.g. 0x7FFFFFFF + 0x02000000). */
    int64_t alo = a->lo, ahi = a->hi, blo = b->lo, bhi = b->hi;
    int64_t rlo = r->lo, rhi = r->hi;

    /* r in [a.lo+b.lo, a.hi+b.hi], clamped to int32 range */
    int64_t fwd_lo = alo + blo;
    int64_t fwd_hi = ahi + bhi;
    if (fwd_lo > INT32_MAX) fwd_lo = INT32_MAX;
    if (fwd_lo < INT32_MIN) fwd_lo = INT32_MIN;
    if (fwd_hi > INT32_MAX) fwd_hi = INT32_MAX;
    if (fwd_hi < INT32_MIN) fwd_hi = INT32_MIN;
    if ((res = ctx_tighten_lb32(ctx, rid, (int32_t)fwd_lo)) != PROP_OK) return res;
    if ((res = ctx_tighten_ub32(ctx, rid, (int32_t)fwd_hi)) != PROP_OK) return res;

    /* Re-read r bounds after possible tightening */
    rlo = r->lo; rhi = r->hi;

    /* a in [r.lo-b.hi, r.hi-b.lo] */
    int64_t a_new_lo = rlo - bhi;
    int64_t a_new_hi = rhi - blo;
    if (a_new_lo < INT32_MIN) a_new_lo = INT32_MIN;
    if (a_new_hi > INT32_MAX) a_new_hi = INT32_MAX;
    if ((res = ctx_tighten_lb32(ctx, aid, (int32_t)a_new_lo)) != PROP_OK) return res;
    if ((res = ctx_tighten_ub32(ctx, aid, (int32_t)a_new_hi)) != PROP_OK) return res;

    /* b in [r.lo-a.hi, r.hi-a.lo] */
    alo = a->lo; ahi = a->hi;  /* re-read after tightening */
    int64_t b_new_lo = rlo - ahi;
    int64_t b_new_hi = rhi - alo;
    if (b_new_lo < INT32_MIN) b_new_lo = INT32_MIN;
    if (b_new_hi > INT32_MAX) b_new_hi = INT32_MAX;
    if ((res = ctx_tighten_lb32(ctx, bid, (int32_t)b_new_lo)) != PROP_OK) return res;
    if ((res = ctx_tighten_ub32(ctx, bid, (int32_t)b_new_hi)) != PROP_OK) return res;

    if (r->lo == r->hi && a->lo == a->hi && b->lo == b->hi) return PROP_ENTAILED;
    return PROP_OK;
}

uint32_t prop_add_bounds_add_32(dvs_ctx_t *ctx, uint32_t r_id, uint32_t a_id,
                                  uint32_t b_id, uint8_t priority) {
    uint32_t ids[3] = { r_id, a_id, b_id };
    return _alloc_prop(ctx, _fire_bounds_add_32, priority, 3, ids,
                       sizeof(BoundsAdd_32_t));
}

/* ------------------------------------------------------------------ */
/* BoundsMul_32:  r = a * b  (conservative: only when one is fixed)  */
/* ------------------------------------------------------------------ */

static PropResult _fire_bounds_mul_32(Propagator *self, dvs_ctx_t *ctx) {
    PropWatchSect *ws  = PROP_WS(self);
    uint32_t       rid = ws->var_ids[0];
    uint32_t       aid = ws->var_ids[1];
    uint32_t       bid = ws->var_ids[2];
    Variable      *r   = &ctx->vars[rid];
    Variable      *a   = &ctx->vars[aid];
    Variable      *b   = &ctx->vars[bid];

    PropResult res;
    /* A zero factor makes the product zero. Without this, a == b == 0 left r
     * untouched and r=1 was accepted (found by test_prop_exhaustive). */
    if ((a->lo == 0 && a->hi == 0) || (b->lo == 0 && b->hi == 0)) {
        if ((res = ctx_tighten_lb32(ctx, rid, 0)) != PROP_OK) return res;
        return ctx_tighten_ub32(ctx, rid, 0);
    }
    if (a->lo == a->hi) {
        int32_t k = a->lo;
        if (k > 0) {
            if ((res = ctx_tighten_lb32(ctx, rid, k * b->lo)) != PROP_OK) return res;
            if ((res = ctx_tighten_ub32(ctx, rid, k * b->hi)) != PROP_OK) return res;
            /* Backward: b = r / k */
            if ((res = ctx_tighten_lb32(ctx, bid, r->lo / k)) != PROP_OK) return res;
            if ((res = ctx_tighten_ub32(ctx, bid, r->hi / k)) != PROP_OK) return res;
        } else if (k < 0) {
            if ((res = ctx_tighten_lb32(ctx, rid, k * b->hi)) != PROP_OK) return res;
            if ((res = ctx_tighten_ub32(ctx, rid, k * b->lo)) != PROP_OK) return res;
            /* Backward: b = r / k (reversed due to negative k) */
            if ((res = ctx_tighten_lb32(ctx, bid, r->hi / k)) != PROP_OK) return res;
            if ((res = ctx_tighten_ub32(ctx, bid, r->lo / k)) != PROP_OK) return res;
        }
    }
    if (b->lo == b->hi) {
        int32_t k = b->lo;
        if (k > 0) {
            if ((res = ctx_tighten_lb32(ctx, rid, a->lo * k)) != PROP_OK) return res;
            if ((res = ctx_tighten_ub32(ctx, rid, a->hi * k)) != PROP_OK) return res;
            /* Backward: a = r / k */
            if ((res = ctx_tighten_lb32(ctx, aid, r->lo / k)) != PROP_OK) return res;
            if ((res = ctx_tighten_ub32(ctx, aid, r->hi / k)) != PROP_OK) return res;
        } else if (k < 0) {
            if ((res = ctx_tighten_lb32(ctx, rid, a->hi * k)) != PROP_OK) return res;
            if ((res = ctx_tighten_ub32(ctx, rid, a->lo * k)) != PROP_OK) return res;
            /* Backward: a = r / k (reversed due to negative k) */
            if ((res = ctx_tighten_lb32(ctx, aid, r->hi / k)) != PROP_OK) return res;
            if ((res = ctx_tighten_ub32(ctx, aid, r->lo / k)) != PROP_OK) return res;
        }
    }
    return PROP_OK;
}

uint32_t prop_add_bounds_mul_32(dvs_ctx_t *ctx, uint32_t r_id, uint32_t a_id,
                                  uint32_t b_id, uint8_t priority) {
    uint32_t ids[3] = { r_id, a_id, b_id };
    return _alloc_prop(ctx, _fire_bounds_mul_32, priority, 3, ids,
                       sizeof(BoundsMul_32_t));
}

/* ------------------------------------------------------------------ */
/* BoundsDiv_32:  r = a / b  (conservative, b > 0)                   */
/* ------------------------------------------------------------------ */

static PropResult _fire_bounds_div_32(Propagator *self, dvs_ctx_t *ctx) {
    PropWatchSect *ws  = PROP_WS(self);
    uint32_t       rid = ws->var_ids[0];
    uint32_t       aid = ws->var_ids[1];
    uint32_t       bid = ws->var_ids[2];
    Variable      *r   = &ctx->vars[rid];
    Variable      *a   = &ctx->vars[aid];
    Variable      *b   = &ctx->vars[bid];

    /* Division is TRUNCATING on integer values. The unsigned path below is
     * only a faster special case for non-negative operands, so the signed
     * path must be taken whenever ANY operand is signed -- keying it off the
     * result var alone sent a signed dividend through the unsigned path when
     * the result was a compile-time pin var (`(x / 3) == c`). */
    int signed_op = ((r->flags | a->flags | b->flags) & VAR_SIGNED) != 0;

    PropResult res;
    if (signed_op) {
        /* SV-truncated signed division. var_lo64/hi64 return signed values
         * for signed vars. Divisor may be a negative singleton. */
        int64_t blo = var_lo64(ctx, b);
        int64_t bhi = var_hi64(ctx, b);
        if (blo != bhi && blo > 0) {
            /* All-positive divisor range: SV trunc-division (see 64-bit). */
            int64_t alo = var_lo64(ctx, a);
            int64_t ahi = var_hi64(ctx, a);
            int64_t rhi = sv_sdiv64(ahi, ahi >= 0 ? blo : bhi);
            int64_t rlo = sv_sdiv64(alo, alo <  0 ? blo : bhi);
            if ((res = ctx_tighten_lb32(ctx, rid, (int32_t)rlo)) != PROP_OK) return res;
            if ((res = ctx_tighten_ub32(ctx, rid, (int32_t)rhi)) != PROP_OK) return res;
            return PROP_OK;
        }
        if (blo == bhi && blo != 0) {
            uint32_t w   = r->width;
            int64_t k   = blo;
            int64_t alo = var_lo64(ctx, a);
            int64_t ahi = var_hi64(ctx, a);
            if (alo == ahi) {
                /* Exact: a singleton too. Wrap covers INT_MIN/-1 overflow. */
                int64_t q = sv_wrap_signed(sv_sdiv64(alo, k), w);
                if ((res = ctx_tighten_lb32(ctx, rid, (int32_t)q)) != PROP_OK) return res;
                if ((res = ctx_tighten_ub32(ctx, rid, (int32_t)q)) != PROP_OK) return res;
            } else {
                /* trunc-toward-zero division is monotonic in the dividend for
                 * a fixed divisor, so the extreme quotients occur at the
                 * dividend endpoints. If either endpoint overflows the result
                 * width (only k==-1 with a==INT_MIN), the wrapped result set
                 * is non-interval -> propagate weakly (SOUND: skip). */
                int64_t q0 = sv_sdiv64(alo, k);
                int64_t q1 = sv_sdiv64(ahi, k);
                if (sv_fits_signed(q0, w) && sv_fits_signed(q1, w)) {
                    int64_t rlo = i64_min(q0, q1);
                    int64_t rhi = i64_max(q0, q1);
                    if ((res = ctx_tighten_lb32(ctx, rid, (int32_t)rlo)) != PROP_OK) return res;
                    if ((res = ctx_tighten_ub32(ctx, rid, (int32_t)rhi)) != PROP_OK) return res;
                }
            }
        }
        return PROP_OK;
    }

    /* Unsigned: floor division, positive divisor only (unchanged). */
    if (b->lo == b->hi && b->lo > 0) {
        int32_t k = b->lo;
        /* integer division: floor(a.lo/k) .. floor(a.hi/k) */
        int32_t rlo = a->lo / k;
        int32_t rhi = a->hi / k;
        if (rlo > rhi) { int32_t t = rlo; rlo = rhi; rhi = t; }
        if ((res = ctx_tighten_lb32(ctx, rid, rlo)) != PROP_OK) return res;
        if ((res = ctx_tighten_ub32(ctx, rid, rhi)) != PROP_OK) return res;
    }
    (void)aid; (void)bid;
    return PROP_OK;
}

uint32_t prop_add_bounds_div_32(dvs_ctx_t *ctx, uint32_t r_id, uint32_t a_id,
                                  uint32_t b_id, uint8_t priority) {
    uint32_t ids[3] = { r_id, a_id, b_id };
    return _alloc_prop(ctx, _fire_bounds_div_32, priority, 3, ids,
                       sizeof(BoundsDiv_32_t));
}

/* ------------------------------------------------------------------ */
/* BoundsMod_32:  r = a % b  (conservative, b > 0)                   */
/* ------------------------------------------------------------------ */

static PropResult _fire_bounds_mod_32(Propagator *self, dvs_ctx_t *ctx) {
    PropWatchSect *ws  = PROP_WS(self);
    uint32_t       rid = ws->var_ids[0];
    uint32_t       aid = ws->var_ids[1];
    uint32_t       bid = ws->var_ids[2];
    Variable      *r   = &ctx->vars[rid];
    Variable      *a   = &ctx->vars[aid];
    Variable      *b   = &ctx->vars[bid];

    /* Signed (truncating, sign-of-dividend) remainder whenever ANY operand is
     * signed. Keying this off the result var alone was a wrong-answer bug:
     * `(x % 3) == -2` over a signed x pins the result to an unsigned compile-
     * time var, the unsigned path then computed the FLOORED remainder
     * (-8 % 3 -> 1 instead of -2), and the solve returned unsat for -2 and sat
     * for 1. */
    int signed_op = ((r->flags | a->flags | b->flags) & VAR_SIGNED) != 0;

    PropResult res;

    if (signed_op) {
        /* SV remainder: r = a % b, takes the SIGN OF THE DIVIDEND a, valid
         * for negative divisors. |r| < |b|. We propagate exactly only when
         * a (and b) are singletons; otherwise we keep a SOUND but weak
         * r-range bound and leave the rest to search + the EQ relation.  */
        int64_t alo = var_lo64(ctx, a);
        int64_t ahi = var_hi64(ctx, a);
        int64_t blo = var_lo64(ctx, b);
        int64_t bhi = var_hi64(ctx, b);

        /* Forward: |r| <= |b|-1. With b a nonzero singleton, the sign of r
         * is constrained by the sign range of a:
         *   a >= 0 over its whole range -> r in [0, |b|-1]
         *   a <= 0 over its whole range -> r in [-(|b|-1), 0]
         *   mixed -> r in [-(|b|-1), |b|-1]                                */
        if (blo == bhi && blo != 0) {
            int64_t absb = blo < 0 ? -blo : blo;
            int64_t r_lo = (alo >= 0) ? 0 : -(absb - 1);
            int64_t r_hi = (ahi <= 0) ? 0 :  (absb - 1);
            if ((res = ctx_tighten_lb32(ctx, rid, (int32_t)r_lo)) != PROP_OK) return res;
            if ((res = ctx_tighten_ub32(ctx, rid, (int32_t)r_hi)) != PROP_OK) return res;
        }

        /* Forward: singleton a and b -> compute r exactly. */
        if (alo == ahi && blo == bhi && blo != 0) {
            int32_t val = (int32_t)sv_smod64(alo, blo);
            if ((res = ctx_tighten_lb32(ctx, rid, val)) != PROP_OK) return res;
            if ((res = ctx_tighten_ub32(ctx, rid, val)) != PROP_OK) return res;
        }
        return PROP_OK;
    }

    /* ---- Unsigned path (unchanged): non-negative remainder, b > 0. ---- */

    /* Forward: tighten r range */
    if (b->lo == b->hi && b->lo > 0) {
        int32_t k = b->lo;
        if ((res = ctx_tighten_lb32(ctx, rid, 0))     != PROP_OK) return res;
        if ((res = ctx_tighten_ub32(ctx, rid, k - 1)) != PROP_OK) return res;
    }

    /* Forward: singleton a and b -> compute r exactly */
    if (a->lo == a->hi && b->lo == b->hi && b->lo > 0) {
        int32_t val = a->lo % b->lo;
        if (val < 0) val += b->lo;
        if ((res = ctx_tighten_lb32(ctx, rid, val)) != PROP_OK) return res;
        if ((res = ctx_tighten_ub32(ctx, rid, val)) != PROP_OK) return res;
    }

    /* Backward: r and b singletons -> constrain a */
    r = &ctx->vars[rid]; a = &ctx->vars[aid]; b = &ctx->vars[bid];
    if (r->lo == r->hi && b->lo == b->hi && b->lo > 0) {
        int32_t r_val = r->lo;
        int32_t b_val = b->lo;
        int32_t cur_lo = a->lo;
        int32_t cur_hi = a->hi;

        int32_t rem = cur_lo % b_val;
        if (rem < 0) rem += b_val;
        int32_t new_lo = cur_lo + (int32_t)(((int64_t)r_val - rem + b_val) % b_val);
        if (new_lo > cur_hi) return PROP_CONFLICT;
        if ((res = ctx_tighten_lb32(ctx, aid, new_lo)) != PROP_OK) return res;

        rem = cur_hi % b_val;
        if (rem < 0) rem += b_val;
        int32_t new_hi = cur_hi - (int32_t)(((int64_t)rem - r_val + b_val) % b_val);
        if (new_hi < new_lo) return PROP_CONFLICT;
        if ((res = ctx_tighten_ub32(ctx, aid, new_hi)) != PROP_OK) return res;
    }

    return PROP_OK;
}

/* Record `r == a % b` for the value picker when b is a positive constant
 * and nothing is signed (see DvsModLink). */
static void _note_mod_link(dvs_ctx_t *ctx, uint32_t ref, uint32_t r_id,
                           uint32_t a_id, uint32_t b_id) {
    if (ref == EXPR_NULL) return;
    const Variable *r = &ctx->vars[r_id], *a = &ctx->vars[a_id], *b = &ctx->vars[b_id];
    if ((r->flags | a->flags | b->flags) & VAR_SIGNED) return;
    int64_t blo = var_lo64(ctx, b), bhi = var_hi64(ctx, b);
    if (blo != bhi || blo <= 1) return;
    if (ctx->n_mod_links == ctx->mod_links_cap) {
        uint32_t cap = ctx->mod_links_cap ? 2 * ctx->mod_links_cap : 8;
        DvsModLink *m = (DvsModLink *)dvs_ctx_resize(ctx, ctx->mod_links,
                                                     ctx->mod_links_cap * sizeof(DvsModLink),
                                                     cap * sizeof(DvsModLink));
        if (!m) return;
        ctx->mod_links = m;
        ctx->mod_links_cap = cap;
    }
    ctx->mod_links[ctx->n_mod_links++] =
        (DvsModLink){ .a = a_id, .r = r_id, .prop = ctx->n_props - 1, .b = blo };
}

uint32_t prop_add_bounds_mod_32(dvs_ctx_t *ctx, uint32_t r_id, uint32_t a_id,
                                  uint32_t b_id, uint8_t priority) {
    uint32_t ids[3] = { r_id, a_id, b_id };
    uint32_t ref = _alloc_prop(ctx, _fire_bounds_mod_32, priority, 3, ids,
                               sizeof(BoundsMod_32_t));
    _note_mod_link(ctx, ref, r_id, a_id, b_id);
    return ref;
}

/* ------------------------------------------------------------------ */
/* UnaryNeg_32:  r = -a                                               */
/* ------------------------------------------------------------------ */

static PropResult _fire_unary_neg_32(Propagator *self, dvs_ctx_t *ctx) {
    PropWatchSect *ws  = PROP_WS(self);
    uint32_t       rid = ws->var_ids[0];
    uint32_t       aid = ws->var_ids[1];
    Variable      *r   = &ctx->vars[rid];
    Variable      *a   = &ctx->vars[aid];

    PropResult res;
    if ((res = ctx_tighten_lb32(ctx, rid, -a->hi)) != PROP_OK) return res;
    if ((res = ctx_tighten_ub32(ctx, rid, -a->lo)) != PROP_OK) return res;
    if ((res = ctx_tighten_lb32(ctx, aid, -r->hi)) != PROP_OK) return res;
    if ((res = ctx_tighten_ub32(ctx, aid, -r->lo)) != PROP_OK) return res;

    if (r->lo == r->hi && a->lo == a->hi) return PROP_ENTAILED;
    return PROP_OK;
}

uint32_t prop_add_unary_neg_32(dvs_ctx_t *ctx, uint32_t r_id, uint32_t a_id,
                                uint8_t priority) {
    uint32_t ids[2] = { r_id, a_id };
    return _alloc_prop(ctx, _fire_unary_neg_32, priority, 2, ids,
                       sizeof(UnaryNeg_32_t));
}

/* ------------------------------------------------------------------ */
/* InSet_32:  x ∈ {elems[0], …}                                      */
/* ------------------------------------------------------------------ */

static PropResult _fire_in_set_32(Propagator *self, dvs_ctx_t *ctx) {
    PropWatchSect *ws    = PROP_WS(self);
    uint32_t       xid   = ws->var_ids[0];
    Variable      *x     = &ctx->vars[xid];
    InSet_32_t    *iself = (InSet_32_t *)self;
    int32_t       *elems = (int32_t *)((char *)self + sizeof(InSet_32_t));
    uint32_t       n     = iself->n_elems;

    PropResult res;
    /* Find min/max in set that overlap [x->lo, x->hi] */
    int32_t new_lo = INT32_MAX, new_hi = INT32_MIN;
    for (uint32_t i = 0; i < n; i++) {
        if (elems[i] >= x->lo && elems[i] <= x->hi) {
            if (elems[i] < new_lo) new_lo = elems[i];
            if (elems[i] > new_hi) new_hi = elems[i];
        }
    }
    if (new_lo == INT32_MAX) return PROP_CONFLICT;  /* no valid element */

    if ((res = ctx_tighten_lb32(ctx, xid, new_lo)) != PROP_OK) return res;
    if ((res = ctx_tighten_ub32(ctx, xid, new_hi)) != PROP_OK) return res;
    return PROP_OK;
}

uint32_t prop_add_in_set_32(dvs_ctx_t *ctx, uint32_t x_id,
                              uint32_t n_elems, const int32_t *elems,
                              uint8_t priority) {
    uint32_t ids[1] = { x_id };
    uint32_t sz = (uint32_t)(sizeof(InSet_32_t) + n_elems * sizeof(int32_t));
    uint32_t ref = _alloc_prop(ctx, _fire_in_set_32, priority, 1, ids, sz);
    if (ref == EXPR_NULL) return EXPR_NULL;

    InSet_32_t *p = (InSet_32_t *)dvs_spool_ptr(&ctx->pool, ref);
    p->n_elems = n_elems;
    int32_t   *dst = (int32_t *)((char *)p + sizeof(InSet_32_t));
    memcpy(dst, elems, n_elems * sizeof(int32_t));
    return ref;
}

/* ------------------------------------------------------------------ */
/* Implication_32:  guard → (var ≤/≥ bound)                          */
/*   var_ids[0]=guard, var_ids[1]=var                                 */
/* ------------------------------------------------------------------ */

static PropResult _fire_implication_32(Propagator *self, dvs_ctx_t *ctx) {
    PropWatchSect    *ws    = PROP_WS(self);
    Implication_32_t *iself = (Implication_32_t *)self;
    uint32_t          gid   = ws->var_ids[0];
    uint32_t          vid   = ws->var_ids[1];
    Variable         *g     = &ctx->vars[gid];

    /* guard is definitively false → entailed */
    if (g->hi == 0) return PROP_ENTAILED;

    /* guard is definitively true → enforce bound */
    if (g->lo == 1) {
        PropResult r;
        if (iself->is_ub)
            r = ctx_tighten_ub32(ctx, vid, iself->bound);
        else
            r = ctx_tighten_lb32(ctx, vid, iself->bound);
        return r;
    }
    return PROP_OK;
}

/* Tier-1 (int64) sibling of _fire_implication_32: guard → (var ≤/≥ bound), using
 * the edge-guarded 64-bit tighten so it is sound on fields whose representable max
 * exceeds INT32_MAX (unsigned width 32). */
static PropResult _fire_implication_64(Propagator *self, dvs_ctx_t *ctx) {
    PropWatchSect    *ws    = PROP_WS(self);
    Implication_64_t *iself = (Implication_64_t *)self;
    uint32_t          gid   = ws->var_ids[0];
    uint32_t          vid   = ws->var_ids[1];
    Variable         *g     = &ctx->vars[gid];

    if (g->hi == 0) return PROP_ENTAILED;          /* guard false → entailed */
    if (g->lo == 1) {                              /* guard true → enforce   */
        return iself->is_ub ? ctx_tighten_ub64(ctx, vid, iself->bound)
                            : ctx_tighten_lb64(ctx, vid, iself->bound);
    }
    return PROP_OK;
}

uint32_t prop_add_implication_64(dvs_ctx_t *ctx,
                                   uint32_t guard_id, uint32_t var_id,
                                   int64_t bound, uint8_t is_ub,
                                   uint8_t priority) {
    uint32_t ids[2] = { guard_id, var_id };
    uint32_t ref = _alloc_prop(ctx, _fire_implication_64, priority, 2, ids,
                                sizeof(Implication_64_t));
    if (ref == EXPR_NULL) return EXPR_NULL;

    Implication_64_t *p = (Implication_64_t *)dvs_spool_ptr(&ctx->pool, ref);
    p->bound = bound;
    p->is_ub = is_ub;
    return ref;
}

uint32_t prop_add_implication_32(dvs_ctx_t *ctx,
                                   uint32_t guard_id, uint32_t var_id,
                                   int32_t bound, uint8_t is_ub,
                                   uint8_t priority) {
    /* Auto-promote to the 64-bit propagator when the constrained var is tier-1;
     * the 32-bit fire reads int32 bounds and re-queues forever on such fields. */
    if (!VAR_IS_TIER0(ctx->vars[var_id].flags))
        return prop_add_implication_64(ctx, guard_id, var_id,
                                       (int64_t)bound, is_ub, priority);
    uint32_t ids[2] = { guard_id, var_id };
    uint32_t ref = _alloc_prop(ctx, _fire_implication_32, priority, 2, ids,
                                sizeof(Implication_32_t));
    if (ref == EXPR_NULL) return EXPR_NULL;

    Implication_32_t *p = (Implication_32_t *)dvs_spool_ptr(&ctx->pool, ref);
    p->bound = bound;
    p->is_ub = is_ub;
    return ref;
}

/* ------------------------------------------------------------------ */
/* Reification_32:  guard ↔ (x ≤ y)                                  */
/* ------------------------------------------------------------------ */

static PropResult _fire_reification_32(Propagator *self, dvs_ctx_t *ctx) {
    PropWatchSect *ws  = PROP_WS(self);
    uint32_t       gid = ws->var_ids[0];
    uint32_t       xid = ws->var_ids[1];
    uint32_t       yid = ws->var_ids[2];
    Variable      *g   = &ctx->vars[gid];
    Variable      *x   = &ctx->vars[xid];
    Variable      *y   = &ctx->vars[yid];

    /* x and y the same variable: x <= x always holds. Decide it outright --
     * the guard=0 branch below would otherwise climb x one value per firing
     * (x > x never empties a domain in one step). */
    if (xid == yid) {
        if (g->hi == 0) return PROP_CONFLICT;
        if (g->lo != g->hi) return ctx_tighten_lb32(ctx, gid, 1);
        return PROP_OK;
    }
    /* if guard=1, enforce x ≤ y */
    if (g->lo == 1) {
        PropResult r;
        if ((r = ctx_tighten_ub32(ctx, xid, y->hi)) != PROP_OK) return r;
        if ((r = ctx_tighten_lb32(ctx, yid, x->lo)) != PROP_OK) return r;
    }
    /* if guard=0, x > y must hold — in BOTH directions (see the 64-bit twin,
     * where the missing y direction made a satisfiable `j < k+2` under an OR
     * report NO-SOLUTION). The edge guards also keep the ±1 from overflowing
     * int32, which a signed width-32 operand at INT32_MAX/INT32_MIN reaches.
     *
     * The supports are y.lo and x.hi: x > y >= y.lo, and y < x <= x.hi. Using
     * y.hi / x.lo instead (as this once did) demands x exceed EVERY value of y,
     * which is entailment, not propagation -- a wrong `unsat` whenever both
     * operands are ranges (B31). */
    if (g->hi == 0) {
        /* At the edge the +1/-1 would overflow, but the edge is not "no
         * information": y.lo at x's maximum (or x.hi at y's minimum) means no
         * x exceeds y. Skipping instead accepted x=0, y=max with g=0 (B55). */
        PropResult r;
        if (y->lo >= var_repr_max(x) || x->hi <= var_repr_min(y)) return PROP_CONFLICT;
        if ((r = ctx_tighten_lb32(ctx, xid, y->lo + 1)) != PROP_OK) return r;
        if ((r = ctx_tighten_ub32(ctx, yid, x->hi - 1)) != PROP_OK) return r;
    }
    /* Backward: if domain proves x ≤ y unconditionally, force guard=1.
     * If domain proves x > y unconditionally, force guard=0. */
    if (g->lo != g->hi) {
        if (x->hi <= y->lo) {
            PropResult r;
            if ((r = ctx_tighten_lb32(ctx, gid, 1)) != PROP_OK) return r;
        } else if (x->lo > y->hi) {
            PropResult r;
            if ((r = ctx_tighten_ub32(ctx, gid, 0)) != PROP_OK) return r;
        }
    }
    return PROP_OK;
}

uint32_t prop_add_reification_32(dvs_ctx_t *ctx, uint32_t guard_id,
                                   uint32_t x_id, uint32_t y_id,
                                   uint8_t priority) {
    /* Auto-promote to the 64-bit propagator when either compared operand is
     * tier-1 (representable max > INT32_MAX). The 32-bit fire reads int32 bounds
     * and is unsound / non-terminating on such fields; delegating here covers
     * every reification call site through one choke point. */
    if (!VAR_IS_TIER0(ctx->vars[x_id].flags) ||
        !VAR_IS_TIER0(ctx->vars[y_id].flags))
        return prop_add_reification_64(ctx, guard_id, x_id, y_id, priority);
    uint32_t ids[3] = { guard_id, x_id, y_id };
    return _alloc_prop(ctx, _fire_reification_32, priority, 3, ids,
                       sizeof(Reification_32_t));
}

/* ------------------------------------------------------------------ */
/* ReificationEq_32: guard <-> (x == y)                                */
/* ------------------------------------------------------------------ */

static PropResult _fire_reification_eq_32(Propagator *self, dvs_ctx_t *ctx) {
    PropWatchSect *ws  = PROP_WS(self);
    uint32_t       gid = ws->var_ids[0];
    uint32_t       xid = ws->var_ids[1];
    uint32_t       yid = ws->var_ids[2];
    /* g <-> (x == x): g is 1. Otherwise g = 0 would leave x != x to search,
     * which enumerates the whole domain (B61). */
    if (xid == yid) {
        if (var_hi64(ctx, &ctx->vars[gid]) == 0) return PROP_CONFLICT;
        return ctx_tighten_lb64(ctx, gid, 1);
    }
    Variable      *g   = &ctx->vars[gid];
    Variable      *x   = &ctx->vars[xid];
    Variable      *y   = &ctx->vars[yid];

    /* Forward: guard=1 -> enforce x == y (intersect bounds) */
    if (g->lo == 1) {
        PropResult r;
        int32_t new_lo = x->lo > y->lo ? x->lo : y->lo;
        int32_t new_hi = x->hi < y->hi ? x->hi : y->hi;
        if (new_lo > new_hi) return PROP_CONFLICT;
        if ((r = ctx_tighten_lb32(ctx, xid, new_lo)) != PROP_OK) return r;
        if ((r = ctx_tighten_ub32(ctx, xid, new_hi)) != PROP_OK) return r;
        if ((r = ctx_tighten_lb32(ctx, yid, new_lo)) != PROP_OK) return r;
        if ((r = ctx_tighten_ub32(ctx, yid, new_hi)) != PROP_OK) return r;
    }
    /* Forward: guard=0 -> x != y. Only propagate when one is singleton. */
    if (g->hi == 0) {
        if (x->lo == x->hi && y->lo == x->lo && y->hi == x->hi) {
            /* Both pinned to same value: conflict */
            return PROP_CONFLICT;
        }
        if (x->lo == x->hi) {
            /* x is singleton: exclude x->lo from y */
            if (y->lo == x->lo) {
                PropResult r;
                if ((r = ctx_tighten_lb32(ctx, yid, x->lo + 1)) != PROP_OK) return r;
            }
            if (y->hi == x->lo) {
                PropResult r;
                if ((r = ctx_tighten_ub32(ctx, yid, x->lo - 1)) != PROP_OK) return r;
            }
        }
        if (y->lo == y->hi) {
            /* y is singleton: exclude y->lo from x */
            if (x->lo == y->lo) {
                PropResult r;
                if ((r = ctx_tighten_lb32(ctx, xid, y->lo + 1)) != PROP_OK) return r;
            }
            if (x->hi == y->lo) {
                PropResult r;
                if ((r = ctx_tighten_ub32(ctx, xid, y->lo - 1)) != PROP_OK) return r;
            }
        }
    }
    /* Backward: if x definitely == y (both singletons with same value), guard=1 */
    if (x->lo == x->hi && y->lo == y->hi && x->lo == y->lo) {
        PropResult r;
        if ((r = ctx_tighten_lb32(ctx, gid, 1)) != PROP_OK) return r;
    }
    /* Backward: if x and y domains don't overlap, guard=0 */
    if (x->lo > y->hi || y->lo > x->hi) {
        PropResult r;
        if ((r = ctx_tighten_ub32(ctx, gid, 0)) != PROP_OK) return r;
    }
    return PROP_OK;
}

uint32_t prop_add_reification_eq_32(dvs_ctx_t *ctx, uint32_t guard_id,
                                     uint32_t x_id, uint32_t y_id,
                                     uint8_t priority) {
    /* Auto-promote to the 64-bit propagator when either compared operand is
     * tier-1 (see prop_add_reification_32). */
    if (!VAR_IS_TIER0(ctx->vars[x_id].flags) ||
        !VAR_IS_TIER0(ctx->vars[y_id].flags))
        return prop_add_reification_eq_64(ctx, guard_id, x_id, y_id, priority);
    uint32_t ids[3] = { guard_id, x_id, y_id };
    return _alloc_prop(ctx, _fire_reification_eq_32, priority, 3, ids,
                       sizeof(ReificationEq_32_t));
}

/* ------------------------------------------------------------------ */
/* BitSlice_32:  r = a[hi_bit:lo_bit]                                 */
/* ------------------------------------------------------------------ */

/* Backward bit-slice support: for r == extract(a, hi, lo) with r fixed to a
 * single value v, the bits [lo,hi] of a must equal v. These helpers compute the
 * tightest bound on the operand a within [alo,ahi] consistent with that
 * (all-unsigned arithmetic). Without backward propagation the operand is left
 * free, and because a forward-only slice is not bounds-consistent the search's
 * domain-bisection can wrongly report UNSAT (BUG-2). Exhaustively validated
 * against brute force for widths <= 10 by tests/unit/test_bitslice_backward.py. */

/* Values of `a` whose slice [lo,hi]==v form, within each fixed setting of the
 * bits above `hi`, a contiguous run [group_base, group_base|lomask] where
 * group_base = (high_bits | (v<<lo)) and the free low bits [0,lo) vary. The
 * helpers below walk to the nearest such run. */

/* Smallest a in [alo,ahi] whose slice [lo,hi] == v; *ok=0 if none exists. */
static uint64_t _slice_min_ge(uint64_t alo, uint64_t ahi,
                              uint32_t lo, uint32_t hi, uint64_t v, int *ok) {
    uint32_t sw = hi - lo + 1;
    uint64_t smask  = ((sw >= 64) ? ~(uint64_t)0 : (((uint64_t)1 << sw) - 1)) << lo;
    uint64_t lomask = (lo == 0) ? 0 : (((uint64_t)1 << lo) - 1);
    uint64_t himask = (hi + 1 >= 64) ? 0 : ~(((uint64_t)1 << (hi + 1)) - 1);
    uint64_t tgt = (v << lo) & smask;
    uint64_t base = (alo & himask) | tgt;   /* this group's run, low bits = 0 */
    uint64_t run_hi = base | lomask;
    uint64_t nlo;
    if (base >= alo)          nlo = base;   /* whole run is >= alo */
    else if (run_hi >= alo)   nlo = alo;    /* alo sits inside this run */
    else {                                  /* run is below alo -> next group up */
        if (hi + 1 >= 64) { *ok = 0; return 0; }
        uint64_t nh = (alo >> (hi + 1)) + 1;
        nlo = (nh << (hi + 1)) | tgt;
    }
    if (nlo > ahi) { *ok = 0; return 0; }
    *ok = 1; return nlo;
}

/* Largest a in [alo,ahi] whose slice [lo,hi] == v; *ok=0 if none exists. */
static uint64_t _slice_max_le(uint64_t alo, uint64_t ahi,
                              uint32_t lo, uint32_t hi, uint64_t v, int *ok) {
    uint32_t sw = hi - lo + 1;
    uint64_t smask  = ((sw >= 64) ? ~(uint64_t)0 : (((uint64_t)1 << sw) - 1)) << lo;
    uint64_t lomask = (lo == 0) ? 0 : (((uint64_t)1 << lo) - 1);
    uint64_t himask = (hi + 1 >= 64) ? 0 : ~(((uint64_t)1 << (hi + 1)) - 1);
    uint64_t tgt = (v << lo) & smask;
    uint64_t base = (ahi & himask) | tgt;   /* this group's run, low bits = 0 */
    uint64_t run_hi = base | lomask;
    uint64_t nhi;
    if (run_hi <= ahi)        nhi = run_hi;  /* whole run is <= ahi */
    else if (base <= ahi)     nhi = ahi;     /* ahi sits inside this run */
    else {                                   /* run is above ahi -> next group down */
        uint64_t hh = (hi + 1 >= 64) ? 0 : (ahi >> (hi + 1));
        if (hh == 0) { *ok = 0; return 0; }
        hh -= 1;
        nhi = (hh << (hi + 1)) | tgt | lomask;
    }
    if (nhi < alo) { *ok = 0; return 0; }
    *ok = 1; return nhi;
}

/* Tighten operand `aid` from a singleton result `v` for slice [lo,hi]. Applies
 * only for a non-negative (unsigned-interpretable) operand interval, or to a
 * slice of the whole of a signed operand, which fixes it.
 *
 * The `DV_NO_BITSLICE_BACKWARD` env var (read once) disables this backward
 * pruning, leaving the propagator forward-only. That is a *test knob*: with
 * backward pruning off the operand must be resolved by the search alone, which
 * exercises the domain-bisection completeness fix for BUG-3
 * (tests/unit/test_search_completeness.py). It has no effect on results — a
 * correct solver returns the same SAT/UNSAT either way — only on how much work
 * the search does. Not for production use. */
static PropResult _bit_slice_backward(dvs_ctx_t *ctx, uint32_t aid,
                                      uint32_t lo, uint32_t hi, uint64_t v,
                                      int64_t alo, int64_t ahi) {
    static int disabled = -1;
    if (disabled < 0) disabled = getenv("DV_NO_BITSLICE_BACKWARD") ? 1 : 0;
    if (disabled) return PROP_OK;
    /* alo/ahi are raw 64-bit bound patterns. For an UNSIGNED width>=64 source a
     * bound above INT64_MAX (e.g. a full-range hi = 2^64-1) reads as negative in
     * int64 — that is a valid unsigned value, not a malformed bound. The slice
     * math below is purely unsigned (_slice_min_ge/_max_le take uint64_t), so it
     * is correct across the full range; only reject a genuinely inverted domain.
     * For a signed source (or a narrow unsigned var with a negative *intermediate*
     * bound) a negative pattern is real and the unsigned slice logic doesn't
     * apply, so bail as before. Fixes B6: `((_ extract 63 63) v) == 1` on a
     * 64-bit unsigned v used to bail here (ahi = -1) → v never forced to bit 63
     * → wrong `unsat`. */
    const Variable *av = &ctx->vars[aid];
    PropResult r;
    if ((av->flags & VAR_SIGNED) && lo == 0 && hi + 1 == av->width) {
        /* The whole of a signed operand, read unsigned: v is its two's
         * complement, so the operand is fixed, negative or not. */
        int64_t x = hi < 63 && ((v >> hi) & 1) ? (int64_t)(v - ((uint64_t)1 << (hi + 1)))
                                               : (int64_t)v;
        if ((r = ctx_tighten_lb64(ctx, aid, x)) != PROP_OK) return r;
        return ctx_tighten_ub64(ctx, aid, x);
    }
    int wide_unsigned = !(av->flags & VAR_SIGNED) && av->width >= 64;
    if (wide_unsigned) {
        if ((uint64_t)alo > (uint64_t)ahi) return PROP_OK;
    } else {
        if (alo < 0 || ahi < 0 || (uint64_t)alo > (uint64_t)ahi) return PROP_OK;
    }
    int ok1, ok2;
    uint64_t nlo = _slice_min_ge((uint64_t)alo, (uint64_t)ahi, lo, hi, v, &ok1);
    uint64_t nhi = _slice_max_le((uint64_t)alo, (uint64_t)ahi, lo, hi, v, &ok2);
    if (!ok1 || !ok2) return PROP_CONFLICT;
    if ((r = ctx_tighten_lb64(ctx, aid, (int64_t)nlo)) != PROP_OK) return r;
    if ((r = ctx_tighten_ub64(ctx, aid, (int64_t)nhi)) != PROP_OK) return r;
    return PROP_OK;
}

static PropResult _fire_bit_slice_32(Propagator *self, dvs_ctx_t *ctx) {
    BitSlice_32_t *bself = (BitSlice_32_t *)self;
    PropWatchSect *ws    = PROP_WS(self);
    uint32_t       rid   = ws->var_ids[0];
    uint32_t       aid   = ws->var_ids[1];

    uint32_t width = (uint32_t)(bself->hi_bit - bself->lo_bit + 1);
    int32_t  max_v = (width < 32) ? (int32_t)((1u << width) - 1) : INT32_MAX;

    PropResult res;
    if ((res = ctx_tighten_lb32(ctx, rid, 0))     != PROP_OK) return res;
    if ((res = ctx_tighten_ub32(ctx, rid, max_v)) != PROP_OK) return res;

    /* When the operand is pinned, compute r exactly. */
    int64_t alo = var_lo64(ctx, &ctx->vars[aid]);
    int64_t ahi = var_hi64(ctx, &ctx->vars[aid]);
    if (alo == ahi) {
        uint64_t mask = (width >= 64) ? ~(uint64_t)0
                                     : (((uint64_t)1 << width) - 1);
        uint64_t v = ((uint64_t)alo >> bself->lo_bit) & mask;
        if ((res = ctx_tighten_lb32(ctx, rid, (int32_t)v)) != PROP_OK) return res;
        if ((res = ctx_tighten_ub32(ctx, rid, (int32_t)v)) != PROP_OK) return res;
        return PROP_ENTAILED;
    }
    /* Backward: operand not singleton, but if the slice result is fixed, tighten
     * the operand's bounds to values whose slice matches. Required for
     * bounds-consistency and a complete search — see _bit_slice_backward /
     * BUG-2 (the old forward-only version returned spurious UNSAT). */
    {
        int64_t rlo = var_lo64(ctx, &ctx->vars[rid]);
        int64_t rhi = var_hi64(ctx, &ctx->vars[rid]);
        if (rlo == rhi) {
            res = _bit_slice_backward(ctx, aid, bself->lo_bit, bself->hi_bit,
                                      (uint64_t)rlo, alo, ahi);
            if (res != PROP_OK) return res;
        }
    }
    return PROP_OK;
}

uint32_t prop_add_bit_slice_32(dvs_ctx_t *ctx, uint32_t r_id, uint32_t a_id,
                                uint8_t hi_bit, uint8_t lo_bit,
                                uint8_t priority) {
    uint32_t ids[2] = { r_id, a_id };
    uint32_t ref = _alloc_prop(ctx, _fire_bit_slice_32, priority, 2, ids,
                                sizeof(BitSlice_32_t));
    if (ref == EXPR_NULL) return EXPR_NULL;

    BitSlice_32_t *p = (BitSlice_32_t *)dvs_spool_ptr(&ctx->pool, ref);
    p->hi_bit = hi_bit;
    p->lo_bit = lo_bit;
    return ref;
}

/* ================================================================== */
/* _64 variants                                                       */
/* ================================================================== */

/* x <= y. Each bound is moved into the other side's order first (see
 * var_bound_to_order): x.hi from y.hi, none when y.hi is above all of x;
 * y.lo from x.lo, none when x.lo is below all of y. */
static PropResult _bounds_le_64(dvs_ctx_t *ctx, uint32_t xid, uint32_t yid) {
    const Variable *xv = &ctx->vars[xid], *yv = &ctx->vars[yid];
    int64_t b;
    int c;
    PropResult r;
    if (var_u64_order(xv) == var_u64_order(yv)) {
        /* Same order (the common case): the bounds need no conversion, and a
         * tightening that changes nothing is skipped without the call. */
        b = var_hi64(ctx, yv);
        if (var_b_lt(xv, b, var_hi64(ctx, xv))
            && (r = ctx_tighten_ub64(ctx, xid, b)) != PROP_OK) return r;
        b = var_lo64(ctx, xv);
        if (var_b_gt(yv, b, var_lo64(ctx, yv))
            && (r = ctx_tighten_lb64(ctx, yid, b)) != PROP_OK) return r;
        return PROP_OK;
    }
    if ((c = var_bound_to_order(yv, xv, var_hi64(ctx, yv), &b)) < 0) return PROP_CONFLICT;
    if (c == 0 && (r = ctx_tighten_ub64(ctx, xid, b)) != PROP_OK) return r;
    if ((c = var_bound_to_order(xv, yv, var_lo64(ctx, xv), &b)) > 0) return PROP_CONFLICT;
    if (c == 0 && (r = ctx_tighten_lb64(ctx, yid, b)) != PROP_OK) return r;
    return PROP_OK;
}

static PropResult _fire_bounds_le_64(Propagator *self, dvs_ctx_t *ctx) {
    PropWatchSect *ws  = PROP_WS(self);
    return _bounds_le_64(ctx, ws->var_ids[0], ws->var_ids[1]);
}
/* Explain: x <= y. We tighten x.hi from y.hi and y.lo from x.lo. */
static int _explain_bounds_le_64(Propagator *self, dvs_ctx_t *ctx,
                                  uint32_t var_id, uint8_t is_lb,
                                  int64_t new_bound, Explanation *out) {
    (void)ctx;
    PropWatchSect *ws = PROP_WS(self);
    uint32_t xid = ws->var_ids[0];
    uint32_t yid = ws->var_ids[1];
    out->n_lits = 1;
    out->lits[0]._pad[0] = out->lits[0]._pad[1] = out->lits[0].lflags = 0;
    if (var_id == xid && !is_lb) {
        /* x.hi <= new_bound because y.hi <= new_bound */
        out->lits[0].var_id = yid;
        out->lits[0].is_lb  = 0;
        out->lits[0].bound = new_bound;
        return 0;
    }
    if (var_id == yid && is_lb) {
        /* y.lo >= new_bound because x.lo >= new_bound */
        out->lits[0].var_id = xid;
        out->lits[0].is_lb  = 1;
        out->lits[0].bound = new_bound;
        return 0;
    }
    return -1;
}
uint32_t prop_add_bounds_le_64(dvs_ctx_t *ctx, uint32_t x_id, uint32_t y_id, uint8_t priority) {
    uint32_t ids[2] = { x_id, y_id };
    uint32_t ref = _alloc_prop(ctx, _fire_bounds_le_64, priority, 2, ids, sizeof(BoundsLE_64_t));
    if (ref != EXPR_NULL) {
        Propagator *p = (Propagator *)dvs_spool_ptr(&ctx->pool, ref);
        p->explain = _explain_bounds_le_64;
        p->flags |= PROP_FLAG_IDEMPOTENT;   /* neither tightening reads the other's */
    }
    return ref;
}

/* x < y. */
static PropResult _bounds_lt_64(dvs_ctx_t *ctx, uint32_t xid, uint32_t yid) {
    if (xid == yid) return PROP_CONFLICT;   /* x < x: see _fire_bounds_lt_32 */

    PropResult r;
    const Variable *xv = &ctx->vars[xid], *yv = &ctx->vars[yid];
    int64_t yhi, xlo;
    /* Each bound is first moved into the other side's order (see
     * var_bound_to_order), then `y.hi - 1` / `x.lo + 1` applied there. That
     * wraps when the operand is the minimum (maximum) of the order --
     * INT64_MIN / INT64_MAX signed, 0 / UINT64_MAX for an unsigned 64-bit
     * var -- and the wrapped bound is a no-op where it should be a conflict. */
    int cy = var_bound_to_order(yv, xv, var_hi64(ctx, yv), &yhi);
    int cx = var_bound_to_order(xv, yv, var_lo64(ctx, xv), &xlo);
    if (cy < 0 || (cy == 0 && yhi == (var_u64_order(xv) ? 0 : INT64_MIN))) return PROP_CONFLICT;
    if (cx > 0 || (cx == 0 && xlo == (var_u64_order(yv) ? -1 : INT64_MAX))) return PROP_CONFLICT;
    if (cy == 0 && (r = ctx_tighten_ub64(ctx, xid, yhi - 1)) != PROP_OK) return r;
    if (cx == 0 && (r = ctx_tighten_lb64(ctx, yid, xlo + 1)) != PROP_OK) return r;
    return PROP_OK;
}

static PropResult _fire_bounds_lt_64(Propagator *self, dvs_ctx_t *ctx) {
    PropWatchSect *ws  = PROP_WS(self);
    return _bounds_lt_64(ctx, ws->var_ids[0], ws->var_ids[1]);
}
/* Explain: x < y. x.hi = y.hi - 1 ⇒ (y >= new_bound+1).
 *          y.lo = x.lo + 1 ⇒ (x <= new_bound-1). */
static int _explain_bounds_lt_64(Propagator *self, dvs_ctx_t *ctx,
                                  uint32_t var_id, uint8_t is_lb,
                                  int64_t new_bound, Explanation *out) {
    (void)ctx;
    PropWatchSect *ws = PROP_WS(self);
    uint32_t xid = ws->var_ids[0];
    uint32_t yid = ws->var_ids[1];
    out->n_lits = 1;
    out->lits[0]._pad[0] = out->lits[0]._pad[1] = out->lits[0].lflags = 0;
    if (var_id == xid && !is_lb) {
        /* x.hi <= new_bound because y.hi <= new_bound+1 i.e. (y <= new_bound+1) */
        out->lits[0].var_id = yid;
        out->lits[0].is_lb  = 0;
        out->lits[0].bound = new_bound + 1;
        return 0;
    }
    if (var_id == yid && is_lb) {
        /* y.lo >= new_bound because x.lo >= new_bound-1 i.e. (x >= new_bound-1) */
        out->lits[0].var_id = xid;
        out->lits[0].is_lb  = 1;
        out->lits[0].bound = new_bound - 1;
        return 0;
    }
    return -1;
}
uint32_t prop_add_bounds_lt_64(dvs_ctx_t *ctx, uint32_t x_id, uint32_t y_id, uint8_t priority) {
    uint32_t ids[2] = { x_id, y_id };
    uint32_t ref = _alloc_prop(ctx, _fire_bounds_lt_64, priority, 2, ids, sizeof(BoundsLT_64_t));
    if (ref != EXPR_NULL) {
        Propagator *p = (Propagator *)dvs_spool_ptr(&ctx->pool, ref);
        p->explain = _explain_bounds_lt_64;
    }
    return ref;
}

static PropResult _fire_bounds_eq_64(Propagator *self, dvs_ctx_t *ctx) {
    PropWatchSect *ws  = PROP_WS(self);
    uint32_t       xid = ws->var_ids[0];
    uint32_t       yid = ws->var_ids[1];

    /* The intersection, as x <= y and y <= x: each side's bounds in the
     * other's order, so a u40 x == u64 y does not read y's 2^64-1 as -1. */
    PropResult r;
    if ((r = _bounds_le_64(ctx, xid, yid)) != PROP_OK) return r;
    return _bounds_le_64(ctx, yid, xid);
}
/* Explain: x == y. Whichever bound was tightened on one side came
 * from the same-direction bound on the other side. */
static int _explain_bounds_eq_64(Propagator *self, dvs_ctx_t *ctx,
                                  uint32_t var_id, uint8_t is_lb,
                                  int64_t new_bound, Explanation *out) {
    (void)ctx;
    PropWatchSect *ws = PROP_WS(self);
    uint32_t xid = ws->var_ids[0];
    uint32_t yid = ws->var_ids[1];
    uint32_t other = (var_id == xid) ? yid : (var_id == yid ? xid : EXPR_NULL);
    if (other == EXPR_NULL) return -1;
    out->n_lits = 1;
    out->lits[0].var_id = other;
    out->lits[0].is_lb  = is_lb;
    out->lits[0].bound = new_bound;
    out->lits[0]._pad[0] = out->lits[0]._pad[1] = out->lits[0].lflags = 0;
    return 0;
}
uint32_t prop_add_bounds_eq_64(dvs_ctx_t *ctx, uint32_t x_id, uint32_t y_id, uint8_t priority) {
    uint32_t ids[2] = { x_id, y_id };
    uint32_t ref = _alloc_prop(ctx, _fire_bounds_eq_64, priority, 2, ids, sizeof(BoundsEQ_64_t));
    if (ref != EXPR_NULL) {
        Propagator *p = (Propagator *)dvs_spool_ptr(&ctx->pool, ref);
        p->explain = _explain_bounds_eq_64;
    }
    return ref;
}

int prop_is_bounds_eq(const Propagator *p) {
    return p->fire == _fire_bounds_eq_32 || p->fire == _fire_bounds_eq_64;
}

static PropResult _fire_bounds_ne_64(Propagator *self, dvs_ctx_t *ctx) {
    PropWatchSect *ws  = PROP_WS(self);
    uint32_t       xid = ws->var_ids[0];
    uint32_t       yid = ws->var_ids[1];
    if (xid == yid) return PROP_CONFLICT;   /* x != x: see _fire_bounds_lt_32 */
    int64_t xlo = var_lo64(ctx, &ctx->vars[xid]), xhi = var_hi64(ctx, &ctx->vars[xid]);
    int64_t ylo = var_lo64(ctx, &ctx->vars[yid]), yhi = var_hi64(ctx, &ctx->vars[yid]);

    PropResult r;
    /* Both pinned to the same value: violated. Handled up front because the
     * `v+1` / `v-1` exclusion below wraps at the ends of the var's order
     * (INT64_MAX, or UINT64_MAX for an unsigned 64-bit var) into a no-op
     * bound. With one side non-singleton the exclusion cannot wrap. A pinned
     * pattern is the same number on the other side only when
     * var_bound_to_order says so (a s40 -1 is not a u64 2^64-1). */
    int64_t t;
    int xsame = !var_bound_to_order(&ctx->vars[xid], &ctx->vars[yid], xlo, &t);
    int ysame = !var_bound_to_order(&ctx->vars[yid], &ctx->vars[xid], ylo, &t);
    if (xlo == xhi && ylo == yhi && xlo == ylo && xsame) return PROP_CONFLICT;
    if (xlo == xhi && xsame) {
        int64_t v = xlo;
        if (ylo == v) { if ((r = ctx_tighten_lb64(ctx, yid, v+1)) != PROP_OK) return r; }
        else if (yhi == v) { if ((r = ctx_tighten_ub64(ctx, yid, v-1)) != PROP_OK) return r; }
    }
    if (ylo == yhi && ysame) {
        int64_t v = ylo;
        if (xlo == v) { if ((r = ctx_tighten_lb64(ctx, xid, v+1)) != PROP_OK) return r; }
        else if (xhi == v) { if ((r = ctx_tighten_ub64(ctx, xid, v-1)) != PROP_OK) return r; }
    }
    return PROP_OK;
}
uint32_t prop_add_bounds_ne_64(dvs_ctx_t *ctx, uint32_t x_id, uint32_t y_id, uint8_t priority) {
    uint32_t ids[2] = { x_id, y_id };
    return _alloc_prop(ctx, _fire_bounds_ne_64, priority, 2, ids, sizeof(BoundsNE_64_t));
}

/* ------------------------------------------------------------------ */
/* WideNeConst:  x != K, x a tier-2 (65..128-bit) variable             */
/*   ws.var_ids[0] = x; k = K's width-bit pattern, 2 words             */
/* ------------------------------------------------------------------ */
/* Explanation for every wide propagator below: both bounds of each
 * watched variable (all tier-2), as wide literals. */
int explain_wide_bounds(Propagator *self, dvs_ctx_t *ctx,
                        uint32_t var_id, uint8_t is_lb,
                        int64_t new_bound, Explanation *out) {
    (void)var_id; (void)is_lb; (void)new_bound;
    uint32_t nw;
    const uint32_t *wv = prop_watched_vars(self, &nw);
    out->n_lits = 0;
    for (uint32_t i = 0; i < nw; i++) {
        const Variable *v = &ctx->vars[wv[i]];
        if (out->n_lits + 2 > MAX_EXPLAIN_LITS) return -1;
        if (!VAR_IS_TIER2(v->flags)) {   /* a narrow var (WideZext): int64 bounds */
            if (v->width > 64) return -1;
            for (int lb = 1; lb >= 0; lb--) {
                Literal *L = &out->lits[out->n_lits++];
                L->var_id = wv[i];
                L->is_lb  = (uint8_t)lb;
                L->bound  = lb ? var_lo64(ctx, v) : var_hi64(ctx, v);
                L->_pad[0] = L->_pad[1] = L->lflags = 0;
            }
            continue;
        }
        if (dvs_wide_lit(ctx, wv[i], 1, 0, var_lo_wide(ctx, v), &out->lits[out->n_lits++]))
            return -1;
        if (dvs_wide_lit(ctx, wv[i], 0, 0, var_hi_wide(ctx, v), &out->lits[out->n_lits++]))
            return -1;
    }
    return 0;
}

static uint32_t _wide_explained(dvs_ctx_t *ctx, uint32_t ref) {
    if (ref != EXPR_NULL)
        ((Propagator *)dvs_spool_ptr(&ctx->pool, ref))->explain = explain_wide_bounds;
    return ref;
}

typedef struct { Propagator hdr; PropWatchSect ws; uint64_t k[2]; } WideNeConst_t;

static PropResult _fire_wide_ne_const(Propagator *self, dvs_ctx_t *ctx) {
    WideNeConst_t *p = (WideNeConst_t *)self;
    uint32_t xid = p->ws.var_ids[0];
    const Variable *v = &ctx->vars[xid];
    const uint64_t *lo = var_lo_wide(ctx, v), *hi = var_hi_wide(ctx, v);
    int at_lo = lo[0] == p->k[0] && lo[1] == p->k[1];
    int at_hi = hi[0] == p->k[0] && hi[1] == p->k[1];
    if (at_lo && at_hi) return PROP_CONFLICT;
    if (!at_lo && !at_hi) return PROP_OK;
    /* K is one end and the other end lies beyond it, so the step cannot
     * wrap; on the width-bit pattern +/-1 is the same for either sign. */
    uint64_t nb[2] = { p->k[0], p->k[1] };
    if (at_lo) { nb[0]++; if (nb[0] == 0) nb[1]++; }
    else       { if (nb[0] == 0) nb[1]--; nb[0]--; }
    nb[1] &= (v->width >= 128) ? ~(uint64_t)0
                               : ((uint64_t)1 << (v->width - 64)) - 1;
    return dvs_wide_tighten(ctx, xid, at_lo, nb);
}

uint32_t prop_add_wide_ne_const(dvs_ctx_t *ctx, uint32_t x_id, const uint64_t *k,
                                uint8_t priority) {
    uint32_t ids[1] = { x_id };
    uint32_t ref = _wide_explained(ctx, _alloc_prop(ctx, _fire_wide_ne_const, priority, 1, ids,
                               sizeof(WideNeConst_t)));
    if (ref == EXPR_NULL) return EXPR_NULL;
    WideNeConst_t *p = (WideNeConst_t *)dvs_spool_ptr(&ctx->pool, ref);
    p->k[0] = k[0];
    p->k[1] = k[1];
    return ref;
}

/* ------------------------------------------------------------------ */
/* Wide var-var compares: x <= y, x < y, x == y, x != y, x and y       */
/* tier-2 variables of one width (65..128) and one signedness.         */
/*   ws.var_ids[0] = x, ws.var_ids[1] = y                               */
/* ------------------------------------------------------------------ */
typedef struct { Propagator hdr; PropWatchSect ws; uint8_t strict; } WideLe_t;

/* out = a +/- 1 on v's width-bit pattern (2 words); 0 when that steps
 * past the end of v's order (max + 1, min - 1). */
static int _wide2_step(const Variable *v, const uint64_t *a, uint64_t *out, int up) {
    out[0] = a[0]; out[1] = a[1];
    if (up) { if (++out[0] == 0) out[1]++; }
    else    { if (out[0]-- == 0) out[1]--; }
    out[1] &= (v->width >= 128) ? ~(uint64_t)0
                                : ((uint64_t)1 << (v->width - 64)) - 1;
    return up ? var_wide_lt(v, a, out) : var_wide_lt(v, out, a);
}

/* Raise var's lower bound (is_lb) or lower its upper bound to b, when
 * that is tighter than the bound it has. */
static PropResult _wide2_tighten(dvs_ctx_t *ctx, uint32_t id, int is_lb,
                                 const uint64_t *b) {
    const Variable *v = &ctx->vars[id];
    const uint64_t *cur = is_lb ? var_lo_wide(ctx, v) : var_hi_wide(ctx, v);
    if (is_lb ? !var_wide_lt(v, cur, b) : !var_wide_lt(v, b, cur)) return PROP_OK;
    return dvs_wide_tighten(ctx, id, is_lb, b);
}

static PropResult _fire_wide_le(Propagator *self, dvs_ctx_t *ctx) {
    WideLe_t *p = (WideLe_t *)self;
    uint32_t xid = p->ws.var_ids[0], yid = p->ws.var_ids[1];
    const Variable *vx = &ctx->vars[xid], *vy = &ctx->vars[yid];
    uint64_t xlo[2], yhi[2];
    memcpy(xlo, var_lo_wide(ctx, vx), sizeof xlo);
    memcpy(yhi, var_hi_wide(ctx, vy), sizeof yhi);
    if (p->strict) {   /* x < y: y >= xlo + 1, x <= yhi - 1 */
        uint64_t t[2];
        if (!_wide2_step(vx, xlo, t, 1)) return PROP_CONFLICT;
        memcpy(xlo, t, sizeof t);
        if (!_wide2_step(vy, yhi, t, 0)) return PROP_CONFLICT;
        memcpy(yhi, t, sizeof t);
    }
    PropResult r = _wide2_tighten(ctx, yid, 1, xlo);
    if (r != PROP_OK) return r;
    return _wide2_tighten(ctx, xid, 0, yhi);
}

uint32_t prop_add_wide_le(dvs_ctx_t *ctx, uint32_t x_id, uint32_t y_id, int strict,
                          uint8_t priority) {
    uint32_t ids[2] = { x_id, y_id };
    uint32_t ref = _wide_explained(ctx, _alloc_prop(ctx, _fire_wide_le, priority, 2, ids, sizeof(WideLe_t)));
    if (ref == EXPR_NULL) return EXPR_NULL;
    ((WideLe_t *)dvs_spool_ptr(&ctx->pool, ref))->strict = strict ? 1 : 0;
    return ref;
}

typedef struct { Propagator hdr; PropWatchSect ws; } WideEq_t;

static PropResult _fire_wide_eq(Propagator *self, dvs_ctx_t *ctx) {
    WideEq_t *p = (WideEq_t *)self;
    uint32_t xid = p->ws.var_ids[0], yid = p->ws.var_ids[1];
    const Variable *vx = &ctx->vars[xid], *vy = &ctx->vars[yid];
    uint64_t lo[2], hi[2];
    memcpy(lo, var_lo_wide(ctx, vx), sizeof lo);
    memcpy(hi, var_hi_wide(ctx, vx), sizeof hi);
    const uint64_t *ylo = var_lo_wide(ctx, vy), *yhi = var_hi_wide(ctx, vy);
    if (var_wide_lt(vx, lo, ylo)) memcpy(lo, ylo, sizeof lo);
    if (var_wide_lt(vx, yhi, hi)) memcpy(hi, yhi, sizeof hi);
    if (var_wide_lt(vx, hi, lo)) return PROP_CONFLICT;
    PropResult r;
    if ((r = _wide2_tighten(ctx, xid, 1, lo)) != PROP_OK) return r;
    if ((r = _wide2_tighten(ctx, xid, 0, hi)) != PROP_OK) return r;
    if ((r = _wide2_tighten(ctx, yid, 1, lo)) != PROP_OK) return r;
    return _wide2_tighten(ctx, yid, 0, hi);
}

uint32_t prop_add_wide_eq(dvs_ctx_t *ctx, uint32_t x_id, uint32_t y_id, uint8_t priority) {
    uint32_t ids[2] = { x_id, y_id };
    return _wide_explained(ctx, _alloc_prop(ctx, _fire_wide_eq, priority, 2, ids, sizeof(WideEq_t)));
}

/* x != y: once one side is fixed, step the other's bound past that value
 * when it sits at an end. */
static PropResult _wide_ne_side(dvs_ctx_t *ctx, uint32_t fid, uint32_t oid) {
    const Variable *vf = &ctx->vars[fid], *vo = &ctx->vars[oid];
    const uint64_t *flo = var_lo_wide(ctx, vf), *fhi = var_hi_wide(ctx, vf);
    if (flo[0] != fhi[0] || flo[1] != fhi[1]) return PROP_OK;
    uint64_t k[2] = { flo[0], flo[1] }, nb[2];
    const uint64_t *lo = var_lo_wide(ctx, vo), *hi = var_hi_wide(ctx, vo);
    int at_lo = lo[0] == k[0] && lo[1] == k[1];
    int at_hi = hi[0] == k[0] && hi[1] == k[1];
    if (at_lo && at_hi) return PROP_CONFLICT;
    if (!at_lo && !at_hi) return PROP_OK;
    if (!_wide2_step(vo, k, nb, at_lo)) return PROP_CONFLICT;
    return dvs_wide_tighten(ctx, oid, at_lo, nb);
}

static PropResult _fire_wide_ne(Propagator *self, dvs_ctx_t *ctx) {
    WideEq_t *p = (WideEq_t *)self;
    uint32_t xid = p->ws.var_ids[0], yid = p->ws.var_ids[1];
    PropResult r = _wide_ne_side(ctx, xid, yid);
    if (r != PROP_OK) return r;
    return _wide_ne_side(ctx, yid, xid);
}

uint32_t prop_add_wide_ne(dvs_ctx_t *ctx, uint32_t x_id, uint32_t y_id, uint8_t priority) {
    uint32_t ids[2] = { x_id, y_id };
    return _wide_explained(ctx, _alloc_prop(ctx, _fire_wide_ne, priority, 2, ids, sizeof(WideEq_t)));
}

/* ------------------------------------------------------------------ */
/* WideArith:  r == a + b  or  r == a - b, modulo 2^w (w 65..128).     */
/*   slot 0 = r (a var), slots 1, 2 = a, b: a tier-2 var of r's width  */
/*   and sign, or a constant (its w-bit pattern in k).                 */
/* Each slot's range is an arc of w-bit patterns; a + b (a - b) of two */
/* arcs is the arc from lo+lo (lo-hi) of length span_a + span_b. When  */
/* that length is below 2^w and the arc does not cross the end of the  */
/* target's order (signed: the sign-bit boundary), it is the target's  */
/* new range. Derived: r = a+b, a = r-b, b = r-a (sub: r = a-b,        */
/* a = r+b, b = a-r). Explained by explain_wide_bounds.               */
/* ------------------------------------------------------------------ */
typedef struct {
    Propagator hdr; PropWatchSect ws;
    uint32_t sid[3];       /* var id per slot, UINT32_MAX for a constant */
    uint64_t k[3][2];      /* constant per slot (w-bit pattern) */
    uint32_t width;
    uint8_t  sub;
} WideArith_t;

static void _w2_add(const uint64_t *x, const uint64_t *y, uint64_t *o, int *carry) {
    uint64_t l = x[0] + y[0], c = l < x[0];
    uint64_t h = x[1] + y[1], c2 = h < x[1];
    uint64_t h2 = h + c;
    c2 |= h2 < h;
    o[0] = l; o[1] = h2;
    if (carry) *carry = (int)c2;
}
static void _w2_sub(const uint64_t *x, const uint64_t *y, uint64_t *o) {
    uint64_t br = x[0] < y[0];
    o[0] = x[0] - y[0];
    o[1] = x[1] - y[1] - br;
}
static uint64_t _w2_topmask(uint32_t w) {
    return w >= 128 ? ~(uint64_t)0 : (((uint64_t)1 << (w - 64)) - 1);
}

static void _wide_arith_range(dvs_ctx_t *ctx, const WideArith_t *p, int s,
                              uint64_t *lo, uint64_t *hi) {
    if (p->sid[s] == UINT32_MAX) {
        memcpy(lo, p->k[s], 16); memcpy(hi, p->k[s], 16);
        return;
    }
    const Variable *v = &ctx->vars[p->sid[s]];
    memcpy(lo, var_lo_wide(ctx, v), 16);
    memcpy(hi, var_hi_wide(ctx, v), 16);
}

/* Slot t = slot x (+ or -) slot y. */
static PropResult _wide_arith_derive(dvs_ctx_t *ctx, const WideArith_t *p,
                                     int t, int x, int y, int sub) {
    uint64_t xlo[2], xhi[2], ylo[2], yhi[2], dx[2], dy[2], d[2], lo[2], hi[2];
    _wide_arith_range(ctx, p, x, xlo, xhi);
    _wide_arith_range(ctx, p, y, ylo, yhi);
    uint64_t tm = _w2_topmask(p->width);
    _w2_sub(xhi, xlo, dx); dx[1] &= tm;
    _w2_sub(yhi, ylo, dy); dy[1] &= tm;
    int carry;
    _w2_add(dx, dy, d, &carry);
    if (carry || (p->width < 128 && (d[1] & ~tm))) return PROP_OK; /* covers all */
    if (sub) { _w2_sub(xlo, yhi, lo); _w2_sub(xhi, ylo, hi); }
    else     { _w2_add(xlo, ylo, lo, NULL); _w2_add(xhi, yhi, hi, NULL); }
    lo[1] &= tm; hi[1] &= tm;
    /* The order of every slot is the target's (one width and sign). */
    const Variable *ref = &ctx->vars[p->sid[0]];
    if (var_wide_lt(ref, hi, lo)) return PROP_OK;   /* crosses the end */
    if (p->sid[t] == UINT32_MAX) {
        const uint64_t *k = p->k[t];
        return (var_wide_lt(ref, k, lo) || var_wide_lt(ref, hi, k))
               ? PROP_CONFLICT : PROP_OK;
    }
    PropResult r = _wide2_tighten(ctx, p->sid[t], 1, lo);
    if (r != PROP_OK) return r;
    return _wide2_tighten(ctx, p->sid[t], 0, hi);
}

static PropResult _fire_wide_arith(Propagator *self, dvs_ctx_t *ctx) {
    WideArith_t *p = (WideArith_t *)self;
    PropResult r;
    if (p->sub) {
        if ((r = _wide_arith_derive(ctx, p, 0, 1, 2, 1)) != PROP_OK) return r;
        if ((r = _wide_arith_derive(ctx, p, 1, 0, 2, 0)) != PROP_OK) return r;
        return _wide_arith_derive(ctx, p, 2, 1, 0, 1);
    }
    if ((r = _wide_arith_derive(ctx, p, 0, 1, 2, 0)) != PROP_OK) return r;
    if ((r = _wide_arith_derive(ctx, p, 1, 0, 2, 1)) != PROP_OK) return r;
    return _wide_arith_derive(ctx, p, 2, 0, 1, 1);
}

uint32_t prop_add_wide_arith(dvs_ctx_t *ctx, const uint32_t *sid,
                             const uint64_t (*k)[2], uint32_t width, int sub,
                             uint8_t priority) {
    uint32_t ids[3], n = 0;
    for (int s = 0; s < 3; s++) {
        if (sid[s] == UINT32_MAX) continue;
        int dup = 0;
        for (uint32_t j = 0; j < n; j++) if (ids[j] == sid[s]) dup = 1;
        if (!dup) ids[n++] = sid[s];
    }
    uint32_t ref = _wide_explained(ctx, _alloc_prop(ctx, _fire_wide_arith, priority, n, ids,
                               sizeof(WideArith_t)));
    if (ref == EXPR_NULL) return EXPR_NULL;
    WideArith_t *p = (WideArith_t *)dvs_spool_ptr(&ctx->pool, ref);
    for (int s = 0; s < 3; s++) {
        p->sid[s] = sid[s];
        p->k[s][0] = k[s][0]; p->k[s][1] = k[s][1];
    }
    p->width = width;
    p->sub = sub ? 1 : 0;
    return ref;
}

/* ------------------------------------------------------------------ */
/* WideZext:  w == zero_extend(n), w tier-2 unsigned, n an unsigned    */
/* narrow var of at most 63 bits (its int64 bounds are its values).    */
/*   ws.var_ids[0] = w, ws.var_ids[1] = n                               */
/* ------------------------------------------------------------------ */
typedef struct { Propagator hdr; PropWatchSect ws; } WideZext_t;

static PropResult _fire_wide_zext(Propagator *self, dvs_ctx_t *ctx) {
    WideZext_t *p = (WideZext_t *)self;
    uint32_t wid = p->ws.var_ids[0], nid = p->ws.var_ids[1];
    const Variable *vw = &ctx->vars[wid], *vn = &ctx->vars[nid];
    const uint64_t *wlo = var_lo_wide(ctx, vw), *whi = var_hi_wide(ctx, vw);
    if (wlo[1] != 0) return PROP_CONFLICT;          /* w >= 2^64 > any n */
    int64_t nlo = var_lo64(ctx, vn), nhi = var_hi64(ctx, vn);
    int64_t lo = nlo, hi = nhi;
    if (wlo[0] > (uint64_t)lo) {
        if (wlo[0] > (uint64_t)nhi) return PROP_CONFLICT;
        lo = (int64_t)wlo[0];
    }
    if (whi[1] == 0 && whi[0] < (uint64_t)hi) {
        if (whi[0] < (uint64_t)lo) return PROP_CONFLICT;
        hi = (int64_t)whi[0];
    }
    if (lo > hi) return PROP_CONFLICT;
    PropResult r;
    if (lo != nlo && (r = ctx_tighten_lb64(ctx, nid, lo)) != PROP_OK) return r;
    if (hi != nhi && (r = ctx_tighten_ub64(ctx, nid, hi)) != PROP_OK) return r;
    uint64_t b[2] = { (uint64_t)lo, 0 };
    if ((r = _wide2_tighten(ctx, wid, 1, b)) != PROP_OK) return r;
    b[0] = (uint64_t)hi;
    return _wide2_tighten(ctx, wid, 0, b);
}

uint32_t prop_add_wide_zext(dvs_ctx_t *ctx, uint32_t w_id, uint32_t n_id, uint8_t priority) {
    uint32_t ids[2] = { w_id, n_id };
    return _wide_explained(ctx, _alloc_prop(ctx, _fire_wide_zext, priority, 2, ids,
                                            sizeof(WideZext_t)));
}

static PropResult _fire_bounds_add_64(Propagator *self, dvs_ctx_t *ctx) {
    PropWatchSect *ws  = PROP_WS(self);
    uint32_t       rid = ws->var_ids[0];
    uint32_t       aid = ws->var_ids[1];
    uint32_t       bid = ws->var_ids[2];
    const Variable *rv = &ctx->vars[rid];
    const Variable *av = &ctx->vars[aid];
    const Variable *bv = &ctx->vars[bid];
    int64_t rlo = var_lo64(ctx,rv), rhi = var_hi64(ctx,rv);
    int64_t alo = var_lo64(ctx,av), ahi = var_hi64(ctx,av);
    int64_t blo = var_lo64(ctx,bv), bhi = var_hi64(ctx,bv);

    /* An operand bound that does not denote an int64 value poisons every
     * interval it feeds; drop those terms rather than computing from them. */
    int rlo_u = _bound_beyond_i64(rv, rlo), rhi_u = _bound_beyond_i64(rv, rhi);
    int alo_u = _bound_beyond_i64(av, alo), ahi_u = _bound_beyond_i64(av, ahi);
    int blo_u = _bound_beyond_i64(bv, blo), bhi_u = _bound_beyond_i64(bv, bhi);

    /* r = a + b is infeasible unless [a.lo+b.lo, a.hi+b.hi] meets [r.lo, r.hi].
     * Exact, so it also catches a fully-assigned r != a + b whose sum is out
     * of int64 range -- the case every tightening below declines. */
    {
        DvsI128 slo = _i128_add(_true_bound(av, alo), _true_bound(bv, blo));
        DvsI128 shi = _i128_add(_true_bound(av, ahi), _true_bound(bv, bhi));
        if (_i128_lt(_true_bound(rv, rhi), slo) ||
            _i128_lt(shi, _true_bound(rv, rlo)))
            return PROP_CONFLICT;
    }

    PropResult r;
    int64_t t;
    if (!alo_u && !blo_u) {                       /* r.lo >= a.lo + b.lo */
        int ok = _i64_add_chk(alo, blo, &t);
        if ((r = _tighten_lb_safe(ctx, rid, t, ok)) != PROP_OK) return r;
    }
    if (!ahi_u && !bhi_u) {                       /* r.hi <= a.hi + b.hi */
        int ok = _i64_add_chk(ahi, bhi, &t);
        if ((r = _tighten_ub_safe(ctx, rid, t, ok)) != PROP_OK) return r;
    }
    if (!rlo_u && !bhi_u) {                       /* a.lo >= r.lo - b.hi */
        int ok = _i64_sub_chk(rlo, bhi, &t);
        if ((r = _tighten_lb_safe(ctx, aid, t, ok)) != PROP_OK) return r;
    }
    if (!rhi_u && !blo_u) {                       /* a.hi <= r.hi - b.lo */
        int ok = _i64_sub_chk(rhi, blo, &t);
        if ((r = _tighten_ub_safe(ctx, aid, t, ok)) != PROP_OK) return r;
    }
    if (!rlo_u && !ahi_u) {                       /* b.lo >= r.lo - a.hi */
        int ok = _i64_sub_chk(rlo, ahi, &t);
        if ((r = _tighten_lb_safe(ctx, bid, t, ok)) != PROP_OK) return r;
    }
    if (!rhi_u && !alo_u) {                       /* b.hi <= r.hi - a.lo */
        int ok = _i64_sub_chk(rhi, alo, &t);
        if ((r = _tighten_ub_safe(ctx, bid, t, ok)) != PROP_OK) return r;
    }
    return PROP_OK;
}
/* Explain: r = a + b. Two-literal explanations using current bounds. */
static int _explain_bounds_add_64(Propagator *self, dvs_ctx_t *ctx,
                                   uint32_t var_id, uint8_t is_lb,
                                   int64_t new_bound, Explanation *out) {
    PropWatchSect *ws = PROP_WS(self);
    uint32_t rid = ws->var_ids[0];
    uint32_t aid = ws->var_ids[1];
    uint32_t bid = ws->var_ids[2];
    out->n_lits = 2;
    for (int i = 0; i < 2; i++) {
        out->lits[i]._pad[0] = out->lits[i]._pad[1] = out->lits[i].lflags = 0;
    }
    /* For each tightening direction, build a sound explanation using
     * the current bounds on the two "other" variables. Monotonicity
     * keeps these literals true at conflict-analysis time. */
    if (var_id == rid && is_lb) {
        /* r.lo >= new_bound because a.lo + b.lo >= new_bound */
        int64_t alo = var_lo64(ctx, &ctx->vars[aid]);
        int64_t blo = var_lo64(ctx, &ctx->vars[bid]);
        out->lits[0].var_id = aid; out->lits[0].is_lb = 1; out->lits[0].bound = alo;
        out->lits[1].var_id = bid; out->lits[1].is_lb = 1; out->lits[1].bound = blo;
        return 0;
    }
    if (var_id == rid && !is_lb) {
        int64_t ahi = var_hi64(ctx, &ctx->vars[aid]);
        int64_t bhi = var_hi64(ctx, &ctx->vars[bid]);
        out->lits[0].var_id = aid; out->lits[0].is_lb = 0; out->lits[0].bound = ahi;
        out->lits[1].var_id = bid; out->lits[1].is_lb = 0; out->lits[1].bound = bhi;
        return 0;
    }
    if (var_id == aid && is_lb) {
        /* a.lo >= new_bound because r.lo - b.hi >= new_bound */
        int64_t rlo = var_lo64(ctx, &ctx->vars[rid]);
        int64_t bhi = var_hi64(ctx, &ctx->vars[bid]);
        out->lits[0].var_id = rid; out->lits[0].is_lb = 1; out->lits[0].bound = rlo;
        out->lits[1].var_id = bid; out->lits[1].is_lb = 0; out->lits[1].bound = bhi;
        return 0;
    }
    if (var_id == aid && !is_lb) {
        int64_t rhi = var_hi64(ctx, &ctx->vars[rid]);
        int64_t blo = var_lo64(ctx, &ctx->vars[bid]);
        out->lits[0].var_id = rid; out->lits[0].is_lb = 0; out->lits[0].bound = rhi;
        out->lits[1].var_id = bid; out->lits[1].is_lb = 1; out->lits[1].bound = blo;
        return 0;
    }
    if (var_id == bid && is_lb) {
        int64_t rlo = var_lo64(ctx, &ctx->vars[rid]);
        int64_t ahi = var_hi64(ctx, &ctx->vars[aid]);
        out->lits[0].var_id = rid; out->lits[0].is_lb = 1; out->lits[0].bound = rlo;
        out->lits[1].var_id = aid; out->lits[1].is_lb = 0; out->lits[1].bound = ahi;
        return 0;
    }
    if (var_id == bid && !is_lb) {
        int64_t rhi = var_hi64(ctx, &ctx->vars[rid]);
        int64_t alo = var_lo64(ctx, &ctx->vars[aid]);
        out->lits[0].var_id = rid; out->lits[0].is_lb = 0; out->lits[0].bound = rhi;
        out->lits[1].var_id = aid; out->lits[1].is_lb = 1; out->lits[1].bound = alo;
        return 0;
    }
    return -1;
}
uint32_t prop_add_bounds_add_64(dvs_ctx_t *ctx, uint32_t r_id, uint32_t a_id, uint32_t b_id, uint8_t priority) {
    uint32_t ids[3] = { r_id, a_id, b_id };
    uint32_t ref = _alloc_prop(ctx, _fire_bounds_add_64, priority, 3, ids, sizeof(BoundsAdd_64_t));
    if (ref != EXPR_NULL) {
        Propagator *p = (Propagator *)dvs_spool_ptr(&ctx->pool, ref);
        p->explain = _explain_bounds_add_64;
    }
    return ref;
}

/* ------------------------------------------------------------------ */
/* BvAddConst_64:  r = (x + c) mod 2^width  (BV modular add with const) */
/*   var_ids[0]=r, var_ids[1]=x                                       */
/* ------------------------------------------------------------------ */
static PropResult _fire_bvadd_const_64(Propagator *self, dvs_ctx_t *ctx) {
    PropWatchSect *ws  = PROP_WS(self);
    uint32_t       rid = ws->var_ids[0];
    uint32_t       xid = ws->var_ids[1];
    BvAddConst_64_t *bp = (BvAddConst_64_t *)self;
    uint8_t  w = bp->width;
    uint64_t c = bp->c;

    /* w==64 is not handled cleanly: bounds are stored signed and the wrap
     * would split [0, 2^63-1] vs [2^63, 2^64-1] in ways that mix with
     * sign. Fall back to non-modular bounds (caller should use the
     * regular bounds_add path for w=64). */
    if (w == 0 || w >= 64) return PROP_OK;

    uint64_t M = (uint64_t)1 << w;
    /* c reduced mod M; the constructor already does this but be defensive */
    c &= (M - 1);

    uint64_t xlo = (uint64_t)var_lo64(ctx, &ctx->vars[xid]);
    uint64_t xhi = (uint64_t)var_hi64(ctx, &ctx->vars[xid]);

    PropResult res;

    /* Forward: r = (x + c) mod M.  Three sub-cases by where xlo+c, xhi+c
     * land relative to M:
     *   - xhi+c < M           : no wrap, single interval [xlo+c, xhi+c]
     *   - xlo+c >= M          : full wrap, single interval [xlo+c-M, xhi+c-M]
     *   - else                : partial wrap, two disjoint intervals
     *                           [xlo+c, M-1] ∪ [0, xhi+c-M]. We only
     *                           tighten when r's current interval lies
     *                           entirely inside one piece. */
    if (xhi + c < M) {
        if ((res = ctx_tighten_lb64(ctx, rid, (int64_t)(xlo + c))) != PROP_OK) return res;
        if ((res = ctx_tighten_ub64(ctx, rid, (int64_t)(xhi + c))) != PROP_OK) return res;
    } else if (xlo + c >= M) {
        if ((res = ctx_tighten_lb64(ctx, rid, (int64_t)(xlo + c - M))) != PROP_OK) return res;
        if ((res = ctx_tighten_ub64(ctx, rid, (int64_t)(xhi + c - M))) != PROP_OK) return res;
    } else {
        uint64_t up_lo = xlo + c;            /* lower bound of upper piece */
        uint64_t low_hi = xhi + c - M;       /* upper bound of lower piece */
        uint64_t rlo = (uint64_t)var_lo64(ctx, &ctx->vars[rid]);
        uint64_t rhi = (uint64_t)var_hi64(ctx, &ctx->vars[rid]);
        if (rlo > low_hi) {
            /* r confined to upper piece [up_lo, M-1] */
            if ((res = ctx_tighten_lb64(ctx, rid, (int64_t)up_lo)) != PROP_OK) return res;
            if ((res = ctx_tighten_ub64(ctx, rid, (int64_t)(M - 1))) != PROP_OK) return res;
        } else if (rhi < up_lo) {
            /* r confined to lower piece [0, low_hi] */
            if ((res = ctx_tighten_lb64(ctx, rid, 0)) != PROP_OK) return res;
            if ((res = ctx_tighten_ub64(ctx, rid, (int64_t)low_hi)) != PROP_OK) return res;
        }
    }

    /* Backward: x = (r - c) mod M = (r + (M-c)) mod M */
    uint64_t nc  = (c == 0) ? 0 : (M - c);
    uint64_t rlo = (uint64_t)var_lo64(ctx, &ctx->vars[rid]);
    uint64_t rhi = (uint64_t)var_hi64(ctx, &ctx->vars[rid]);

    if (rhi + nc < M) {
        if ((res = ctx_tighten_lb64(ctx, xid, (int64_t)(rlo + nc))) != PROP_OK) return res;
        if ((res = ctx_tighten_ub64(ctx, xid, (int64_t)(rhi + nc))) != PROP_OK) return res;
    } else if (rlo + nc >= M) {
        if ((res = ctx_tighten_lb64(ctx, xid, (int64_t)(rlo + nc - M))) != PROP_OK) return res;
        if ((res = ctx_tighten_ub64(ctx, xid, (int64_t)(rhi + nc - M))) != PROP_OK) return res;
    } else {
        uint64_t up_lo  = rlo + nc;
        uint64_t low_hi = rhi + nc - M;
        uint64_t xlo_cur = (uint64_t)var_lo64(ctx, &ctx->vars[xid]);
        uint64_t xhi_cur = (uint64_t)var_hi64(ctx, &ctx->vars[xid]);
        if (xlo_cur > low_hi) {
            if ((res = ctx_tighten_lb64(ctx, xid, (int64_t)up_lo)) != PROP_OK) return res;
            if ((res = ctx_tighten_ub64(ctx, xid, (int64_t)(M - 1))) != PROP_OK) return res;
        } else if (xhi_cur < up_lo) {
            if ((res = ctx_tighten_lb64(ctx, xid, 0)) != PROP_OK) return res;
            if ((res = ctx_tighten_ub64(ctx, xid, (int64_t)low_hi)) != PROP_OK) return res;
        }
    }

    return PROP_OK;
}

/* Explain: r = (x + c) mod 2^w. The modular tightening depends on the
 * full current domain of the other variable (since wrap can split the
 * feasible region into two pieces). Conservative sound explanation:
 * both LB and UB of the "other" variable. */
static int _explain_bvadd_const_64(Propagator *self, dvs_ctx_t *ctx,
                                    uint32_t var_id, uint8_t is_lb,
                                    int64_t new_bound, Explanation *out) {
    (void)is_lb; (void)new_bound;
    PropWatchSect *ws = PROP_WS(self);
    uint32_t rid = ws->var_ids[0];
    uint32_t xid = ws->var_ids[1];
    uint32_t other = (var_id == rid) ? xid : (var_id == xid ? rid : EXPR_NULL);
    if (other == EXPR_NULL) return -1;
    int64_t olo = var_lo64(ctx, &ctx->vars[other]);
    int64_t ohi = var_hi64(ctx, &ctx->vars[other]);
    out->n_lits = 2;
    out->lits[0].var_id = other; out->lits[0].is_lb = 1; out->lits[0].bound = olo;
    out->lits[0]._pad[0] = out->lits[0]._pad[1] = out->lits[0].lflags = 0;
    out->lits[1].var_id = other; out->lits[1].is_lb = 0; out->lits[1].bound = ohi;
    out->lits[1]._pad[0] = out->lits[1]._pad[1] = out->lits[1].lflags = 0;
    return 0;
}

uint32_t prop_add_bvadd_const_64(dvs_ctx_t *ctx, uint32_t r_id, uint32_t x_id,
                                  uint64_t c, uint8_t width, uint8_t priority) {
    /* Reduce c mod 2^width */
    if (width < 64) c &= ((uint64_t)1 << width) - 1;
    uint32_t ids[2] = { r_id, x_id };
    uint32_t ref = _alloc_prop(ctx, _fire_bvadd_const_64, priority, 2, ids,
                                sizeof(BvAddConst_64_t));
    if (ref == EXPR_NULL) return ref;
    BvAddConst_64_t *bp = (BvAddConst_64_t *)dvs_spool_ptr(&ctx->pool, ref);
    bp->c     = c;
    bp->width = width;
    Propagator *p = (Propagator *)dvs_spool_ptr(&ctx->pool, ref);
    p->explain = _explain_bvadd_const_64;
    return ref;
}

/* ------------------------------------------------------------------ */
/* BvBin_64: modular fixed-width 2's-complement var-var arithmetic.    */
/*   r = (a op b) mod 2^w  for op in {ADD, SUB, MUL, SHL}, width 1..63 */
/*   var_ids[0]=r, var_ids[1]=a, var_ids[2]=b.                         */
/*                                                                     */
/* SIGNEDNESS: every variable's signed/unsigned [lo,hi] (which fits in */
/* the w-bit width, so hi-lo < 2^w) maps to a contiguous *modular*     */
/* interval of w-bit unsigned residues. With mask = 2^w-1 the residue  */
/* set is { (lo&mask + i) mod 2^w : 0 <= i <= hi-lo }, represented as a */
/* (start, len) pair. This is bit-identical for signed and unsigned    */
/* operands because 2's-complement add/sub/mul wrap == unsigned mod    */
/* 2^w. All modular arithmetic below is therefore signedness-agnostic; */
/* signedness only re-enters when we map a residue interval back onto a */
/* signed result variable's [lo,hi] for tightening.                    */
/* ------------------------------------------------------------------ */

/* A modular interval over residues mod M = 2^w, w in 1..64:
 *   { (start + i) mod M : 0 <= i <= span }        (full: every residue)
 * `span` (= length - 1) rather than the length, so that M = 2^64 needs no
 * 128-bit arithmetic: span <= M - 1 always fits a uint64. */
typedef struct { uint64_t start; uint64_t span; int full; } ModIv;

static inline uint64_t _bv_mask(uint8_t w) {
    return (w >= 64) ? ~(uint64_t)0 : (((uint64_t)1 << w) - 1);
}

static ModIv _modiv_full(void) {
    ModIv r; r.start = 0; r.span = 0; r.full = 1; return r;
}

static ModIv _modiv_one(uint64_t v) {
    ModIv r; r.start = v; r.span = 0; r.full = 0; return r;
}

/* Number of residues is 1? */
static inline int _modiv_single(ModIv x) { return !x.full && x.span == 0; }

/* Convert a variable's current [lo,hi] domain to its modular interval. The
 * domain is contiguous in the var's own order, and `hi - lo` computed in
 * uint64 is its span for a signed var and for an unsigned one (whose 64-bit
 * bounds are bit patterns ordered unsigned) alike. */
static ModIv _var_modiv(dvs_ctx_t *ctx, uint32_t id, uint8_t w) {
    uint64_t mask = _bv_mask(w);
    int64_t lo = var_lo64(ctx, &ctx->vars[id]);
    int64_t hi = var_hi64(ctx, &ctx->vars[id]);
    uint64_t span = (uint64_t)hi - (uint64_t)lo;
    if (span >= mask) return _modiv_full();
    ModIv iv;
    iv.start = (uint64_t)lo & mask;
    iv.span  = span;
    iv.full  = 0;
    return iv;
}

/* Tighten variable `id` so that its residues mod 2^w are confined to `iv`.
 * SOUND: only removes values proven infeasible.
 *
 * `id` may be narrower than w (an operand extended to the context width).
 * Its values then occupy at most two residue blocks: the non-negative values
 * [0, P] at the bottom and, for a signed var, the negative values
 * [M - half, M - 1] at the top (value = residue - M). We intersect a
 * non-wrapping `iv` with each block and tighten the var to the value-space
 * hull of what is left (a sound superset); nothing left is a conflict. */
static PropResult _tighten_to_modiv(dvs_ctx_t *ctx, uint32_t id,
                                    ModIv iv, uint8_t w) {
    if (iv.full) return PROP_OK;               /* nothing to learn */
    uint64_t mask = _bv_mask(w);
    uint64_t a0 = iv.start;
    uint64_t a1 = (iv.start + iv.span) & mask;
    if (a1 < a0) return PROP_OK;               /* wraps: keep it simple & sound */

    const Variable *v = &ctx->vars[id];
    int signed_v = (v->flags & VAR_SIGNED) != 0;
    uint8_t vw = (uint8_t)v->width;
    if (vw == 0 || vw > w) return PROP_OK;     /* wider than the modulus: skip */

    int64_t new_lo, new_hi;
    if (!signed_v) {
        /* Values are residues in [0, vmax]. */
        uint64_t vmax = _bv_mask(vw);
        if (a0 > vmax) return PROP_CONFLICT;
        uint64_t hi = (a1 < vmax) ? a1 : vmax;
        new_lo = (int64_t)a0;                  /* bit patterns for width 64 */
        new_hi = (int64_t)hi;
    } else {
        uint64_t half  = (uint64_t)1 << (vw - 1);
        uint64_t pmax  = half - 1;                  /* top non-negative residue */
        uint64_t nmin  = (0 - half) & mask;         /* M - half */
        uint64_t Mlow  = (w >= 64) ? 0 : ((uint64_t)1 << w);  /* M mod 2^64 */
        int has_p = (a0 <= pmax);
        int has_n = (a1 >= nmin);
        if (!has_p && !has_n) return PROP_CONFLICT;
        if (has_n) {
            uint64_t n_lo = (a0 > nmin) ? a0 : nmin;
            new_lo = (int64_t)(n_lo - Mlow);        /* residue - M */
        } else {
            new_lo = (int64_t)a0;
        }
        if (has_p) {
            new_hi = (int64_t)((a1 < pmax) ? a1 : pmax);
        } else {
            new_hi = (int64_t)(a1 - Mlow);
        }
    }
    int64_t cur_lo = var_lo64(ctx, v);
    int64_t cur_hi = var_hi64(ctx, v);
    PropResult res;
    if ((res = ctx_tighten_lb64(ctx, id, var_b_max(v, new_lo, cur_lo))) != PROP_OK)
        return res;
    if ((res = ctx_tighten_ub64(ctx, id, var_b_min(v, new_hi, cur_hi))) != PROP_OK)
        return res;
    return PROP_OK;
}

/* Minkowski sum of two modular intervals (exact). */
static ModIv _modiv_add(ModIv x, ModIv y, uint8_t w) {
    uint64_t mask = _bv_mask(w);
    if (x.full || y.full) return _modiv_full();
    uint64_t span;
    if (dvs_add_u64_ovf(x.span, y.span, &span) || span >= mask)
        return _modiv_full();
    ModIv r;
    r.start = (x.start + y.start) & mask;
    r.span  = span;
    r.full  = 0;
    return r;
}

/* Negate a modular interval: { (-u) mod M : u in iv } (exact). */
static ModIv _modiv_neg(ModIv x, uint8_t w) {
    uint64_t mask = _bv_mask(w);
    if (x.full) return x;
    uint64_t hi = (x.start + x.span) & mask;
    ModIv r;
    r.start = (0 - hi) & mask;            /* -hi mod M is the new lowest */
    r.span  = x.span;
    r.full  = 0;
    return r;
}

/* Lift a modular interval to a contiguous INTEGER interval of the same
 * residues: either [start, start+span] or, when the residues sit in the top
 * half of the range, [start-M, start+span-M] (their negative, 2's-complement
 * reading). Picks the one of smaller magnitude so products stay small.
 * Returns 0 if neither fits an int64. */
static int _modiv_lift(ModIv x, uint8_t w, int64_t *lo, int64_t *hi) {
    uint64_t end;
    int u_ok = !dvs_add_u64_ovf(x.start, x.span, &end) &&
               end <= (uint64_t)INT64_MAX;
    uint64_t half = (uint64_t)1 << (w - 1);
    int s_ok = (x.start >= half);
    int64_t slo = 0, shi = 0;
    if (s_ok) {
        uint64_t Mlow = (w >= 64) ? 0 : ((uint64_t)1 << w);
        slo = (int64_t)(x.start - Mlow);        /* start - M, < 0 */
        if (x.span > (uint64_t)INT64_MAX ||
            dvs_add_i64_ovf(slo, (int64_t)x.span, &shi)) s_ok = 0;
    }
    if (u_ok && (!s_ok || end <= (uint64_t)0 - (uint64_t)slo)) {
        *lo = (int64_t)x.start; *hi = (int64_t)end; return 1;
    }
    if (s_ok) { *lo = slo; *hi = shi; return 1; }
    return 0;
}

/* Product of two modular intervals, bounded soundly. Each is lifted to an
 * integer interval of the same residues; the integer Minkowski product
 * (min/max of the four corner products) reduced mod M is a sound superset
 * of the true residue set, unless its span reaches M (then: full). */
static ModIv _modiv_mul(ModIv x, ModIv y, uint8_t w) {
    uint64_t mask = _bv_mask(w);
    /* A singleton-zero operand forces the product to 0 regardless of the
     * other operand's range (handle before the full-domain shortcut). */
    if ((_modiv_single(x) && x.start == 0) || (_modiv_single(y) && y.start == 0))
        return _modiv_one(0);
    if (_modiv_single(x) && _modiv_single(y))       /* exact, wraps mod 2^w */
        return _modiv_one((x.start * y.start) & mask);
    if (x.full || y.full) return _modiv_full();
    int64_t xl, xh, yl, yh;
    if (!_modiv_lift(x, w, &xl, &xh) || !_modiv_lift(y, w, &yl, &yh))
        return _modiv_full();
    int64_t p[4];
    if (dvs_mul_i64_ovf(xl, yl, &p[0]) | dvs_mul_i64_ovf(xl, yh, &p[1]) |
        dvs_mul_i64_ovf(xh, yl, &p[2]) | dvs_mul_i64_ovf(xh, yh, &p[3]))
        return _modiv_full();
    int64_t plo = p[0], phi = p[0];
    for (int i = 1; i < 4; i++) {
        if (p[i] < plo) plo = p[i];
        if (p[i] > phi) phi = p[i];
    }
    uint64_t span = (uint64_t)phi - (uint64_t)plo;
    if (span >= mask) return _modiv_full();
    ModIv r;
    r.start = (uint64_t)plo & mask;
    r.span  = span;
    r.full  = 0;
    return r;
}

/* Shift-left of a modular interval by a shift-amount interval [s0,s1]
 * (s0,s1 are actual non-negative shift counts). Sound superset. */
static ModIv _modiv_shl(ModIv x, uint64_t s0, uint64_t s1, uint8_t w) {
    uint64_t mask = _bv_mask(w);
    /* Any shift >= w produces residue 0 (checked before the full-domain
     * shortcut: even a full-domain operand shifted out is exactly 0). */
    if (s0 >= w) return _modiv_one(0);   /* all shifts -> 0 */
    if (_modiv_single(x) && s0 == s1)    /* exact, wraps mod 2^w */
        return _modiv_one((x.start << s0) & mask);
    if (x.full) return _modiv_full();
    int has_zero = (s1 >= w);
    uint64_t eff_hi = (s1 >= w) ? (uint64_t)(w - 1) : s1;
    uint64_t xlo = x.start, xhi;
    if (dvs_add_u64_ovf(x.start, x.span, &xhi)) return _modiv_full();
    /* Representative integer interval over shifts [s0, eff_hi]:
     * min value = xlo << s0, max value = xhi << eff_hi (monotone). */
    if (eff_hi >= 64) return _modiv_full();
    uint64_t plo = xlo << s0;
    uint64_t phi = xhi << eff_hi;
    if (xhi != 0 && (phi >> eff_hi) != xhi) return _modiv_full();  /* overflow */
    if (xlo != 0 && (plo >> s0) != xlo) return _modiv_full();
    ModIv shifted;
    if (phi - plo >= mask) return _modiv_full();
    shifted.start = plo & mask;
    shifted.span  = phi - plo;
    shifted.full  = 0;
    if (!has_zero) return shifted;
    /* Union {0} with `shifted`. If 0 already inside, no change. Else we
     * cannot represent a non-contiguous union as one modular interval, so
     * fall back to the full domain (sound, weak). */
    uint64_t s_lo = shifted.start;
    uint64_t s_hi = (shifted.start + shifted.span) & mask;
    int zero_in = (s_lo <= s_hi) ? (s_lo == 0) : 1;
    if (zero_in) return shifted;
    return _modiv_full();
}

/* The inverse of an odd k modulo 2^64 (Newton: each step doubles the
 * correct low bits, from 3 for x = k). Modulo 2^w it is this, masked. */
static uint64_t _inv_odd_u64(uint64_t k) {
    uint64_t x = k;
    for (int i = 0; i < 5; i++) x *= 2 - k * x;
    return x;
}

/* Backward tighten for r = (a * k) mod M with k a singleton residue, used
 * to detect infeasible r values and pin `a` once `r` is fixed. We solve
 *   a*k ≡ rr (mod M)
 * for the (singleton) required residue rr. SOUND and, crucially, returns
 * PROP_CONFLICT when no `a` residue can produce the required r (e.g. r odd
 * but k even) — this keeps the chronological search complete when r is a
 * decision variable. M = 2^w, so with k = ko * 2^t (ko odd) the solutions
 * exist iff the low t bits of rr are 0, and are the g = 2^t residues
 *   a0 + j * 2^(w-t),  a0 = (rr >> t) * inv(ko)  (mod 2^(w-t)).
 * Everything stays in uint64 (no 2^w is formed), so w = 64 is handled like
 * any other width. We pin `a` when the solution is unique (g==1) or narrow
 * it to the bounding range of its feasible solutions: for an unsigned `a`
 * the first and last of the progression inside its domain, in O(1); for a
 * signed one by enumeration when g is small (skipped otherwise: sound,
 * weaker). */
#define BV_MUL_BACK_MAX_SOLS 4096u
static PropResult _bv_mul_back_singleton(dvs_ctx_t *ctx, uint32_t aid,
                                         uint64_t k, ModIv R, uint8_t w) {
    if (!_modiv_single(R)) return PROP_OK;   /* only when r is fixed */
    uint64_t mask = _bv_mask(w);
    uint64_t rr = R.start;
    k &= mask;
    if (k == 0) {
        if (rr != 0) return PROP_CONFLICT;   /* 0 != rr -> infeasible */
        return PROP_OK;
    }
    unsigned t = (unsigned)__builtin_ctzll(k);   /* < w, as k != 0 mod 2^w */
    uint64_t g = (uint64_t)1 << t;
    if (rr & (g - 1)) return PROP_CONFLICT;      /* no solution -> conflict */
    uint64_t maskg = _bv_mask((uint8_t)(w - t));
    uint64_t a0 = ((rr >> t) * _inv_odd_u64(k >> t)) & maskg;

    if (g == 1)                           /* unique solution */
        return _tighten_to_modiv(ctx, aid, _modiv_one(a0), w);

    const Variable *v = &ctx->vars[aid];
    uint8_t  vw = (uint8_t)v->width;
    if (vw == 0 || vw > w) return PROP_OK;
    int64_t  cur_lo = var_lo64(ctx, v);
    int64_t  cur_hi = var_hi64(ctx, v);
    PropResult res;
    if (!(v->flags & VAR_SIGNED)) {
        /* Values are the residues themselves (patterns at 64 bits, in
         * uint64 order): the solutions in [lo, hi] are those of the
         * progression a0 + j * step, step = 2^(w-t). */
        uint64_t lo = (uint64_t)cur_lo, hi = (uint64_t)cur_hi;
        if (hi > _bv_mask(vw)) hi = _bv_mask(vw);
        if (lo > hi) return PROP_CONFLICT;
        uint64_t sm = maskg;                          /* step - 1 */
        uint64_t first = lo + ((a0 - lo) & sm);       /* least solution >= lo */
        if (first < lo || first > hi) return PROP_CONFLICT;  /* (< lo: wrapped) */
        uint64_t last = hi - ((hi - a0) & sm);        /* greatest <= hi */
        if ((res = ctx_tighten_lb64(ctx, aid, (int64_t)first)) != PROP_OK) return res;
        if ((res = ctx_tighten_ub64(ctx, aid, (int64_t)last)) != PROP_OK) return res;
        return PROP_OK;
    }
    if (g > BV_MUL_BACK_MAX_SOLS) return PROP_OK;  /* too many: skip (sound) */

    /* Enumerate the g feasible residues; tighten the operand to the hull of
     * those inside its domain; none -> conflict. */
    int      found = 0;
    int64_t  fmin = 0, fmax = 0;
    for (uint64_t j = 0; j < g; j++) {
        uint64_t r0 = (a0 + (j << (w - t))) & mask;
        uint64_t half = (uint64_t)1 << (vw - 1);
        uint64_t nmin = mask - half + 1;                /* M - half */
        int64_t  val;
        if (r0 < half)                 val = (int64_t)r0;
        else if (r0 >= nmin)           val = (int64_t)(r0 - nmin) - (int64_t)half;
        else                           continue;       /* not a value of v */
        if (val < cur_lo || val > cur_hi) continue;
        if (!found) { fmin = fmax = val; found = 1; }
        else { if (val < fmin) fmin = val; if (val > fmax) fmax = val; }
    }
    if (!found) return PROP_CONFLICT;     /* no feasible operand value */
    if ((res = ctx_tighten_lb64(ctx, aid, fmin)) != PROP_OK) return res;
    if ((res = ctx_tighten_ub64(ctx, aid, fmax)) != PROP_OK) return res;
    return PROP_OK;
}

/* Derive the shift-amount range from the shift operand's *unsigned w-bit
 * pattern* (matching SystemVerilog / the model validator, which uses the
 * unsigned value of the shift operand). Returns 1 if the patterns form a
 * contiguous range [s0,s1]; 0 if they wrap (non-contiguous) and the caller
 * should fall back to the full domain (sound). */
static int _shift_range(ModIv B, uint8_t w, uint64_t *s0, uint64_t *s1) {
    uint64_t mask = _bv_mask(w);
    if (B.full) { *s0 = 0; *s1 = mask; return 1; }
    uint64_t hi = (B.start + B.span) & mask;
    if (hi < B.start) return 0;   /* wraps: non-contiguous pattern set */
    *s0 = B.start;
    *s1 = hi;
    return 1;
}

/* The shift-amount range [s0,s1] read from the amount's REAL value. Its
 * residue mod 2^w (_shift_range) only stands for the value when the amount
 * var is no wider than w; a wider amount (an 8-bit amount of a 4-bit shift,
 * a 16-bit one of an 8-bit shift) aliases: 16 is residue 0 mod 16 but shifts
 * everything out. Any amount >= w acts the same, so values are clamped to w,
 * which keeps the range exact. */
static int _shift_amount_range(dvs_ctx_t *ctx, uint32_t bid, ModIv B, uint8_t w,
                               uint64_t *s0, uint64_t *s1) {
    const Variable *bv = &ctx->vars[bid];
    if (bv->width <= w) return _shift_range(B, w, s0, s1);
    int64_t lo = var_lo64(ctx, bv), hi = var_hi64(ctx, bv);
    if ((bv->flags & VAR_SIGNED) && lo < 0)
        return 0;                          /* a negative signed amount */
    /* (an unsigned 64-bit amount's bounds are unsigned patterns) */
    uint64_t ulo = (uint64_t)lo, uhi = (uint64_t)hi;
    *s0 = ulo > w ? w : ulo;
    *s1 = uhi > w ? w : uhi;
    return 1;
}

/* Bounds of an unsigned, non-wrapping product r = a * b by interval division:
 * a in [ceil(lo(r) / hi(b)), floor(hi(r) / lo(b))], and likewise b; a
 * positive r makes both operands positive. Applies only when every variable
 * is unsigned and no wider than w and hi(a) * hi(b) < 2^w, which is when the
 * modular product is the integer one. SOUND: removes only values no product
 * in r can use. */
static PropResult _bv_mul_divide(dvs_ctx_t *ctx, uint32_t rid, uint32_t aid,
                                 uint32_t bid, uint8_t w) {
    const uint32_t ids[3] = { rid, aid, bid };
    for (int i = 0; i < 3; i++) {
        const Variable *v = &ctx->vars[ids[i]];
        if ((v->flags & VAR_SIGNED) || v->width == 0 || v->width > w) return PROP_OK;
    }
    const uint64_t mask = _bv_mask(w);
    uint64_t rlo = (uint64_t)var_lo64(ctx, &ctx->vars[rid]);
    uint64_t rhi = (uint64_t)var_hi64(ctx, &ctx->vars[rid]);
    uint64_t ahi = (uint64_t)var_hi64(ctx, &ctx->vars[aid]);
    uint64_t bhi = (uint64_t)var_hi64(ctx, &ctx->vars[bid]);
    if (ahi != 0 && bhi > mask / ahi) return PROP_OK;        /* may wrap */
    PropResult res;
    for (int k = 0; k < 2; k++) {
        uint32_t x = k ? bid : aid, y = k ? aid : bid;       /* x = r / y */
        uint64_t ylo = (uint64_t)var_lo64(ctx, &ctx->vars[y]);
        uint64_t yhi = (uint64_t)var_hi64(ctx, &ctx->vars[y]);
        if (rlo > 0) {
            if (yhi == 0) return PROP_CONFLICT;              /* r >= 1, y == 0 */
            uint64_t need = rlo / yhi + (rlo % yhi != 0);    /* ceil(rlo / yhi) */
            if ((res = ctx_tighten_lb64(ctx, x, (int64_t)need)) != PROP_OK) return res;
        }
        if (ylo > 0) {
            if ((res = ctx_tighten_ub64(ctx, x, (int64_t)(rhi / ylo))) != PROP_OK)
                return res;
        }
    }
    return PROP_OK;
}

/* r == x * x (one variable on both sides: a square). When the square cannot
 * wrap -- everything unsigned and hi(x)^2 < 2^w -- x lies between the integer
 * square roots of r's bounds: x in [ceil(sqrt(lo r)), floor(sqrt(hi r))]. So
 * a fixed r pins x, or is a conflict when r is not a perfect square; without
 * this a fixed r taught x only r / hi(x), and the search tried x's values
 * one by one for a square it could not find. When the square may wrap, a
 * fixed r must still be a square mod 2^w (dvs_is_square_residue). SOUND. */
static PropResult _bv_square(dvs_ctx_t *ctx, uint32_t rid, uint32_t xid, uint8_t w) {
    const Variable *rv = &ctx->vars[rid], *xv = &ctx->vars[xid];
    if ((rv->flags | xv->flags) & VAR_SIGNED) return PROP_OK;
    if (rv->width == 0 || rv->width > w || xv->width == 0 || xv->width > w) return PROP_OK;
    const uint64_t mask = _bv_mask(w);
    uint64_t rlo = (uint64_t)var_lo64(ctx, rv), rhi = (uint64_t)var_hi64(ctx, rv);
    uint64_t xhi = (uint64_t)var_hi64(ctx, xv);
    if (xhi <= dvs_isqrt_u64(mask)) {
        PropResult res;
        uint64_t lo = dvs_isqrt_ceil_u64(rlo), hi = dvs_isqrt_u64(rhi);
        if (lo > hi) return PROP_CONFLICT;
        if ((res = ctx_tighten_lb64(ctx, xid, (int64_t)lo)) != PROP_OK) return res;
        if ((res = ctx_tighten_ub64(ctx, xid, (int64_t)hi)) != PROP_OK) return res;
        return PROP_OK;
    }
    if (rlo == rhi && !dvs_is_square_residue(rlo, w)) return PROP_CONFLICT;
    return PROP_OK;
}

/* r == a * b, a and b distinct, with r fixed to K and no wrap possible
 * (unsigned, hi(a) * hi(b) < 2^w): each operand is a divisor of K whose
 * cofactor lies in the other operand's domain. Each operand narrows to the
 * smallest and largest such divisor; none is a conflict. Interval division
 * (_bv_mul_divide) narrows to [ceil(K / hi(b)), K / lo(b)] but cannot see
 * that most values there do not divide K, so `a * b == K` was searched one
 * value of `a` at a time. The value picker draws from the same divisors
 * (_pick_mul_divisor in dvs_search.c). SOUND. */
#define BV_MUL_MAX_DIVISORS (1u << 17)
static PropResult _bv_mul_divisors(dvs_ctx_t *ctx, uint32_t rid, uint32_t aid,
                                   uint32_t bid, uint8_t w) {
    const uint32_t ids[3] = { rid, aid, bid };
    for (int i = 0; i < 3; i++) {
        const Variable *v = &ctx->vars[ids[i]];
        if ((v->flags & VAR_SIGNED) || v->width == 0 || v->width > w) return PROP_OK;
    }
    uint64_t K = (uint64_t)var_lo64(ctx, &ctx->vars[rid]);
    if (K == 0 || (uint64_t)var_hi64(ctx, &ctx->vars[rid]) != K) return PROP_OK;
    const uint64_t mask = _bv_mask(w);
    uint64_t ahi = (uint64_t)var_hi64(ctx, &ctx->vars[aid]);
    uint64_t bhi = (uint64_t)var_hi64(ctx, &ctx->vars[bid]);
    if (ahi != 0 && bhi > mask / ahi) return PROP_OK;        /* may wrap */
    for (int k = 0; k < 2; k++) {
        uint32_t x = k ? bid : aid, y = k ? aid : bid;
        uint64_t xlo = (uint64_t)var_lo64(ctx, &ctx->vars[x]);
        uint64_t xhi = (uint64_t)var_hi64(ctx, &ctx->vars[x]);
        if (xlo == xhi) continue;                            /* the singleton rule's */
        uint64_t ylo = (uint64_t)var_lo64(ctx, &ctx->vars[y]);
        uint64_t yhi = (uint64_t)var_hi64(ctx, &ctx->vars[y]);
        if (yhi == 0) return PROP_CONFLICT;
        uint64_t L = K / yhi + (K % yhi != 0), U = ylo ? K / ylo : xhi;
        if (L < xlo) L = xlo;
        if (U > xhi) U = xhi;
        if (L > U) return PROP_CONFLICT;
        if (!dvs_divisors(&ctx->divisors, K, BV_MUL_MAX_DIVISORS)) return PROP_OK;
        uint32_t i = dvs_divisors_lower(&ctx->divisors, L);
        uint32_t j = dvs_divisors_upper(&ctx->divisors, U);
        if (i >= j) return PROP_CONFLICT;
        PropResult res;
        if ((res = ctx_tighten_lb64(ctx, x, (int64_t)ctx->divisors.divs[i])) != PROP_OK) return res;
        if ((res = ctx_tighten_ub64(ctx, x, (int64_t)ctx->divisors.divs[j - 1])) != PROP_OK) return res;
    }
    return PROP_OK;
}

/* r = a + b, unsigned, where a + b cannot carry: r is the integer sum, so
 * a <= hi(r) - lo(b) and a >= lo(r) - hi(b), and likewise for b. The
 * modular backward step above cannot see this when r - b wraps as an
 * interval (r = 200, b in [0,255]: r - b spans 2^w - 55 .. 200), so it
 * kept a's upper bound, and a sum of extends `zext(a) + zext(b) + zext(c)
 * == 200` never narrowed an operand's upper bound (A4b in
 * docs/accuracy_closure_plan.md). The conditions are those under which
 * _explain_bvsum_lifted explains each bound it sets. */
static int _bvsum_exact(dvs_ctx_t *ctx, uint32_t X, uint32_t Y, uint32_t Z, uint8_t w) {
    if (w == 0 || w > 64 || Y == Z || ctx->vars[X].width != w) return 0;
    const uint32_t ids[3] = { X, Y, Z };
    for (int i = 0; i < 3; i++) {
        const Variable *v = &ctx->vars[ids[i]];
        if ((v->flags & VAR_SIGNED) || v->width == 0 || v->width > w) return 0;
    }
    uint64_t s;
    return !dvs_add_u64_ovf((uint64_t)var_hi64(ctx, &ctx->vars[Y]),
                            (uint64_t)var_hi64(ctx, &ctx->vars[Z]), &s)
           && s < _bv_mask(w);
}

static PropResult _bvsum_exact_back(dvs_ctx_t *ctx, uint32_t X, uint32_t Y, uint32_t Z,
                                    uint8_t w) {
    PropResult res;
    for (int side = 0; side < 2; side++) {
        if (!_bvsum_exact(ctx, X, Y, Z, w)) return PROP_OK;
        uint32_t y = side ? Z : Y, o = side ? Y : Z;
        uint64_t xl = (uint64_t)var_lo64(ctx, &ctx->vars[X]);
        uint64_t xh = (uint64_t)var_hi64(ctx, &ctx->vars[X]);
        uint64_t ol = (uint64_t)var_lo64(ctx, &ctx->vars[o]);
        uint64_t oh = (uint64_t)var_hi64(ctx, &ctx->vars[o]);
        uint64_t yl = (uint64_t)var_lo64(ctx, &ctx->vars[y]);
        uint64_t yh = (uint64_t)var_hi64(ctx, &ctx->vars[y]);
        /* hi(r) < lo(b) is left to the forward step, which then finds
         * lo(a) + lo(b) > hi(r). */
        if (xh >= ol && xh - ol < yh
                && (res = ctx_tighten_ub64(ctx, y, (int64_t)(xh - ol))) != PROP_OK)
            return res;
        if (xl > oh && xl - oh > yl
                && (res = ctx_tighten_lb64(ctx, y, (int64_t)(xl - oh))) != PROP_OK)
            return res;
    }
    return PROP_OK;
}

/* One round of the add r = a + b where _bvsum_exact holds (no carry) and r
 * is neither operand: the modular steps of _fire_bvbin_64 and then
 * _bvsum_exact_back, written out over plain bounds. The same tightenings in
 * the same order, so the trail and every result are the same; it skips the
 * modular-interval arithmetic, which cannot wrap here except where it is
 * skipped. hi(a) + hi(b) < 2^w - 1 keeps every sum below the modulus, and
 * each operand's own hi below its width's maximum. */
static PropResult _fire_bvadd_exact(dvs_ctx_t *ctx, uint32_t rid, uint32_t aid,
                                    uint32_t bid, uint8_t w) {
    const uint64_t mask = _bv_mask(w);
    const Variable *r = &ctx->vars[rid], *a = &ctx->vars[aid], *b = &ctx->vars[bid];
#define LO(v) ((uint64_t)var_lo64(ctx, v))
#define HI(v) ((uint64_t)var_hi64(ctx, v))
    PropResult res;
    /* Forward: r within [lo(a) + lo(b), hi(a) + hi(b)]. */
    const uint64_t al = LO(a), ah = HI(a), bl = LO(b), bh = HI(b);
    if ((res = ctx_tighten_lb64(ctx, rid, (int64_t)(al + bl))) != PROP_OK) return res;
    if ((res = ctx_tighten_ub64(ctx, rid, (int64_t)(ah + bh))) != PROP_OK) return res;
    /* Backward, modular: a = r - b from b as read on entry, then b = r - a
     * from the new a. A difference interval that wraps (lo(r) < hi(b)), or
     * spans every residue, teaches nothing. */
    const uint64_t rl = LO(r), rh = HI(r);
    if (rh - rl + (bh - bl) < mask && rl >= bh) {
        if (rl - bh > _bv_mask((uint8_t)a->width)) return PROP_CONFLICT;
        if ((res = ctx_tighten_lb64(ctx, aid, (int64_t)(rl - bh))) != PROP_OK) return res;
        if ((res = ctx_tighten_ub64(ctx, aid, (int64_t)(rh - bl))) != PROP_OK) return res;
    }
    const uint64_t al2 = LO(a), ah2 = HI(a);
    if (rh - rl + (ah2 - al2) < mask && rl >= ah2) {
        if (rl - ah2 > _bv_mask((uint8_t)b->width)) return PROP_CONFLICT;
        if ((res = ctx_tighten_lb64(ctx, bid, (int64_t)(rl - ah2))) != PROP_OK) return res;
        if ((res = ctx_tighten_ub64(ctx, bid, (int64_t)(rh - al2))) != PROP_OK) return res;
    }
    /* Backward, exact (_bvsum_exact_back): a, then b, from fresh bounds. */
    for (int side = 0; side < 2; side++) {
        const uint32_t y = side ? bid : aid;
        const Variable *yv = side ? b : a, *ov = side ? a : b;
        const uint64_t xl = LO(r), xh = HI(r), ol = LO(ov), oh = HI(ov);
        const uint64_t yl = LO(yv), yh = HI(yv);
        if (xh >= ol && xh - ol < yh
                && (res = ctx_tighten_ub64(ctx, y, (int64_t)(xh - ol))) != PROP_OK)
            return res;
        if (xl > oh && xl - oh > yl
                && (res = ctx_tighten_lb64(ctx, y, (int64_t)(xl - oh))) != PROP_OK)
            return res;
    }
#undef LO
#undef HI
    return PROP_OK;
}

/* r's low t bits are zero (a shift by at least t, a product with t trailing
 * zeros between its fixed operands): round an unsigned r's bounds to
 * multiples of 2^t. An interval cannot say this, so without it a decision on
 * r was drawn from the whole hull and nearly always rejected (a 64-bit
 * `a << k`, k = 24: one value in 2^24; docs/structural_reasoning_design.md,
 * "Why CDCL stalls"). The new bounds rest on r's own (which conflict
 * analysis adds) and on the bounds that gave t, which the explainer cites. */
static PropResult _round_to_stride(dvs_ctx_t *ctx, uint32_t rid, uint64_t t, uint8_t w) {
    static int off = -1;                       /* DV_NO_STRIDE: A/B switch */
    if (off < 0) off = getenv("DV_NO_STRIDE") != NULL;
    const Variable *rv = &ctx->vars[rid];
    if (off || t == 0 || (rv->flags & VAR_SIGNED) || rv->width != w) return PROP_OK;
    uint64_t lo = (uint64_t)var_lo64(ctx, rv), hi = (uint64_t)var_hi64(ctx, rv);
    if (lo > hi) return PROP_OK;
    if (t >= w || t >= 64) {
        if (lo > 0) return PROP_CONFLICT;
        return ctx_tighten_ub64(ctx, rid, 0);
    }
    uint64_t m = ((uint64_t)1 << t) - 1;
    uint64_t nhi = hi & ~m, nlo;
    if (dvs_add_u64_ovf(lo, m, &nlo)) return PROP_CONFLICT;
    nlo &= ~m;
    if (nlo > nhi) return PROP_CONFLICT;
    PropResult res;
    if (nlo != lo && (res = ctx_tighten_lb64(ctx, rid, (int64_t)nlo)) != PROP_OK) return res;
    if (nhi != hi && (res = ctx_tighten_ub64(ctx, rid, (int64_t)nhi)) != PROP_OK) return res;
    return PROP_OK;
}

/* r == (2q + 1) * 2^j for some q: its low j bits zero and bit j one. */
static PropResult _round_to_odd_multiple(dvs_ctx_t *ctx, uint32_t rid, uint64_t j, uint8_t w) {
    const Variable *rv = &ctx->vars[rid];
    if ((rv->flags & VAR_SIGNED) || rv->width != w || j >= w || j >= 63) return PROP_OK;
    uint64_t lo = (uint64_t)var_lo64(ctx, rv), hi = (uint64_t)var_hi64(ctx, rv);
    if (lo > hi) return PROP_OK;
    uint64_t step = (uint64_t)1 << j, m = step - 1, nlo, nhi = hi & ~m;
    if (dvs_add_u64_ovf(lo, m, &nlo)) return PROP_CONFLICT;
    nlo &= ~m;
    if (!(nlo & step) && dvs_add_u64_ovf(nlo, step, &nlo)) return PROP_CONFLICT;
    if (!(nhi & step)) {
        if (nhi < step) return PROP_CONFLICT;
        nhi -= step;
    }
    if (nlo > nhi || nhi > _bv_mask(w)) return PROP_CONFLICT;
    PropResult res;
    if (nlo != lo && (res = ctx_tighten_lb64(ctx, rid, (int64_t)nlo)) != PROP_OK) return res;
    if (nhi != hi && (res = ctx_tighten_ub64(ctx, rid, (int64_t)nhi)) != PROP_OK) return res;
    return PROP_OK;
}

/* How many low bits of v are zero in every solution (static known bits,
 * ctx->sk_mask), and in *exact whether the next one is known one. */
static uint64_t _sk_low_zeros(const dvs_ctx_t *ctx, uint32_t v, uint8_t w, int *exact) {
    *exact = 0;
    if (v >= ctx->sk_n || (ctx->vars[v].flags & VAR_SIGNED)) return 0;
    uint64_t m = ctx->sk_mask[v], x = ctx->sk_val[v];
    uint64_t z = 0;
    while (z < w && ((m >> z) & 1) && !((x >> z) & 1)) z++;
    *exact = z < w && ((m >> z) & 1);
    return z;
}

static uint64_t _ctz_single(ModIv v, uint8_t w) {
    if (!_modiv_single(v)) return 0;
    if (v.start == 0) return w;
    return (uint64_t)__builtin_ctzll(v.start);
}

static PropResult _tighten_u64(dvs_ctx_t *ctx, uint32_t id, uint64_t lo, uint64_t hi);

static PropResult _fire_bvbin_64(Propagator *self, dvs_ctx_t *ctx, int op) {
    PropWatchSect *ws  = PROP_WS(self);
    uint32_t       rid = ws->var_ids[0];
    uint32_t       aid = ws->var_ids[1];
    uint32_t       bid = ws->var_ids[2];
    BvBin_64_t    *bp  = (BvBin_64_t *)self;
    uint8_t        w   = bp->width;
    if (w == 0 || w > 64) return PROP_OK;
    uint64_t mask = _bv_mask(w);
    if (op == DVS_BIN_ADD && rid != aid && rid != bid && _bvsum_exact(ctx, rid, aid, bid, w))
        return _fire_bvadd_exact(ctx, rid, aid, bid, w);

    ModIv A = _var_modiv(ctx, aid, w);
    ModIv B = _var_modiv(ctx, bid, w);
    PropResult res;

    if (op == DVS_BIN_ADD) {
        ModIv R = _modiv_add(A, B, w);
        if ((res = _tighten_to_modiv(ctx, rid, R, w)) != PROP_OK) return res;
        /* Backward: a = r - b, b = r - a. */
        ModIv Rc = _var_modiv(ctx, rid, w);
        ModIv Anew = _modiv_add(Rc, _modiv_neg(B, w), w);
        if ((res = _tighten_to_modiv(ctx, aid, Anew, w)) != PROP_OK) return res;
        ModIv Ac = _var_modiv(ctx, aid, w);
        ModIv Bnew = _modiv_add(Rc, _modiv_neg(Ac, w), w);
        if ((res = _tighten_to_modiv(ctx, bid, Bnew, w)) != PROP_OK) return res;
        if ((res = _bvsum_exact_back(ctx, rid, aid, bid, w)) != PROP_OK) return res;
    } else if (op == DVS_BIN_SUB) {
        ModIv R = _modiv_add(A, _modiv_neg(B, w), w);
        if ((res = _tighten_to_modiv(ctx, rid, R, w)) != PROP_OK) return res;
        /* Backward: a = r + b, b = a - r. */
        ModIv Rc = _var_modiv(ctx, rid, w);
        ModIv Anew = _modiv_add(Rc, B, w);
        if ((res = _tighten_to_modiv(ctx, aid, Anew, w)) != PROP_OK) return res;
        ModIv Ac = _var_modiv(ctx, aid, w);
        ModIv Bnew = _modiv_add(Ac, _modiv_neg(Rc, w), w);
        if ((res = _tighten_to_modiv(ctx, bid, Bnew, w)) != PROP_OK) return res;
    } else if (op == DVS_BIN_MUL) {
        ModIv R = _modiv_mul(A, B, w);
        if ((res = _tighten_to_modiv(ctx, rid, R, w)) != PROP_OK) return res;
        /* Backward: when one operand is a singleton constant, derive the
         * other operand from r. This detects infeasible r values (e.g. r
         * odd while the constant is even) so the search stays complete. */
        ModIv Rc = _var_modiv(ctx, rid, w);
        ModIv Ac = _var_modiv(ctx, aid, w);
        ModIv Bc = _var_modiv(ctx, bid, w);
        if (_modiv_single(Bc)) {
            if ((res = _bv_mul_back_singleton(ctx, aid, Bc.start, Rc, w)) != PROP_OK) return res;
        } else if (_modiv_single(Ac)) {
            if ((res = _bv_mul_back_singleton(ctx, bid, Ac.start, Rc, w)) != PROP_OK) return res;
        }
        /* Everything fixed: the product is decided exactly. */
        if (_modiv_single(Rc) && _modiv_single(Ac) && _modiv_single(Bc) &&
            ((Ac.start * Bc.start) & mask) != Rc.start)
            return PROP_CONFLICT;
        /* Unsigned and unable to wrap: r == a * b over the integers, and
         * the operands follow from r by interval division. (Without this an
         * interval of r taught the operands nothing; only a fixed r did, so
         * `n == k * 512 or k * 4096` was searched one value of n at a time.) */
        if ((res = _round_to_stride(ctx, rid, _ctz_single(Ac, w) + _ctz_single(Bc, w), w))
                != PROP_OK)
            return res;
        if ((res = _bv_mul_divide(ctx, rid, aid, bid, w)) != PROP_OK) return res;
        if (aid == bid) {
            if ((res = _bv_square(ctx, rid, aid, w)) != PROP_OK) return res;
        } else {
            if ((res = _bv_mul_divisors(ctx, rid, aid, bid, w)) != PROP_OK) return res;
        }
    } else if (op == DVS_BIN_LSHIFT) {
        uint64_t s0, s1;
        if (_shift_amount_range(ctx, bid, B, w, &s0, &s1)) {
            ModIv R = _modiv_shl(A, s0, s1, w);
            if ((res = _tighten_to_modiv(ctx, rid, R, w)) != PROP_OK) return res;
            /* a's static trailing zeros add to the shift's: r = a << s has
             * at least z + s0 of them, exactly z + s when a's next bit is
             * known one (a odd: z = 0). Then r fixed gives s = ctz(r) - z,
             * the one fact an interval of s cannot reach from r. */
            int exact;
            uint64_t z = _sk_low_zeros(ctx, aid, w, &exact);
            if ((res = _round_to_stride(ctx, rid, s0 + z, w)) != PROP_OK) return res;
            if (exact && s0 == s1 && s0 + z < w
                    && (res = _round_to_odd_multiple(ctx, rid, s0 + z, w)) != PROP_OK)
                return res;
            ModIv Rf = _var_modiv(ctx, rid, w);
            const Variable *bv = &ctx->vars[bid];
            if (exact && _modiv_single(Rf) && bid != rid && !(bv->flags & VAR_SIGNED)
                    && bv->width <= 64) {
                if (Rf.start == 0) {
                    if ((res = ctx_tighten_lb64(ctx, bid, (int64_t)(w - z))) != PROP_OK)
                        return res;
                } else {
                    uint64_t t = (uint64_t)__builtin_ctzll(Rf.start);
                    if (t < z) return PROP_CONFLICT;
                    if ((res = ctx_tighten_lb64(ctx, bid, (int64_t)(t - z))) != PROP_OK)
                        return res;
                    if ((res = ctx_tighten_ub64(ctx, bid, (int64_t)(t - z))) != PROP_OK)
                        return res;
                }
            }
        }
        /* r = 1 << s, r nonzero: r is a power of two 2^s with s < w, so
         * r's bounds round to powers of two and s's follow (r >= 37: s >= 6,
         * r >= 64). Without it a bound on r reached s only once r was fixed,
         * and the search tried r one non-power at a time. */
        {
            static int p2_off = -1;
            if (p2_off < 0) p2_off = getenv("DV_NO_POW2_REWRITE") != NULL;
            const Variable *rv = &ctx->vars[rid], *sv = &ctx->vars[bid];
            uint64_t rlo = (uint64_t)var_lo64(ctx, rv), rhi = (uint64_t)var_hi64(ctx, rv);
            if (!p2_off && _modiv_single(A) && A.start == 1 && bid != rid
                    && !((rv->flags | sv->flags) & VAR_SIGNED) && sv->width <= 64
                    && rlo >= 1 && rlo <= rhi) {
                uint64_t lo_s = rlo == 1 ? 0 : (uint64_t)(64 - __builtin_clzll(rlo - 1));
                uint64_t hi_s = (uint64_t)(63 - __builtin_clzll(rhi));
                if (hi_s > (uint64_t)w - 1) hi_s = (uint64_t)w - 1;
                if (lo_s > hi_s) return PROP_CONFLICT;
                if ((res = _tighten_u64(ctx, bid, lo_s, hi_s)) != PROP_OK) return res;
                uint64_t k0 = (uint64_t)var_lo64(ctx, sv), k1 = (uint64_t)var_hi64(ctx, sv);
                if (k1 > (uint64_t)w - 1) k1 = (uint64_t)w - 1;
                if (k0 > k1) return PROP_CONFLICT;
                if ((res = _tighten_u64(ctx, rid, (uint64_t)1 << k0, (uint64_t)1 << k1)) != PROP_OK)
                    return res;
            }
        }
        /* Backward (keeps the search complete when r is a decision var):
         * when r is fixed to rr, rr must be producible by SOME feasible
         * shift s and SOME a-residue. For s<w, rr is producible (by some
         * a-residue in the full space) iff rr's low s bits are 0; for any
         * s>=w, rr is producible iff rr==0. If NO feasible shift can yield
         * rr, the assignment is infeasible -> conflict.  We deliberately
         * ignore a's domain restriction here (only makes us weaker, never
         * unsound). When the shift is a singleton s and rr is producible we
         * additionally pin a for s==0 (a==rr). */
        uint64_t bs0, bs1;
        ModIv Rc = _var_modiv(ctx, rid, w);
        ModIv Ac2 = _var_modiv(ctx, aid, w);
        if (_shift_amount_range(ctx, bid, B, w, &bs0, &bs1) && _modiv_single(Rc) && _modiv_single(Ac2)) {
            /* Both a and r fixed: rr must equal (a<<s)&mask for some feasible
             * shift s, else conflict. Exact and sound. */
            uint64_t rr = Rc.start;
            uint64_t av = Ac2.start;
            int any = 0;
            /* Any shift >= w yields result 0. */
            if (bs1 >= w && rr == 0) any = 1;
            if (!any) {
                uint64_t hi_s = (bs1 > (uint64_t)(w - 1)) ? (uint64_t)(w - 1) : bs1;
                for (uint64_t s = bs0; s <= hi_s; s++) {
                    if (((av << s) & mask) == rr) { any = 1; break; }
                }
            }
            if (!any) return PROP_CONFLICT;
        } else if (_shift_amount_range(ctx, bid, B, w, &bs0, &bs1) && _modiv_single(Rc)) {
            uint64_t rr = Rc.start;
            int any = 0;
            /* If any feasible shift is >= w, the result-0 case is reachable,
             * so rr==0 is producible. */
            if (bs1 >= w && rr == 0) any = 1;
            /* Otherwise scan the meaningful shifts s in [bs0, min(bs1,w-1)]:
             * rr is producible by shift s iff rr's low s bits are 0. */
            if (!any) {
                uint64_t lo_s = bs0;
                uint64_t hi_s = (bs1 > (uint64_t)(w - 1)) ? (uint64_t)(w - 1) : bs1;
                for (uint64_t s = lo_s; s <= hi_s; s++) {
                    uint64_t low_mask = (s == 0) ? 0 : ((uint64_t)1 << s) - 1;
                    if ((rr & low_mask) == 0) { any = 1; break; }
                }
            }
            if (!any) return PROP_CONFLICT;
            /* A singleton shift s < w: a << s == a * 2^s (mod 2^w), so a's
             * low w - s bits are rr's high ones (s == 0: a == rr). */
            if (bs0 == bs1 && bs0 < w) {
                if ((res = _bv_mul_back_singleton(ctx, aid, (uint64_t)1 << bs0, Rc, w)) != PROP_OK)
                    return res;
            }
        }
    }
    return PROP_OK;
}

/* Rounds of an add or subtract before it leaves the rest to the queue. One
 * relation settles in one or two; the cap only stops a crawl. */
#define BVBIN_FIX_ROUNDS 8

/* Fire `op` to its own fixpoint, so it is PROP_FLAG_IDEMPOTENT. A round
 * reads a and b, writes r, then reads r to narrow a and b: if it left a and
 * b as they were, another would read what this one read and narrow nothing.
 * Most firings narrow r alone (a chain's sums, forward), and stop at one. */
static PropResult _fire_bvbin_64_fix(Propagator *self, dvs_ctx_t *ctx, int op) {
    const uint32_t *ids = PROP_WS(self)->var_ids;
    const Variable *a = &ctx->vars[ids[1]], *b = &ctx->vars[ids[2]];
    for (int round = 0; round < BVBIN_FIX_ROUNDS; round++) {
        const int64_t al = var_lo64(ctx, a), ah = var_hi64(ctx, a);
        const int64_t bl = var_lo64(ctx, b), bh = var_hi64(ctx, b);
        PropResult r = _fire_bvbin_64(self, ctx, op);
        if (r != PROP_OK) return r;
        if (al == var_lo64(ctx, a) && ah == var_hi64(ctx, a)
                && bl == var_lo64(ctx, b) && bh == var_hi64(ctx, b))
            return PROP_OK;
    }
    prop_enqueue(ctx, ctx->current_prop_ref);
    return PROP_OK;
}

static PropResult _fire_bvadd_64(Propagator *self, dvs_ctx_t *ctx) { return _fire_bvbin_64_fix(self, ctx, DVS_BIN_ADD); }
static PropResult _fire_bvsub_64(Propagator *self, dvs_ctx_t *ctx) { return _fire_bvbin_64_fix(self, ctx, DVS_BIN_SUB); }
static PropResult _fire_bvmul_64(Propagator *self, dvs_ctx_t *ctx) { return _fire_bvbin_64(self, ctx, DVS_BIN_MUL); }
static PropResult _fire_bvshl_64(Propagator *self, dvs_ctx_t *ctx) { return _fire_bvbin_64(self, ctx, DVS_BIN_LSHIFT); }

/* Lifted explanation of an unsigned add/subtract that does not wrap.
 *
 * Both are read as X = Y + Z (mod 2^w): an add r = a + b is X=r, Y=a, Z=b; a
 * subtract r = a - b is a = r + b, X=a, Y=r, Z=b. Asked for literal `need` on
 * one of the three, it names the WEAKEST bounds that imply it, plus the
 * bounds that rule out wrap-around (borrow, for Y and Z) -- not the operands'
 * current bounds. That is what lets a conflict generalize: with `a` decided
 * to some 64-bit value X0, `r = a + b <= 2^20` fails, and the conservative
 * explanation (`a == X0`) teaches only `a != X0`; this one teaches
 * `a <= 2^20 - lo(b) or a >= 2^64 - hi(b)`.
 *
 * Every literal returned holds in the (rewound) state it is asked in, and
 * together they imply `need`; when the current bounds cannot support such a
 * set (a wrap is possible, a signed or mixed-width operand), returns -1 and
 * the caller uses the conservative explanation. */
static int _explain_bvsum_lifted(dvs_ctx_t *ctx, uint32_t X, uint32_t Y, uint32_t Z,
                                 uint8_t w, uint32_t var_id, uint8_t is_lb,
                                 int64_t new_bound, Explanation *out) {
    const uint32_t ids[3] = { X, Y, Z };
    for (int i = 0; i < 3; i++) {
        const Variable *v = &ctx->vars[ids[i]];
        if ((v->flags & VAR_SIGNED) || v->width == 0 || v->width > w) return -1;
    }
    if (w == 0 || w > 64 || ctx->vars[X].width != w) return -1;
    const uint64_t mask = _bv_mask(w);
#define LO(v) ((uint64_t)var_lo64(ctx, &ctx->vars[v]))
#define HI(v) ((uint64_t)var_hi64(ctx, &ctx->vars[v]))
#define LIT(v, lb, b) do { out->lits[out->n_lits].var_id = (v); \
        out->lits[out->n_lits].is_lb = (lb); out->lits[out->n_lits].bound = (int64_t)(b); \
        out->lits[out->n_lits]._pad[0] = out->lits[out->n_lits]._pad[1] = \
        out->lits[out->n_lits].lflags = 0; out->n_lits++; } while (0)
    const uint64_t B = (uint64_t)new_bound;
    uint64_t t;
    out->n_lits = 0;
    if (var_id == X) {
        if (is_lb) {                      /* Y + Z >= B, and Y + Z <= mask */
            if (dvs_add_u64_ovf(HI(Y), HI(Z), &t) || t > mask) return -1;
            if (dvs_add_u64_ovf(LO(Y), LO(Z), &t) || t < B) return -1;
            /* Z's literals as weak as Y's current bounds allow, down to
             * Z's root bounds, which the clause drops: with Z decided and
             * Y far from both edges the clause is about Y alone (02-mem-map:
             * a decided `size` kept every clause on `base` to that size). */
            uint64_t zl = B > LO(Y) ? B - LO(Y) : 0, zh = mask - HI(Y);
            if (zl < (uint64_t)lcg_root_bound(ctx, Z, 1)) zl = (uint64_t)lcg_root_bound(ctx, Z, 1);
            if (zh > (uint64_t)lcg_root_bound(ctx, Z, 0)) zh = (uint64_t)lcg_root_bound(ctx, Z, 0);
            LIT(Y, 1, B > zl ? B - zl : 0);
            LIT(Z, 1, zl);
            LIT(Y, 0, mask - zh);
            LIT(Z, 0, zh);
        } else {                          /* Y + Z <= B (cannot wrap: B <= mask) */
            if (dvs_add_u64_ovf(HI(Y), HI(Z), &t) || t > B) return -1;
            uint64_t zh = B - HI(Y);   /* as above */
            if (zh > (uint64_t)lcg_root_bound(ctx, Z, 0)) zh = (uint64_t)lcg_root_bound(ctx, Z, 0);
            LIT(Y, 0, B - zh);
            LIT(Z, 0, zh);
        }
        return 0;
    }
    if (var_id != Y && var_id != Z) return -1;
    const uint32_t O = (var_id == Y) ? Z : Y;   /* var = X - O, exact when X >= O */
    if (is_lb) {                          /* X >= B + hi(O) */
        if (dvs_add_u64_ovf(B, HI(O), &t) || t > mask || LO(X) < t) return -1;
        LIT(X, 1, t);
        LIT(O, 0, HI(O));
    } else if (LO(X) >= HI(O)) {          /* X >= hi(O) (no borrow), X <= B + lo(O) */
        if (dvs_add_u64_ovf(B, LO(O), &t) || HI(X) > t) return -1;
        LIT(X, 0, t);
        LIT(O, 1, LO(O));
        LIT(X, 1, HI(O));
        LIT(O, 0, HI(O));
    } else {                              /* var + O cannot carry, X <= B + lo(O) */
        /* var <= mask - hi(O) and O <= hi(O) keep var + O below 2^w, so
         * X == var + O over the integers and var <= hi(X) - lo(O). The
         * literal on var itself is strictly weaker than `need` (see
         * _bvsum_exact: hi(var) + hi(O) < mask), so it is no circular
         * reason. */
        uint64_t s;
        if (dvs_add_u64_ovf(HI(var_id), HI(O), &s) || s >= mask) return -1;
        if (dvs_add_u64_ovf(B, LO(O), &t) || HI(X) > t) return -1;
        if (mask - HI(O) <= B) return -1;
        LIT(X, 0, t);
        LIT(O, 1, LO(O));
        LIT(var_id, 0, mask - HI(O));
        LIT(O, 0, HI(O));
    }
    return 0;
#undef LO
#undef HI
#undef LIT
}

/* Conservative sound explanation: the modular tightening of any one var
 * depends on the full current domains of the other two vars; cite both
 * bounds of each other variable. An unsigned add or subtract that cannot
 * wrap gets a lifted explanation instead (_explain_bvsum_lifted). */
static int _explain_bvbin_64(Propagator *self, dvs_ctx_t *ctx,
                             uint32_t var_id, uint8_t is_lb,
                             int64_t new_bound, Explanation *out) {
    PropWatchSect *ws = PROP_WS(self);
    {
        const BvBin_64_t *bp = (const BvBin_64_t *)self;
        uint32_t r = ws->var_ids[0], a = ws->var_ids[1], b = ws->var_ids[2];
        if (self->fire == _fire_bvadd_64 &&
            _explain_bvsum_lifted(ctx, r, a, b, bp->width, var_id, is_lb, new_bound, out) == 0)
            return 0;
        if (self->fire == _fire_bvsub_64 &&
            _explain_bvsum_lifted(ctx, a, r, b, bp->width, var_id, is_lb, new_bound, out) == 0)
            return 0;
        if (self->fire == _fire_bvmul_64) {
            /* A multiply's narrowing of var_id rests on the others' bounds and
             * on var_id's own OTHER bound too: the no-wrap test reads hi(a)
             * and hi(b), and for a square the other operand is var_id. */
            uint32_t ids[3] = { r, a, b };
            int n = 0;
            for (int i = 0; i < 3; i++) {
                if (i == 2 && b == a) break;
                for (int lb = 1; lb >= 0; lb--) {
                    if (ids[i] == var_id && lb == is_lb) continue;
                    const Variable *v = &ctx->vars[ids[i]];
                    out->lits[n].var_id = ids[i];
                    out->lits[n].is_lb = (uint8_t)lb;
                    out->lits[n].bound = lb ? var_lo64(ctx, v) : var_hi64(ctx, v);
                    out->lits[n]._pad[0] = out->lits[n]._pad[1] = out->lits[n].lflags = 0;
                    n++;
                }
            }
            out->n_lits = (uint32_t)n;
            return 0;
        }
    }
    uint32_t ids[3] = { ws->var_ids[0], ws->var_ids[1], ws->var_ids[2] };
    int n = 0;
    for (int i = 0; i < 3; i++) {
        if (ids[i] == var_id) continue;
        int64_t olo = var_lo64(ctx, &ctx->vars[ids[i]]);
        int64_t ohi = var_hi64(ctx, &ctx->vars[ids[i]]);
        out->lits[n].var_id = ids[i]; out->lits[n].is_lb = 1; out->lits[n].bound = olo;
        out->lits[n]._pad[0] = out->lits[n]._pad[1] = out->lits[n].lflags = 0;
        n++;
        out->lits[n].var_id = ids[i]; out->lits[n].is_lb = 0; out->lits[n].bound = ohi;
        out->lits[n]._pad[0] = out->lits[n]._pad[1] = out->lits[n].lflags = 0;
        n++;
    }
    out->n_lits = (uint32_t)n;
    return 0;
}

static uint32_t _prop_add_bvbin_64(dvs_ctx_t *ctx, uint32_t r_id, uint32_t a_id,
                                   uint32_t b_id, uint8_t width, uint8_t priority,
                                   PropResult (*fire)(Propagator *, dvs_ctx_t *)) {
    uint32_t ids[3] = { r_id, a_id, b_id };
    uint32_t ref = _alloc_prop(ctx, fire, priority, 3, ids, sizeof(BvBin_64_t));
    if (ref == EXPR_NULL) return ref;
    BvBin_64_t *bp = (BvBin_64_t *)dvs_spool_ptr(&ctx->pool, ref);
    bp->width = width;
    Propagator *p = (Propagator *)dvs_spool_ptr(&ctx->pool, ref);
    p->explain = _explain_bvbin_64;
    if (fire == _fire_bvadd_64 || fire == _fire_bvsub_64) p->flags |= PROP_FLAG_IDEMPOTENT;
    return ref;
}

uint32_t prop_add_bvadd_64(dvs_ctx_t *ctx, uint32_t r_id, uint32_t a_id, uint32_t b_id, uint8_t width, uint8_t priority) {
    return _prop_add_bvbin_64(ctx, r_id, a_id, b_id, width, priority, _fire_bvadd_64);
}
uint32_t prop_add_bvsub_64(dvs_ctx_t *ctx, uint32_t r_id, uint32_t a_id, uint32_t b_id, uint8_t width, uint8_t priority) {
    return _prop_add_bvbin_64(ctx, r_id, a_id, b_id, width, priority, _fire_bvsub_64);
}
/* Record `r == a * b` for the value picker and the decision order
 * (DvsMulLink). Best effort: without memory there is no link, and the search
 * draws and orders as it did before. */
static void _note_mul_link(dvs_ctx_t *ctx, uint32_t ref, uint32_t r_id,
                           uint32_t a_id, uint32_t b_id, uint8_t width) {
    if (ref == EXPR_NULL) return;
    if (ctx->n_mul_links == ctx->mul_links_cap) {
        uint32_t cap = ctx->mul_links_cap ? 2 * ctx->mul_links_cap : 8;
        DvsMulLink *m = (DvsMulLink *)dvs_ctx_resize(ctx, ctx->mul_links,
                                                     ctx->mul_links_cap * sizeof(DvsMulLink),
                                                     cap * sizeof(DvsMulLink));
        if (!m) return;
        ctx->mul_links = m;
        ctx->mul_links_cap = cap;
    }
    ctx->mul_links[ctx->n_mul_links++] = (DvsMulLink){
        .r = r_id, .a = a_id, .b = b_id, .prop = ctx->n_props - 1, .width = width };
}

uint32_t prop_add_bvmul_64(dvs_ctx_t *ctx, uint32_t r_id, uint32_t a_id, uint32_t b_id, uint8_t width, uint8_t priority) {
    /* `ext(c) * c`, or two extensions of c that were made apart: one value
     * on both sides. Name it by one variable, so the propagator sees the
     * square (_bv_square); the extension is c's value, so this is exact. */
    if (a_id != b_id && dvs_value_src(ctx, a_id) == dvs_value_src(ctx, b_id)) {
        if (ctx->vars[a_id].width >= ctx->vars[b_id].width) b_id = a_id;
        else a_id = b_id;
    }
    uint32_t ref = _prop_add_bvbin_64(ctx, r_id, a_id, b_id, width, priority, _fire_bvmul_64);
    _note_mul_link(ctx, ref, r_id, a_id, b_id, width);
    return ref;
}
uint32_t prop_add_bvshl_64(dvs_ctx_t *ctx, uint32_t r_id, uint32_t a_id, uint32_t b_id, uint8_t width, uint8_t priority) {
    return _prop_add_bvbin_64(ctx, r_id, a_id, b_id, width, priority, _fire_bvshl_64);
}

/* Stubs for Mul/Div/Mod _64 (conservative: no propagation) */
static PropResult _fire_noop(Propagator *self, dvs_ctx_t *ctx) { (void)self;(void)ctx; return PROP_OK; }

/* ------------------------------------------------------------------ */
/* BoundsMul_64:  r = a * b  (singleton specialisation + range approx) */
/* ------------------------------------------------------------------ */

/* Overflow-safe 64-bit multiply: returns 1 if a*b overflows int64 */
static int _mul64_overflow(int64_t a, int64_t b, int64_t *out) {
    if (a == 0 || b == 0) { *out = 0; return 0; }
#ifdef __GNUC__
    return __builtin_mul_overflow(a, b, out);
#else
    /* Conservative fallback: clamp to INT64_MIN/MAX */
    int64_t res = a * b;
    if (a != 0 && res / a != b) {
        *out = ((a > 0) == (b > 0)) ? INT64_MAX : INT64_MIN;
        return 1;
    }
    *out = res;
    return 0;
#endif
}

static PropResult _fire_bounds_mul_64(Propagator *self, dvs_ctx_t *ctx) {
    PropWatchSect *ws  = PROP_WS(self);
    uint32_t       rid = ws->var_ids[0];
    uint32_t       aid = ws->var_ids[1];
    uint32_t       bid = ws->var_ids[2];

    int64_t alo = var_lo64(ctx, &ctx->vars[aid]);
    int64_t ahi = var_hi64(ctx, &ctx->vars[aid]);
    int64_t blo = var_lo64(ctx, &ctx->vars[bid]);
    int64_t bhi = var_hi64(ctx, &ctx->vars[bid]);

    PropResult res;

    /* Singleton a: r = k * b */
    if (alo == ahi) {
        int64_t k = alo;
        if (k > 0) {
            int64_t fwd_lo, fwd_hi;
            if (!_mul64_overflow(k, blo, &fwd_lo))
                if ((res = ctx_tighten_lb64(ctx, rid, fwd_lo)) != PROP_OK) return res;
            if (!_mul64_overflow(k, bhi, &fwd_hi))
                if ((res = ctx_tighten_ub64(ctx, rid, fwd_hi)) != PROP_OK) return res;
            /* Backward: b = r / k */
            int64_t rlo = var_lo64(ctx, &ctx->vars[rid]);
            int64_t rhi = var_hi64(ctx, &ctx->vars[rid]);
            if ((res = ctx_tighten_lb64(ctx, bid, rlo / k)) != PROP_OK) return res;
            if ((res = ctx_tighten_ub64(ctx, bid, rhi / k)) != PROP_OK) return res;
        } else if (k < 0) {
            int64_t fwd_lo, fwd_hi;
            if (!_mul64_overflow(k, bhi, &fwd_lo))
                if ((res = ctx_tighten_lb64(ctx, rid, fwd_lo)) != PROP_OK) return res;
            if (!_mul64_overflow(k, blo, &fwd_hi))
                if ((res = ctx_tighten_ub64(ctx, rid, fwd_hi)) != PROP_OK) return res;
            /* Backward: b = r / k (reversed due to negative k) */
            int64_t rlo = var_lo64(ctx, &ctx->vars[rid]);
            int64_t rhi = var_hi64(ctx, &ctx->vars[rid]);
            if ((res = ctx_tighten_lb64(ctx, bid, rhi / k)) != PROP_OK) return res;
            if ((res = ctx_tighten_ub64(ctx, bid, rlo / k)) != PROP_OK) return res;
        }
        /* k == 0: r must be 0 */
        if (k == 0) {
            if ((res = ctx_tighten_lb64(ctx, rid, 0)) != PROP_OK) return res;
            if ((res = ctx_tighten_ub64(ctx, rid, 0)) != PROP_OK) return res;
        }
    }

    /* Singleton b: r = a * k (symmetric case) */
    if (blo == bhi) {
        int64_t k = blo;
        if (k > 0) {
            int64_t fwd_lo, fwd_hi;
            if (!_mul64_overflow(alo, k, &fwd_lo))
                if ((res = ctx_tighten_lb64(ctx, rid, fwd_lo)) != PROP_OK) return res;
            if (!_mul64_overflow(ahi, k, &fwd_hi))
                if ((res = ctx_tighten_ub64(ctx, rid, fwd_hi)) != PROP_OK) return res;
            int64_t rlo = var_lo64(ctx, &ctx->vars[rid]);
            int64_t rhi = var_hi64(ctx, &ctx->vars[rid]);
            if ((res = ctx_tighten_lb64(ctx, aid, rlo / k)) != PROP_OK) return res;
            if ((res = ctx_tighten_ub64(ctx, aid, rhi / k)) != PROP_OK) return res;
        } else if (k < 0) {
            int64_t fwd_lo, fwd_hi;
            if (!_mul64_overflow(ahi, k, &fwd_lo))
                if ((res = ctx_tighten_lb64(ctx, rid, fwd_lo)) != PROP_OK) return res;
            if (!_mul64_overflow(alo, k, &fwd_hi))
                if ((res = ctx_tighten_ub64(ctx, rid, fwd_hi)) != PROP_OK) return res;
            int64_t rlo = var_lo64(ctx, &ctx->vars[rid]);
            int64_t rhi = var_hi64(ctx, &ctx->vars[rid]);
            if ((res = ctx_tighten_lb64(ctx, aid, rhi / k)) != PROP_OK) return res;
            if ((res = ctx_tighten_ub64(ctx, aid, rlo / k)) != PROP_OK) return res;
        }
        if (k == 0) {
            if ((res = ctx_tighten_lb64(ctx, rid, 0)) != PROP_OK) return res;
            if ((res = ctx_tighten_ub64(ctx, rid, 0)) != PROP_OK) return res;
        }
    }

    return PROP_OK;
}

uint32_t prop_add_bounds_mul_64(dvs_ctx_t *c, uint32_t r, uint32_t a, uint32_t b, uint8_t p) {
    uint32_t ids[3]={r,a,b};
    return _alloc_prop(c, _fire_bounds_mul_64, p, 3, ids, sizeof(BoundsMul_64_t));
}

/* ------------------------------------------------------------------ */
/* BoundsDiv_64:  r = a / b  (conservative, singleton b > 0)          */
/* ------------------------------------------------------------------ */

/* An unsigned operation with an unsigned 64-bit operand or result: int64
 * storage holds a value >= 2^63 as a negative pattern, so the bounds must be
 * read and computed as uint64 (each var's own order is uint64 then, and
 * narrower unsigned values are non-negative either way). */
static int _u64_op(const dvs_ctx_t *ctx, uint32_t r, uint32_t a, uint32_t b) {
    const Variable *v[3] = { &ctx->vars[r], &ctx->vars[a], &ctx->vars[b] };
    int wide = 0;
    for (int i = 0; i < 3; i++) {
        if (v[i]->flags & VAR_SIGNED) return 0;
        if (v[i]->width >= 64) wide = 1;
    }
    return wide;
}

/* Tighten `id` to [lo, hi] read as uint64. A narrower unsigned var holds
 * no value above its mask, so hi is clamped there (passed through, a bound
 * >= 2^63 would read as negative in its signed int64 order). */
static PropResult _tighten_u64(dvs_ctx_t *ctx, uint32_t id, uint64_t lo, uint64_t hi) {
    uint32_t vw = ctx->vars[id].width;
    uint64_t vmax = (vw >= 64) ? ~(uint64_t)0 : (((uint64_t)1 << vw) - 1);
    if (lo > vmax) return PROP_CONFLICT;
    if (hi > vmax) hi = vmax;
    PropResult res;
    if ((res = ctx_tighten_lb64(ctx, id, (int64_t)lo)) != PROP_OK) return res;
    return ctx_tighten_ub64(ctx, id, (int64_t)hi);
}

/* r = a / b, all unsigned, some 64-bit. Nothing is known while b may be 0:
 * SV leaves x / 0 unknown (elaboration guards the typed operators). */
static PropResult _div_u64(dvs_ctx_t *ctx, uint32_t rid, uint32_t aid, uint32_t bid) {
    uint64_t blo = (uint64_t)var_lo64(ctx, &ctx->vars[bid]);
    uint64_t bhi = (uint64_t)var_hi64(ctx, &ctx->vars[bid]);
    if (blo == 0) return PROP_OK;
    uint64_t alo = (uint64_t)var_lo64(ctx, &ctx->vars[aid]);
    uint64_t ahi = (uint64_t)var_hi64(ctx, &ctx->vars[aid]);
    return _tighten_u64(ctx, rid, alo / bhi, ahi / blo);
}

/* r = a % b, all unsigned, some 64-bit: r <= min(a, b - 1), exact for
 * singletons, and a moved to the nearest values with a % b == r when r and
 * b are singletons. */
static PropResult _mod_u64(dvs_ctx_t *ctx, uint32_t rid, uint32_t aid, uint32_t bid) {
    uint64_t blo = (uint64_t)var_lo64(ctx, &ctx->vars[bid]);
    uint64_t bhi = (uint64_t)var_hi64(ctx, &ctx->vars[bid]);
    if (blo == 0) return PROP_OK;
    uint64_t alo = (uint64_t)var_lo64(ctx, &ctx->vars[aid]);
    uint64_t ahi = (uint64_t)var_hi64(ctx, &ctx->vars[aid]);
    PropResult res;
    if (alo == ahi && blo == bhi)
        return _tighten_u64(ctx, rid, alo % blo, alo % blo);
    uint64_t rmax = bhi - 1 < ahi ? bhi - 1 : ahi;
    if ((res = _tighten_u64(ctx, rid, 0, rmax)) != PROP_OK) return res;

    uint64_t rlo = (uint64_t)var_lo64(ctx, &ctx->vars[rid]);
    uint64_t rhi = (uint64_t)var_hi64(ctx, &ctx->vars[rid]);
    if (rlo != rhi || blo != bhi) return PROP_OK;
    uint64_t r = rlo, b = blo;
    if (r >= b) return PROP_CONFLICT;
    /* Smallest a >= alo with a % b == r, then the largest <= ahi. */
    uint64_t m = alo % b;
    uint64_t up = m <= r ? r - m : b - (m - r);
    if (alo + up < alo || alo + up > ahi) return PROP_CONFLICT;
    uint64_t nlo = alo + up;
    m = ahi % b;
    uint64_t down = m >= r ? m - r : b - (r - m);
    if (down > ahi || ahi - down < nlo) return PROP_CONFLICT;
    return _tighten_u64(ctx, aid, nlo, ahi - down);
}

static PropResult _fire_bounds_div_64(Propagator *self, dvs_ctx_t *ctx) {
    PropWatchSect *ws  = PROP_WS(self);
    uint32_t       rid = ws->var_ids[0];
    uint32_t       aid = ws->var_ids[1];
    uint32_t       bid = ws->var_ids[2];

    /* Truncating signed division whenever ANY operand is signed (see
     * _fire_bounds_div_32). */
    int signed_op = ((ctx->vars[rid].flags | ctx->vars[aid].flags |
                      ctx->vars[bid].flags) & VAR_SIGNED) != 0;
    if (_u64_op(ctx, rid, aid, bid)) return _div_u64(ctx, rid, aid, bid);

    int64_t blo = var_lo64(ctx, &ctx->vars[bid]);
    int64_t bhi = var_hi64(ctx, &ctx->vars[bid]);

    PropResult res;

    /* Only propagate when divisor is a non-zero singleton or positive range */
    if (signed_op && blo == bhi && blo != 0) {
        /* SV-truncated signed division. */
        uint32_t w   = ctx->vars[rid].width;
        int64_t  k   = blo;
        int64_t  alo = var_lo64(ctx, &ctx->vars[aid]);
        int64_t  ahi = var_hi64(ctx, &ctx->vars[aid]);
        if (alo == ahi) {
            int64_t q = sv_wrap_signed(sv_sdiv64(alo, k), w);
            if ((res = ctx_tighten_lb64(ctx, rid, q)) != PROP_OK) return res;
            if ((res = ctx_tighten_ub64(ctx, rid, q)) != PROP_OK) return res;
        } else {
            /* trunc-toward-zero is monotonic in the dividend for fixed k;
             * extremes occur at the endpoints. Skip (weak/sound) if an
             * endpoint overflows the width (INT_MIN/-1). */
            int64_t q0 = sv_sdiv64(alo, k);
            int64_t q1 = sv_sdiv64(ahi, k);
            if (sv_fits_signed(q0, w) && sv_fits_signed(q1, w)) {
                int64_t rlo = i64_min(q0, q1);
                int64_t rhi = i64_max(q0, q1);
                if ((res = ctx_tighten_lb64(ctx, rid, rlo)) != PROP_OK) return res;
                if ((res = ctx_tighten_ub64(ctx, rid, rhi)) != PROP_OK) return res;
            }
        }
        return PROP_OK;
    }
    if (signed_op && blo > 0) {
        /* Divisor is an all-positive range: SV trunc-division. trunc(a/b) is
         * increasing in a (fixed b>0) and shrinks in |q| as b grows. The
         * extreme quotients are therefore:
         *   max = trunc(ahi / (ahi>=0 ? blo : bhi))
         *   min = trunc(alo / (alo< 0 ? blo : bhi))
         * No INT_MIN/-1 overflow is possible with a positive divisor. */
        int64_t alo = var_lo64(ctx, &ctx->vars[aid]);
        int64_t ahi = var_hi64(ctx, &ctx->vars[aid]);
        int64_t rhi = sv_sdiv64(ahi, ahi >= 0 ? blo : bhi);
        int64_t rlo = sv_sdiv64(alo, alo <  0 ? blo : bhi);
        if ((res = ctx_tighten_lb64(ctx, rid, rlo)) != PROP_OK) return res;
        if ((res = ctx_tighten_ub64(ctx, rid, rhi)) != PROP_OK) return res;
        return PROP_OK;
    }
    if (!signed_op && blo == bhi && blo != 0) {
        int64_t k = blo;
        int64_t alo = var_lo64(ctx, &ctx->vars[aid]);
        int64_t ahi = var_hi64(ctx, &ctx->vars[aid]);
        int64_t rlo, rhi;
        if (k > 0) {
            rlo = alo / k;
            rhi = ahi / k;
        } else {
            rlo = ahi / k;
            rhi = alo / k;
        }
        if (rlo > rhi) { int64_t t = rlo; rlo = rhi; rhi = t; }
        if ((res = ctx_tighten_lb64(ctx, rid, rlo)) != PROP_OK) return res;
        if ((res = ctx_tighten_ub64(ctx, rid, rhi)) != PROP_OK) return res;
    } else if (!signed_op && blo > 0) {
        /* Divisor is positive range: r in [a_lo/b_hi, a_hi/b_lo] */
        int64_t alo = var_lo64(ctx, &ctx->vars[aid]);
        int64_t ahi = var_hi64(ctx, &ctx->vars[aid]);
        int64_t rlo = alo / bhi;
        int64_t rhi = ahi / blo;
        if ((res = ctx_tighten_lb64(ctx, rid, rlo)) != PROP_OK) return res;
        if ((res = ctx_tighten_ub64(ctx, rid, rhi)) != PROP_OK) return res;
    }

    return PROP_OK;
}

uint32_t prop_add_bounds_div_64(dvs_ctx_t *c, uint32_t r, uint32_t a, uint32_t b, uint8_t p) {
    uint32_t ids[3]={r,a,b};
    return _alloc_prop(c, _fire_bounds_div_64, p, 3, ids, sizeof(BoundsDiv_64_t));
}

/* ------------------------------------------------------------------ */
/* BoundsMod_64:  r = a % b  (tighten r range from b)                */
/* ------------------------------------------------------------------ */

static PropResult _fire_bounds_mod_64(Propagator *self, dvs_ctx_t *ctx) {
    PropWatchSect *ws  = PROP_WS(self);
    uint32_t       rid = ws->var_ids[0];
    uint32_t       aid = ws->var_ids[1];
    uint32_t       bid = ws->var_ids[2];

    /* Truncating signed remainder whenever ANY operand is signed (see
     * _fire_bounds_mod_32). */
    int signed_op = ((ctx->vars[rid].flags | ctx->vars[aid].flags |
                      ctx->vars[bid].flags) & VAR_SIGNED) != 0;
    if (_u64_op(ctx, rid, aid, bid)) return _mod_u64(ctx, rid, aid, bid);

    int64_t rlo = var_lo64(ctx, &ctx->vars[rid]);
    int64_t rhi = var_hi64(ctx, &ctx->vars[rid]);
    int64_t alo = var_lo64(ctx, &ctx->vars[aid]);
    int64_t ahi = var_hi64(ctx, &ctx->vars[aid]);
    int64_t blo = var_lo64(ctx, &ctx->vars[bid]);
    int64_t bhi = var_hi64(ctx, &ctx->vars[bid]);

    PropResult res;

    if (signed_op) {
        /* SV remainder: r takes the SIGN OF THE DIVIDEND a, |r| < |b|, valid
         * for negative divisors. Exact only when a (and b) are singletons;
         * otherwise keep a SOUND but weak r-range bound (sign of r follows
         * the sign range of a) and let search + the EQ relation finish. */
        /* Forward r-range bound. |r| <= max|b| - 1 over the divisor range
         * (a divisor of 0 is excluded by the constraint, contributing
         * nothing). The sign of r follows the sign range of the dividend a:
         *   a >= 0 throughout -> r >= 0;  a <= 0 throughout -> r <= 0. */
        int64_t ablo = blo < 0 ? -blo : blo;
        int64_t abhi = bhi < 0 ? -bhi : bhi;
        int64_t maxb = ablo > abhi ? ablo : abhi;
        if (maxb >= 1) {
            int64_t r_lo = (alo >= 0) ? 0 : -(maxb - 1);
            int64_t r_hi = (ahi <= 0) ? 0 :  (maxb - 1);
            if ((res = ctx_tighten_lb64(ctx, rid, r_lo)) != PROP_OK) return res;
            if ((res = ctx_tighten_ub64(ctx, rid, r_hi)) != PROP_OK) return res;
        }
        if (alo == ahi && blo == bhi && blo != 0) {
            int64_t val = sv_smod64(alo, blo);
            if ((res = ctx_tighten_lb64(ctx, rid, val)) != PROP_OK) return res;
            if ((res = ctx_tighten_ub64(ctx, rid, val)) != PROP_OK) return res;
        }
        return PROP_OK;
    }

    /* ---- Unsigned path (unchanged). ---- */

    /* Forward: tighten r from b */
    if (blo == bhi && blo > 0) {
        int64_t k = blo;
        if ((res = ctx_tighten_lb64(ctx, rid, 0))     != PROP_OK) return res;
        if ((res = ctx_tighten_ub64(ctx, rid, k - 1)) != PROP_OK) return res;
    } else if (blo > 0) {
        if ((res = ctx_tighten_lb64(ctx, rid, 0))       != PROP_OK) return res;
        if ((res = ctx_tighten_ub64(ctx, rid, bhi - 1)) != PROP_OK) return res;
    }

    /* Forward: when a is singleton, compute r exactly */
    if (alo == ahi && blo == bhi && blo > 0) {
        int64_t val = alo % blo;
        if (val < 0) val += blo;  /* ensure non-negative remainder */
        if ((res = ctx_tighten_lb64(ctx, rid, val)) != PROP_OK) return res;
        if ((res = ctx_tighten_ub64(ctx, rid, val)) != PROP_OK) return res;
    }

    /* Backward: when r and b are singletons, constrain a.
     * a % b == r means a = b*k + r for some integer k >= 0.
     * Tighten a_lo up to the nearest value >= a_lo with a%b == r,
     * and a_hi down to the nearest value <= a_hi with a%b == r. */
    rlo = var_lo64(ctx, &ctx->vars[rid]);
    rhi = var_hi64(ctx, &ctx->vars[rid]);
    if (rlo == rhi && blo == bhi && blo > 0) {
        int64_t r_val = rlo;
        int64_t b_val = blo;
        /* Refresh a bounds after possible forward tightening */
        alo = var_lo64(ctx, &ctx->vars[aid]);
        ahi = var_hi64(ctx, &ctx->vars[aid]);

        /* Find smallest a >= alo with a % b == r */
        int64_t rem = alo % b_val;
        if (rem < 0) rem += b_val;
        int64_t new_alo = alo + ((r_val - rem + b_val) % b_val);
        if (new_alo > ahi) return PROP_CONFLICT;
        if ((res = ctx_tighten_lb64(ctx, aid, new_alo)) != PROP_OK) return res;

        /* Find largest a <= ahi with a % b == r */
        rem = ahi % b_val;
        if (rem < 0) rem += b_val;
        int64_t new_ahi = ahi - ((rem - r_val + b_val) % b_val);
        if (new_ahi < new_alo) return PROP_CONFLICT;
        if ((res = ctx_tighten_ub64(ctx, aid, new_ahi)) != PROP_OK) return res;
    }

    return PROP_OK;
}

uint32_t prop_add_bounds_mod_64(dvs_ctx_t *c, uint32_t r, uint32_t a, uint32_t b, uint8_t p) {
    uint32_t ids[3]={r,a,b};
    uint32_t ref = _alloc_prop(c, _fire_bounds_mod_64, p, 3, ids, sizeof(BoundsMod_64_t));
    _note_mod_link(c, ref, r, a, b);
    return ref;
}

static PropResult _fire_unary_neg_64(Propagator *self, dvs_ctx_t *ctx) {
    PropWatchSect *ws  = PROP_WS(self);
    uint32_t       rid = ws->var_ids[0];
    uint32_t       aid = ws->var_ids[1];

    PropResult r;
    if ((r = ctx_tighten_lb64(ctx, rid, -var_hi64(ctx,&ctx->vars[aid]))) != PROP_OK) return r;
    if ((r = ctx_tighten_ub64(ctx, rid, -var_lo64(ctx,&ctx->vars[aid]))) != PROP_OK) return r;
    if ((r = ctx_tighten_lb64(ctx, aid, -var_hi64(ctx,&ctx->vars[rid]))) != PROP_OK) return r;
    if ((r = ctx_tighten_ub64(ctx, aid, -var_lo64(ctx,&ctx->vars[rid]))) != PROP_OK) return r;
    return PROP_OK;
}
uint32_t prop_add_unary_neg_64(dvs_ctx_t *ctx, uint32_t r_id, uint32_t a_id, uint8_t priority) {
    uint32_t ids[2] = { r_id, a_id };
    return _alloc_prop(ctx, _fire_unary_neg_64, priority, 2, ids, sizeof(UnaryNeg_64_t));
}


/* ------------------------------------------------------------------ */
/* ITEValue_64:  r = cond ? a : b                                     */
/*   var_ids[0]=r, var_ids[1]=cond, var_ids[2]=a, var_ids[3]=b       */
/* ------------------------------------------------------------------ */

static PropResult _fire_ite_value_64(Propagator *self, dvs_ctx_t *ctx) {
    PropWatchSect *ws   = PROP_WS(self);
    uint32_t       rid  = ws->var_ids[0];
    uint32_t       cid  = ws->var_ids[1];
    uint32_t       aid  = ws->var_ids[2];
    uint32_t       bid  = ws->var_ids[3];
    /* Bounds are compared in r's order: a 64-bit unsigned domain [0, 2^64-1]
     * is stored as [0, -1], and signed min/max/</> on it saw an empty
     * intersection where there was none -- `x <= ite(true, x, y)` came back
     * unsat at 64 bits (B65, the 2^63 cliff of B22/B26). */
    const Variable *rv  = &ctx->vars[rid];

    int64_t clo = var_lo64(ctx, &ctx->vars[cid]);
    int64_t chi = var_hi64(ctx, &ctx->vars[cid]);
    int64_t alo = var_lo64(ctx, &ctx->vars[aid]);
    int64_t ahi = var_hi64(ctx, &ctx->vars[aid]);
    int64_t blo = var_lo64(ctx, &ctx->vars[bid]);
    int64_t bhi = var_hi64(ctx, &ctx->vars[bid]);
    int64_t rlo = var_lo64(ctx, &ctx->vars[rid]);
    int64_t rhi = var_hi64(ctx, &ctx->vars[rid]);

    PropResult res;

    if (clo == 1 && chi == 1) {
        /* cond is true: r == a */
        int64_t lo = var_b_max(rv, rlo, alo);
        int64_t hi = var_b_min(rv, rhi, ahi);
        if (var_b_gt(rv, lo, hi)) return PROP_CONFLICT;
        if ((res = ctx_tighten_lb64(ctx, rid, lo)) != PROP_OK) return res;
        if ((res = ctx_tighten_ub64(ctx, rid, hi)) != PROP_OK) return res;
        if ((res = ctx_tighten_lb64(ctx, aid, lo)) != PROP_OK) return res;
        if ((res = ctx_tighten_ub64(ctx, aid, hi)) != PROP_OK) return res;
        /* Entailed only when r and a are both fixed to the same value. A
         * tightening above can propagate a learnt clause on the spot and
         * narrow r further than `hi`, so a may still be wider: comparing
         * a.lo alone retired the propagator with a = [8,9], r = 8, and a
         * later a = 9 went unenforced -- a wrong model (B60). */
        rlo = var_lo64(ctx, &ctx->vars[rid]);
        rhi = var_hi64(ctx, &ctx->vars[rid]);
        alo = var_lo64(ctx, &ctx->vars[aid]);
        ahi = var_hi64(ctx, &ctx->vars[aid]);
        if (rlo == rhi && alo == ahi && alo == rlo) return PROP_ENTAILED;
    } else if (clo == 0 && chi == 0) {
        /* cond is false: r == b */
        int64_t lo = var_b_max(rv, rlo, blo);
        int64_t hi = var_b_min(rv, rhi, bhi);
        if (var_b_gt(rv, lo, hi)) return PROP_CONFLICT;
        if ((res = ctx_tighten_lb64(ctx, rid, lo)) != PROP_OK) return res;
        if ((res = ctx_tighten_ub64(ctx, rid, hi)) != PROP_OK) return res;
        if ((res = ctx_tighten_lb64(ctx, bid, lo)) != PROP_OK) return res;
        if ((res = ctx_tighten_ub64(ctx, bid, hi)) != PROP_OK) return res;
        rlo = var_lo64(ctx, &ctx->vars[rid]);
        rhi = var_hi64(ctx, &ctx->vars[rid]);
        blo = var_lo64(ctx, &ctx->vars[bid]);
        bhi = var_hi64(ctx, &ctx->vars[bid]);
        if (rlo == rhi && blo == bhi && blo == rlo) return PROP_ENTAILED;   /* see above */
    } else {
        /* cond is undecided: r covers the union of a's and b's ranges.
         * Also back-propagate the condition when r forces a branch:
         *   r disjoint from a's domain  -> cond must be 0 (else branch)
         *   r disjoint from b's domain  -> cond must be 1 (then branch)
         * Without this, an aux r whose domain is already pinned by an
         * outer constraint cannot drive the search away from values that
         * couldn't possibly come from the surviving branch. */
        int a_disjoint = var_b_lt(rv, rhi, alo) || var_b_gt(rv, rlo, ahi);
        int b_disjoint = var_b_lt(rv, rhi, blo) || var_b_gt(rv, rlo, bhi);
        if (a_disjoint && b_disjoint) return PROP_CONFLICT;
        if (a_disjoint) {
            /* must be else-branch -> cond = 0 */
            if ((res = ctx_tighten_ub64(ctx, cid, 0)) != PROP_OK) return res;
            int64_t lo = var_b_max(rv, rlo, blo);
            int64_t hi = var_b_min(rv, rhi, bhi);
            if (var_b_gt(rv, lo, hi)) return PROP_CONFLICT;
            if ((res = ctx_tighten_lb64(ctx, rid, lo)) != PROP_OK) return res;
            if ((res = ctx_tighten_ub64(ctx, rid, hi)) != PROP_OK) return res;
            if ((res = ctx_tighten_lb64(ctx, bid, lo)) != PROP_OK) return res;
            if ((res = ctx_tighten_ub64(ctx, bid, hi)) != PROP_OK) return res;
            return PROP_OK;
        }
        if (b_disjoint) {
            /* must be then-branch -> cond = 1 */
            if ((res = ctx_tighten_lb64(ctx, cid, 1)) != PROP_OK) return res;
            int64_t lo = var_b_max(rv, rlo, alo);
            int64_t hi = var_b_min(rv, rhi, ahi);
            if (var_b_gt(rv, lo, hi)) return PROP_CONFLICT;
            if ((res = ctx_tighten_lb64(ctx, rid, lo)) != PROP_OK) return res;
            if ((res = ctx_tighten_ub64(ctx, rid, hi)) != PROP_OK) return res;
            if ((res = ctx_tighten_lb64(ctx, aid, lo)) != PROP_OK) return res;
            if ((res = ctx_tighten_ub64(ctx, aid, hi)) != PROP_OK) return res;
            return PROP_OK;
        }
        /* Both branches still feasible: r is the interval hull of a, b. */
        int64_t lo = var_b_min(rv, alo, blo);
        int64_t hi = var_b_max(rv, ahi, bhi);
        if ((res = ctx_tighten_lb64(ctx, rid, lo)) != PROP_OK) return res;
        if ((res = ctx_tighten_ub64(ctx, rid, hi)) != PROP_OK) return res;
    }

    return PROP_OK;
}

uint32_t prop_add_ite_value_64(dvs_ctx_t *ctx, uint32_t r_id,
                                uint32_t cond_id, uint32_t a_id,
                                uint32_t b_id, uint8_t priority) {
    uint32_t ids[4] = { r_id, cond_id, a_id, b_id };
    return _alloc_prop(ctx, _fire_ite_value_64, priority, 4, ids,
                       sizeof(ITEValue_64_t));
}

static PropResult _fire_in_set_64(Propagator *self, dvs_ctx_t *ctx) {
    PropWatchSect *ws    = PROP_WS(self);
    uint32_t       xid   = ws->var_ids[0];
    InSet_64_t    *iself = (InSet_64_t *)self;
    int64_t       *elems = (int64_t *)((char *)self + sizeof(InSet_64_t));
    uint32_t       n     = iself->n_elems;
    int64_t xlo = var_lo64(ctx,&ctx->vars[xid]), xhi = var_hi64(ctx,&ctx->vars[xid]);

    /* In x's own order: an unsigned 64-bit x has bounds and elements from 2^63
     * up as negative int64s. */
    const Variable *v = &ctx->vars[xid];
    int have = 0;
    int64_t new_lo = 0, new_hi = 0;
    for (uint32_t i = 0; i < n; i++) {
        if (var_b_lt(v, elems[i], xlo) || var_b_gt(v, elems[i], xhi)) continue;
        if (!have || var_b_lt(v, elems[i], new_lo)) new_lo = elems[i];
        if (!have || var_b_gt(v, elems[i], new_hi)) new_hi = elems[i];
        have = 1;
    }
    if (!have) return PROP_CONFLICT;

    PropResult r;
    if ((r = ctx_tighten_lb64(ctx, xid, new_lo)) != PROP_OK) return r;
    if ((r = ctx_tighten_ub64(ctx, xid, new_hi)) != PROP_OK) return r;
    return PROP_OK;
}
uint32_t prop_add_in_set_64(dvs_ctx_t *ctx, uint32_t x_id,
                              uint32_t n_elems, const int64_t *elems,
                              uint8_t priority) {
    uint32_t ids[1] = { x_id };
    uint32_t sz  = (uint32_t)(sizeof(InSet_64_t) + n_elems * sizeof(int64_t));
    uint32_t ref = _alloc_prop(ctx, _fire_in_set_64, priority, 1, ids, sz);
    if (ref == EXPR_NULL) return EXPR_NULL;
    InSet_64_t *p = (InSet_64_t *)dvs_spool_ptr(&ctx->pool, ref);
    p->n_elems = n_elems;
    int64_t *dst = (int64_t *)((char *)p + sizeof(InSet_64_t));
    memcpy(dst, elems, n_elems * sizeof(int64_t));
    return ref;
}

/* x in [los[0],his[0]] U ... U [los[n-1],his[n-1]].  Interval propagator:
 * narrow x's [lo,hi] to the hull of ranges overlapping it; conflict when none
 * overlaps (a gap-only domain, including a singleton that fell in a gap). The
 * gap *between* surviving ranges stays in the hull — membership of in-between
 * values is rejected only once they pin to a singleton, while the paired
 * add_dist keeps draws inside the ranges. Sign-aware (unsigned width-64 safe)
 * via the var_b_* comparators. */
static PropResult _fire_in_ranges_64(Propagator *self, dvs_ctx_t *ctx) {
    PropWatchSect  *ws    = PROP_WS(self);
    uint32_t        xid   = ws->var_ids[0];
    InRanges_64_t  *iself = (InRanges_64_t *)self;
    int64_t        *los   = (int64_t *)((char *)self + sizeof(InRanges_64_t));
    int64_t        *his   = los + iself->n_ranges;
    uint32_t        n     = iself->n_ranges;
    const Variable *v     = &ctx->vars[xid];
    int64_t xlo = var_lo64(ctx, v), xhi = var_hi64(ctx, v);

    int     have   = 0;
    int64_t new_lo = 0, new_hi = 0;
    for (uint32_t i = 0; i < n; i++) {
        int64_t lo = var_b_max(v, los[i], xlo);   /* overlap of range i with */
        int64_t hi = var_b_min(v, his[i], xhi);   /* the current domain      */
        if (var_b_gt(v, lo, hi)) continue;        /* range i doesn't overlap */
        if (!have || var_b_lt(v, lo, new_lo)) new_lo = lo;
        if (!have || var_b_gt(v, hi, new_hi)) new_hi = hi;
        have = 1;
    }
    if (!have) return PROP_CONFLICT;              /* no feasible range left   */

    PropResult r;
    if ((r = ctx_tighten_lb64(ctx, xid, new_lo)) != PROP_OK) return r;
    if ((r = ctx_tighten_ub64(ctx, xid, new_hi)) != PROP_OK) return r;
    return PROP_OK;
}
uint32_t prop_add_in_ranges_64(dvs_ctx_t *ctx, uint32_t x_id,
                                uint32_t n_ranges, const int64_t *los,
                                const int64_t *his, uint8_t priority) {
    uint32_t ids[1] = { x_id };
    uint32_t sz  = (uint32_t)(sizeof(InRanges_64_t) +
                              2u * n_ranges * sizeof(int64_t));
    uint32_t ref = _alloc_prop(ctx, _fire_in_ranges_64, priority, 1, ids, sz);
    if (ref == EXPR_NULL) return EXPR_NULL;
    InRanges_64_t *p = (InRanges_64_t *)dvs_spool_ptr(&ctx->pool, ref);
    p->n_ranges = n_ranges;
    int64_t *lo_dst = (int64_t *)((char *)p + sizeof(InRanges_64_t));
    int64_t *hi_dst = lo_dst + n_ranges;
    memcpy(lo_dst, los, n_ranges * sizeof(int64_t));
    memcpy(hi_dst, his, n_ranges * sizeof(int64_t));
    return ref;
}

/* 64-bit (tier-1) reification of `guard <-> (x <= y)`. Sign-aware sibling of
 * _fire_reification_32: reads bounds via var_lo64/var_hi64 (which resolve tier-1
 * WideBounds64) and tightens via the edge-guarded ctx_tighten_*64, so it is sound
 * for fields whose representable max exceeds INT32_MAX (e.g. unsigned width 32). */
static PropResult _fire_reification_64(Propagator *self, dvs_ctx_t *ctx) {
    PropWatchSect *ws  = PROP_WS(self);
    uint32_t       gid = ws->var_ids[0];
    uint32_t       xid = ws->var_ids[1];
    uint32_t       yid = ws->var_ids[2];
    Variable      *g   = &ctx->vars[gid];
    Variable      *x   = &ctx->vars[xid];
    Variable      *y   = &ctx->vars[yid];
    int64_t xlo = var_lo64(ctx, x), xhi = var_hi64(ctx, x);
    int64_t ylo = var_lo64(ctx, y), yhi = var_hi64(ctx, y);

    /* x and y the same variable: x <= x always holds. Decide it outright --
     * the guard=0 branch below would otherwise climb x one value per firing
     * (x > x never empties a domain in one step). */
    if (xid == yid) {
        if (g->hi == 0) return PROP_CONFLICT;
        if (g->lo != g->hi) return ctx_tighten_lb64(ctx, gid, 1);
        return PROP_OK;
    }
    /* guard=1 -> enforce x <= y (each bound in the other side's order: a
     * u40 x against a u64 y, see _bounds_le_64) */
    if (g->lo == 1) {
        PropResult r;
        if ((r = _bounds_le_64(ctx, xid, yid)) != PROP_OK) return r;
    }
    /* guard=0 -> x > y. BOTH directions, or the branch is half a propagator:
     * x.lb above y.lo, and y.ub below x.hi. Each is edge-guarded (y.lo < x's
     * representable max, x.hi > y's representable min) so the +1/-1 cannot
     * overflow — at the edge there is no information to add anyway.
     *
     * Tightening only x was enough for `x > c` against a constant, where y is
     * pinned and the one direction carries everything. It is NOT enough once y
     * is a variable: the reified `j < k+2` reaches here as ¬(r ≤ j) with x=r
     * and y=j, and only the y direction can bound j. Without it j stayed at its
     * full domain, the search had to guess it, and `solve` reported NO-SOLUTION
     * on a satisfiable problem -- propagation was sound but blind, which reads
     * to a caller exactly like unsat. */
    /* The supports are y.lo and x.hi (x > y >= y.lo; y < x <= x.hi). This
     * previously used y.hi / x.lo -- requiring x to exceed EVERY value of y --
     * which over-pruned and returned a wrong `unsat` whenever both operands
     * were ranges, e.g. the reified `x < (y | 1)` (B31). */
    if (g->hi == 0) {
        /* At the edge there is no x > y at all: conflict, not "nothing to
         * add" (B55, see _fire_reification_32). _bounds_lt_64 does both. */
        PropResult r;
        if ((r = _bounds_lt_64(ctx, yid, xid)) != PROP_OK) return r;
    }
    /* Backward: if the domains prove x <= y (or x > y) unconditionally, pin g. */
    if (g->lo != g->hi) {
        if (!var_val_lt(y, ylo, x, xhi)) {       /* x.hi <= y.lo */
            PropResult r;
            if ((r = ctx_tighten_lb64(ctx, gid, 1)) != PROP_OK) return r;
        } else if (var_val_lt(y, yhi, x, xlo)) { /* x.lo >  y.hi */
            PropResult r;
            if ((r = ctx_tighten_ub64(ctx, gid, 0)) != PROP_OK) return r;
        }
    }
    return PROP_OK;
}

uint32_t prop_add_reification_64(dvs_ctx_t *ctx, uint32_t guard_id,
                                   uint32_t x_id, uint32_t y_id,
                                   uint8_t priority) {
    uint32_t ids[3] = { guard_id, x_id, y_id };
    return _alloc_prop(ctx, _fire_reification_64, priority, 3, ids,
                       sizeof(Reification_64_t));
}

/* 64-bit (tier-1) reification of `guard <-> (x == y)`. Sign-aware sibling of
 * _fire_reification_eq_32; the guard=1 intersection mirrors _fire_bounds_eq_64 and
 * the guard=0 exclusion mirrors _fire_bounds_ne_64. */
static PropResult _fire_reification_eq_64(Propagator *self, dvs_ctx_t *ctx) {
    PropWatchSect *ws  = PROP_WS(self);
    uint32_t       gid = ws->var_ids[0];
    uint32_t       xid = ws->var_ids[1];
    uint32_t       yid = ws->var_ids[2];
    /* g <-> (x == x): g is 1. Otherwise g = 0 would leave x != x to search,
     * which enumerates the whole domain (B61). */
    if (xid == yid) {
        if (var_hi64(ctx, &ctx->vars[gid]) == 0) return PROP_CONFLICT;
        return ctx_tighten_lb64(ctx, gid, 1);
    }
    Variable      *g   = &ctx->vars[gid];
    Variable      *x   = &ctx->vars[xid];
    Variable      *y   = &ctx->vars[yid];
    int64_t xlo = var_lo64(ctx, x), xhi = var_hi64(ctx, x);
    int64_t ylo = var_lo64(ctx, y), yhi = var_hi64(ctx, y);

    /* A pinned pattern is the same number on the other side only when
     * var_bound_to_order says so (see _fire_bounds_ne_64). */
    int64_t t;
    int xsame = !var_bound_to_order(x, y, xlo, &t);

    /* Forward: guard=1 -> enforce x == y (intersect bounds, as x <= y and
     * y <= x: see _fire_bounds_eq_64). */
    if (g->lo == 1) {
        PropResult r;
        if ((r = _bounds_le_64(ctx, xid, yid)) != PROP_OK) return r;
        if ((r = _bounds_le_64(ctx, yid, xid)) != PROP_OK) return r;
    }
    /* Forward: guard=0 -> x != y. Only propagates when one side is singleton. */
    if (g->hi == 0) {
        int ysame = !var_bound_to_order(y, x, ylo, &t);
        if (xlo == xhi && ylo == xlo && yhi == xhi && xsame) return PROP_CONFLICT;
        if (xlo == xhi && xsame) {
            int64_t v = xlo; PropResult r;
            if (ylo == v) { if ((r = ctx_tighten_lb64(ctx, yid, v + 1)) != PROP_OK) return r; }
            else if (yhi == v) { if ((r = ctx_tighten_ub64(ctx, yid, v - 1)) != PROP_OK) return r; }
        }
        if (ylo == yhi && ysame) {
            int64_t v = ylo; PropResult r;
            if (xlo == v) { if ((r = ctx_tighten_lb64(ctx, xid, v + 1)) != PROP_OK) return r; }
            else if (xhi == v) { if ((r = ctx_tighten_ub64(ctx, xid, v - 1)) != PROP_OK) return r; }
        }
    }
    /* Reload: the forward branch may have tightened x/y before the backward pins. */
    xlo = var_lo64(ctx, x); xhi = var_hi64(ctx, x);
    ylo = var_lo64(ctx, y); yhi = var_hi64(ctx, y);
    /* Backward: both singleton at the same value -> guard=1. */
    if (xlo == xhi && ylo == yhi && xlo == ylo && !var_bound_to_order(x, y, xlo, &t)) {
        PropResult r;
        if ((r = ctx_tighten_lb64(ctx, gid, 1)) != PROP_OK) return r;
    }
    /* Backward: disjoint domains -> guard=0. */
    if (var_val_lt(y, yhi, x, xlo) || var_val_lt(x, xhi, y, ylo)) {
        PropResult r;
        if ((r = ctx_tighten_ub64(ctx, gid, 0)) != PROP_OK) return r;
    }
    return PROP_OK;
}

uint32_t prop_add_reification_eq_64(dvs_ctx_t *ctx, uint32_t guard_id,
                                     uint32_t x_id, uint32_t y_id,
                                     uint8_t priority) {
    uint32_t ids[3] = { guard_id, x_id, y_id };
    return _alloc_prop(ctx, _fire_reification_eq_64, priority, 3, ids,
                       sizeof(ReificationEq_64_t));
}

static PropResult _fire_bit_slice_64(Propagator *self, dvs_ctx_t *ctx) {
    BitSlice_64_t *bself = (BitSlice_64_t *)self;
    PropWatchSect *ws    = PROP_WS(self);
    uint32_t       rid   = ws->var_ids[0];
    uint32_t       aid   = ws->var_ids[1];
    uint32_t width = (uint32_t)(bself->hi_bit - bself->lo_bit + 1);
    /* A 64-bit slice is an unsigned 64-bit value: its top is the all-ones
     * pattern (as _new_bits_var), not INT64_MAX, which refuted every value
     * with bit 63 set -- `((_ extract 63 0) x) == #x8000000000000001` was a
     * wrong unsat (milestone 3, C3b). */
    int64_t  max_v = (width < 64) ? (int64_t)((1ULL << width) - 1) : (int64_t)UINT64_MAX;

    PropResult r;
    if ((r = ctx_tighten_lb64(ctx, rid, 0))     != PROP_OK) return r;
    if ((r = ctx_tighten_ub64(ctx, rid, max_v)) != PROP_OK) return r;

    int64_t alo = var_lo64(ctx, &ctx->vars[aid]);
    int64_t ahi = var_hi64(ctx, &ctx->vars[aid]);
    if (alo == ahi) {
        uint64_t mask = (width >= 64) ? ~(uint64_t)0
                                     : (((uint64_t)1 << width) - 1);
        uint64_t v = ((uint64_t)alo >> bself->lo_bit) & mask;
        if ((r = ctx_tighten_lb64(ctx, rid, (int64_t)v)) != PROP_OK) return r;
        if ((r = ctx_tighten_ub64(ctx, rid, (int64_t)v)) != PROP_OK) return r;
        return PROP_ENTAILED;
    }
    /* A slice up to a's top bit is a >> lo, monotone: bounds pass both ways
     * by shifting. Without it a's bounds reached the decided field a[63:1]
     * only once a was fixed, so whatever narrowed a (a stride from a shift)
     * never steered the search (docs/structural_reasoning_design.md, "Why
     * CDCL stalls", part 3). A signed a qualifies while it is non-negative
     * (below 64 bits, so a's bound from r stays a non-negative int64): its
     * pattern is then its value. lo = 0 is the unsigned view of a, as
     * `size() == n` compiles: without it a 32-bit size was drawn over
     * [0, 2^31) and each conflict excluded one value. The explainer cites
     * the other side's bounds (and a >= 0 for a signed a).
     *
     * A negative a is its pattern too, less 2^w: monotone over either sign.
     * So the bounds pass forward while a keeps to one sign, and backward
     * while r keeps to one value of its top bit, a's sign bit, whatever a's
     * bounds. Without that, `int'(x) <= 50` over a signed x, as a signed
     * sum read unsigned compiles (`q.sum() with (item + item.index) <= 50`
     * over `int q[]`), drew x over its whole range until a bisection or
     * the timeout found [0, 50]. */
    {
        const Variable *av = &ctx->vars[aid];
        const int sg = (av->flags & VAR_SIGNED) != 0;
        if ((!sg || av->width < 64) && av->width == (uint32_t)bself->hi_bit + 1
                && av->width <= 64 && !(ctx->vars[rid].flags & VAR_SIGNED) && rid != aid) {
            uint32_t lo = bself->lo_bit;
            const uint64_t m = sg ? ((uint64_t)1 << av->width) - 1 : ~(uint64_t)0;
            const int a_ok = sg ? alo >= 0 || ahi < 0 : (uint64_t)alo <= (uint64_t)ahi;
            if (a_ok) {
                if ((r = ctx_tighten_lb64(ctx, rid, (int64_t)(((uint64_t)alo & m) >> lo))) != PROP_OK) return r;
                if ((r = ctx_tighten_ub64(ctx, rid, (int64_t)(((uint64_t)ahi & m) >> lo))) != PROP_OK) return r;
            }
            uint64_t rl = (uint64_t)var_lo64(ctx, &ctx->vars[rid]);
            uint64_t rh = (uint64_t)var_hi64(ctx, &ctx->vars[rid]);
            uint64_t al = rl << lo, ah = (rh << lo) | (((uint64_t)1 << lo) - 1);
            /* A signed a: the patterns of one sign, as values */
            const uint64_t half = sg ? (uint64_t)1 << (av->width - 1) : 0;
            const int one_sign = !sg || ah < half || al >= half;
            if (sg && al >= half) { al -= 2 * half; ah -= 2 * half; }
            if (rl <= rh && (sg ? one_sign : a_ok)) {
                if ((r = ctx_tighten_lb64(ctx, aid, (int64_t)al)) != PROP_OK) return r;
                if ((r = ctx_tighten_ub64(ctx, aid, (int64_t)ah)) != PROP_OK) return r;
                alo = var_lo64(ctx, av);
                ahi = var_hi64(ctx, av);
            }
        }
    }
    /* Backward bounds-consistency when the slice result is fixed (BUG-2). */
    {
        int64_t rlo = var_lo64(ctx, &ctx->vars[rid]);
        int64_t rhi = var_hi64(ctx, &ctx->vars[rid]);
        if (rlo == rhi) {
            r = _bit_slice_backward(ctx, aid, bself->lo_bit, bself->hi_bit,
                                    (uint64_t)rlo, alo, ahi);
            if (r != PROP_OK) return r;
        }
    }
    return PROP_OK;
}
uint32_t prop_add_bit_slice_64(dvs_ctx_t *ctx, uint32_t r_id, uint32_t a_id,
                                uint8_t hi_bit, uint8_t lo_bit, uint8_t priority) {
    uint32_t ids[2] = { r_id, a_id };
    uint32_t ref = _alloc_prop(ctx, _fire_bit_slice_64, priority, 2, ids, sizeof(BitSlice_64_t));
    if (ref == EXPR_NULL) return EXPR_NULL;
    BitSlice_64_t *p = (BitSlice_64_t *)dvs_spool_ptr(&ctx->pool, ref);
    p->hi_bit = hi_bit; p->lo_bit = lo_bit;
    return ref;
}



/* The values y with every bit of `must` set and no bit outside `allow`
 * (must a subset of allow) are must | f, f over the subsets of
 * F = allow & ~must, in the order of f: f's bits are placed by the rank k
 * of f among F's subsets (a software pdep). The least such y >= lo, and the
 * greatest <= hi, are then binary searches over k, in uint64 order (any
 * 64-bit pattern). Return 0 when there is none. */
static uint64_t _pdep64(uint64_t k, uint64_t mask) {
    uint64_t r = 0;
    for (uint64_t m = mask; m; m &= m - 1) {
        if (k & 1) r |= m & (~m + 1);
        k >>= 1;
    }
    return r;
}

static uint64_t _subsets_top(uint64_t F) {      /* rank of F itself */
    int n = __builtin_popcountll(F);
    return (n >= 64) ? ~(uint64_t)0 : (((uint64_t)1 << n) - 1);
}

static int _masked_ceil(uint64_t lo, uint64_t must, uint64_t allow, uint64_t *out) {
    uint64_t F = allow & ~must;
    if ((must | F) < lo) return 0;
    uint64_t a = 0, b = _subsets_top(F);
    while (a < b) {                      /* least k with must|pdep(k) >= lo */
        uint64_t m = a + (b - a) / 2;
        if ((must | _pdep64(m, F)) >= lo) b = m; else a = m + 1;
    }
    *out = must | _pdep64(a, F);
    return 1;
}

static int _masked_floor(uint64_t hi, uint64_t must, uint64_t allow, uint64_t *out) {
    uint64_t F = allow & ~must;
    if (must > hi) return 0;
    uint64_t a = 0, b = _subsets_top(F);
    while (a < b) {                      /* greatest k with must|pdep(k) <= hi */
        uint64_t m = b - (b - a) / 2;
        if ((must | _pdep64(m, F)) <= hi) a = m; else b = m - 1;
    }
    *out = must | _pdep64(a, F);
    return 1;
}

/* Every bit position at or below the highest set bit of x. */
static uint64_t _smear(uint64_t x) {
    x |= x >> 1;  x |= x >> 2;  x |= x >> 4;
    x |= x >> 8;  x |= x >> 16; x |= x >> 32;
    return x;
}

/* Move x's bounds to the nearest values that hold every bit of `must` and
 * none outside `allow` (x's own bounds read as uint64). */
static PropResult _tighten_masked_u64(dvs_ctx_t *ctx, uint32_t x, uint64_t must,
                                      uint64_t allow) {
    uint64_t xl, xh;
    if (!_masked_ceil((uint64_t)var_lo64(ctx, &ctx->vars[x]), must, allow, &xl) ||
        !_masked_floor((uint64_t)var_hi64(ctx, &ctx->vars[x]), must, allow, &xh) ||
        xl > xh)
        return PROP_CONFLICT;
    return _tighten_u64(ctx, x, xl, xh);
}

/* r = a & b, a | b or a ^ b, all unsigned, some 64-bit (_u64_op): the int64
 * rules below read a pattern >= 2^63 as negative, so these read every bound
 * as uint64, where each unsigned value is "non-negative". */
static PropResult _bitwise_u64(dvs_ctx_t *ctx, dvs_binop_t op,
                               uint32_t rid, uint32_t aid, uint32_t bid) {
#define LO(v) ((uint64_t)var_lo64(ctx, &ctx->vars[v]))
#define HI(v) ((uint64_t)var_hi64(ctx, &ctx->vars[v]))
    PropResult res;
    uint64_t alo = LO(aid), ahi = HI(aid), blo = LO(bid), bhi = HI(bid);
    if (alo == ahi && blo == bhi) {
        uint64_t x = op == DVS_BIN_BAND ? (alo & blo)
                   : op == DVS_BIN_BOR  ? (alo | blo) : (alo ^ blo);
        return _tighten_u64(ctx, rid, x, x);
    }
    if (op == DVS_BIN_BAND) {
        /* r's bits are a subset of each operand's: r <= min(a, b), and each
         * operand >= r. A fixed r and b: a holds r's bits and none of the
         * bits b has and r lacks. */
        if ((res = _tighten_u64(ctx, rid, 0, ahi < bhi ? ahi : bhi)) != PROP_OK) return res;
        uint64_t rlo = LO(rid), rhi = HI(rid);
        if ((res = _tighten_u64(ctx, aid, rlo, ~(uint64_t)0)) != PROP_OK) return res;
        if ((res = _tighten_u64(ctx, bid, rlo, ~(uint64_t)0)) != PROP_OK) return res;
        if (rlo == rhi) {
            for (int k = 0; k < 2; k++) {
                uint32_t x = k ? bid : aid, y = k ? aid : bid;
                uint64_t ylo = LO(y);
                if (ylo != HI(y)) continue;
                if (rlo & ~ylo) return PROP_CONFLICT;
                if ((res = _tighten_masked_u64(ctx, x, rlo, ~(ylo & ~rlo))) != PROP_OK)
                    return res;
            }
        }
        return PROP_OK;
    }
    if (op == DVS_BIN_BOR) {
        /* a|b >= a and >= b; below the operands' common power of two; each
         * operand's bits a subset of r's. A fixed r: each operand within r's
         * bits, holding those a fixed other operand lacks. */
        if ((res = _tighten_u64(ctx, rid, alo > blo ? alo : blo, _smear(ahi | bhi))) != PROP_OK)
            return res;
        uint64_t rlo = LO(rid), rhi = HI(rid);
        if ((res = _tighten_u64(ctx, aid, 0, rhi)) != PROP_OK) return res;
        if ((res = _tighten_u64(ctx, bid, 0, rhi)) != PROP_OK) return res;
        if (rlo == rhi) {
            for (int k = 0; k < 2; k++) {
                uint32_t x = k ? bid : aid, y = k ? aid : bid;
                uint64_t ylo = LO(y), must = 0;
                if (ylo == HI(y)) {
                    if (ylo & ~rlo) return PROP_CONFLICT;
                    must = rlo & ~ylo;
                }
                if ((res = _tighten_masked_u64(ctx, x, must, rlo)) != PROP_OK) return res;
            }
        }
        return PROP_OK;
    }
    /* XOR: each of r, a, b is the xor of the other two, so it lies below
     * their common power of two, and is fixed once they are. A single-bit
     * constant 2^m flips only bit m: order-preserving on any range inside
     * one 2^m-aligned block (2^63 included: the 64-bit sign flip). */
    if ((res = _tighten_u64(ctx, rid, 0, _smear(ahi | bhi))) != PROP_OK) return res;
    uint64_t rlo = LO(rid), rhi = HI(rid);
    if ((res = _tighten_u64(ctx, aid, 0, _smear(rhi | bhi))) != PROP_OK) return res;
    if ((res = _tighten_u64(ctx, bid, 0, _smear(rhi | HI(aid)))) != PROP_OK) return res;
    for (int k = 0; k < 2; k++) {
        uint32_t c = k ? aid : bid, y = k ? bid : aid;
        uint64_t kv = LO(c);
        if (kv != HI(c)) continue;
        if (rlo == rhi) {
            if ((res = _tighten_u64(ctx, y, rlo ^ kv, rlo ^ kv)) != PROP_OK) return res;
            continue;
        }
        if (kv == 0 || (kv & (kv - 1))) continue;
        int m = __builtin_ctzll(kv);
        uint64_t ylo = LO(y), yhi = HI(y);
        if ((ylo >> m) == (yhi >> m)) {
            uint64_t r0 = ylo ^ kv, r1 = yhi ^ kv;
            if ((res = _tighten_u64(ctx, rid, r0 < r1 ? r0 : r1, r0 < r1 ? r1 : r0)) != PROP_OK)
                return res;
        }
        uint64_t rl = LO(rid), rh = HI(rid);
        if ((rl >> m) == (rh >> m)) {
            uint64_t y0 = rl ^ kv, y1 = rh ^ kv;
            if ((res = _tighten_u64(ctx, y, y0 < y1 ? y0 : y1, y0 < y1 ? y1 : y0)) != PROP_OK)
                return res;
        }
    }
    return PROP_OK;
#undef LO
#undef HI
}

/* ------------------------------------------------------------------ */
/* BoundsBAND_64:  r = a & b                                          */
/* ------------------------------------------------------------------ */

static PropResult _band_64_bounds(Propagator *self, dvs_ctx_t *ctx) {
    PropWatchSect *ws  = PROP_WS(self);
    uint32_t       rid = ws->var_ids[0];
    uint32_t       aid = ws->var_ids[1];
    uint32_t       bid = ws->var_ids[2];
    if (_u64_op(ctx, rid, aid, bid)) return _bitwise_u64(ctx, DVS_BIN_BAND, rid, aid, bid);

    int64_t alo = var_lo64(ctx, &ctx->vars[aid]);
    int64_t ahi = var_hi64(ctx, &ctx->vars[aid]);
    int64_t blo = var_lo64(ctx, &ctx->vars[bid]);
    int64_t bhi = var_hi64(ctx, &ctx->vars[bid]);

    PropResult res;

    /* Both singletons: exact result */
    if (alo == ahi && blo == bhi) {
        int64_t exact = alo & blo;
        if ((res = ctx_tighten_lb64(ctx, rid, exact)) != PROP_OK) return res;
        if ((res = ctx_tighten_ub64(ctx, rid, exact)) != PROP_OK) return res;
        return PROP_OK;
    }

    /* Bounds of a & b, sound for SIGNED (2's complement) operands too.
     * AND only clears bits. A non-negative operand keeps the result in
     * [0, that operand]. When both are negative the sign bit survives and
     * clearing any other bit only lowers the value, so r <= min(a, b) < 0.
     * (`r <= min(a_hi, b_hi)` with mixed signs is wrong: 0 & -56 == 0.)
     * AND is not monotone, so a_lo & b_lo is NOT a lower bound. */
    if (alo >= 0) {
        if ((res = ctx_tighten_lb64(ctx, rid, 0))   != PROP_OK) return res;
        if ((res = ctx_tighten_ub64(ctx, rid, ahi)) != PROP_OK) return res;
    }
    if (blo >= 0) {
        if ((res = ctx_tighten_lb64(ctx, rid, 0))   != PROP_OK) return res;
        if ((res = ctx_tighten_ub64(ctx, rid, bhi)) != PROP_OK) return res;
    }
    if (ahi < 0 && bhi < 0) {
        if ((res = ctx_tighten_ub64(ctx, rid, i64_min(ahi, bhi))) != PROP_OK)
            return res;
    }
    /* (A backward rule `a_lo |= r` once r and b were fixed used to live here.
     * It is unsound: the least a >= a_lo that has r's bits set is not a_lo | r
     * -- a_lo = 5, r = 2 gives 7, skipping the solution 6. The singleton case
     * above decides a fully-fixed a & b exactly, which keeps search complete.) */

    return PROP_OK;
}

/* The bounds rules, then known bits (dvs_kb.h). */
static PropResult _fire_bounds_band_64(Propagator *self, dvs_ctx_t *ctx) {
    PropResult res = _band_64_bounds(self, ctx);
    if (res != PROP_OK) return res;
    PropWatchSect *ws = PROP_WS(self);
    return kb_bitwise(ctx, KB_AND, ws->var_ids[0], ws->var_ids[1], ws->var_ids[2]);
}

uint32_t prop_add_bounds_band_64(dvs_ctx_t *ctx, uint32_t r_id,
                                  uint32_t a_id, uint32_t b_id,
                                  uint8_t priority) {
    uint32_t ids[3] = { r_id, a_id, b_id };
    return _alloc_prop(ctx, _fire_bounds_band_64, priority, 3, ids,
                       sizeof(BoundsBAND_64_t));
}

/* ------------------------------------------------------------------ */
/* BoundsBOR_64:  r = a | b                                           */
/* ------------------------------------------------------------------ */

static PropResult _bor_64_bounds(Propagator *self, dvs_ctx_t *ctx) {
    PropWatchSect *ws  = PROP_WS(self);
    uint32_t       rid = ws->var_ids[0];
    uint32_t       aid = ws->var_ids[1];
    uint32_t       bid = ws->var_ids[2];
    if (_u64_op(ctx, rid, aid, bid)) return _bitwise_u64(ctx, DVS_BIN_BOR, rid, aid, bid);

    int64_t alo = var_lo64(ctx, &ctx->vars[aid]);
    int64_t ahi = var_hi64(ctx, &ctx->vars[aid]);
    int64_t blo = var_lo64(ctx, &ctx->vars[bid]);
    int64_t bhi = var_hi64(ctx, &ctx->vars[bid]);

    PropResult res;

    /* Both singletons: exact result */
    if (alo == ahi && blo == bhi) {
        int64_t exact = alo | blo;
        if ((res = ctx_tighten_lb64(ctx, rid, exact)) != PROP_OK) return res;
        if ((res = ctx_tighten_ub64(ctx, rid, exact)) != PROP_OK) return res;
        return PROP_OK;
    }

    /* Lower bound: r >= max(a_lo, b_lo) since a|b >= a and a|b >= b.
     * NOT a_lo | b_lo — that's unsound when low bits of the OR'd value
     * are not actually forced by the range constraints. Counter:
     * a in [2,_], b in [1,_]; a=2, b=2 gives r=2 < (2|1)=3. */
    if (alo >= 0 && blo >= 0) {
        int64_t r_lb = (alo > blo) ? alo : blo;
        if ((res = ctx_tighten_lb64(ctx, rid, r_lb)) != PROP_OK) return res;
        /* Upper bound: below 2^n when both operands are. Without it a 16-bit
         * or extended to 32 bits kept r's full 32-bit range, and a product
         * over it (`a * (a | b) == K`) looked like it could wrap, so the
         * divisor rule (_bv_mul_divisors) never ran. SOUND. */
        uint64_t top = (uint64_t)ahi | (uint64_t)bhi;
        top |= top >> 1;  top |= top >> 2;  top |= top >> 4;
        top |= top >> 8;  top |= top >> 16; top |= top >> 32;
        if ((res = ctx_tighten_ub64(ctx, rid, (int64_t)top)) != PROP_OK) return res;
        /* Backward: each operand's bits are a subset of r's, so neither
         * exceeds r, and a fixed operand with a bit a fixed r lacks is a
         * conflict. SOUND. */
        int64_t rhi = var_hi64(ctx, &ctx->vars[rid]);
        if ((res = ctx_tighten_ub64(ctx, aid, rhi)) != PROP_OK) return res;
        if ((res = ctx_tighten_ub64(ctx, bid, rhi)) != PROP_OK) return res;
        int64_t rlo = var_lo64(ctx, &ctx->vars[rid]);
        if (rlo == rhi) {
            /* r fixed: each operand is a subset of r's bits, and holds the
             * bits of r a fixed other operand lacks. Its bounds move to the
             * nearest such values, so a search or a walk over its values
             * steps from one to the next (`a * (a | b) == K`). */
            for (int k = 0; k < 2; k++) {
                uint32_t x = k ? bid : aid, y = k ? aid : bid;
                int64_t ylo = var_lo64(ctx, &ctx->vars[y]);
                uint64_t must = 0;
                if (ylo == var_hi64(ctx, &ctx->vars[y])) {
                    if (ylo & ~rlo) return PROP_CONFLICT;
                    must = (uint64_t)rlo & ~(uint64_t)ylo;
                }
                uint64_t xl, xh;
                if (!_masked_ceil((uint64_t)var_lo64(ctx, &ctx->vars[x]), must,
                                  (uint64_t)rlo, &xl) ||
                    !_masked_floor((uint64_t)var_hi64(ctx, &ctx->vars[x]), must,
                                   (uint64_t)rlo, &xh) || xl > xh)
                    return PROP_CONFLICT;
                if ((res = ctx_tighten_lb64(ctx, x, (int64_t)xl)) != PROP_OK) return res;
                if ((res = ctx_tighten_ub64(ctx, x, (int64_t)xh)) != PROP_OK) return res;
            }
        }
    }

    /* Singleton: r >= singleton_val -- only when the OTHER operand cannot
     * be negative: a | b with b < 0 is itself negative, below a. */
    if (alo == ahi && alo >= 0 && blo >= 0) {
        if ((res = ctx_tighten_lb64(ctx, rid, alo)) != PROP_OK) return res;
    }
    if (blo == bhi && blo >= 0 && alo >= 0) {
        if ((res = ctx_tighten_lb64(ctx, rid, blo)) != PROP_OK) return res;
    }

    return PROP_OK;
}

/* The bounds rules, then known bits (dvs_kb.h). */
static PropResult _fire_bounds_bor_64(Propagator *self, dvs_ctx_t *ctx) {
    PropResult res = _bor_64_bounds(self, ctx);
    if (res != PROP_OK) return res;
    PropWatchSect *ws = PROP_WS(self);
    return kb_bitwise(ctx, KB_OR, ws->var_ids[0], ws->var_ids[1], ws->var_ids[2]);
}

uint32_t prop_add_bounds_bor_64(dvs_ctx_t *ctx, uint32_t r_id,
                                 uint32_t a_id, uint32_t b_id,
                                 uint8_t priority) {
    uint32_t ids[3] = { r_id, a_id, b_id };
    return _alloc_prop(ctx, _fire_bounds_bor_64, priority, 3, ids,
                       sizeof(BoundsBOR_64_t));
}

/* ------------------------------------------------------------------ */
/* BoundsBXOR_64:  r = a ^ b                                         */
/* ------------------------------------------------------------------ */

static PropResult _bxor_64_bounds(Propagator *self, dvs_ctx_t *ctx) {
    PropWatchSect *ws  = PROP_WS(self);
    uint32_t       rid = ws->var_ids[0];
    uint32_t       aid = ws->var_ids[1];
    uint32_t       bid = ws->var_ids[2];
    if (_u64_op(ctx, rid, aid, bid)) return _bitwise_u64(ctx, DVS_BIN_BXOR, rid, aid, bid);

    int64_t alo = var_lo64(ctx, &ctx->vars[aid]);
    int64_t ahi = var_hi64(ctx, &ctx->vars[aid]);
    int64_t blo = var_lo64(ctx, &ctx->vars[bid]);
    int64_t bhi = var_hi64(ctx, &ctx->vars[bid]);

    PropResult res;

    /* Both singletons: exact result */
    if (alo == ahi && blo == bhi) {
        int64_t exact = alo ^ blo;
        if ((res = ctx_tighten_lb64(ctx, rid, exact)) != PROP_OK) return res;
        if ((res = ctx_tighten_ub64(ctx, rid, exact)) != PROP_OK) return res;
        return PROP_OK;
    }

    /* One singleton: XOR is a bijection, but bounds approximation only
     * works correctly when the other operand is also singleton.
     * For non-singleton cases, XOR can scramble bit ordering.
     * Only do backward propagation when both endpoints XOR to valid bounds. */
    if (alo == ahi) {
        int64_t k = alo;
        int64_t rlo = var_lo64(ctx, &ctx->vars[rid]);
        int64_t rhi = var_hi64(ctx, &ctx->vars[rid]);
        if (rlo == rhi) {
            /* r is singleton: b = r ^ k */
            int64_t b_exact = rlo ^ k;
            if ((res = ctx_tighten_lb64(ctx, bid, b_exact)) != PROP_OK) return res;
            if ((res = ctx_tighten_ub64(ctx, bid, b_exact)) != PROP_OK) return res;
        }
    } else if (blo == bhi) {
        int64_t k = blo;
        int64_t rlo = var_lo64(ctx, &ctx->vars[rid]);
        int64_t rhi = var_hi64(ctx, &ctx->vars[rid]);
        if (rlo == rhi) {
            /* r is singleton: a = r ^ k */
            int64_t a_exact = rlo ^ k;
            if ((res = ctx_tighten_lb64(ctx, aid, a_exact)) != PROP_OK) return res;
            if ((res = ctx_tighten_ub64(ctx, aid, a_exact)) != PROP_OK) return res;
        }
    }

    /* Non-negative operands below 2^n: so is r. Without this bound, a 16-bit
     * xor extended to 32 bits kept r's full 32-bit range, and a product over
     * it (`a * (a ^ b) == K`) looked like it could wrap, so the divisor rule
     * (_bv_mul_divisors) never ran and the search enumerated a. SOUND. */
    if (alo >= 0 && blo >= 0) {
        uint64_t top = (uint64_t)ahi | (uint64_t)bhi;
        top |= top >> 1;  top |= top >> 2;  top |= top >> 4;
        top |= top >> 8;  top |= top >> 16; top |= top >> 32;
        if ((res = ctx_tighten_lb64(ctx, rid, 0)) != PROP_OK) return res;
        if ((res = ctx_tighten_ub64(ctx, rid, (int64_t)top)) != PROP_OK) return res;
    }

    /* Single-bit constant operand (r = y ^ 2^m): xor flips only bit m, so it is
     * an order-preserving shift on any range whose values all share the same
     * bit m (i.e. lie in one 2^m-aligned block: (lo>>m)==(hi>>m)). This is the
     * signed-compare MSB-flip case (2^(w-1)); without bounds propagation here
     * the flipped var is only linked to its source at singleton assignment, so
     * the search loses all bound guidance and blind-enumerates. Propagate both
     * directions when the block condition holds. Positive powers of two only
     * (excludes the int64-negative 2^63, i.e. 64-bit sign bit — sound: that
     * stays `unknown`). */
    int have_k = 0; int64_t kbit = 0; uint32_t yid = 0;
    if (blo == bhi && blo > 0 && (blo & (blo - 1)) == 0) { kbit = blo; yid = aid; have_k = 1; }
    else if (alo == ahi && alo > 0 && (alo & (alo - 1)) == 0) { kbit = alo; yid = bid; have_k = 1; }
    if (have_k) {
        int m = __builtin_ctzll((uint64_t)kbit);
        int64_t ylo = var_lo64(ctx, &ctx->vars[yid]);
        int64_t yhi = var_hi64(ctx, &ctx->vars[yid]);
        if (ylo >= 0 && (ylo >> m) == (yhi >> m)) {
            int64_t r0 = ylo ^ kbit, r1 = yhi ^ kbit;
            int64_t rmin = r0 < r1 ? r0 : r1, rmax = r0 < r1 ? r1 : r0;
            if ((res = ctx_tighten_lb64(ctx, rid, rmin)) != PROP_OK) return res;
            if ((res = ctx_tighten_ub64(ctx, rid, rmax)) != PROP_OK) return res;
        }
        int64_t rl = var_lo64(ctx, &ctx->vars[rid]);
        int64_t rh = var_hi64(ctx, &ctx->vars[rid]);
        if (rl >= 0 && (rl >> m) == (rh >> m)) {
            int64_t y0 = rl ^ kbit, y1 = rh ^ kbit;
            int64_t ymin = y0 < y1 ? y0 : y1, ymax = y0 < y1 ? y1 : y0;
            if ((res = ctx_tighten_lb64(ctx, yid, ymin)) != PROP_OK) return res;
            if ((res = ctx_tighten_ub64(ctx, yid, ymax)) != PROP_OK) return res;
        }
    }

    return PROP_OK;
}

/* The bounds rules, then known bits (dvs_kb.h). */
static PropResult _fire_bounds_bxor_64(Propagator *self, dvs_ctx_t *ctx) {
    PropResult res = _bxor_64_bounds(self, ctx);
    if (res != PROP_OK) return res;
    PropWatchSect *ws = PROP_WS(self);
    return kb_bitwise(ctx, KB_XOR, ws->var_ids[0], ws->var_ids[1], ws->var_ids[2]);
}

uint32_t prop_add_bounds_bxor_64(dvs_ctx_t *ctx, uint32_t r_id,
                                  uint32_t a_id, uint32_t b_id,
                                  uint8_t priority) {
    uint32_t ids[3] = { r_id, a_id, b_id };
    return _alloc_prop(ctx, _fire_bounds_bxor_64, priority, 3, ids,
                       sizeof(BoundsBXOR_64_t));
}

/* ------------------------------------------------------------------ */
/* BoundsBNOT_64:  r = ~a                                            */
/* ------------------------------------------------------------------ */

static PropResult _bnot_64_bounds(Propagator *self, dvs_ctx_t *ctx) {
    PropWatchSect *ws  = PROP_WS(self);
    uint32_t       rid = ws->var_ids[0];
    uint32_t       aid = ws->var_ids[1];

    /* Bit-width mask: bvnot on an n-bit value flips n bits, so the
     * complement must be re-confined to [0, 2^n - 1]. C's `~` flips
     * all 64 bits and produces a negative int64 for any small
     * unsigned value (e.g. ~5 = -6, not 250 for an 8-bit value).
     * Use min(r.width, a.width) since they should match for bvnot. */
    Variable *rv = &ctx->vars[rid];
    Variable *av = &ctx->vars[aid];
    uint32_t  w  = rv->width ? rv->width : av->width;
    uint64_t  mask = (w >= 64) ? ~(uint64_t)0 : (((uint64_t)1 << w) - 1);
    /* bvnot is antitone. For a SIGNED domain it is the two's-complement
     * identity ~a = -a-1, whose value stays in the signed w-bit range, so we
     * map directly in signed value space (no masking — masking would store the
     * unsigned bit pattern, e.g. ~0 as 2^w-1 instead of -1, which is out of a
     * signed var's range and never reaches fixpoint). For an UNSIGNED domain,
     * ~a = mask - a, mapped via the masked complement. */
    int is_signed = (rv->flags & VAR_SIGNED) || (av->flags & VAR_SIGNED);

    int64_t alo = var_lo64(ctx, av);
    int64_t ahi = var_hi64(ctx, av);

    PropResult res;

    /* Forward: r = ~a, ordering reversed. */
    int64_t new_rlo, new_rhi;
    if (is_signed) {
        new_rlo = -ahi - 1;
        new_rhi = -alo - 1;
    } else {
        new_rlo = (int64_t)(mask & (uint64_t)~ahi);
        new_rhi = (int64_t)(mask & (uint64_t)~alo);
    }
    if ((res = ctx_tighten_lb64(ctx, rid, new_rlo)) != PROP_OK) return res;
    if ((res = ctx_tighten_ub64(ctx, rid, new_rhi)) != PROP_OK) return res;

    /* Backward: a = ~r. */
    int64_t rlo = var_lo64(ctx, rv);
    int64_t rhi = var_hi64(ctx, rv);
    int64_t new_alo, new_ahi;
    if (is_signed) {
        new_alo = -rhi - 1;
        new_ahi = -rlo - 1;
    } else {
        new_alo = (int64_t)(mask & (uint64_t)~rhi);
        new_ahi = (int64_t)(mask & (uint64_t)~rlo);
    }
    if ((res = ctx_tighten_lb64(ctx, aid, new_alo)) != PROP_OK) return res;
    if ((res = ctx_tighten_ub64(ctx, aid, new_ahi)) != PROP_OK) return res;

    return PROP_OK;
}

/* The bounds rules, then known bits (dvs_kb.h). */
static PropResult _fire_bounds_bnot_64(Propagator *self, dvs_ctx_t *ctx) {
    PropResult res = _bnot_64_bounds(self, ctx);
    if (res != PROP_OK) return res;
    PropWatchSect *ws = PROP_WS(self);
    return kb_bitwise(ctx, KB_NOT, ws->var_ids[0], ws->var_ids[1], EXPR_NULL);
}

uint32_t prop_add_bounds_bnot_64(dvs_ctx_t *ctx, uint32_t r_id,
                                  uint32_t a_id, uint8_t priority) {
    uint32_t ids[2] = { r_id, a_id };
    return _alloc_prop(ctx, _fire_bounds_bnot_64, priority, 2, ids,
                       sizeof(BoundsBNOT_64_t));
}


/* ------------------------------------------------------------------ */
/* BoundsSHL_64:  r = a << b                                          */
/* ------------------------------------------------------------------ */

static PropResult _fire_bounds_shl_64(Propagator *self, dvs_ctx_t *ctx) {
    PropWatchSect *ws  = PROP_WS(self);
    uint32_t       rid = ws->var_ids[0];
    uint32_t       aid = ws->var_ids[1];
    uint32_t       bid = ws->var_ids[2];

    int64_t alo = var_lo64(ctx, &ctx->vars[aid]);
    int64_t ahi = var_hi64(ctx, &ctx->vars[aid]);
    int64_t blo = var_lo64(ctx, &ctx->vars[bid]);
    int64_t bhi = var_hi64(ctx, &ctx->vars[bid]);

    PropResult res;

    /* Clamp shift amount to [0, 63] */
    if (blo < 0) blo = 0;
    if (bhi > 63) bhi = 63;

    /* Both singletons: exact result */
    if (alo == ahi && blo == bhi) {
        int64_t exact = alo << blo;
        if ((res = ctx_tighten_lb64(ctx, rid, exact)) != PROP_OK) return res;
        if ((res = ctx_tighten_ub64(ctx, rid, exact)) != PROP_OK) return res;
        return PROP_OK;
    }

    /* Singleton shift amount */
    if (blo == bhi) {
        int64_t s = blo;
        if (alo >= 0) {
            if ((res = ctx_tighten_lb64(ctx, rid, alo << s)) != PROP_OK) return res;
            if ((res = ctx_tighten_ub64(ctx, rid, ahi << s)) != PROP_OK) return res;
        }
        /* Backward: a = r >> s */
        int64_t rlo = var_lo64(ctx, &ctx->vars[rid]);
        int64_t rhi = var_hi64(ctx, &ctx->vars[rid]);
        if (s > 0 && rlo >= 0) {
            if ((res = ctx_tighten_lb64(ctx, aid, rlo >> s)) != PROP_OK) return res;
            if ((res = ctx_tighten_ub64(ctx, aid, rhi >> s)) != PROP_OK) return res;
        }
    } else if (alo >= 0) {
        /* Variable shift: conservative bounds */
        if ((res = ctx_tighten_lb64(ctx, rid, alo << blo)) != PROP_OK) return res;
    }

    return PROP_OK;
}

uint32_t prop_add_bounds_shl_64(dvs_ctx_t *ctx, uint32_t r_id,
                                 uint32_t a_id, uint32_t b_id,
                                 uint8_t priority) {
    uint32_t ids[3] = { r_id, a_id, b_id };
    return _alloc_prop(ctx, _fire_bounds_shl_64, priority, 3, ids,
                       sizeof(BoundsSHL_64_t));
}

/* ------------------------------------------------------------------ */
/* BoundsLSHR_64:  r = a >> b                                         */
/*                                                                    */
/* Semantics follow the value model of the operand:                   */
/*   - unsigned a: logical shift (a is a non-negative integer, so     */
/*     this is floor(a / 2^b)).                                       */
/*   - SIGNED a: floor(a / 2^b), i.e. an arithmetic shift of the      */
/*     integer value (Python `>>`, SV `>>>`). The builder API          */
/*     evaluates expressions over integers, not width-wrapped bit      */
/*     patterns, and floor division is the only width-independent      */
/*     meaning of `>>` for a negative integer. This is also what the   */
/*     model validator (dvs_validate.c) checks.                        */
/* The previous code shifted a negative singleton LOGICALLY at 64 bits */
/* ((uint64)-8 >> 1 == 2^63-4) and skipped every other negative-       */
/* operand case, so `r == x >> 1` with x == -8 was unsat for every r.  */
/* ------------------------------------------------------------------ */

/* floor(v / 2^s) for 0 <= s <= 63 -- an arithmetic right shift, written
 * without relying on implementation-defined `>>` of a negative value. */
static int64_t _ashr64(int64_t v, int64_t s) {
    if (v >= 0) return v >> s;
    return (int64_t)~((~(uint64_t)v) >> s);
}

/* v * 2^s, or 0 (and *ok = 0) if it does not fit an int64. */
static int64_t _shl_checked(int64_t v, int64_t s, int *ok) {
    int64_t r;
    if (dvs_shl_i64_ovf(v, s, &r)) { *ok = 0; return 0; }
    return r;
}

/* Narrow the shift amount b of r = a >> b to the amounts that can still
 * produce a value in r's domain. For each s the operand interval maps to
 * [lo(a) >> s, hi(a) >> s], and both ends move monotonically with s, so
 * the amounts whose image meets [lo(r), hi(r)] form one interval
 * [s0, s1]: scan the (at most 64) clamped amounts for it. Every amount
 * above the clamp behaves as the clamp, so cutting the upper bound below
 * it is sound only because the clamp itself was found infeasible.
 *
 * Without this the result never narrowed the amount: with the operand
 * fixed, a decided result value that no amount reaches was refuted only
 * after deciding every amount, and the search walked the hull of the few
 * reachable values one value at a time (`c = a >>> k`, k < 5).
 *
 * Explained by _explain_binary_bitwise (bounds of a, b and r). */
static PropResult _shr_narrow_amount(dvs_ctx_t *ctx, uint32_t rid, uint32_t bid,
                                     int64_t alo, int64_t ahi,
                                     int64_t *blo, int64_t *bhi, int a_signed) {
    int64_t rlo = var_lo64(ctx, &ctx->vars[rid]);
    int64_t rhi = var_hi64(ctx, &ctx->vars[rid]);
    if (!a_signed && (alo < 0 || ahi < 0 || rhi < 0)) return PROP_OK;
    if (!a_signed && rlo < 0) rlo = 0;
    int64_t s0 = -1, s1 = -1;
    for (int64_t s = *blo; s <= *bhi; s++) {
        int64_t ilo = a_signed ? _ashr64(alo, s) : (alo >> s);
        int64_t ihi = a_signed ? _ashr64(ahi, s) : (ahi >> s);
        if (ilo <= rhi && ihi >= rlo) {
            if (s0 < 0) s0 = s;
            s1 = s;
        }
    }
    if (s0 < 0) return PROP_CONFLICT;
    PropResult res;
    if (s0 > *blo) {
        if ((res = ctx_tighten_lb64(ctx, bid, s0)) != PROP_OK) return res;
        *blo = s0;
    }
    if (s1 < *bhi) {
        if ((res = ctx_tighten_ub64(ctx, bid, s1)) != PROP_OK) return res;
        *bhi = s1;
    }
    return PROP_OK;
}

static PropResult _fire_bounds_lshr_64(Propagator *self, dvs_ctx_t *ctx) {
    PropWatchSect *ws  = PROP_WS(self);
    uint32_t       rid = ws->var_ids[0];
    uint32_t       aid = ws->var_ids[1];
    uint32_t       bid = ws->var_ids[2];

    int64_t alo = var_lo64(ctx, &ctx->vars[aid]);
    int64_t ahi = var_hi64(ctx, &ctx->vars[aid]);
    int64_t blo = var_lo64(ctx, &ctx->vars[bid]);
    int64_t bhi = var_hi64(ctx, &ctx->vars[bid]);
    int a_signed = (ctx->vars[aid].flags & VAR_SIGNED) != 0;

    /* The amount is an unsigned value. An unsigned 64-bit amount stores a
     * pattern >= 2^63 as a negative int64: that is a HUGE amount, not a
     * negative one (clamped to the operand width below). */
    if (!(ctx->vars[bid].flags & VAR_SIGNED) && ctx->vars[bid].width >= 64) {
        if (blo < 0) blo = INT64_MAX;
        if (bhi < 0) bhi = INT64_MAX;
    }

    PropResult res;
    /* The amount's bounds are plain non-negative integers (no u64 pattern
     * >= 2^63, no negative signed amount): only then is the narrowing scan
     * allowed to write them back. */
    const int b_plain = var_lo64(ctx, &ctx->vars[bid]) >= 0 &&
                        var_hi64(ctx, &ctx->vars[bid]) >= 0;

    if (a_signed) {
        /* Arithmetic (floor) shift. A shift of >= 63 bits already yields
         * the fixed point (0 or -1), so clamping the amount to 63 is exact
         * (and avoids C undefined behaviour). */
        if (blo < 0) blo = 0;
        if (bhi < 0) bhi = 0;
        if (blo > 63) blo = 63;
        if (bhi > 63) bhi = 63;
        if (b_plain && (res = _shr_narrow_amount(ctx, rid, bid, alo, ahi,
                                                 &blo, &bhi, 1)) != PROP_OK)
            return res;
        /* floor(a / 2^s) is non-decreasing in a, and moves monotonically
         * toward 0 / -1 as s grows, so the extremes are at the corners. */
        int64_t r_lo = alo >= 0 ? _ashr64(alo, bhi) : _ashr64(alo, blo);
        int64_t r_hi = ahi >= 0 ? _ashr64(ahi, blo) : _ashr64(ahi, bhi);
        if ((res = ctx_tighten_lb64(ctx, rid, r_lo)) != PROP_OK) return res;
        if ((res = ctx_tighten_ub64(ctx, rid, r_hi)) != PROP_OK) return res;
        if (blo == bhi) {
            /* Backward: floor(a / 2^s) in [rlo, rhi]
             *   <=>  rlo * 2^s <= a <= (rhi + 1) * 2^s - 1 */
            int64_t s   = blo;
            int64_t rlo = var_lo64(ctx, &ctx->vars[rid]);
            int64_t rhi = var_hi64(ctx, &ctx->vars[rid]);
            int ok = 1;
            int64_t nlo = _shl_checked(rlo, s, &ok);
            if (ok && (res = ctx_tighten_lb64(ctx, aid, nlo)) != PROP_OK) return res;
            ok = 1;
            int64_t nhi = (rhi < INT64_MAX) ? _shl_checked(rhi + 1, s, &ok) : 0;
            if (rhi < INT64_MAX && ok && nhi > INT64_MIN) {
                if ((res = ctx_tighten_ub64(ctx, aid, nhi - 1)) != PROP_OK) return res;
            }
        }
        return PROP_OK;
    }

    if (ctx->vars[aid].width >= 64) {
        /* An unsigned 64-bit operand, read as uint64 (its own order); an
         * amount >= 64 leaves 0. */
        uint64_t ua_lo = (uint64_t)alo, ua_hi = (uint64_t)ahi;
        uint64_t s_lo = blo < 0 ? 0 : blo > 64 ? 64 : (uint64_t)blo;
        uint64_t s_hi = bhi < 0 ? 0 : bhi > 64 ? 64 : (uint64_t)bhi;
        uint64_t r_lo = s_hi >= 64 ? 0 : ua_lo >> s_hi;
        uint64_t r_hi = s_lo >= 64 ? 0 : ua_hi >> s_lo;
        if ((res = _tighten_u64(ctx, rid, r_lo, r_hi)) != PROP_OK) return res;
        if (s_lo != s_hi || s_lo >= 64) return PROP_OK;
        /* Backward: a >> s in [rlo, rhi]  <=>  rlo << s <= a <= ((rhi+1) << s) - 1 */
        uint64_t s = s_lo, top = UINT64_MAX >> s;
        uint64_t rl = (uint64_t)var_lo64(ctx, &ctx->vars[rid]);
        uint64_t rh = (uint64_t)var_hi64(ctx, &ctx->vars[rid]);
        if (rl > top) return PROP_CONFLICT;
        uint64_t nhi = rh >= top ? UINT64_MAX : ((rh + 1) << s) - 1;
        return _tighten_u64(ctx, aid, rl << s, nhi);
    }

    /* Clamp the shift amount to the operand width: a logical right shift of a
     * w-bit value by >= w bits yields 0. Clamping *both* bounds to w makes
     * `a >> shift` produce 0 for any shift >= w (and avoids the C undefined
     * behaviour of shifting by >= 64). The previous code clamped only bhi, and
     * to 63 not w, so e.g. b==128 (128 & 63 == 0 on x86) was treated as a
     * shift-by-0 and returned ~a instead of 0. */
    uint32_t aw = ctx->vars[aid].width;
    int64_t maxsh = (aw != 0 && aw <= 63) ? (int64_t)aw : 63;
    if (blo < 0) blo = 0;
    if (bhi < 0) bhi = 0;
    if (blo > maxsh) blo = maxsh;
    if (bhi > maxsh) bhi = maxsh;
    if (b_plain && (res = _shr_narrow_amount(ctx, rid, bid, alo, ahi,
                                             &blo, &bhi, 0)) != PROP_OK)
        return res;

    /* Both singletons: exact result */
    if (alo == ahi && blo == bhi) {
        int64_t exact = (alo >= 0) ? (alo >> blo) : (int64_t)((uint64_t)alo >> blo);
        if ((res = ctx_tighten_lb64(ctx, rid, exact)) != PROP_OK) return res;
        if ((res = ctx_tighten_ub64(ctx, rid, exact)) != PROP_OK) return res;
        return PROP_OK;
    }

    /* Singleton shift amount */
    if (blo == bhi && alo >= 0) {
        int64_t s = blo;
        if ((res = ctx_tighten_lb64(ctx, rid, alo >> s)) != PROP_OK) return res;
        if ((res = ctx_tighten_ub64(ctx, rid, ahi >> s)) != PROP_OK) return res;
        /* Backward */
        int64_t rlo = var_lo64(ctx, &ctx->vars[rid]);
        int64_t rhi = var_hi64(ctx, &ctx->vars[rid]);
        int ok = 1;
        int64_t nlo = _shl_checked(rlo, s, &ok);
        if (ok && (res = ctx_tighten_lb64(ctx, aid, nlo)) != PROP_OK) return res;
        ok = 1;
        int64_t nhi = (rhi < INT64_MAX) ? _shl_checked(rhi + 1, s, &ok) : 0;
        if (rhi < INT64_MAX && ok && nhi > INT64_MIN) {
            if ((res = ctx_tighten_ub64(ctx, aid, nhi - 1)) != PROP_OK) return res;
        }
    } else if (alo >= 0 && bhi > 0) {
        /* Variable shift: r_lo = a_lo >> b_hi, r_hi = a_hi >> b_lo */
        if ((res = ctx_tighten_lb64(ctx, rid, alo >> bhi)) != PROP_OK) return res;
        if ((res = ctx_tighten_ub64(ctx, rid, ahi >> blo)) != PROP_OK) return res;
    }

    return PROP_OK;
}

uint32_t prop_add_bounds_lshr_64(dvs_ctx_t *ctx, uint32_t r_id,
                                  uint32_t a_id, uint32_t b_id,
                                  uint8_t priority) {
    uint32_t ids[3] = { r_id, a_id, b_id };
    return _alloc_prop(ctx, _fire_bounds_lshr_64, priority, 3, ids,
                       sizeof(BoundsLSHR_64_t));
}


/* ------------------------------------------------------------------ */
/* BoundsConcat_64:  r = {hi, lo}                                     */
/*   var_ids[0]=r, var_ids[1]=hi, var_ids[2]=lo                      */
/*   lo_width = bit width of lo operand                               */
/* ------------------------------------------------------------------ */

/* r = {hi, lo}, r unsigned 64-bit: compile gives hi and lo exactly
 * 64 - lo_w and lo_w bits, unsigned, so only r's bounds need uint64. */
static PropResult _concat_u64(dvs_ctx_t *ctx, uint32_t rid, uint32_t hid,
                              uint32_t lid, uint8_t lo_w) {
#define LO(v) ((uint64_t)var_lo64(ctx, &ctx->vars[v]))
#define HI(v) ((uint64_t)var_hi64(ctx, &ctx->vars[v]))
    if (lo_w == 0 || lo_w >= 64) return PROP_OK;
    uint64_t lmask = ((uint64_t)1 << lo_w) - 1, hmax = ~(uint64_t)0 >> lo_w;
    PropResult res;
    if ((res = _tighten_u64(ctx, lid, 0, lmask)) != PROP_OK) return res;
    if ((res = _tighten_u64(ctx, hid, 0, hmax)) != PROP_OK) return res;
    /* Forward. */
    if ((res = _tighten_u64(ctx, rid, (LO(hid) << lo_w) | LO(lid),
                            (HI(hid) << lo_w) | HI(lid))) != PROP_OK) return res;
    /* Backward: hi = r >> lo_w; with hi fixed, lo is r's low bits at the ends
     * of r's range that share that hi. */
    uint64_t rlo = LO(rid), rhi = HI(rid);
    if ((res = _tighten_u64(ctx, hid, rlo >> lo_w, rhi >> lo_w)) != PROP_OK) return res;
    uint64_t h = LO(hid);
    if (h == HI(hid)) {
        uint64_t llo = (rlo >> lo_w) == h ? (rlo & lmask) : 0;
        uint64_t lhi = (rhi >> lo_w) == h ? (rhi & lmask) : lmask;
        if ((res = _tighten_u64(ctx, lid, llo, lhi)) != PROP_OK) return res;
        if (LO(lid) == HI(lid)) {
            uint64_t r = (h << lo_w) | LO(lid);
            if ((res = _tighten_u64(ctx, rid, r, r)) != PROP_OK) return res;
            return PROP_ENTAILED;
        }
    }
    return PROP_OK;
#undef LO
#undef HI
}

static PropResult _fire_bounds_concat_64(Propagator *self, dvs_ctx_t *ctx) {
    BoundsConcat_64_t *cself = (BoundsConcat_64_t *)self;
    PropWatchSect *ws  = PROP_WS(self);
    uint32_t       rid = ws->var_ids[0];
    uint32_t       hid = ws->var_ids[1];
    uint32_t       lid = ws->var_ids[2];

    uint8_t lo_w = cself->lo_width;
    if (_u64_op(ctx, rid, hid, lid)) return _concat_u64(ctx, rid, hid, lid, lo_w);
    int64_t lo_mask = (lo_w < 64) ? ((int64_t)1 << lo_w) - 1 : -1;

    int64_t rlo = var_lo64(ctx, &ctx->vars[rid]);
    int64_t rhi = var_hi64(ctx, &ctx->vars[rid]);
    int64_t hlo = var_lo64(ctx, &ctx->vars[hid]);
    int64_t hhi = var_hi64(ctx, &ctx->vars[hid]);
    int64_t llo = var_lo64(ctx, &ctx->vars[lid]);
    int64_t lhi = var_hi64(ctx, &ctx->vars[lid]);

    PropResult res;

    /* Forward: r = (hi << lo_w) | lo (unsigned concat) */
    if (hlo >= 0 && llo >= 0 && lo_w < 64) {
        int64_t fwd_lo = (hlo << lo_w) | llo;
        int64_t fwd_hi = (hhi << lo_w) | lhi;
        if ((res = ctx_tighten_lb64(ctx, rid, fwd_lo)) != PROP_OK) return res;
        if ((res = ctx_tighten_ub64(ctx, rid, fwd_hi)) != PROP_OK) return res;
    }

    /* Re-read r after possible tightening */
    rlo = var_lo64(ctx, &ctx->vars[rid]);
    rhi = var_hi64(ctx, &ctx->vars[rid]);

    /* Backward: hi = r >> lo_w */
    if (rlo >= 0 && lo_w < 64) {
        if ((res = ctx_tighten_lb64(ctx, hid, rlo >> lo_w)) != PROP_OK) return res;
        if ((res = ctx_tighten_ub64(ctx, hid, rhi >> lo_w)) != PROP_OK) return res;
    }

    /* Backward: lo = r & lo_mask (only precise when hi is singleton) */
    hlo = var_lo64(ctx, &ctx->vars[hid]);
    hhi = var_hi64(ctx, &ctx->vars[hid]);
    if (hlo == hhi && rlo >= 0 && lo_w < 64) {
        int64_t base = hlo << lo_w;
        int64_t lo_from_rlo = rlo - base;
        int64_t lo_from_rhi = rhi - base;
        if (lo_from_rlo >= 0 && lo_from_rhi >= 0) {
            if ((res = ctx_tighten_lb64(ctx, lid, lo_from_rlo)) != PROP_OK) return res;
            if ((res = ctx_tighten_ub64(ctx, lid, lo_from_rhi)) != PROP_OK) return res;
        }
    }
    /* Constrain lo to valid range */
    if (lo_w < 64) {
        if ((res = ctx_tighten_lb64(ctx, lid, 0)) != PROP_OK) return res;
        if ((res = ctx_tighten_ub64(ctx, lid, lo_mask)) != PROP_OK) return res;
    }

    /* Entailment: all three singletons */
    rlo = var_lo64(ctx, &ctx->vars[rid]);
    rhi = var_hi64(ctx, &ctx->vars[rid]);
    hlo = var_lo64(ctx, &ctx->vars[hid]);
    hhi = var_hi64(ctx, &ctx->vars[hid]);
    llo = var_lo64(ctx, &ctx->vars[lid]);
    lhi = var_hi64(ctx, &ctx->vars[lid]);
    if (rlo == rhi && hlo == hhi && llo == lhi) return PROP_ENTAILED;

    return PROP_OK;
}

uint32_t prop_add_bounds_concat_64(dvs_ctx_t *ctx, uint32_t r_id,
                                    uint32_t hi_id, uint32_t lo_id,
                                    uint8_t lo_width, uint8_t priority) {
    uint32_t ids[3] = { r_id, hi_id, lo_id };
    uint32_t ref = _alloc_prop(ctx, _fire_bounds_concat_64, priority, 3, ids,
                                sizeof(BoundsConcat_64_t));
    if (ref == EXPR_NULL) return EXPR_NULL;

    BoundsConcat_64_t *p = (BoundsConcat_64_t *)dvs_spool_ptr(&ctx->pool, ref);
    p->lo_width = lo_width;
    return ref;
}

/* r = a % b and s = a[j-1:0]: once b is a power of two 2^k with k <= j,
 * a % b == s % b, so r = s % b; with k > j, r = a[k-1:0], so s = r[j-1:0].
 * Any other even b = 2^t * odd fixes s's low t bits once r is fixed. Redundant, but it lets a congruence on a
 * reach a decided low slice: `a % 64 == 0` against `a[11:0] == 216` used
 * to move a's bounds one page at a time between the two propagators
 * (docs/structural_reasoning_design.md, axi_burst_bytes_64). The explainer
 * is the remainder's, over (r, s, b): b's singleton bounds give the
 * condition. */
typedef struct { Propagator hdr; PropWatchSect ws; uint32_t j; } LowSliceMod_t;

static PropResult _fire_lowslice_mod(Propagator *self, dvs_ctx_t *ctx) {
    PropWatchSect *ws = PROP_WS(self);
    uint32_t rid = ws->var_ids[0], sid = ws->var_ids[1], bid = ws->var_ids[2];
    uint64_t blo = (uint64_t)var_lo64(ctx, &ctx->vars[bid]);
    uint64_t bhi = (uint64_t)var_hi64(ctx, &ctx->vars[bid]);
    uint32_t j = ((LowSliceMod_t *)self)->j;
    if (blo != bhi || blo == 0) return PROP_OK;
    if ((blo & (blo - 1)) != 0) {
        /* b = 2^t * odd: a % b == r gives a % 2^t == r % 2^t, so once r is
         * fixed, s's low min(t, j) bits are r's (`addr % 12 == 0` against a
         * decided addr[0]). */
        uint32_t t = (uint32_t)__builtin_ctzll(blo);
        uint64_t rlo = (uint64_t)var_lo64(ctx, &ctx->vars[rid]);
        if (t == 0 || rlo != (uint64_t)var_hi64(ctx, &ctx->vars[rid])) return PROP_OK;
        if (t > j) t = j;
        uint64_t v = rlo & (((uint64_t)1 << t) - 1);
        if (t == j) return _tighten_u64(ctx, sid, v, v);
        return _bit_slice_backward(ctx, sid, 0, t - 1, v, var_lo64(ctx, &ctx->vars[sid]),
                                   var_hi64(ctx, &ctx->vars[sid]));
    }
    if (j >= 64 || blo <= ((uint64_t)1 << j))
        return _mod_u64(ctx, rid, sid, bid);
    /* k > j: r = a[k-1:0], so s = r[j-1:0]. */
    PropResult res;
    uint64_t rlo = (uint64_t)var_lo64(ctx, &ctx->vars[rid]);
    uint64_t rhi = (uint64_t)var_hi64(ctx, &ctx->vars[rid]);
    if (rlo == rhi) {
        uint64_t v = rlo & (((uint64_t)1 << j) - 1);
        return _tighten_u64(ctx, sid, v, v);
    }
    int64_t slo = var_lo64(ctx, &ctx->vars[sid]);
    if (slo == var_hi64(ctx, &ctx->vars[sid])
            && (res = _bit_slice_backward(ctx, rid, 0, j - 1, (uint64_t)slo,
                                          (int64_t)rlo, (int64_t)rhi)) != PROP_OK)
        return res;
    return PROP_OK;
}

/* Propagator p as a low slice s = src[j-1:0]: a bit slice from bit 0, or the
 * low half of a concat (`a[j-1:0] == c` compiles to this, the constant as
 * s). 1 and *sid, *src, *j; else 0. */
static int _low_slice_of(Propagator *p, uint32_t *sid, uint32_t *src, uint32_t *j) {
    PropWatchSect *w = PROP_WS(p);
    if (p->fire == _fire_bit_slice_64 || p->fire == _fire_bit_slice_32) {
        uint32_t lo = p->fire == _fire_bit_slice_64
            ? ((BitSlice_64_t *)p)->lo_bit : ((BitSlice_32_t *)p)->lo_bit;
        if (lo != 0) return 0;
        *sid = w->var_ids[0]; *src = w->var_ids[1];
        *j = 1u + (p->fire == _fire_bit_slice_64
            ? ((BitSlice_64_t *)p)->hi_bit : ((BitSlice_32_t *)p)->hi_bit);
        return 1;
    }
    if (p->fire == _fire_bounds_concat_64) {
        *sid = w->var_ids[2]; *src = w->var_ids[0];
        *j = ((BoundsConcat_64_t *)p)->lo_width;
        return 1;
    }
    return 0;
}

/* After the compile walk: link each unsigned remainder r = a % b to the
 * low slices s = a[j-1:0] of the same a (at most 64 links). A low slice of
 * a low slice is one of a too: reading address[0] and address[31] splits
 * address into {a31, {a30_1, a0}}, and `address % 16 == 0` against a
 * decided a0 == 1 moved the low part's bounds 16 at a time between the
 * remainder and the inner concat, 2^27 rounds, until the trail cap gave the
 * solve up (Verilator's t_constraint_implication_set). With a0 linked,
 * r == 0 fixes a0 = 0 before any decision. */
void prop_add_lowslice_mod_links(dvs_ctx_t *ctx) {
    enum { MAXL = 64, MAXS = 16 };
    uint32_t lim = ctx->n_props < ctx->n_prop_refs_capacity
                   ? ctx->n_props : ctx->n_prop_refs_capacity;
    uint32_t n_links = 0;
    for (uint32_t mi = 0; mi < lim && n_links < MAXL; mi++) {
        if (ctx->prop_refs[mi] == EXPR_NULL) continue;
        Propagator *m = (Propagator *)dvs_spool_ptr(&ctx->pool, ctx->prop_refs[mi]);
        if (m->fire != _fire_bounds_mod_64 && m->fire != _fire_bounds_mod_32) continue;
        PropWatchSect *mw = PROP_WS(m);
        uint32_t rid = mw->var_ids[0], aid = mw->var_ids[1], bid = mw->var_ids[2];
        if (((ctx->vars[rid].flags | ctx->vars[aid].flags |
              ctx->vars[bid].flags) & VAR_SIGNED) || ctx->vars[aid].width > 64)
            continue;
        /* a's low slices: lv[i] = a[lj[i]-1:0], a itself first. Grown to a
         * fixed point, as a slice may be compiled before the one it reads. */
        uint32_t lv[MAXS], lj[MAXS], nl = 1;
        lv[0] = aid; lj[0] = ctx->vars[aid].width;
        for (int grew = 1; grew && nl < MAXS; ) {
            grew = 0;
            for (uint32_t si = 0; si < lim && nl < MAXS; si++) {
                if (ctx->prop_refs[si] == EXPR_NULL) continue;
                Propagator *sp = (Propagator *)dvs_spool_ptr(&ctx->pool, ctx->prop_refs[si]);
                uint32_t sid, src, j, i, k;
                if (!_low_slice_of(sp, &sid, &src, &j) || j == 0) continue;
                if (ctx->vars[sid].flags & VAR_SIGNED) continue;
                for (i = 0; i < nl && lv[i] != src; i++) {}
                if (i == nl) continue;
                if (j > lj[i]) j = lj[i];
                if (j >= ctx->vars[aid].width) continue;   /* whole of a */
                for (k = 0; k < nl && lv[k] != sid; k++) {}
                if (k < nl) continue;
                lv[nl] = sid; lj[nl] = j; nl++;
                grew = 1;
                uint32_t ids[3] = { rid, sid, bid };
                if (n_links >= MAXL) return;
                uint32_t ref = _alloc_prop(ctx, _fire_lowslice_mod, 0, 3, ids,
                                           sizeof(LowSliceMod_t));
                if (ref == EXPR_NULL) return;
                ((LowSliceMod_t *)dvs_spool_ptr(&ctx->pool, ref))->j = j;
                n_links++;
            }
        }
    }
}

/* ------------------------------------------------------------------ */
/* DisjClause: (v0 op0 c0) OR ... OR (vN opN cN)                     */
/*                                                                     */
/* Fire logic: check each clause against current bounds.              */
/* "definitely false" means every value in the domain violates it.    */
/* When all but one are definitely false, enforce the survivor.       */
/* ------------------------------------------------------------------ */

/** Is comparison (lo..hi) op constant definitely false?
 *
 * Every comparison here is ORDER-sensitive, so it must go through the
 * sign-aware var_b_* helpers rather than bare signed operators. For an
 * unsigned variable of width >= 64 the stored lo/hi are *bit patterns*: a
 * value above INT64_MAX reads back negative. A width-64 var starts at
 * hi = 2^64-1, whose pattern is -1, so a bare `hi <= c` said "definitely
 * false" for every c >= -1 -- i.e. for every constant. Both disjuncts of
 * `(or (bvult 5 v) (bvuge v 9))` were then falsified at once and the
 * propagator reported a conflict, minting a wrong UNSAT on a trivially
 * satisfiable constraint. (The "2^63 cliff" the var_b_* comment in
 * dvs_ctx.h warns about; this path had not been converted.)
 */
/**
 * Order two bound values drawn from a PAIR of variables.
 *
 * var_b_lt takes a single variable, which is all a var-const comparison needs.
 * A var-var disjunct compares bounds from two different variables, and a bare
 * signed compare there is the 2^63 cliff again: for an unsigned width-64 var
 * the full domain is lo=0, hi=-1, so `(or (bvult a b) (bvugt a b))` had BOTH
 * disjuncts "definitely false" and returned a wrong UNSAT (B29 — the var-var
 * half of B22, which only fixed the var-const side).
 *
 * Unsigned ordering is used only when BOTH operands are unsigned and at least
 * one is width >= 64 — i.e. exactly when a bound can be a pattern above
 * INT64_MAX. Anything else keeps signed ordering, which is what makes a
 * genuinely negative bound (a signed var, or a negative intermediate) still
 * read as "below the domain" rather than as a huge unsigned value.
 * Mixed signedness cannot occur for a well-typed BV comparison; if it somehow
 * does, signed ordering is the conservative choice, since a spurious
 * "definitely false" is what mints the wrong answer.
 */
static inline int _pair_lt(const Variable *lv, const Variable *rv,
                           int64_t a, int64_t b) {
    if (!(lv->flags & VAR_SIGNED) && !(rv->flags & VAR_SIGNED) &&
        (lv->width >= 64 || rv->width >= 64))
        return (uint64_t)a < (uint64_t)b;
    return a < b;
}

static int _clause_definitely_false(Variable *v, dvs_ctx_t *ctx,
                                     uint32_t op, int64_t c) {
    int64_t lo = var_lo64(ctx, v);
    int64_t hi = var_hi64(ctx, v);
    /* Negate the op and check if negation is definitely true */
    switch (op) {
    case DVS_BIN_EQ:   return (var_b_gt(v, lo, c) || var_b_lt(v, hi, c));
    case DVS_BIN_NEQ:  return (lo == hi && lo == c);      /* singleton == c */
    case DVS_BIN_LT:   return !var_b_lt(v, lo, c);        /* all >= c => none < c */
    case DVS_BIN_LTE:  return var_b_gt(v, lo, c);
    case DVS_BIN_GT:   return !var_b_gt(v, hi, c);
    case DVS_BIN_GTE:  return var_b_lt(v, hi, c);
    default:       return 0;
    }
}

/** Enforce clause: tighten var's domain so (var op constant) can hold. */
static PropResult _enforce_clause(dvs_ctx_t *ctx, uint32_t var_id,
                                   uint32_t op, int64_t c) {
    switch (op) {
    case DVS_BIN_EQ:
        if (ctx_tighten_lb64(ctx, var_id, c) == PROP_CONFLICT) return PROP_CONFLICT;
        if (ctx_tighten_ub64(ctx, var_id, c) == PROP_CONFLICT) return PROP_CONFLICT;
        return PROP_OK;
    case DVS_BIN_NEQ:
        /* Can only tighten if domain is singleton or c is at a bound */
        {
            Variable *v = &ctx->vars[var_id];
            int64_t lo = var_lo64(ctx, v);
            int64_t hi = var_hi64(ctx, v);
            /* At the representable edge there is nothing to carve off, and
             * c+1 / c-1 would wrap around the domain. */
            if (lo == c) {
                if (c == var_repr_max(v)) return PROP_CONFLICT;
                return ctx_tighten_lb64(ctx, var_id, c + 1);
            }
            if (hi == c) {
                if (c == var_repr_min(v)) return PROP_CONFLICT;
                return ctx_tighten_ub64(ctx, var_id, c - 1);
            }
        }
        return PROP_OK;
    case DVS_BIN_LT:
        /* v < repr_min is unsatisfiable; c-1 would otherwise wrap. */
        if (c == var_repr_min(&ctx->vars[var_id])) return PROP_CONFLICT;
        return ctx_tighten_ub64(ctx, var_id, c - 1);
    case DVS_BIN_LTE:  return ctx_tighten_ub64(ctx, var_id, c);
    case DVS_BIN_GT:
        if (c == var_repr_max(&ctx->vars[var_id])) return PROP_CONFLICT;
        return ctx_tighten_lb64(ctx, var_id, c + 1);
    case DVS_BIN_GTE:  return ctx_tighten_lb64(ctx, var_id, c);
    default:       return PROP_OK;
    }
}

/* Saturating helpers, clamped to what the VARIABLE can represent.
 *
 * These must be domain-relative, not int64-relative. For an unsigned width-64
 * var the bounds are bit patterns, so "the largest value" is -1, not
 * INT64_MAX, and `c - 1` at c == 0 would wrap to the top of the domain rather
 * than saturate at the bottom. Clamping at var_repr_min/max keeps every
 * derived endpoint inside the domain and keeps the hull an over-approximation.
 */
static inline int64_t _bnd_dec(const Variable *v, int64_t c) {
    return (c == var_repr_min(v)) ? c : c - 1;
}
static inline int64_t _bnd_inc(const Variable *v, int64_t c) {
    return (c == var_repr_max(v)) ? c : c + 1;
}

/**
 * Range of `v` permitted by a single disjunct, as [*lo, *hi].
 *
 * Returns 0 if this disjunct does not constrain `v` at all (in which case
 * the caller must treat the range as unbounded, killing the hull).
 *
 * SOUNDNESS: the range must depend ONLY on the disjunct's constants and on
 * the *other* variable's bounds -- never on `v`'s own current bounds.
 * explain_disj_clause() reports exactly the other watched vars' bounds as
 * antecedents, so a hull that also depended on v's own domain would be
 * asserted with a too-weak (for a var-const disjunction, empty, i.e.
 * unconditional) reason. That is precisely how a wrong UNSAT is minted.
 * Hence: unconstrained directions become INT64_MIN/INT64_MAX, and we never
 * consult var_lo64/var_hi64 of `v` here.
 */
static int _disj_var_range(const dvs_ctx_t *ctx, const DisjClause_t *dc,
                           uint32_t i, uint32_t v,
                           int64_t *lo, int64_t *hi) {
    uint32_t lhs = dc->clauses[i].var_id;
    uint32_t rhs = dc->clauses[i].rhs_var_id;
    uint32_t op  = dc->clauses[i].op;
    const Variable *vv = &ctx->vars[v];

    /* "Unbounded" is the variable's representable range, NOT the int64 range:
     * for an unsigned width-64 var the top of the domain is the pattern -1. */
    *lo = var_repr_min(vv); *hi = var_repr_max(vv);

    /* Degenerate self-comparison (v op v): claim nothing. */
    if (lhs == v && rhs == v) return 0;

    if (lhs == v && rhs == UINT32_MAX) {
        int64_t c = dc->clauses[i].constant;
        switch (op) {
        case DVS_BIN_EQ:  *lo = c; *hi = c;           return 1;
        case DVS_BIN_LT:  *hi = _bnd_dec(vv, c);      return 1;
        case DVS_BIN_LTE: *hi = c;                    return 1;
        case DVS_BIN_GT:  *lo = _bnd_inc(vv, c);      return 1;
        case DVS_BIN_GTE: *lo = c;                    return 1;
        default:      return 0;   /* DVS_BIN_NEQ and friends: no interval */
        }
    }

    if (lhs == v && rhs != UINT32_MAX) {
        /* v op rhs. Across orders (u40 v, u64 rhs) a bound with no value in
         * v's order claims nothing (see var_bound_to_order). */
        const Variable *rv = &ctx->vars[rhs];
        int64_t r_lo, r_hi;
        if (var_bound_to_order(rv, vv, var_lo64(ctx, rv), &r_lo)
            || var_bound_to_order(rv, vv, var_hi64(ctx, rv), &r_hi)) return 1;
        switch (op) {
        case DVS_BIN_EQ:  *lo = r_lo; *hi = r_hi;     return 1;
        case DVS_BIN_LT:  *hi = _bnd_dec(vv, r_hi);   return 1;
        case DVS_BIN_LTE: *hi = r_hi;                 return 1;
        case DVS_BIN_GT:  *lo = _bnd_inc(vv, r_lo);   return 1;
        case DVS_BIN_GTE: *lo = r_lo;                 return 1;
        default:      return 0;
        }
    }

    if (rhs == v && lhs != UINT32_MAX) {
        /* lhs op v  ->  mirror the operator onto v */
        const Variable *lv = &ctx->vars[lhs];
        int64_t l_lo, l_hi;
        if (var_bound_to_order(lv, vv, var_lo64(ctx, lv), &l_lo)
            || var_bound_to_order(lv, vv, var_hi64(ctx, lv), &l_hi)) return 1;
        switch (op) {
        case DVS_BIN_EQ:  *lo = l_lo; *hi = l_hi;     return 1;
        case DVS_BIN_LT:  *lo = _bnd_inc(vv, l_lo);   return 1;  /* lhs <  v */
        case DVS_BIN_LTE: *lo = l_lo;                 return 1;  /* lhs <= v */
        case DVS_BIN_GT:  *hi = _bnd_dec(vv, l_hi);   return 1;  /* lhs >  v */
        case DVS_BIN_GTE: *hi = l_hi;                 return 1;  /* lhs >= v */
        default:      return 0;
        }
    }

    return 0;   /* disjunct does not mention v */
}

/**
 * Interval-hull propagation for a disjunction.
 *
 * The watched-literal rule below only fires once all but one disjunct is
 * falsified. For `x inside {3,4,5}` over a 32-bit x nothing is ever
 * falsified, so the domain stays [0, 2^32) and the search enumerates it.
 * The union of the disjuncts is contained in the hull of their per-disjunct
 * ranges, so tightening x to that hull is sound.
 *
 * Deliberately hulls over ALL disjuncts, including ones currently falsified
 * by the trail: skipping those would make the result depend on the var's own
 * domain, which explain_disj_clause() does not report. See _disj_var_range.
 */
static PropResult _disj_hull(DisjClause_t *dc, dvs_ctx_t *ctx) {
    uint32_t n = dc->n_clauses;

    for (uint32_t w = 0; w < dc->n_vars; w++) {     /* each variable once */
        uint32_t v = dc->var_ids[w];
        if (v >= ctx->n_vars) continue;

        const Variable *vv = &ctx->vars[v];
        int64_t rmin = var_repr_min(vv), rmax = var_repr_max(vv);
        int64_t hull_lo = rmax, hull_hi = rmin;
        int usable = 1;
        for (uint32_t i = 0; i < n && usable; i++) {
            int64_t lo, hi;
            if (!_disj_var_range(ctx, dc, i, v, &lo, &hi)) {
                usable = 0;      /* this disjunct leaves v free */
                break;
            }
            hull_lo = var_b_min(vv, hull_lo, lo);
            hull_hi = var_b_max(vv, hull_hi, hi);
        }
        if (!usable) continue;

        /* A hull at the representable edge carries no information. */
        if (hull_lo != rmin &&
            ctx_tighten_lb64(ctx, v, hull_lo) == PROP_CONFLICT)
            return PROP_CONFLICT;
        if (hull_hi != rmax &&
            ctx_tighten_ub64(ctx, v, hull_hi) == PROP_CONFLICT)
            return PROP_CONFLICT;
    }
    return PROP_OK;
}

static PropResult _fire_disj_clause(Propagator *self, dvs_ctx_t *ctx) {
    DisjClause_t *dc = (DisjClause_t *)self;
    uint32_t n = dc->n_clauses;

    /* Opt-out kill switch. Cached: this is a hot propagation path, so the
     * lookup must not happen per fire. */
    static int hull_off = -1;
    if (hull_off < 0) {
        const char *e = getenv("DV_DISJ_HULL");
        hull_off = (e && e[0] == '0') ? 1 : 0;
    }
    if (!hull_off && _disj_hull(dc, ctx) == PROP_CONFLICT) return PROP_CONFLICT;

    /* Count how many clauses are definitely false */
    uint32_t n_false = 0;
    uint32_t survivor = 0;  /* index of the last non-false clause */
    for (uint32_t i = 0; i < n; i++) {
        if (dc->clauses[i].rhs_var_id == UINT32_MAX) {
            Variable *v = &ctx->vars[dc->clauses[i].var_id];
            if (_clause_definitely_false(v, ctx, dc->clauses[i].op,
                                         dc->clauses[i].constant)) {
                n_false++;
            } else {
                survivor = i;
            }
        } else {
            /* var-var clause: check if definitely false */
            Variable *lv = &ctx->vars[dc->clauses[i].var_id];
            Variable *rv = &ctx->vars[dc->clauses[i].rhs_var_id];
            int64_t l_lo = var_lo64(ctx, lv), l_hi = var_hi64(ctx, lv);
            int64_t r_lo = var_lo64(ctx, rv), r_hi = var_hi64(ctx, rv);
            int def_false = 0;
            switch (dc->clauses[i].op) {
            case DVS_BIN_LT:  def_false = !_pair_lt(lv, rv, l_lo, r_hi); break;
            case DVS_BIN_LTE: def_false = _pair_lt(lv, rv, r_hi, l_lo);  break;
            case DVS_BIN_GT:  def_false = !_pair_lt(lv, rv, r_lo, l_hi); break;
            case DVS_BIN_GTE: def_false = _pair_lt(lv, rv, l_hi, r_lo);  break;
            case DVS_BIN_EQ:  def_false = (_pair_lt(lv, rv, r_hi, l_lo) ||
                                       _pair_lt(lv, rv, l_hi, r_lo)); break;
            case DVS_BIN_NEQ: def_false = (l_lo == l_hi && r_lo == r_hi && l_lo == r_lo); break;
            default: break;
            }
            if (def_false) n_false++;
            else survivor = i;
        }
    }

    if (n_false == n) return PROP_CONFLICT;  /* all false */
    if (n_false < n - 1) return PROP_OK;     /* 2+ undecided */

    /* Exactly one survivor — enforce it */
    if (dc->clauses[survivor].rhs_var_id == UINT32_MAX) {
        return _enforce_clause(ctx, dc->clauses[survivor].var_id,
                               dc->clauses[survivor].op,
                               dc->clauses[survivor].constant);
    } else {
        /* var-var survivor: tighten both sides, each bound in the other
         * side's order (the bounds_le/lt_64 rules). */
        uint32_t lv = dc->clauses[survivor].var_id;
        uint32_t rv = dc->clauses[survivor].rhs_var_id;
        PropResult r;
        switch (dc->clauses[survivor].op) {
        case DVS_BIN_GTE: return _bounds_le_64(ctx, rv, lv);
        case DVS_BIN_LTE: return _bounds_le_64(ctx, lv, rv);
        case DVS_BIN_GT:  return _bounds_lt_64(ctx, rv, lv);
        case DVS_BIN_LT:  return _bounds_lt_64(ctx, lv, rv);
        case DVS_BIN_EQ:
            if ((r = _bounds_le_64(ctx, lv, rv)) != PROP_OK) return r;
            return _bounds_le_64(ctx, rv, lv);
        default:
            return PROP_OK;
        }
    }
}

uint32_t prop_add_disj_clause(dvs_ctx_t *ctx,
                               uint32_t n_clauses,
                               const uint32_t *var_ids,
                               const uint32_t *ops,
                               const int64_t *constants,
                               uint8_t priority,
                               const uint32_t *rhs_var_ids) {
    if (n_clauses == 0 || n_clauses > MAX_DISJ_CLAUSES) return EXPR_NULL;

    /* Collect the watched variables (lhs and rhs), each once. */
    uint32_t all_vids[MAX_DISJ_WATCHES];
    uint32_t n_watch = 0;
    for (uint32_t i = 0; i < n_clauses; i++) {
        uint32_t cand[2] = { var_ids[i],
                             rhs_var_ids ? rhs_var_ids[i] : UINT32_MAX };
        for (uint32_t c = 0; c < 2; c++) {
            if (cand[c] == UINT32_MAX) continue;
            uint32_t k = 0;
            while (k < n_watch && all_vids[k] != cand[c]) k++;
            if (k == n_watch) all_vids[n_watch++] = cand[c];
        }
    }

    /* Refuse any variable wider than 64 bits. This whole propagator reasons
     * through var_lo64/var_hi64, which cannot represent a tier-2 domain -- it
     * would read some other struct's bytes as the bounds and then "prove"
     * disjuncts false, i.e. mint a wrong UNSAT (that is exactly what a 65-bit
     * `(or (bvult 5 v) (bvuge v 9))` did). Declining here leaves the
     * constraint uncompiled, so the model-validation net downgrades to
     * `unknown` and the solve escalates -- correct-or-unknown, never wrong. */
    for (uint32_t i = 0; i < n_watch; i++) {
        if (all_vids[i] >= ctx->n_vars) return EXPR_NULL;
        if (ctx->vars[all_vids[i]].width > 64) return EXPR_NULL;
    }
    if (dvs_ctx_room_prop(ctx) != 0) return EXPR_NULL;  /* prop_refs slot */
    uint32_t ref = dvs_spool_alloc(&ctx->pool, (uint32_t)sizeof(DisjClause_t), 8u);
    if (ref == EXPR_NULL) return EXPR_NULL;

    DisjClause_t *dc = (DisjClause_t *)dvs_spool_ptr(&ctx->pool, ref);
    memset(dc, 0, sizeof(DisjClause_t));
    dc->hdr.fire       = _fire_disj_clause;
    dc->hdr.queue_next = EXPR_NULL;
    dc->hdr.prop_id    = ctx->n_props++;
    dc->hdr.priority   = priority;
    dc->hdr.flags      = PROP_FLAG_WIDE_WATCH;
    dc->n_vars         = n_watch;
    dc->_capacity      = MAX_DISJ_WATCHES;
    for (uint32_t i = 0; i < n_watch; i++) {
        dc->var_ids[i]          = all_vids[i];
        dc->watcher_nexts[i]    = ctx->watcher_heads[all_vids[i]];
        ctx->watcher_heads[all_vids[i]] = ref;
    }
    if (ctx->prop_refs && dc->hdr.prop_id < ctx->n_prop_refs_capacity)
        ctx->prop_refs[dc->hdr.prop_id] = ref;

    dc->n_clauses = n_clauses;
    for (uint32_t i = 0; i < n_clauses; i++) {
        dc->clauses[i].var_id   = var_ids[i];
        dc->clauses[i].op       = ops[i];
        dc->clauses[i].constant = constants[i];
        dc->clauses[i].rhs_var_id = (rhs_var_ids ? rhs_var_ids[i] : UINT32_MAX);
    }
    prop_enqueue(ctx, ref);
    return ref;
}

uint32_t prop_disj_eq_set(const Propagator *p, uint32_t *out_var,
                          int64_t *out_vals, uint32_t max_vals) {
    if (!p || p->fire != _fire_disj_clause) return 0;

    const DisjClause_t *dc = (const DisjClause_t *)p;
    uint32_t n = dc->n_clauses;
    if (n < 2 || n > max_vals) return 0;

    uint32_t v = dc->clauses[0].var_id;
    for (uint32_t i = 0; i < n; i++) {
        /* Every disjunct must pin the SAME variable to a CONSTANT. Anything
         * else (an inequality, a var-var compare, a second variable) means the
         * solution set is not the finite set {constants}, and installing it as
         * one would drop solutions. */
        if (dc->clauses[i].op != DVS_BIN_EQ) return 0;
        if (dc->clauses[i].rhs_var_id != UINT32_MAX) return 0;
        if (dc->clauses[i].var_id != v) return 0;
        out_vals[i] = dc->clauses[i].constant;
    }
    *out_var = v;
    return n;
}

/* ------------------------------------------------------------------ */
/* AllDifferent_32:  x0, x1, ..., xN are all distinct                 */
/*                                                                     */
/* Bounds consistency in O(n log n) (Lopez-Ortiz, Quimper, Tromp and   */
/* van Beek, "A fast and simple algorithm for bounds consistency of    */
/* the alldifferent constraint", IJCAI 2003): every bound that lies in */
/* a Hall interval (an interval that as many other variables fill as   */
/* it has values) moves past it, and an overfull interval is a         */
/* conflict. Singleton exclusion is the width-1 case. Until 6c         */
/* (2026-11-12) this was singleton exclusion over all pairs plus a     */
/* Hall sweep over all start/end pairs, O(n^2) a firing: 90% of        */
/* simbench unique_64 under CDCL.                                      */
/*                                                                     */
/* Scratch after watcher_nexts (prop_add_all_different sizes it):      */
/* int64 L[n], H[n], NL[n], NH[n], bnd[2n+2], d[2n+2]; int32 t[2n+2],  */
/* h[2n+2]; uint32 minsorted[n], maxsorted[n], minrank[n], maxrank[n]. */
/* minsorted/maxsorted persist between firings, so their insertion     */
/* sort starts from the last order.                                    */
/* ------------------------------------------------------------------ */

/* minsorted[n], maxsorted[n]: after L..NH (4n int64), bnd and d
 * (2 x (2n+2) int64), t and h (2 x (2n+2) int32). */
static uint32_t *_ad_orders(AllDifferent_t *ad) {
    uint32_t n = ad->n_vars;
    int64_t *d_end = (int64_t *)(ad->var_ids + 2u * ad->_capacity) + 4u * n + 2u * (2u * n + 2u);
    return (uint32_t *)((int32_t *)d_end + 2u * (2u * n + 2u));
}

static void _ad_pathset(int32_t *t, int32_t start, int32_t end, int32_t to) {
    int32_t k, l;
    for (l = start; (k = l) != end; t[k] = to) l = t[k];
}
static int32_t _ad_pathmin(const int32_t *t, int32_t i) { while (t[i] < i) i = t[i]; return i; }
static int32_t _ad_pathmax(const int32_t *t, int32_t i) { while (t[i] > i) i = t[i]; return i; }

static void _ad_isort(uint32_t *o, uint32_t n, const int64_t *key) {
    for (uint32_t i = 1; i < n; i++) {
        uint32_t x = o[i], j = i;
        while (j > 0 && key[o[j - 1]] > key[x]) { o[j] = o[j - 1]; j--; }
        o[j] = x;
    }
}

static PropResult _fire_all_different_32(Propagator *self, dvs_ctx_t *ctx) {
    AllDifferent_t *ad = (AllDifferent_t *)self;
    uint32_t n = ad->n_vars;
    uint32_t nbmax = 2u * n + 2u;

    /* Bounds through var_lo64/var_hi64: a width-32 unsigned variable is
     * tier-1, its int32 lo/hi fields are not its bounds. */
    int64_t *L = (int64_t *)(ad->var_ids + 2u * ad->_capacity);
    int64_t *H = L + n, *NL = H + n, *NH = NL + n;
    int64_t *bnd = NH + n, *d = bnd + nbmax;
    int32_t *t = (int32_t *)(d + nbmax), *h = t + nbmax;
    uint32_t *minsorted = _ad_orders(ad), *maxsorted = minsorted + n;
    uint32_t *minrank = maxsorted + n, *maxrank = minrank + n;
    for (uint32_t i = 0; i < n; i++) {
        Variable *vi = &ctx->vars[ad->var_ids[i]];
        NL[i] = L[i] = var_lo64(ctx, vi);
        NH[i] = H[i] = var_hi64(ctx, vi);
    }
    _ad_isort(minsorted, n, L);
    _ad_isort(maxsorted, n, H);

    /* The distinct values of every L and H + 1, in order, between
     * sentinels; each variable's ranks index them. */
    int32_t nb = 0;
    {
        int64_t mn = L[minsorted[0]], mx = H[maxsorted[0]] + 1, last = mn - 2;
        uint32_t i = 0, j = 0;
        bnd[0] = last;
        for (;;) {
            if (i < n && mn <= mx) {
                if (mn != last) bnd[++nb] = last = mn;
                minrank[minsorted[i]] = (uint32_t)nb;
                if (++i < n) mn = L[minsorted[i]];
            } else {
                if (mx != last) bnd[++nb] = last = mx;
                maxrank[maxsorted[j]] = (uint32_t)nb;
                if (++j == n) break;
                mx = H[maxsorted[j]] + 1;
            }
        }
        bnd[nb + 1] = bnd[nb] + 2;
    }

    /* Lower bounds: variables by increasing upper bound. */
    for (int32_t i = 1; i <= nb + 1; i++) {
        t[i] = h[i] = i - 1;
        d[i] = bnd[i] - bnd[i - 1];
    }
    for (uint32_t i = 0; i < n; i++) {
        uint32_t v = maxsorted[i];
        int32_t x = (int32_t)minrank[v], y = (int32_t)maxrank[v];
        int32_t z = _ad_pathmax(t, x + 1), j = t[z];
        if (--d[z] == 0) {
            t[z] = z + 1;
            z = _ad_pathmax(t, t[z]);
            t[z] = j;
        }
        _ad_pathset(t, x + 1, z, z);
        if (d[z] < bnd[z] - bnd[y]) return PROP_CONFLICT;
        if (h[x] > x) {
            int32_t w = _ad_pathmax(h, h[x]);
            NL[v] = bnd[w];
            _ad_pathset(h, x, w, w);
        }
        if (d[z] == bnd[z] - bnd[y]) {
            _ad_pathset(h, h[y], j - 1, y);
            h[y] = j - 1;
        }
    }

    /* Upper bounds: variables by decreasing lower bound. */
    for (int32_t i = 0; i <= nb; i++) {
        t[i] = h[i] = i + 1;
        d[i] = bnd[i + 1] - bnd[i];
    }
    for (uint32_t i = n; i-- > 0;) {
        uint32_t v = minsorted[i];
        int32_t x = (int32_t)maxrank[v], y = (int32_t)minrank[v];
        int32_t z = _ad_pathmin(t, x - 1), j = t[z];
        if (--d[z] == 0) {
            t[z] = z - 1;
            z = _ad_pathmin(t, t[z]);
            t[z] = j;
        }
        _ad_pathset(t, x - 1, z, z);
        if (d[z] < bnd[y] - bnd[z]) return PROP_CONFLICT;
        if (h[x] < x) {
            int32_t w = _ad_pathmin(h, h[x]);
            NH[v] = bnd[w] - 1;
            _ad_pathset(h, x, w, w);
        }
        if (d[z] == bnd[y] - bnd[z]) {
            _ad_pathset(h, h[y], j + 1, y);
            h[y] = j + 1;
        }
    }

    int all_fixed = 1;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t vid = ad->var_ids[i];
        if (NL[i] > L[i] && ctx_tighten_lb64(ctx, vid, NL[i]) == PROP_CONFLICT)
            return PROP_CONFLICT;
        if (NH[i] < H[i] && ctx_tighten_ub64(ctx, vid, NH[i]) == PROP_CONFLICT)
            return PROP_CONFLICT;
        if (NL[i] != NH[i]) all_fixed = 0;
    }
    /* All fixed and consistent: two equal would be an overfull interval. */
    return all_fixed ? PROP_ENTAILED : PROP_OK;
}

uint32_t prop_add_all_different(dvs_ctx_t *ctx, uint32_t n_vars,
                                 const uint32_t *var_ids, uint8_t priority) {
    /* var_ids[n], watcher_nexts[n], then the fire's scratch (see
     * _fire_all_different_32): 104 bytes a variable and 48 more. The bound
     * keeps the size within a uint32. */
    if (n_vars < 2 || n_vars > (UINT32_MAX - (uint32_t)sizeof(AllDifferent_t) - 48u) / 104u)
        return EXPR_NULL;
    uint32_t sz = (uint32_t)sizeof(AllDifferent_t) + 104u * n_vars + 48u;

    /* Reject variables wider than 32 bits */
    for (uint32_t i = 0; i < n_vars; i++) {
        if (ctx->vars[var_ids[i]].width > 32) return EXPR_NULL;
    }

    if (dvs_ctx_room_prop(ctx) != 0) return EXPR_NULL;  /* prop_refs slot */
    uint32_t ref = dvs_spool_alloc(&ctx->pool, sz, 8u);
    if (ref == EXPR_NULL) return EXPR_NULL;

    AllDifferent_t *ad = (AllDifferent_t *)dvs_spool_ptr(&ctx->pool, ref);
    memset(ad, 0, sz);
    uint32_t *watcher_nexts = ad->var_ids + n_vars;

    ad->hdr.fire       = _fire_all_different_32;
    ad->hdr.queue_next = EXPR_NULL;
    ad->hdr.prop_id    = ctx->n_props++;
    ad->hdr.priority   = priority;
    ad->hdr.flags      = PROP_FLAG_WIDE_WATCH;
    ad->n_vars         = n_vars;
    ad->_capacity      = n_vars;

    for (uint32_t i = 0; i < n_vars; i++) {
        ad->var_ids[i] = var_ids[i];
    }
    {   /* The fire's sort orders start as the identity. */
        uint32_t *minsorted = _ad_orders(ad);
        for (uint32_t i = 0; i < 2u * n_vars; i++) minsorted[i] = i % n_vars;
    }

    /* Register watchers: insert this propagator into each variable's
       watcher chain.  Store the previous head as watcher_nexts[i]. */
    for (uint32_t i = 0; i < n_vars; i++) {
        uint32_t vid = var_ids[i];
        watcher_nexts[i]        = ctx->watcher_heads[vid];
        ctx->watcher_heads[vid] = ref;
    }

    prop_enqueue(ctx, ref);

    /* Record prop ref for checkpoint/restore */
    if (ctx->prop_refs && ad->hdr.prop_id < ctx->n_prop_refs_capacity)
        ctx->prop_refs[ad->hdr.prop_id] = ref;

    return ref;
}

/* ------------------------------------------------------------------ */
/* SumEq_32: result == summand[0] + summand[1] + ... + summand[N-1]   */
/* ------------------------------------------------------------------ */

/* v's bound `b` as an integer: an unsigned 64-bit one is stored as a pattern. */
static int _sum_u64(const Variable *v) { return !(v->flags & VAR_SIGNED) && v->width >= 64; }
static dvs_i128 _sum_val(const Variable *v, int64_t b) {
    return _sum_u64(v) ? dvs_i128_from_u64((uint64_t)b) : dvs_i128_from_i64(b);
}

/* v in [lo, hi]. A bound that is news to v and has no int64 spelling there is
 * past the end of its domain. */
static PropResult _sum_tighten(dvs_ctx_t *ctx, uint32_t vid, dvs_i128 lo, dvs_i128 hi) {
    const Variable *v = &ctx->vars[vid];
    const dvs_i128 max = _sum_u64(v) ? dvs_i128_from_u64(UINT64_MAX) : dvs_i128_from_i64(INT64_MAX);
    const dvs_i128 min = dvs_i128_from_i64(_sum_u64(v) ? 0 : INT64_MIN);
    PropResult r;
    if (dvs_i128_lt(_sum_val(v, var_lo64(ctx, v)), lo)) {
        if (dvs_i128_lt(max, lo)) return PROP_CONFLICT;
        if ((r = ctx_tighten_lb64(ctx, vid, (int64_t)dvs_i128_low(lo))) != PROP_OK) return r;
    }
    if (dvs_i128_lt(hi, _sum_val(v, var_hi64(ctx, v)))) {
        if (dvs_i128_lt(hi, min)) return PROP_CONFLICT;
        if ((r = ctx_tighten_ub64(ctx, vid, (int64_t)dvs_i128_low(hi))) != PROP_OK) return r;
    }
    return PROP_OK;
}

/* An exact integer sum, in 128 bits: unsigned 64-bit bounds and their sums
 * pass int64, where a summand's negative lower bound (`r.lo - others.hi`) read
 * as a huge one refuted `100 == u64 + u8`. */
static PropResult _fire_sum_eq_32(Propagator *self, dvs_ctx_t *ctx) {
    SumEq_32_t *s = (SumEq_32_t *)self;
    uint32_t n = s->n_vars;  /* total watches: [0]=result, [1..n-1]=summands */
    uint32_t rid = s->var_ids[0];

    dvs_i128 sum_lo = dvs_i128_from_i64(0), sum_hi = sum_lo;
    for (uint32_t i = 1; i < n; i++) {
        const Variable *v = &ctx->vars[s->var_ids[i]];
        sum_lo = dvs_i128_add(sum_lo, _sum_val(v, var_lo64(ctx, v)));
        sum_hi = dvs_i128_add(sum_hi, _sum_val(v, var_hi64(ctx, v)));
    }

    /* Forward: tighten result bounds */
    PropResult r = _sum_tighten(ctx, rid, sum_lo, sum_hi);
    if (r != PROP_OK) return r;

    /* Backward: for each summand i, tighten using
     *   xi_lo >= result_lo - sum_of_others_hi
     *   xi_hi <= result_hi - sum_of_others_lo */
    const Variable *rv = &ctx->vars[rid];
    dvs_i128 r_lo = _sum_val(rv, var_lo64(ctx, rv)), r_hi = _sum_val(rv, var_hi64(ctx, rv));
    for (uint32_t i = 1; i < n; i++) {
        const Variable *v = &ctx->vars[s->var_ids[i]];
        dvs_i128 others_lo = dvs_i128_sub(sum_lo, _sum_val(v, var_lo64(ctx, v)));
        dvs_i128 others_hi = dvs_i128_sub(sum_hi, _sum_val(v, var_hi64(ctx, v)));
        r = _sum_tighten(ctx, s->var_ids[i], dvs_i128_sub(r_lo, others_hi),
                         dvs_i128_sub(r_hi, others_lo));
        if (r != PROP_OK) return r;
    }

    return PROP_OK;
}

uint32_t prop_add_sum_eq_32(dvs_ctx_t *ctx, uint32_t result_id,
                             uint32_t n_summands, const uint32_t *summand_ids,
                             uint8_t priority) {
    /* Sized to the summands: var_ids[n_total] then watcher_nexts[n_total].
     * The bound keeps the byte size within the pool's uint32 allocation. */
    if (n_summands < 1 ||
        n_summands > (UINT32_MAX - (uint32_t)sizeof(SumEq_32_t)) / 8u - 1u)
        return EXPR_NULL;

    uint32_t n_total = 1 + n_summands;  /* result + summands */
    uint32_t sz = (uint32_t)sizeof(SumEq_32_t) + 2u * n_total * (uint32_t)sizeof(uint32_t);

    if (dvs_ctx_room_prop(ctx) != 0) return EXPR_NULL;  /* prop_refs slot */
    uint32_t ref = dvs_spool_alloc(&ctx->pool, sz, 8u);
    if (ref == EXPR_NULL) return EXPR_NULL;

    SumEq_32_t *s = (SumEq_32_t *)dvs_spool_ptr(&ctx->pool, ref);
    memset(s, 0, sz);
    uint32_t *watcher_nexts = s->var_ids + n_total;

    s->hdr.fire       = _fire_sum_eq_32;
    s->hdr.queue_next = EXPR_NULL;
    s->hdr.prop_id    = ctx->n_props++;
    s->hdr.priority   = priority;
    s->hdr.flags      = PROP_FLAG_WIDE_WATCH;
    s->n_vars         = n_total;
    s->_capacity      = n_total;

    s->var_ids[0] = result_id;
    for (uint32_t i = 0; i < n_summands; i++) {
        s->var_ids[1 + i] = summand_ids[i];
    }

    /* Register watchers */
    for (uint32_t i = 0; i < n_total; i++) {
        uint32_t vid = s->var_ids[i];
        watcher_nexts[i]        = ctx->watcher_heads[vid];
        ctx->watcher_heads[vid] = ref;
    }

    prop_enqueue(ctx, ref);

    if (ctx->prop_refs && s->hdr.prop_id < ctx->n_prop_refs_capacity)
        ctx->prop_refs[s->hdr.prop_id] = ref;

    return ref;
}

/* ------------------------------------------------------------------ */
/* Countones_32: result == popcount(operand)                           */
/* ------------------------------------------------------------------ */

static int _popcount64(uint64_t v) {
    int c = 0;
    while (v) { v &= v - 1; c++; }
    return c;
}

/* result == popcount(operand).
 *
 * Tier-aware: reads operand/result bounds via var_lo64/var_hi64 and tightens
 * via ctx_tighten_*_64, so it is correct for tier-0 AND tier-1 (33-64 bit, incl.
 * 32-bit unsigned) vars. The earlier _32 version read Variable.lo/hi directly,
 * which is garbage for tier-1 vars -> silent wrong models (BUG-1).
 *
 * Soundness rests on the forward-singleton rule: once the operand is fully
 * assigned, result is tightened to the exact popcount, so any inconsistent leaf
 * conflicts. The backward interval rules only prune; to stay clear of int64 sign
 * issues at the top of the range they are applied only for width <= 62 (the
 * exact all-ones and >=63-bit cases still terminate soundly via the forward
 * rule, just with less pruning). */
static PropResult _fire_countones_32(Propagator *self, dvs_ctx_t *ctx) {
    PropWatchSect *ws = PROP_WS(self);
    uint32_t rid = ws->var_ids[0];  /* result */
    uint32_t xid = ws->var_ids[1];  /* operand */
    Variable *rv = &ctx->vars[rid];
    Variable *xv = &ctx->vars[xid];

    uint32_t width = xv->width;
    if (width > 64) width = 64;
    uint64_t mask = (width < 64) ? (((uint64_t)1 << width) - 1) : ~(uint64_t)0;
    int bw_safe = (width <= 62);  /* backward shifts stay in positive int64 */

    int64_t xlo = var_lo64(ctx, xv);
    int64_t xhi = var_hi64(ctx, xv);
    int64_t rlo = var_lo64(ctx, rv);
    int64_t rhi = var_hi64(ctx, rv);

    /* The rules below reason about bit patterns. Values are ordered like
     * their patterns when the operand is unsigned, or signed with both
     * bounds of one sign; a signed range spanning zero is not a contiguous
     * range of patterns. The backward rules also bound the operand's VALUE
     * by patterns, which is only right when no value is negative. */
    int is_signed     = (xv->flags & VAR_SIGNED) != 0;
    int patt_ordered  = !is_signed || xlo >= 0 || xhi < 0;
    int nonneg_values = !is_signed || xlo >= 0;

    PropResult r;

    /* Forward: bound result from operand's domain */
    if (xlo == xhi) {
        /* Operand is singleton: result is exact popcount */
        int pc = _popcount64((uint64_t)xlo & mask);
        if ((r = ctx_tighten_lb64(ctx, rid, pc)) != PROP_OK) return r;
        if ((r = ctx_tighten_ub64(ctx, rid, pc)) != PROP_OK) return r;
    } else if (patt_ordered) {
        /* Every pattern in [lo, hi] shares the bits above the highest bit
         * where lo and hi differ; the bits at and below it are free. (Bits
         * set in both lo and hi are NOT forced: [3, 7] holds 4 = 0b100.) */
        uint64_t ulo = (uint64_t)xlo & mask, uhi = (uint64_t)xhi & mask;
        int top = 63 - __builtin_clzll(ulo ^ uhi);
        uint64_t free_bits = (top >= 63) ? ~(uint64_t)0
                                         : (((uint64_t)1 << (top + 1)) - 1);
        int fixed_pc = _popcount64(ulo & ~free_bits);
        if ((r = ctx_tighten_lb64(ctx, rid, fixed_pc)) != PROP_OK) return r;
        if ((r = ctx_tighten_ub64(ctx, rid, fixed_pc + top + 1)) != PROP_OK) return r;
    } else {
        if ((r = ctx_tighten_ub64(ctx, rid, (int64_t)width)) != PROP_OK) return r;
    }

    /* Backward: bound operand from result */
    if (rlo == rhi) {
        int64_t k = rlo;
        if (k < 0 || k > (int64_t)width) return PROP_CONFLICT;
        if (k == 0) {
            if ((r = ctx_tighten_lb64(ctx, xid, 0)) != PROP_OK) return r;
            if ((r = ctx_tighten_ub64(ctx, xid, 0)) != PROP_OK) return r;
        } else if (!nonneg_values) {
            /* a negative operand: the value bounds below don't apply */
        } else if (k == (int64_t)width && bw_safe) {
            if ((r = ctx_tighten_lb64(ctx, xid, (int64_t)mask)) != PROP_OK) return r;
            if ((r = ctx_tighten_ub64(ctx, xid, (int64_t)mask)) != PROP_OK) return r;
        } else if (k > 0 && k < (int64_t)width && bw_safe) {
            /* min x with popcount k: lowest k bits set = (1<<k)-1 */
            uint64_t min_x = ((uint64_t)1 << k) - 1;
            /* max x with popcount k: highest k bits set (within width) */
            uint64_t max_x = (((uint64_t)1 << k) - 1) << (width - (uint32_t)k);
            if ((r = ctx_tighten_lb64(ctx, xid, (int64_t)min_x)) != PROP_OK) return r;
            if ((r = ctx_tighten_ub64(ctx, xid, (int64_t)max_x)) != PROP_OK) return r;
        }
    } else if (nonneg_values) {
        /* result_lo > 0 means operand cannot be 0 */
        if (rlo > 0) {
            if ((r = ctx_tighten_lb64(ctx, xid, 1)) != PROP_OK) return r;
        }
        /* result_hi < width means not all bits can be set */
        if (rhi >= 0 && rhi < (int64_t)width && bw_safe) {
            /* max x with at most rhi bits set: top rhi bits within width */
            uint64_t max_bits = (uint64_t)rhi;
            uint64_t max_x = (max_bits == 0)
                ? 0
                : ((((uint64_t)1 << max_bits) - 1) << (width - (uint32_t)max_bits));
            if ((r = ctx_tighten_ub64(ctx, xid, (int64_t)max_x)) != PROP_OK) return r;
        }
    }

    return PROP_OK;
}

uint32_t prop_add_countones_32(dvs_ctx_t *ctx, uint32_t result_id,
                                uint32_t operand_id, uint8_t priority) {
    uint32_t ids[2] = { result_id, operand_id };
    return _alloc_prop(ctx, _fire_countones_32, priority, 2, ids,
                       sizeof(Countones_32_t));
}

/* ------------------------------------------------------------------ */
/* Clog2_32: result == ceil(log2(operand))                             */
/* ------------------------------------------------------------------ */

static int32_t _clog2_64(uint64_t v) {
    if (v <= 1) return 0;
    int32_t r = 0;
    uint64_t t = v - 1;
    while (t) { r++; t >>= 1; }
    return r;
}

/* result == $clog2(operand): the number of bits needed to hold values
 * 0 .. operand-1, with $clog2(0) == $clog2(1) == 0. As in SystemVerilog the
 * operand is read as an unsigned bit pattern, so a negative signed value
 * counts as its two's-complement pattern.
 *
 * $clog2 is monotone in the pattern. Patterns are ordered like values when
 * the operand is unsigned, or signed with both bounds of one sign (see
 * _fire_countones_32); otherwise only the result's 0..width range is known.
 * The backward rule bounds the operand's VALUE by patterns, so it applies
 * only when no value is negative, and only for k < 62 so `1 << k` stays in
 * positive int64. */
static PropResult _fire_clog2_32(Propagator *self, dvs_ctx_t *ctx) {
    PropWatchSect *ws = PROP_WS(self);
    uint32_t rid = ws->var_ids[0];  /* result */
    uint32_t xid = ws->var_ids[1];  /* operand */
    Variable *rv = &ctx->vars[rid];
    Variable *xv = &ctx->vars[xid];

    uint32_t width = xv->width;
    if (width > 64) width = 64;
    uint64_t mask = (width < 64) ? (((uint64_t)1 << width) - 1) : ~(uint64_t)0;
    int64_t xlo = var_lo64(ctx, xv);
    int64_t xhi = var_hi64(ctx, xv);
    int is_signed     = (xv->flags & VAR_SIGNED) != 0;
    int patt_ordered  = !is_signed || xlo >= 0 || xhi < 0;
    int nonneg_values = !is_signed || xlo >= 0;

    PropResult r;

    /* Forward */
    if (patt_ordered) {
        int32_t clog_lo = _clog2_64((uint64_t)xlo & mask);
        int32_t clog_hi = _clog2_64((uint64_t)xhi & mask);
        if ((r = ctx_tighten_lb64(ctx, rid, clog_lo)) != PROP_OK) return r;
        if ((r = ctx_tighten_ub64(ctx, rid, clog_hi)) != PROP_OK) return r;
    } else {
        if ((r = ctx_tighten_lb64(ctx, rid, 0)) != PROP_OK) return r;
        if ((r = ctx_tighten_ub64(ctx, rid, (int64_t)width)) != PROP_OK) return r;
    }

    /* Backward: if result is singleton k, tighten operand range */
    int64_t rlo = var_lo64(ctx, rv);
    int64_t rhi = var_hi64(ctx, rv);
    if (rlo == rhi && nonneg_values) {
        int64_t k = rlo;
        if (k == 0) {
            /* $clog2(x) == 0 -> x is 0 or 1 */
            if ((r = ctx_tighten_ub64(ctx, xid, 1)) != PROP_OK) return r;
        } else if (k > 0 && k < 62) {
            /* $clog2(x) == k -> x in [(1 << (k-1)) + 1, 1 << k] */
            int64_t x_lo = ((int64_t)1 << (k - 1)) + 1;
            int64_t x_hi = ((int64_t)1 << k);
            if ((r = ctx_tighten_lb64(ctx, xid, x_lo)) != PROP_OK) return r;
            if ((r = ctx_tighten_ub64(ctx, xid, x_hi)) != PROP_OK) return r;
        }
    }

    return PROP_OK;
}

uint32_t prop_add_clog2_32(dvs_ctx_t *ctx, uint32_t result_id,
                            uint32_t operand_id, uint8_t priority) {
    uint32_t ids[2] = { result_id, operand_id };
    return _alloc_prop(ctx, _fire_clog2_32, priority, 2, ids,
                       sizeof(Clog2_32_t));
}

/* ------------------------------------------------------------------ */
/* contra_register_explanations -- walk all propagators and set        */
/* explain callbacks based on fire function pointer lookup.            */
/* ------------------------------------------------------------------ */

typedef struct {
    PropResult (*fire)(Propagator *, dvs_ctx_t *);
    int (*explain)(Propagator *, dvs_ctx_t *, uint32_t, uint8_t, int64_t, Explanation *);
} ExplainEntry;

/* Reverse-lookup: propagator fire-fn pointer -> short human-readable
 * name. Kept in lockstep with the explain table below; if you add a
 * propagator there, add it here too. Used only by DV_LCG_TRACE. */
const char *prop_fire_name(PropResult (*fire)(Propagator *, dvs_ctx_t *)) {
    #define FN_NAME(F) if (fire == F) return #F
    FN_NAME(_fire_bounds_le_32);
    if (fire == dvs_reach_fire) return "reach";
    if (fire == dvs_relprop_fire) return "relate";
    FN_NAME(_fire_bounds_lt_32);
    FN_NAME(_fire_bounds_eq_32);
    FN_NAME(_fire_bounds_ne_32);
    FN_NAME(_fire_bounds_add_32);
    FN_NAME(_fire_bounds_mul_32);
    FN_NAME(_fire_bounds_div_32);
    FN_NAME(_fire_bounds_mod_32);
    FN_NAME(_fire_unary_neg_32);
    FN_NAME(_fire_in_set_32);
    FN_NAME(_fire_implication_32);
    FN_NAME(_fire_implication_64);
    FN_NAME(_fire_reification_32);
    FN_NAME(_fire_reification_eq_32);
    FN_NAME(_fire_reification_64);
    FN_NAME(_fire_reification_eq_64);
    FN_NAME(_fire_bit_slice_32);
    FN_NAME(_fire_bounds_le_64);
    FN_NAME(_fire_bounds_lt_64);
    FN_NAME(_fire_bounds_eq_64);
    FN_NAME(_fire_bounds_ne_64);
    FN_NAME(_fire_wide_ne_const);
    FN_NAME(_fire_wide_le);
    FN_NAME(_fire_wide_eq);
    FN_NAME(_fire_wide_ne);
    FN_NAME(_fire_wide_arith);
    FN_NAME(_fire_wide_zext);
    FN_NAME(_fire_bounds_add_64);
    FN_NAME(_fire_bounds_mul_64);
    FN_NAME(_fire_bounds_div_64);
    FN_NAME(_fire_bounds_mod_64);
    FN_NAME(_fire_unary_neg_64);
    FN_NAME(_fire_ite_value_64);
    FN_NAME(_fire_in_set_64);
    FN_NAME(_fire_in_ranges_64);
    FN_NAME(_fire_bit_slice_64);
    FN_NAME(_fire_lowslice_mod);
    FN_NAME(_fire_bounds_band_64);
    FN_NAME(_fire_bounds_bor_64);
    FN_NAME(_fire_bounds_bxor_64);
    FN_NAME(_fire_bounds_bnot_64);
    FN_NAME(_fire_bounds_shl_64);
    FN_NAME(_fire_bounds_lshr_64);
    FN_NAME(_fire_bounds_concat_64);
    FN_NAME(_fire_disj_clause);
    FN_NAME(_fire_all_different_32);
    FN_NAME(_fire_sum_eq_32);
    FN_NAME(_fire_countones_32);
    FN_NAME(_fire_clog2_32);
    #undef FN_NAME
    return "?fire";
}

void contra_register_explanations(dvs_ctx_t *ctx) {
    static const ExplainEntry table[] = {
        { _fire_bounds_le_32,       explain_bounds_le },
        { _fire_bounds_lt_32,       explain_bounds_lt },
        { _fire_bounds_eq_32,       explain_bounds_eq },
        { _fire_bounds_ne_32,       explain_bounds_ne },
        { _fire_bounds_add_32,      explain_bounds_add },
        { _fire_bounds_mul_32,      explain_bounds_mul },
        { _fire_bounds_div_32,      explain_bounds_div },
        { _fire_bounds_mod_32,      explain_bounds_mod },
        { _fire_unary_neg_32,       explain_unary_neg },
        { _fire_in_set_32,          explain_in_set },
        { _fire_implication_32,     explain_implication },
        { _fire_implication_64,     explain_implication },
        { _fire_reification_32,     explain_reification },
        { _fire_reification_eq_32,  explain_reification_eq },
        { _fire_reification_64,     explain_reification },
        { _fire_reification_eq_64,  explain_reification_eq },
        { _fire_bit_slice_32,       explain_bit_slice },
        { _fire_bounds_le_64,       explain_bounds_le },
        { _fire_bounds_lt_64,       explain_bounds_lt },
        { _fire_bounds_eq_64,       explain_bounds_eq },
        { _fire_bounds_ne_64,       explain_bounds_ne },
        { _fire_bounds_add_64,      explain_bounds_add },
        { _fire_bounds_mul_64,      explain_bounds_mul },
        { _fire_bounds_div_64,      explain_bounds_div },
        { _fire_bounds_mod_64,      explain_bounds_mod },
        { _fire_unary_neg_64,       explain_unary_neg },
        { _fire_ite_value_64,       explain_ite_value },
        { _fire_in_set_64,          explain_in_set },
        /* Membership in constant ranges narrows x from x's own bounds alone,
         * exactly as a constant set does. With no explainer every conflict
         * through it fell back to chronological backtracking. */
        { _fire_in_ranges_64,       explain_in_set },
        { _fire_bit_slice_64,       explain_bit_slice },
        { _fire_lowslice_mod,       explain_bounds_mod },
        { _fire_bounds_band_64,     explain_bounds_band },
        { _fire_bounds_bor_64,      explain_bounds_bor },
        { _fire_bounds_bxor_64,     explain_bounds_bxor },
        { _fire_bounds_bnot_64,     explain_bounds_bnot },
        { _fire_bounds_shl_64,      explain_bounds_shl },
        { _fire_bounds_lshr_64,     explain_bounds_lshr },
        { _fire_bounds_concat_64,   explain_bounds_concat },
        { _fire_disj_clause,        explain_disj_clause },
        { _fire_all_different_32,   explain_all_different },
        { _fire_sum_eq_32,          explain_sum_eq },
        { _fire_countones_32,       explain_countones },
        { _fire_clog2_32,           explain_clog2 },
    };
    static const uint32_t n_entries = sizeof(table) / sizeof(table[0]);

    uint32_t lim = ctx->n_props < ctx->n_prop_refs_capacity
                   ? ctx->n_props : ctx->n_prop_refs_capacity;
    for (uint32_t pi = 0; pi < lim; pi++) {
        if (ctx->prop_refs[pi] == EXPR_NULL) continue;
        Propagator *p = (Propagator *)dvs_spool_ptr(&ctx->pool, ctx->prop_refs[pi]);
        if (p->explain) continue;  /* already set */

        for (uint32_t j = 0; j < n_entries; j++) {
            if (p->fire == table[j].fire) {
                p->explain = table[j].explain;
                break;
            }
        }
    }
}

/* ------------------------------------------------------------------ */
/* Difference relations (dvs_diffcycle.c)                              */
/*                                                                     */
/* Which of the propagators above state a difference relation, and     */
/* over which variables. Identified here, by fire function, because    */
/* that is where the fire functions are visible.                       */
/* ------------------------------------------------------------------ */

int prop_difference_relations(const Propagator *p, const dvs_ctx_t *ctx,
                              DiffRel out[2]) {
    (void)ctx;
    if (p->flags & PROP_FLAG_WIDE_WATCH) return 0;
    const PropWatchSect *ws = (const PropWatchSect *)((const char *)p + sizeof(Propagator));
    PropResult (*f)(Propagator *, dvs_ctx_t *) = p->fire;
    memset(out, 0, 2 * sizeof(DiffRel));
    if (f == _fire_bounds_le_32 || f == _fire_bounds_le_64 ||
        f == _fire_bounds_lt_32 || f == _fire_bounds_lt_64) {
        out[0].kind = DREL_LE;               /* x <= y (+ 0 | - 1) */
        out[0].v[0] = ws->var_ids[0];
        out[0].v[1] = ws->var_ids[1];
        out[0].c    = (f == _fire_bounds_lt_32 || f == _fire_bounds_lt_64) ? -1 : 0;
        return 1;
    }
    if (f == _fire_bounds_eq_32 || f == _fire_bounds_eq_64) {
        out[0].kind = DREL_LE; out[0].v[0] = ws->var_ids[0]; out[0].v[1] = ws->var_ids[1];
        out[1].kind = DREL_LE; out[1].v[0] = ws->var_ids[1]; out[1].v[1] = ws->var_ids[0];
        return 2;
    }
    if (f == _fire_bounds_add_32 || f == _fire_bounds_add_64) {
        out[0].kind = DREL_SUM;              /* exact integer add */
        out[0].v[0] = ws->var_ids[0]; out[0].v[1] = ws->var_ids[1]; out[0].v[2] = ws->var_ids[2];
        return 1;
    }
    if (f == _fire_bvadd_64 || f == _fire_bvsub_64) {
        const BvBin_64_t *bp = (const BvBin_64_t *)p;
        out[0].kind  = (f == _fire_bvadd_64) ? DREL_SUM : DREL_SUB;
        out[0].width = bp->width;
        out[0].v[0] = ws->var_ids[0]; out[0].v[1] = ws->var_ids[1]; out[0].v[2] = ws->var_ids[2];
        return 1;
    }
    if (f == _fire_bvadd_const_64) {
        const BvAddConst_64_t *bp = (const BvAddConst_64_t *)p;
        out[0].kind  = DREL_ADDC;
        out[0].width = bp->width;
        out[0].v[0]  = ws->var_ids[0];
        out[0].v[1]  = ws->var_ids[1];
        out[0].c     = (int64_t)bp->c;       /* residue in [0, 2^width) */
        return 1;
    }
    return 0;
}

dvs_pick_kind_t prop_pick_kind(const Propagator *p, uint32_t *hi_bit, uint32_t *lo_bit) {
    PropResult (*f)(Propagator *, dvs_ctx_t *) = p->fire;
    if (f == _fire_bounds_eq_64 || f == _fire_bounds_eq_32) return PPK_EQ;
    if (f == _fire_bounds_band_64) return PPK_BAND;
    if (f == _fire_bounds_shl_64 || f == _fire_bvshl_64) return PPK_SHL;
    if (f == _fire_bounds_mod_64 || f == _fire_bounds_mod_32) return PPK_MOD;
    if (f == _fire_reification_64 || f == _fire_reification_32) return PPK_REIF_LE;
    if (f == _fire_reification_eq_64 || f == _fire_reification_eq_32) return PPK_REIF_EQ;
    if (f == _fire_ite_value_64) return PPK_ITE;
    if (f == _fire_bounds_add_64 || f == _fire_bounds_add_32) return PPK_ADD;
    if (f == _fire_disj_clause) return PPK_DISJ;
    if (f == _fire_countones_32) return PPK_POPCNT;
    if (f == _fire_bit_slice_64) {
        *hi_bit = ((const BitSlice_64_t *)p)->hi_bit;
        *lo_bit = ((const BitSlice_64_t *)p)->lo_bit;
        return PPK_SLICE;
    }
    if (f == _fire_bounds_concat_64) {
        *lo_bit = ((const BoundsConcat_64_t *)p)->lo_width;
        return PPK_CONCAT;
    }
    if (f == _fire_bit_slice_32) {
        *hi_bit = ((const BitSlice_32_t *)p)->hi_bit;
        *lo_bit = ((const BitSlice_32_t *)p)->lo_bit;
        return PPK_SLICE;
    }
    return PPK_OTHER;
}

/* ------------------------------------------------------------------ */
/* Linear rows for the probe evaluator (dvs_linprobe.h)                */
/* ------------------------------------------------------------------ */

uint8_t prop_linear_row(const Propagator *p, const dvs_ctx_t *ctx, uint32_t v[3], uint8_t *w) {
    PropResult (*f)(Propagator *, dvs_ctx_t *) = p->fire;
    if (p->flags & PROP_FLAG_WIDE_WATCH) return LINROW_NONE;
    const uint32_t *ids = ((const PropWatchSect *)((const char *)p + sizeof(Propagator)))->var_ids;
    if (f == _fire_bvadd_64 || f == _fire_bvsub_64) {
        /* X = Y + Z, as _bvsum_exact reads it: r = a + b, or a = r + b */
        const uint8_t bw = ((const BvBin_64_t *)p)->width;
        const uint32_t X = f == _fire_bvadd_64 ? ids[0] : ids[1];
        const uint32_t Y = f == _fire_bvadd_64 ? ids[1] : ids[0];
        const uint32_t Z = ids[2];
        if (X == Y || X == Z || Y == Z || ctx->vars[X].width != bw
                || ctx->vars[Y].width > bw || ctx->vars[Z].width > bw)
            return LINROW_NONE;
        v[0] = X; v[1] = Y; v[2] = Z;
        *w = bw;
        return LINROW_ADD;
    }
    uint8_t k = f == _fire_bounds_le_64 || f == _fire_bounds_le_32 ? LINROW_LE
              : f == _fire_bounds_lt_64 || f == _fire_bounds_lt_32 ? LINROW_LT
              : f == _fire_bounds_eq_64 || f == _fire_bounds_eq_32 ? LINROW_EQ : LINROW_NONE;
    if (k == LINROW_NONE || ids[0] == ids[1]) return LINROW_NONE;
    /* The 32-bit forms compare int32 bounds: the unsigned order up to 31 bits. */
    if ((f == _fire_bounds_le_32 || f == _fire_bounds_lt_32 || f == _fire_bounds_eq_32)
            && (ctx->vars[ids[0]].width > 31 || ctx->vars[ids[1]].width > 31))
        return LINROW_NONE;
    v[0] = ids[0]; v[1] = ids[1]; v[2] = ids[1];
    *w = 0;
    return k;
}
