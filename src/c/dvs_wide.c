/*
 * dvs_wide.c -- tier-2 (> 64-bit) variable storage. See dvs_wide.h.
 */
#include <string.h>
#include "dvs_wide.h"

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
