/* A comparison a signed variable's range decides (`x >= -128` for 8 bits)
 * compiles to a constant guard. Reifying
 * `x >= -128` as NOT(x <= -129) needs a constant no 8-bit value holds, so the
 * constraint was left uncompiled; with a dist, which needs CDCL, the call
 * failed. Verilator writes `x dist {[-128:-1] :/ 1, [5:6] :/ 1}` this way. */
#include <stdio.h>
#include <stdint.h>
#include <string.h>

#include "dv_solve.h"

static int failures = 0;
#define CHECK(c) do { if (!(c)) { \
    fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #c); \
    failures++; } } while (0)

static dvs_builder_t *B;

static dvs_expr_t c8(int64_t v) { return dvs_builder_expr_const_sized(B, v, 1, 8); }
static dvs_expr_t bin(dvs_binop_t op, dvs_expr_t l, dvs_expr_t r) {
    return dvs_builder_expr_binary(B, op, l, r);
}
/* lo <= x && x <= hi, with x's bounds written out as a dist range does */
static dvs_expr_t in(int64_t lo, int64_t hi) {
    dvs_expr_t x = dvs_builder_expr_var(B, 0);
    return bin(DVS_BIN_AND, bin(DVS_BIN_GTE, x, c8(lo)), bin(DVS_BIN_LTE, x, c8(hi)));
}

int main(void) {
    for (int i = 0; i < 20; i++) {
        /* (-128 <= x <= -1) || (5 <= x <= 6), as Verilator writes a dist's values */
        B = dvs_builder_create(0, NULL);
        dvs_builder_set_explicit(B);
        dvs_builder_add_var(B, 0, 8, 1, -128, 127);
        dvs_builder_add_constraint(B, bin(DVS_BIN_OR, in(-128, -1), in(5, 6)));
        dvs_dist_entry_t e[2];
        memset(e, 0, sizeof e);
        e[0].lo = -128; e[0].hi = -1; e[0].weight = 1;
        e[1].lo = 5; e[1].hi = 6; e[1].weight = 1;
        dvs_builder_add_dist(B, 0, 2, e);
        size_t sz = 0;
        dvs_problem_t *p = dvs_builder_finalize(B, &sz);
        dvs_handle_t *h = p ? dvs_handle_new(p, sz) : NULL;
        if (p) dvs_builder_free_problem(B, p, sz);
        dvs_builder_destroy(B);
        CHECK(h);
        if (!h) break;
        int8_t v = 0;
        dvs_ref_t r;
        memset(&r, 0, sizeof r);
        r.addr = &v;
        r.width = 8;
        r.layout = DVS_REF_SCALAR;
        CHECK(dvs_randomize(h, &r, NULL, (uint64_t)i + 1) == DVS_RANDOMIZE_OK);
        CHECK(v < 0 || v == 5 || v == 6);
        dvs_handle_free(h);
    }
    if (failures) fprintf(stderr, "test_signed_fold: %d failure(s)\n", failures);
    else printf("test_signed_fold: OK\n");
    return failures ? 1 : 0;
}
