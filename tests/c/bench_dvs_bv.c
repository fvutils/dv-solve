/*
 * bench_dvs_bv: ns/op of the dvs_bv kernels at a few widths, next to the
 * limb loops smt2_eval.c used before it switched to dvs_bv (copied here,
 * on plain arrays, as "old"). Build with and without DVS_NO_INT128.
 *
 *   bench_dvs_bv [iters]     (default 200000 per op and width)
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "dvs_bv.h"

#define MAXW 1024u
#define NW(w) (((w) + 63u) / 64u)

/* ---- old smt2_eval.c loops (pre-dvs_bv), adapted to arrays ------------- */
static void o_mask(uint64_t *r, uint32_t w) {
    uint32_t k = w % 64u;
    if (k) r[NW(w) - 1] &= (~0ull) >> (64u - k);
}
static int o_bit(const uint64_t *a, uint32_t i) { return (int)((a[i / 64u] >> (i % 64u)) & 1u); }
static void o_set(uint64_t *a, uint32_t i) { a[i / 64u] |= 1ull << (i % 64u); }
static int o_ucmp(const uint64_t *a, const uint64_t *b, uint32_t w) {
    for (uint32_t i = NW(w); i-- > 0;)
        if (a[i] != b[i]) return a[i] < b[i] ? -1 : 1;
    return 0;
}
static void o_add(uint64_t *r, const uint64_t *a, const uint64_t *b, uint32_t w) {
    uint64_t c = 0;
    for (uint32_t i = 0; i < NW(w); i++) {
        uint64_t s = a[i] + c, c1 = s < c;
        s += b[i];
        c1 += s < b[i];
        r[i] = s;
        c = c1;
    }
    o_mask(r, w);
}
static void o_mul64(uint64_t a, uint64_t b, uint64_t *lo, uint64_t *hi) {
    uint64_t a0 = a & 0xFFFFFFFFu, a1 = a >> 32, b0 = b & 0xFFFFFFFFu, b1 = b >> 32;
    uint64_t p00 = a0 * b0, p01 = a0 * b1, p10 = a1 * b0, p11 = a1 * b1;
    uint64_t mid = (p00 >> 32) + (p01 & 0xFFFFFFFFu) + (p10 & 0xFFFFFFFFu);
    *lo = (mid << 32) | (p00 & 0xFFFFFFFFu);
    *hi = p11 + (p01 >> 32) + (p10 >> 32) + (mid >> 32);
}
static void o_mul(uint64_t *r, const uint64_t *a, const uint64_t *b, uint32_t w) {
    uint32_t n = NW(w);
    memset(r, 0, n * 8);
    for (uint32_t i = 0; i < n; i++) {
        uint64_t carry = 0;
        if (!a[i]) continue;
        for (uint32_t j = 0; i + j < n; j++) {
            uint64_t lo, hi;
            o_mul64(a[i], b[j], &lo, &hi);
            uint64_t t = r[i + j] + lo, c1 = t < lo;
            t += carry;
            c1 += t < carry;
            r[i + j] = t;
            carry = hi + c1;
        }
    }
    o_mask(r, w);
}
static void o_udivrem(uint64_t *qq, uint64_t *r, const uint64_t *a, const uint64_t *b, uint32_t w) {
    uint32_t n = NW(w);
    memset(qq, 0, n * 8);
    memset(r, 0, n * 8);
    for (uint32_t i = w; i-- > 0;) {
        uint64_t out = r[n - 1] >> 63;
        if (w % 64u) out = (r[n - 1] >> ((w % 64u) - 1)) & 1u;
        for (uint32_t k = n; k-- > 0;) {
            r[k] <<= 1;
            if (k) r[k] |= r[k - 1] >> 63;
        }
        r[0] |= (uint64_t)o_bit(a, i);
        o_mask(r, w);
        if (out || o_ucmp(r, b, w) >= 0) {
            uint64_t br = 0;
            for (uint32_t k = 0; k < n; k++) {
                uint64_t d = r[k] - b[k], b1 = r[k] < b[k], d2 = d - br;
                b1 |= d < br;
                r[k] = d2;
                br = b1;
            }
            o_mask(r, w);
            o_set(qq, i);
        }
    }
}
static void o_shl(uint64_t *r, const uint64_t *a, uint32_t s, uint32_t w) {
    memset(r, 0, NW(w) * 8);
    for (uint32_t i = 0; i < w; i++)
        if (i >= s && o_bit(a, i - s)) o_set(r, i);
}

/* ---- harness ------------------------------------------------------------ */
static uint64_t A[MAXW / 64], B[MAXW / 64], Bs[MAXW / 64], R[MAXW / 64], Q[MAXW / 64];
static volatile uint64_t sink;

static double now_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec * 1e9 + (double)t.tv_nsec;
}

static uint64_t rnd(void) {
    static uint64_t x = 0x9E3779B97F4A7C15ull;
    x ^= x << 13; x ^= x >> 7; x ^= x << 17;
    return x;
}

enum { ADD, MUL, UDIV, UDIV1, SHL, NOPS };
static const char *names[NOPS] = {"add", "mul", "udiv", "udiv/1w", "shl"};

static double run(int op, int old, uint32_t w, long iters) {
    double t0 = now_ns();
    for (long i = 0; i < iters; i++) {
        A[0] ^= (uint64_t)i;              /* vary input; result feeds sink */
        switch (op) {
        case ADD:  old ? o_add(R, A, B, w) : dvs_bv_add(R, A, B, w); break;
        case MUL:  old ? o_mul(R, A, B, w) : dvs_bv_mul(R, A, B, w); break;
        case UDIV: old ? o_udivrem(Q, R, A, B, w) : dvs_bv_udivrem(Q, R, A, B, w); break;
        case UDIV1: old ? o_udivrem(Q, R, A, Bs, w) : dvs_bv_udivrem(Q, R, A, Bs, w); break;
        case SHL:  old ? o_shl(R, A, 13, w) : dvs_bv_shl(R, A, 13, w); break;
        }
        sink += R[0];
    }
    return (now_ns() - t0) / (double)iters;
}

int main(int argc, char **argv) {
    long iters = argc > 1 ? atol(argv[1]) : 200000;
    static const uint32_t widths[] = {65, 128, 256, 1024};
#if DVS_BV_HAVE_INT128
    const char *mode = "int128";
#else
    const char *mode = "noint128";
#endif
    printf("# bench_dvs_bv (%s), ns/op, %ld iters\n", mode, iters);
    printf("%-8s %6s %10s %10s %8s\n", "op", "width", "old", "dvs_bv", "speedup");
    for (int op = 0; op < NOPS; op++) {
        for (unsigned k = 0; k < sizeof widths / sizeof widths[0]; k++) {
            uint32_t w = widths[k];
            for (uint32_t i = 0; i < NW(w); i++) { A[i] = rnd(); B[i] = rnd(); Bs[i] = 0; }
            dvs_bv_mask(A, w);
            B[NW(w) - 1] = 0;                 /* divisor a bit narrower than a */
            if (NW(w) == 1) B[0] = rnd() >> 8;
            dvs_bv_mask(B, w);
            Bs[0] = rnd() | 1;                /* one-word divisor */
            dvs_bv_mask(Bs, w);
            long it = (op == UDIV || op == UDIV1) ? iters / 8 : iters;
            double o = run(op, 1, w, it), d = run(op, 0, w, it);
            printf("%-8s %6u %10.1f %10.1f %7.1fx\n", names[op], w, o, d, o / d);
        }
    }
    return 0;
}
