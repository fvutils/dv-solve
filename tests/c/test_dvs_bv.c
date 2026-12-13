/* Smoke test for dvs_bv: known values at narrow, 128-bit and multi-word
 * widths, plus a division identity check. The randomized differential test
 * against Python ints lives in tests/unit (item 2.2). */
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "dvs_bv.h"

static int failures = 0;
#define CHECK(c, msg) do { if (!(c)) { fprintf(stderr,"FAIL %s\n",msg); failures++; } else printf("PASS %s\n",msg); } while(0)

#define MAXW 32
typedef uint64_t V[MAXW];

static void hx(uint64_t *r, uint32_t w, const char *s) {
    if (!dvs_bv_from_hex(r, w, s)) { fprintf(stderr, "bad hex %s\n", s); exit(2); }
}

static int is_hex(const uint64_t *a, uint32_t w, const char *s) {
    V e;
    char buf[MAXW * 16 + 1], ebuf[MAXW * 16 + 1];
    hx(e, w, s);
    if (dvs_bv_eq(a, e, w)) return 1;
    fprintf(stderr, "  got %s want %s\n", dvs_bv_to_hex(buf, a, w), dvs_bv_to_hex(ebuf, e, w));
    return 0;
}

static void test_hex(void) {
    V a;
    char buf[64];
    hx(a, 72, "ABcdef0123456789ff");
    CHECK(strcmp(dvs_bv_to_hex(buf, a, 72), "abcdef0123456789ff") == 0, "hex roundtrip 72");
    hx(a, 5, "ff");
    CHECK(strcmp(dvs_bv_to_hex(buf, a, 5), "1f") == 0, "hex truncates to width");
    CHECK(!dvs_bv_from_hex(a, 8, "1g"), "hex rejects bad digit");
    CHECK(!dvs_bv_from_hex(a, 8, ""), "hex rejects empty");
}

static void test_add_sub_neg(void) {
    V a, b, r;
    hx(a, 200, "ffffffffffffffffffffffffffffffffffffffffffffffffff");
    dvs_bv_from_u64(b, 200, 1);
    dvs_bv_add(r, a, b, 200);
    CHECK(dvs_bv_is_zero(r, 200), "add wraps at 200");
    dvs_bv_sub(r, r, b, 200);
    CHECK(dvs_bv_eq(r, a, 200), "sub borrows at 200 (aliased)");
    hx(a, 65, "ffffffffffffffff");
    dvs_bv_add(r, a, b, 65);
    CHECK(is_hex(r, 65, "10000000000000000"), "add carries into word 1 at 65");
    dvs_bv_neg(r, b, 129);
    CHECK(is_hex(r, 129, "1ffffffffffffffffffffffffffffffff"), "neg 1 at 129");
    dvs_bv_from_u64(a, 7, 100);
    dvs_bv_from_u64(b, 7, 50);
    dvs_bv_add(r, a, b, 7);
    CHECK(dvs_bv_to_u64(r, 7) == 22, "add wraps at 7");
}

static void test_mul(void) {
    V a, b, r;
    hx(a, 128, "10000000000000001");
    hx(b, 128, "ffffffffffffffff");
    dvs_bv_mul(r, a, b, 128);
    CHECK(is_hex(r, 128, "ffffffffffffffffffffffffffffffff"), "mul 128");
    hx(a, 256, "100000000000000000000000000000001");
    hx(b, 256, "ffffffffffffffffffffffffffffffff");
    dvs_bv_mul(r, a, b, 256);
    CHECK(is_hex(r, 256, "ffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff"), "mul 256");
    dvs_bv_mul(a, a, b, 200);   /* aliased; truncated to 200 bits */
    CHECK(is_hex(a, 200, "ffffffffffffffffffffffffffffffffffffffffffffffffff"), "mul 200 aliased");
}

static void test_div(void) {
    V a, b, q, r, t;
    hx(a, 65, "10000000000000000");
    dvs_bv_from_u64(b, 65, 3);
    dvs_bv_udivrem(q, r, a, b, 65);
    CHECK(is_hex(q, 65, "5555555555555555") && dvs_bv_to_u64(r, 65) == 1, "udivrem 2^64/3 at 65");
    dvs_bv_zero(b, 300);
    hx(a, 300, "123456789abcdef");
    dvs_bv_udivrem(q, r, a, b, 300);
    CHECK(dvs_bv_msb(q, 300) && dvs_bv_eq(r, a, 300), "udivrem by zero at 300");
    /* q*b + r == a and r < b for a multi-word divisor. */
    hx(a, 300, "fedcba98765432100123456789abcdef0011223344556677889900aabbccddeeff13579");
    hx(b, 300, "1000000000000000000000000000000000003");
    dvs_bv_udivrem(q, r, a, b, 300);
    dvs_bv_mul(t, q, b, 300);
    dvs_bv_add(t, t, r, 300);
    CHECK(dvs_bv_eq(t, a, 300) && dvs_bv_ucmp(r, b, 300) < 0, "udivrem identity 300");
    /* Signed: -7 op 2 at 129 (and at 8). */
    uint32_t ws[2] = {8, 129};
    for (int k = 0; k < 2; k++) {
        uint32_t w = ws[k];
        V m7, two, m1, m3, one;
        char msg[64];
        dvs_bv_from_u64(m7, w, 7); dvs_bv_neg(m7, m7, w);
        dvs_bv_from_u64(two, w, 2);
        dvs_bv_from_u64(one, w, 1);
        dvs_bv_neg(m1, one, w);
        dvs_bv_from_u64(m3, w, 3); dvs_bv_neg(m3, m3, w);
        dvs_bv_sdiv(r, m7, two, w);
        snprintf(msg, sizeof msg, "sdiv -7/2 = -3 at %u", w);
        CHECK(dvs_bv_eq(r, m3, w), msg);
        dvs_bv_srem(r, m7, two, w);
        snprintf(msg, sizeof msg, "srem -7%%2 = -1 at %u", w);
        CHECK(dvs_bv_eq(r, m1, w), msg);
        dvs_bv_smod(r, m7, two, w);
        snprintf(msg, sizeof msg, "smod -7 mod 2 = 1 at %u", w);
        CHECK(dvs_bv_eq(r, one, w), msg);
        dvs_bv_zero(t, w);
        dvs_bv_sdiv(r, m7, t, w);
        snprintf(msg, sizeof msg, "sdiv -7/0 = 1 at %u", w);
        CHECK(dvs_bv_eq(r, one, w), msg);
        CHECK(dvs_bv_scmp(m7, two, w) < 0 && dvs_bv_ucmp(m7, two, w) > 0, "scmp/ucmp sign");
    }
}

static void test_shifts(void) {
    V a, r;
    dvs_bv_from_u64(a, 200, 1);
    dvs_bv_shl(r, a, 150, 200);
    CHECK(dvs_bv_bit(r, 150) && !dvs_bv_bit(r, 0), "shl 150 at 200");
    dvs_bv_lshr(r, r, 150, 200);
    CHECK(dvs_bv_eq(r, a, 200), "lshr 150 at 200 (aliased)");
    hx(a, 200, "80000000000000000000000000000000000000000000000000");
    dvs_bv_ashr(r, a, 130, 200);
    CHECK(is_hex(r, 200, "ffffffffffffffffffffffffffffffffe00000000000000000"), "ashr 130 at 200");
    dvs_bv_ashr(r, a, 300, 200);
    CHECK(is_hex(r, 200, "ffffffffffffffffffffffffffffffffffffffffffffffffff"), "ashr saturates");
    hx(a, 100, "80000000000000000000000ff");
    dvs_bv_ashr(r, a, 4, 100);
    CHECK(is_hex(r, 100, "f80000000000000000000000f"), "ashr 4 at 100");
    dvs_bv_from_u64(a, 200, 7);
    CHECK(dvs_bv_shamt(a, 200, 5) == 5 && dvs_bv_shamt(a, 200, 9) == 7, "shamt saturates");
}

static void test_width_changes(void) {
    V a, b, r;
    hx(a, 200, "abcdef0123456789abcdef0123456789abcdef0123456789ab");
    dvs_bv_extract(r, a, 200, 135, 4);
    CHECK(is_hex(r, 132, "abcdef0123456789abcdef0123456789a"), "extract [135:4] of 200");
    /* Split and rejoin: concat(a[199:77], a[76:0]) == a. */
    V hi, lo;
    dvs_bv_extract(hi, a, 200, 199, 77);
    dvs_bv_extract(lo, a, 200, 76, 0);
    dvs_bv_concat(r, hi, 123, lo, 77);
    CHECK(dvs_bv_eq(r, a, 200), "extract/concat roundtrip 123+77");
    dvs_bv_extract(hi, a, 200, 199, 128);
    dvs_bv_extract(lo, a, 200, 127, 0);
    dvs_bv_concat(lo, hi, 72, lo, 128);   /* aliased lo */
    CHECK(dvs_bv_eq(lo, a, 200), "extract/concat roundtrip 72+128 (aliased)");
    hx(b, 70, "200000000000000001");
    dvs_bv_sext(r, 200, b, 70);
    CHECK(is_hex(r, 200, "ffffffffffffffffffffffffffffffffe00000000000000001"), "sext 70->200");
    dvs_bv_zext(r, 200, b, 70);
    CHECK(is_hex(r, 200, "200000000000000001"), "zext 70->200");
}

static void test_dvsbv_header(void) {
    DvsBv small;
    dvs_bv_init(&small, 64);
    uint64_t *w = small.w;
    dvs_bv_from_u64(w, 64, 42);
    CHECK(sizeof(DvsBv) == 16 && small.w[0] == 42, "DvsBv 16 bytes, holds 64 bits");
    DvsBv *big = (DvsBv *)malloc(DVS_BV_SIZEOF(1024));
    dvs_bv_init(big, 1024);
    uint64_t *bw = big->w;
    dvs_bv_ones(bw, 1024);
    CHECK(DVS_BV_SIZEOF(1024) == 8 + 16 * 8 && bw[15] == ~0ull, "DvsBv heap 1024");
    free(big);
}

int main(void) {
    printf("dvs_bv: int128 fast paths %s\n", DVS_BV_HAVE_INT128 ? "on" : "off");
    test_hex();
    test_add_sub_neg();
    test_mul();
    test_div();
    test_shifts();
    test_width_changes();
    test_dvsbv_header();
    if (failures) { fprintf(stderr, "%d failures\n", failures); return 1; }
    printf("all passed\n");
    return 0;
}
