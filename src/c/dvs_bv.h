#ifndef DVS_BV_H
#define DVS_BV_H

#include <stddef.h>
#include <stdint.h>

/**
 * dvs_bv — arbitrary-width bit-vector arithmetic.
 *
 * Kernels work on caller-owned arrays of little-endian 64-bit words
 * (mpn style): a `width`-bit value occupies DVS_BV_NWORDS(width) words and
 * the bits above `width` in the top word are always zero. Every kernel
 * takes and keeps that invariant. Results wrap modulo 2^width; division
 * follows SMT-LIB's total semantics (x udiv 0 = all ones, x urem 0 = x).
 *
 * Unless a function says otherwise, `r` may alias any input of the same
 * width.
 *
 * Widths up to 128 bits use unsigned __int128 where the compiler has it.
 * Define DVS_NO_INT128 to build the portable word loops only (tests run
 * both ways).
 *
 * `DvsBv` is a thin header over the words: a value of up to 64 bits fits
 * in the struct as declared (16 bytes, can live on the stack); a wider one
 * is allocated with DVS_BV_SIZEOF(width) bytes. Pass `v->w` to the kernels
 * (take the pointer once rather than indexing v->w[i] past 0, see
 * docs/design/wide_vars.md section 4 on `w[1]`).
 *
 * Seeded from the limb code in src/c/smt2/smt2_eval.c.
 */

#if defined(__SIZEOF_INT128__) && !defined(DVS_NO_INT128)
#define DVS_BV_HAVE_INT128 1
#else
#define DVS_BV_HAVE_INT128 0
#endif

#ifdef __cplusplus
extern "C" {
#endif

typedef struct DvsBv {
    uint32_t width;
    uint32_t flags;      /* spare (e.g. signed) */
    uint64_t w[1];       /* little-endian words; DVS_BV_NWORDS(width) of them */
} DvsBv;

#define DVS_BV_NWORDS(width) (((uint32_t)(width) + 63u) / 64u)
#define DVS_BV_SIZEOF(width) \
    (offsetof(DvsBv, w) + \
     (DVS_BV_NWORDS(width) ? DVS_BV_NWORDS(width) : 1u) * sizeof(uint64_t))

/* Initialise a DvsBv (with room for `width` bits) to zero. */
void dvs_bv_init(DvsBv *v, uint32_t width);

/* ---- basics ---------------------------------------------------------- */
void     dvs_bv_mask(uint64_t *r, uint32_t width);   /* clear bits >= width */
void     dvs_bv_zero(uint64_t *r, uint32_t width);
void     dvs_bv_ones(uint64_t *r, uint32_t width);
void     dvs_bv_copy(uint64_t *r, const uint64_t *a, uint32_t width);
void     dvs_bv_from_u64(uint64_t *r, uint32_t width, uint64_t v); /* truncates */
uint64_t dvs_bv_to_u64(const uint64_t *a, uint32_t width);         /* low 64 bits */
int      dvs_bv_is_zero(const uint64_t *a, uint32_t width);
int      dvs_bv_bit(const uint64_t *a, uint32_t i);
void     dvs_bv_set_bit(uint64_t *r, uint32_t i, int b);
int      dvs_bv_msb(const uint64_t *a, uint32_t width);

/* ---- comparison ------------------------------------------------------ */
int dvs_bv_eq(const uint64_t *a, const uint64_t *b, uint32_t width);
int dvs_bv_ucmp(const uint64_t *a, const uint64_t *b, uint32_t width); /* -1/0/1 */
int dvs_bv_scmp(const uint64_t *a, const uint64_t *b, uint32_t width);

/* ---- bitwise --------------------------------------------------------- */
void dvs_bv_not(uint64_t *r, const uint64_t *a, uint32_t width);
void dvs_bv_and(uint64_t *r, const uint64_t *a, const uint64_t *b, uint32_t width);
void dvs_bv_or (uint64_t *r, const uint64_t *a, const uint64_t *b, uint32_t width);
void dvs_bv_xor(uint64_t *r, const uint64_t *a, const uint64_t *b, uint32_t width);

/* ---- arithmetic ------------------------------------------------------ */
void dvs_bv_add(uint64_t *r, const uint64_t *a, const uint64_t *b, uint32_t width);
void dvs_bv_sub(uint64_t *r, const uint64_t *a, const uint64_t *b, uint32_t width);
void dvs_bv_neg(uint64_t *r, const uint64_t *a, uint32_t width);
void dvs_bv_mul(uint64_t *r, const uint64_t *a, const uint64_t *b, uint32_t width);
/* q and/or rem may be NULL; either may alias a or b. */
void dvs_bv_udivrem(uint64_t *q, uint64_t *rem, const uint64_t *a,
                    const uint64_t *b, uint32_t width);
void dvs_bv_udiv(uint64_t *r, const uint64_t *a, const uint64_t *b, uint32_t width);
void dvs_bv_urem(uint64_t *r, const uint64_t *a, const uint64_t *b, uint32_t width);
/* SMT-LIB bvsdiv / bvsrem (sign of a) / bvsmod (sign of b). */
void dvs_bv_sdiv(uint64_t *r, const uint64_t *a, const uint64_t *b, uint32_t width);
void dvs_bv_srem(uint64_t *r, const uint64_t *a, const uint64_t *b, uint32_t width);
void dvs_bv_smod(uint64_t *r, const uint64_t *a, const uint64_t *b, uint32_t width);

/* ---- shifts (amount s in bits; s >= width shifts everything out) ----- */
void dvs_bv_shl (uint64_t *r, const uint64_t *a, uint32_t s, uint32_t width);
void dvs_bv_lshr(uint64_t *r, const uint64_t *a, uint32_t s, uint32_t width);
void dvs_bv_ashr(uint64_t *r, const uint64_t *a, uint32_t s, uint32_t width);
/* A bit-vector shift amount `b` (of `bwidth` bits), saturated at `width`. */
uint32_t dvs_bv_shamt(const uint64_t *b, uint32_t bwidth, uint32_t width);

/* ---- width changes --------------------------------------------------- */
/* r (hi-lo+1 bits) = a[hi:lo]; a is `aw` bits, hi < aw. r may alias a. */
void dvs_bv_extract(uint64_t *r, const uint64_t *a, uint32_t aw,
                    uint32_t hi, uint32_t lo);
/* r (hw+lw bits) = {hi, lo}. r may alias lo but not hi. */
void dvs_bv_concat(uint64_t *r, const uint64_t *hi, uint32_t hw,
                   const uint64_t *lo, uint32_t lw);
/* r (rw bits) = a (aw bits) zero/sign-extended; rw >= aw. r may alias a. */
void dvs_bv_zext(uint64_t *r, uint32_t rw, const uint64_t *a, uint32_t aw);
void dvs_bv_sext(uint64_t *r, uint32_t rw, const uint64_t *a, uint32_t aw);

/* ---- hex text (for tests and debug) ---------------------------------- */
/* Writes exactly (width+3)/4 lowercase hex digits and a NUL; `buf` must
 * hold (width+3)/4 + 1 chars. Returns buf. */
char *dvs_bv_to_hex(char *buf, const uint64_t *a, uint32_t width);
/* Parses hex digits (no prefix), truncating to `width` bits. Returns 1 on
 * success, 0 on an empty string or a non-hex character. */
int dvs_bv_from_hex(uint64_t *r, uint32_t width, const char *s);

#ifdef __cplusplus
}
#endif

#endif /* DVS_BV_H */
