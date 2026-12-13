/*
 * dvs_bv_driver: line-oriented front end to the dvs_bv kernels, used by
 * tests/unit/test_dvs_bv_diff.py to check them against Python integers.
 *
 * One command per input line, one result line per command:
 *   <binop> <w> <hexA> <hexB>      add sub mul udiv urem sdiv srem smod
 *                                  and or xor        -> hex (w bits)
 *   <cmp>   <w> <hexA> <hexB>      eq ucmp scmp      -> decimal -1/0/1
 *   <unop>  <w> <hexA>             not neg           -> hex (w bits)
 *   <shift> <w> <hexA> <decS>      shl lshr ashr     -> hex (w bits)
 *   shamt   <bw> <w> <hexB>        -> decimal
 *   extract <aw> <hi> <lo> <hexA>  -> hex (hi-lo+1 bits)
 *   concat  <hw> <lw> <hexHi> <hexLo> -> hex (hw+lw bits)
 *   zext|sext <aw> <rw> <hexA>     -> hex (rw bits)
 *   hex     <w> <hexA>             -> hex (round trip)
 * A bad line prints "ERR". Widths up to DRV_MAXW bits.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dvs_bv.h"

#define DRV_MAXW 4096u
#define DRV_WORDS (DRV_MAXW / 64u)

static uint64_t A[DRV_WORDS], B[DRV_WORDS], R[DRV_WORDS];
static char hexbuf[DRV_MAXW / 4 + 2];

static int okw(unsigned long w) { return w >= 1 && w <= DRV_MAXW; }

static void put_hex(const uint64_t *r, uint32_t w)
{
    puts(dvs_bv_to_hex(hexbuf, r, w));
}

static int run(char *line)
{
    char op[16];
    static char sa[DRV_MAXW], sb[DRV_MAXW];
    unsigned long w, x, y;
    int n;

    if (sscanf(line, "%15s%n", op, &n) != 1)
        return 0;
    line += n;
    memset(A, 0, sizeof A);
    memset(B, 0, sizeof B);
    memset(R, 0xA5, sizeof R);   /* catch kernels that leave words unset */

#define BIN(name, fn)                                                       \
    if (!strcmp(op, name)) {                                                \
        if (sscanf(line, "%lu %4095s %4095s", &w, sa, sb) != 3 || !okw(w)) \
            return 0;                                                       \
        if (!dvs_bv_from_hex(A, w, sa) || !dvs_bv_from_hex(B, w, sb))       \
            return 0;                                                       \
        fn(R, A, B, (uint32_t)w);                                           \
        put_hex(R, w);                                                      \
        return 1;                                                           \
    }
    BIN("add", dvs_bv_add) BIN("sub", dvs_bv_sub) BIN("mul", dvs_bv_mul)
    BIN("udiv", dvs_bv_udiv) BIN("urem", dvs_bv_urem)
    BIN("sdiv", dvs_bv_sdiv) BIN("srem", dvs_bv_srem) BIN("smod", dvs_bv_smod)
    BIN("and", dvs_bv_and) BIN("or", dvs_bv_or) BIN("xor", dvs_bv_xor)
#undef BIN

#define CMP(name, fn)                                                       \
    if (!strcmp(op, name)) {                                                \
        if (sscanf(line, "%lu %4095s %4095s", &w, sa, sb) != 3 || !okw(w)) \
            return 0;                                                       \
        if (!dvs_bv_from_hex(A, w, sa) || !dvs_bv_from_hex(B, w, sb))       \
            return 0;                                                       \
        printf("%d\n", fn(A, B, (uint32_t)w));                              \
        return 1;                                                           \
    }
    CMP("eq", dvs_bv_eq) CMP("ucmp", dvs_bv_ucmp) CMP("scmp", dvs_bv_scmp)
#undef CMP

#define UN(name, fn)                                                        \
    if (!strcmp(op, name)) {                                                \
        if (sscanf(line, "%lu %4095s", &w, sa) != 2 || !okw(w)              \
            || !dvs_bv_from_hex(A, w, sa))                                  \
            return 0;                                                       \
        fn(R, A, (uint32_t)w);                                              \
        put_hex(R, w);                                                      \
        return 1;                                                           \
    }
    UN("not", dvs_bv_not) UN("neg", dvs_bv_neg)
    UN("hex", dvs_bv_copy)
#undef UN

#define SH(name, fn)                                                        \
    if (!strcmp(op, name)) {                                                \
        if (sscanf(line, "%lu %4095s %lu", &w, sa, &x) != 3 || !okw(w)      \
            || x > 0xffffffffUL || !dvs_bv_from_hex(A, w, sa))              \
            return 0;                                                       \
        fn(R, A, (uint32_t)x, (uint32_t)w);                                 \
        put_hex(R, w);                                                      \
        return 1;                                                           \
    }
    SH("shl", dvs_bv_shl) SH("lshr", dvs_bv_lshr) SH("ashr", dvs_bv_ashr)
#undef SH

    if (!strcmp(op, "shamt")) {
        if (sscanf(line, "%lu %lu %4095s", &x, &w, sb) != 3 || !okw(x)
            || !okw(w) || !dvs_bv_from_hex(B, x, sb))
            return 0;
        printf("%u\n", dvs_bv_shamt(B, (uint32_t)x, (uint32_t)w));
        return 1;
    }
    if (!strcmp(op, "extract")) {
        if (sscanf(line, "%lu %lu %lu %4095s", &w, &x, &y, sa) != 4
            || !okw(w) || x >= w || y > x || !dvs_bv_from_hex(A, w, sa))
            return 0;
        dvs_bv_extract(R, A, (uint32_t)w, (uint32_t)x, (uint32_t)y);
        put_hex(R, (uint32_t)(x - y + 1));
        return 1;
    }
    if (!strcmp(op, "concat")) {
        if (sscanf(line, "%lu %lu %4095s %4095s", &x, &y, sa, sb) != 4
            || !okw(x) || !okw(y) || !okw(x + y)
            || !dvs_bv_from_hex(A, x, sa) || !dvs_bv_from_hex(B, y, sb))
            return 0;
        dvs_bv_concat(R, A, (uint32_t)x, B, (uint32_t)y);
        put_hex(R, (uint32_t)(x + y));
        return 1;
    }
    if (!strcmp(op, "zext") || !strcmp(op, "sext")) {
        if (sscanf(line, "%lu %lu %4095s", &w, &x, sa) != 3 || !okw(w)
            || !okw(x) || x < w || !dvs_bv_from_hex(A, w, sa))
            return 0;
        if (op[0] == 'z')
            dvs_bv_zext(R, (uint32_t)x, A, (uint32_t)w);
        else
            dvs_bv_sext(R, (uint32_t)x, A, (uint32_t)w);
        put_hex(R, (uint32_t)x);
        return 1;
    }
    return 0;
}

int main(void)
{
    static char line[3 * DRV_MAXW];
    while (fgets(line, sizeof line, stdin)) {
        if (!run(line))
            puts("ERR");
    }
    return 0;
}
