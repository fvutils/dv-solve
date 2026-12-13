/* dvs_bv — arbitrary-width bit-vector arithmetic. See dvs_bv.h.
 *
 * Seeded from the limb code in src/c/smt2/smt2_eval.c (_ucmp, _scmp, _add,
 * _neg, _mul64/_mul, _udivrem), reworked to run on caller-owned word arrays.
 */
#include "dvs_bv.h"

#include <stdlib.h>
#include <string.h>

#define NW(width) DVS_BV_NWORDS(width)

#if DVS_BV_HAVE_INT128
__extension__ typedef unsigned __int128 u128;
__extension__ typedef __int128 s128;

static inline u128 _ld128(const uint64_t *a, uint32_t width) {
    return width > 64 ? ((u128)a[1] << 64) | a[0] : (u128)a[0];
}

static inline u128 _mask128(u128 v, uint32_t width) {
    return width >= 128 ? v : v & (((u128)1 << width) - 1);
}

static inline void _st128(uint64_t *r, u128 v, uint32_t width) {
    v = _mask128(v, width);
    r[0] = (uint64_t)v;
    if (width > 64) r[1] = (uint64_t)(v >> 64);
}

/* Sign-extend a width-bit value to 128 bits. */
static inline s128 _sx128(u128 v, uint32_t width) {
    uint32_t sh = 128u - width;
    return (s128)(v << sh) >> sh;
}
#define FAST128(width) ((width) <= 128u)
#else
#define FAST128(width) 0
#endif

static inline uint64_t _m64(uint32_t width) {
    return width >= 64 ? ~0ull : (1ull << width) - 1;
}

/* Scratch words: on the stack when small, else malloc. */
#define SCRATCH_STACK_WORDS 32u
typedef struct {
    uint64_t buf[SCRATCH_STACK_WORDS];
    uint64_t *p;
} Scratch;

static uint64_t *_scratch(Scratch *s, uint32_t nwords) {
    if (nwords <= SCRATCH_STACK_WORDS) {
        s->p = s->buf;
    } else {
        s->p = (uint64_t *)malloc((size_t)nwords * sizeof(uint64_t));
        if (!s->p) abort();
    }
    return s->p;
}

static void _scratch_free(Scratch *s) {
    if (s->p != s->buf) free(s->p);
}

/* ---- basics ---------------------------------------------------------- */

void dvs_bv_init(DvsBv *v, uint32_t width) {
    v->width = width;
    v->flags = 0;
    uint64_t *w = v->w;
    dvs_bv_zero(w, width ? width : 1);
}

void dvs_bv_mask(uint64_t *r, uint32_t width) {
    if (width % 64u) r[NW(width) - 1] &= (1ull << (width % 64u)) - 1;
}

void dvs_bv_zero(uint64_t *r, uint32_t width) {
    memset(r, 0, NW(width) * sizeof(uint64_t));
}

void dvs_bv_ones(uint64_t *r, uint32_t width) {
    memset(r, 0xFF, NW(width) * sizeof(uint64_t));
    dvs_bv_mask(r, width);
}

void dvs_bv_copy(uint64_t *r, const uint64_t *a, uint32_t width) {
    if (r != a) memmove(r, a, NW(width) * sizeof(uint64_t));
}

void dvs_bv_from_u64(uint64_t *r, uint32_t width, uint64_t v) {
    dvs_bv_zero(r, width);
    r[0] = v;
    dvs_bv_mask(r, width);
}

uint64_t dvs_bv_to_u64(const uint64_t *a, uint32_t width) {
    (void)width;
    return a[0];
}

int dvs_bv_is_zero(const uint64_t *a, uint32_t width) {
    for (uint32_t i = 0; i < NW(width); i++) if (a[i]) return 0;
    return 1;
}

int dvs_bv_bit(const uint64_t *a, uint32_t i) {
    return (int)((a[i / 64u] >> (i % 64u)) & 1u);
}

void dvs_bv_set_bit(uint64_t *r, uint32_t i, int b) {
    uint64_t m = 1ull << (i % 64u);
    if (b) r[i / 64u] |= m;
    else   r[i / 64u] &= ~m;
}

int dvs_bv_msb(const uint64_t *a, uint32_t width) {
    return dvs_bv_bit(a, width - 1);
}

/* Set bits [lo, hi) to one. */
static void _set_range(uint64_t *r, uint32_t lo, uint32_t hi) {
    while (lo < hi) {
        uint32_t wi = lo / 64u, b = lo % 64u;
        uint32_t n = hi - lo < 64u - b ? hi - lo : 64u - b;
        uint64_t m = n >= 64u ? ~0ull : ((1ull << n) - 1) << b;
        r[wi] |= m;
        lo += n;
    }
}

/* ---- comparison ------------------------------------------------------ */

int dvs_bv_eq(const uint64_t *a, const uint64_t *b, uint32_t width) {
    return memcmp(a, b, NW(width) * sizeof(uint64_t)) == 0;
}

int dvs_bv_ucmp(const uint64_t *a, const uint64_t *b, uint32_t width) {
    for (uint32_t i = NW(width); i-- > 0;) {
        if (a[i] != b[i]) return a[i] < b[i] ? -1 : 1;
    }
    return 0;
}

int dvs_bv_scmp(const uint64_t *a, const uint64_t *b, uint32_t width) {
    int sa = dvs_bv_msb(a, width), sb = dvs_bv_msb(b, width);
    if (sa != sb) return sa ? -1 : 1;
    return dvs_bv_ucmp(a, b, width);
}

/* ---- bitwise --------------------------------------------------------- */

void dvs_bv_not(uint64_t *r, const uint64_t *a, uint32_t width) {
    for (uint32_t i = 0; i < NW(width); i++) r[i] = ~a[i];
    dvs_bv_mask(r, width);
}

void dvs_bv_and(uint64_t *r, const uint64_t *a, const uint64_t *b, uint32_t width) {
    for (uint32_t i = 0; i < NW(width); i++) r[i] = a[i] & b[i];
}

void dvs_bv_or(uint64_t *r, const uint64_t *a, const uint64_t *b, uint32_t width) {
    for (uint32_t i = 0; i < NW(width); i++) r[i] = a[i] | b[i];
}

void dvs_bv_xor(uint64_t *r, const uint64_t *a, const uint64_t *b, uint32_t width) {
    for (uint32_t i = 0; i < NW(width); i++) r[i] = a[i] ^ b[i];
}

/* ---- arithmetic ------------------------------------------------------ */

void dvs_bv_add(uint64_t *r, const uint64_t *a, const uint64_t *b, uint32_t width) {
    if (width <= 64) { r[0] = (a[0] + b[0]) & _m64(width); return; }
#if DVS_BV_HAVE_INT128
    if (FAST128(width)) { _st128(r, _ld128(a, width) + _ld128(b, width), width); return; }
#endif
    uint64_t c = 0;
    for (uint32_t i = 0; i < NW(width); i++) {
        uint64_t ai = a[i], bi = b[i];
        uint64_t s = ai + c;
        uint64_t c1 = s < c;
        s += bi;
        c1 += s < bi;
        r[i] = s;
        c = c1;
    }
    dvs_bv_mask(r, width);
}

void dvs_bv_sub(uint64_t *r, const uint64_t *a, const uint64_t *b, uint32_t width) {
    if (width <= 64) { r[0] = (a[0] - b[0]) & _m64(width); return; }
#if DVS_BV_HAVE_INT128
    if (FAST128(width)) { _st128(r, _ld128(a, width) - _ld128(b, width), width); return; }
#endif
    uint64_t br = 0;
    for (uint32_t i = 0; i < NW(width); i++) {
        uint64_t ai = a[i], bi = b[i];
        uint64_t d = ai - bi;
        uint64_t b1 = ai < bi;
        b1 |= d < br;
        r[i] = d - br;
        br = b1;
    }
    dvs_bv_mask(r, width);
}

void dvs_bv_neg(uint64_t *r, const uint64_t *a, uint32_t width) {
    if (width <= 64) { r[0] = (0 - a[0]) & _m64(width); return; }
#if DVS_BV_HAVE_INT128
    if (FAST128(width)) { _st128(r, (u128)0 - _ld128(a, width), width); return; }
#endif
    uint64_t c = 1;
    for (uint32_t i = 0; i < NW(width); i++) {
        uint64_t t = ~a[i] + c;
        c = c && t == 0;
        r[i] = t;
    }
    dvs_bv_mask(r, width);
}

static inline void _mul64(uint64_t a, uint64_t b, uint64_t *lo, uint64_t *hi) {
#if DVS_BV_HAVE_INT128
    u128 p = (u128)a * b;
    *lo = (uint64_t)p;
    *hi = (uint64_t)(p >> 64);
#else
    uint64_t a0 = a & 0xFFFFFFFFu, a1 = a >> 32, b0 = b & 0xFFFFFFFFu, b1 = b >> 32;
    uint64_t p00 = a0 * b0, p01 = a0 * b1, p10 = a1 * b0, p11 = a1 * b1;
    uint64_t mid = (p00 >> 32) + (p01 & 0xFFFFFFFFu) + (p10 & 0xFFFFFFFFu);
    *lo = (mid << 32) | (p00 & 0xFFFFFFFFu);
    *hi = p11 + (p01 >> 32) + (p10 >> 32) + (mid >> 32);
#endif
}

void dvs_bv_mul(uint64_t *r, const uint64_t *a, const uint64_t *b, uint32_t width) {
    if (width <= 64) { r[0] = (a[0] * b[0]) & _m64(width); return; }
#if DVS_BV_HAVE_INT128
    if (FAST128(width)) { _st128(r, _ld128(a, width) * _ld128(b, width), width); return; }
#endif
    uint32_t n = NW(width);
    Scratch s;
    uint64_t *t = (r == a || r == b) ? _scratch(&s, n) : (s.p = s.buf, r);
    memset(t, 0, n * sizeof(uint64_t));
    for (uint32_t i = 0; i < n; i++) {
        uint64_t carry = 0;
        if (!a[i]) continue;
        for (uint32_t j = 0; i + j < n; j++) {
            uint64_t lo, hi;
            _mul64(a[i], b[j], &lo, &hi);
            uint64_t x = t[i + j] + lo;
            uint64_t c1 = x < lo;
            x += carry;
            c1 += x < carry;
            t[i + j] = x;
            carry = hi + c1;   /* fits: the column sum is below 2^128 */
        }
    }
    dvs_bv_mask(t, width);
    if (t != r) {
        memcpy(r, t, n * sizeof(uint64_t));
        _scratch_free(&s);
    }
}

/* General unsigned division into qq/rr (distinct from a and b). */
static void _udivrem_words(uint64_t *qq, uint64_t *rr, const uint64_t *a,
                           const uint64_t *b, uint32_t width) {
    uint32_t n = NW(width);
    memset(qq, 0, n * sizeof(uint64_t));
    memset(rr, 0, n * sizeof(uint64_t));
    if (dvs_bv_is_zero(b, width)) {
        dvs_bv_ones(qq, width);
        memcpy(rr, a, n * sizeof(uint64_t));
        return;
    }
#if DVS_BV_HAVE_INT128
    /* Single-word divisor: schoolbook short division by words. */
    {
        int one = 1;
        for (uint32_t i = 1; i < n; i++) if (b[i]) { one = 0; break; }
        if (one) {
            uint64_t d = b[0], rem = 0;
            for (uint32_t i = n; i-- > 0;) {
                u128 cur = ((u128)rem << 64) | a[i];
                qq[i] = (uint64_t)(cur / d);
                rem = (uint64_t)(cur % d);
            }
            rr[0] = rem;
            return;
        }
    }
#endif
    /* Bit-serial restoring division, starting at a's top set bit. */
    uint32_t top = n * 64u;
    while (top > 0 && !dvs_bv_bit(a, top - 1)) top--;
    for (uint32_t i = top; i-- > 0;) {
        /* rr = (rr << 1) | a[i], kept in width+1 bits via the shifted-out bit. */
        uint64_t out = (width % 64u) ? (rr[n - 1] >> ((width % 64u) - 1)) & 1u
                                     : rr[n - 1] >> 63;
        for (uint32_t k = n; k-- > 0;) {
            rr[k] <<= 1;
            if (k) rr[k] |= rr[k - 1] >> 63;
        }
        rr[0] |= (uint64_t)dvs_bv_bit(a, i);
        dvs_bv_mask(rr, width);
        if (out || dvs_bv_ucmp(rr, b, width) >= 0) {
            uint64_t br = 0;
            for (uint32_t k = 0; k < n; k++) {
                uint64_t d = rr[k] - b[k];
                uint64_t b1 = rr[k] < b[k];
                b1 |= d < br;
                rr[k] = d - br;
                br = b1;
            }
            dvs_bv_mask(rr, width);
            dvs_bv_set_bit(qq, i, 1);
        }
    }
}

void dvs_bv_udivrem(uint64_t *q, uint64_t *rem, const uint64_t *a,
                    const uint64_t *b, uint32_t width) {
    if (width <= 64) {
        uint64_t x = a[0], y = b[0];
        uint64_t qv = y ? x / y : _m64(width);
        uint64_t rv = y ? x % y : x;
        if (q) q[0] = qv;
        if (rem) rem[0] = rv;
        return;
    }
#if DVS_BV_HAVE_INT128
    if (FAST128(width)) {
        u128 x = _ld128(a, width), y = _ld128(b, width);
        u128 qv = y ? x / y : _mask128(~(u128)0, width);
        u128 rv = y ? x % y : x;
        if (q) _st128(q, qv, width);
        if (rem) _st128(rem, rv, width);
        return;
    }
#endif
    uint32_t n = NW(width);
    Scratch s;
    uint64_t *t = _scratch(&s, 2 * n);
    _udivrem_words(t, t + n, a, b, width);
    if (q) memcpy(q, t, n * sizeof(uint64_t));
    if (rem) memcpy(rem, t + n, n * sizeof(uint64_t));
    _scratch_free(&s);
}

void dvs_bv_udiv(uint64_t *r, const uint64_t *a, const uint64_t *b, uint32_t width) {
    dvs_bv_udivrem(r, NULL, a, b, width);
}

void dvs_bv_urem(uint64_t *r, const uint64_t *a, const uint64_t *b, uint32_t width) {
    dvs_bv_udivrem(NULL, r, a, b, width);
}

/* kind: 0 sdiv, 1 srem, 2 smod (SMT-LIB definitions). */
static void _sdivop(uint64_t *r, const uint64_t *a, const uint64_t *b,
                    uint32_t width, int kind) {
    int sa = dvs_bv_msb(a, width), sb = dvs_bv_msb(b, width);
    uint32_t n = NW(width);
    Scratch s;
    uint64_t *A = _scratch(&s, 3 * n), *B = A + n, *U = B + n;
    if (sa) dvs_bv_neg(A, a, width); else memcpy(A, a, n * sizeof(uint64_t));
    if (sb) dvs_bv_neg(B, b, width); else memcpy(B, b, n * sizeof(uint64_t));
    if (kind == 0) {
        dvs_bv_udivrem(U, NULL, A, B, width);
        if (sa ^ sb) dvs_bv_neg(U, U, width);
        memcpy(r, U, n * sizeof(uint64_t));
    } else if (kind == 1) {
        dvs_bv_udivrem(NULL, U, A, B, width);
        if (sa) dvs_bv_neg(U, U, width);
        memcpy(r, U, n * sizeof(uint64_t));
    } else {
        dvs_bv_udivrem(NULL, U, A, B, width);
        if (dvs_bv_is_zero(U, width) || (!sa && !sb)) {
            memcpy(r, U, n * sizeof(uint64_t));
        } else if (sa && !sb) {
            dvs_bv_neg(U, U, width);
            dvs_bv_add(r, U, b, width);
        } else if (!sa && sb) {
            dvs_bv_add(r, U, b, width);
        } else {
            dvs_bv_neg(r, U, width);
        }
    }
    _scratch_free(&s);
}

void dvs_bv_sdiv(uint64_t *r, const uint64_t *a, const uint64_t *b, uint32_t width) {
    _sdivop(r, a, b, width, 0);
}

void dvs_bv_srem(uint64_t *r, const uint64_t *a, const uint64_t *b, uint32_t width) {
    _sdivop(r, a, b, width, 1);
}

void dvs_bv_smod(uint64_t *r, const uint64_t *a, const uint64_t *b, uint32_t width) {
    _sdivop(r, a, b, width, 2);
}

/* ---- shifts ---------------------------------------------------------- */

void dvs_bv_shl(uint64_t *r, const uint64_t *a, uint32_t s, uint32_t width) {
    if (s >= width) { dvs_bv_zero(r, width); return; }
    if (width <= 64) { r[0] = (a[0] << s) & _m64(width); return; }
#if DVS_BV_HAVE_INT128
    if (FAST128(width)) { _st128(r, _ld128(a, width) << s, width); return; }
#endif
    uint32_t n = NW(width), ws = s / 64u, bs = s % 64u;
    for (uint32_t i = n; i-- > 0;) {
        uint64_t v = 0;
        if (i >= ws) {
            uint32_t src = i - ws;
            v = a[src] << bs;
            if (bs && src > 0) v |= a[src - 1] >> (64u - bs);
        }
        r[i] = v;
    }
    dvs_bv_mask(r, width);
}

void dvs_bv_lshr(uint64_t *r, const uint64_t *a, uint32_t s, uint32_t width) {
    if (s >= width) { dvs_bv_zero(r, width); return; }
    if (width <= 64) { r[0] = a[0] >> s; return; }
#if DVS_BV_HAVE_INT128
    if (FAST128(width)) { _st128(r, _ld128(a, width) >> s, width); return; }
#endif
    uint32_t n = NW(width), ws = s / 64u, bs = s % 64u;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t src = i + ws;
        uint64_t v = 0;
        if (src < n) {
            v = a[src] >> bs;
            if (bs && src + 1 < n) v |= a[src + 1] << (64u - bs);
        }
        r[i] = v;
    }
}

void dvs_bv_ashr(uint64_t *r, const uint64_t *a, uint32_t s, uint32_t width) {
    int neg = dvs_bv_msb(a, width);
    if (s >= width) {
        if (neg) dvs_bv_ones(r, width); else dvs_bv_zero(r, width);
        return;
    }
#if DVS_BV_HAVE_INT128
    if (FAST128(width)) {
        _st128(r, (u128)(_sx128(_ld128(a, width), width) >> s), width);
        return;
    }
#endif
    dvs_bv_lshr(r, a, s, width);
    if (neg) _set_range(r, width - s, width);
}

uint32_t dvs_bv_shamt(const uint64_t *b, uint32_t bwidth, uint32_t width) {
    for (uint32_t i = 1; i < NW(bwidth); i++) if (b[i]) return width;
    return b[0] >= width ? width : (uint32_t)b[0];
}

/* ---- width changes --------------------------------------------------- */

void dvs_bv_extract(uint64_t *r, const uint64_t *a, uint32_t aw,
                    uint32_t hi, uint32_t lo) {
    uint32_t rw = hi - lo + 1, na = NW(aw), ws = lo / 64u, bs = lo % 64u;
    for (uint32_t i = 0; i < NW(rw); i++) {
        uint32_t src = i + ws;
        uint64_t v = a[src] >> bs;
        if (bs && src + 1 < na) v |= a[src + 1] << (64u - bs);
        r[i] = v;
    }
    dvs_bv_mask(r, rw);
}

void dvs_bv_concat(uint64_t *r, const uint64_t *hi, uint32_t hw,
                   const uint64_t *lo, uint32_t lw) {
    uint32_t rw = hw + lw, nr = NW(rw), nl = NW(lw);
    uint32_t ws = lw / 64u, bs = lw % 64u;
    if (r != lo) memcpy(r, lo, nl * sizeof(uint64_t));
    for (uint32_t i = nl; i < nr; i++) r[i] = 0;
    for (uint32_t j = 0; j < NW(hw); j++) {
        r[ws + j] |= hi[j] << bs;
        if (bs && ws + j + 1 < nr) r[ws + j + 1] |= hi[j] >> (64u - bs);
    }
}

void dvs_bv_zext(uint64_t *r, uint32_t rw, const uint64_t *a, uint32_t aw) {
    uint32_t na = NW(aw);
    if (r != a) memmove(r, a, na * sizeof(uint64_t));
    for (uint32_t i = na; i < NW(rw); i++) r[i] = 0;
}

void dvs_bv_sext(uint64_t *r, uint32_t rw, const uint64_t *a, uint32_t aw) {
    int neg = dvs_bv_msb(a, aw);
    dvs_bv_zext(r, rw, a, aw);
    if (neg) _set_range(r, aw, rw);
}

/* ---- hex text -------------------------------------------------------- */

char *dvs_bv_to_hex(char *buf, const uint64_t *a, uint32_t width) {
    static const char digits[] = "0123456789abcdef";
    uint32_t nd = (width + 3u) / 4u;
    for (uint32_t d = 0; d < nd; d++) {
        uint32_t bit = d * 4u;
        buf[nd - 1 - d] = digits[(a[bit / 64u] >> (bit % 64u)) & 15u];
    }
    buf[nd] = '\0';
    return buf;
}

int dvs_bv_from_hex(uint64_t *r, uint32_t width, const char *s) {
    size_t len = strlen(s);
    if (len == 0) return 0;
    uint32_t n = NW(width);
    dvs_bv_zero(r, width);
    for (size_t k = 0; k < len; k++) {
        char c = s[len - 1 - k];
        uint64_t v;
        if (c >= '0' && c <= '9') v = (uint64_t)(c - '0');
        else if (c >= 'a' && c <= 'f') v = (uint64_t)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') v = (uint64_t)(c - 'A' + 10);
        else return 0;
        uint64_t bit = (uint64_t)k * 4u;
        if (bit < (uint64_t)n * 64u) r[bit / 64u] |= v << (bit % 64u);
    }
    dvs_bv_mask(r, width);
    return 1;
}
