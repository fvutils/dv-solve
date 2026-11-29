/*
 * test_signed_slice.c -- the whole of a signed value read unsigned,
 * `([:] x 31 0)` over an s32 x, on CDCL (a STATE variable or an array keeps a
 * problem there). Its bounds pass to x both ways, so `([:] x 31 0) <= 50`
 * narrows x to [0, 50] at once. Before, the slice passed bounds only for a
 * non-negative x, x was drawn over its whole range, and most calls timed out:
 * `q.sum() with (item + item.index) <= 50` over `rand int q[]`, as Verilator
 * writes it, failed about 4 calls in 5.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dvs_builder.h"
#include "dv_solve.h"

static int g_fail, g_checks;

#define CHECK(c, what) do { g_checks++; if (!(c)) { g_fail++; \
    fprintf(stderr, "%s:%d: FAIL: %s\n", __FILE__, __LINE__, what); } } while (0)

static dvs_handle_t *parse(const char *text) {
    dvs_builder_t *b = dvs_builder_create(0, NULL);
    size_t size = 0;
    char why[256] = "";
    dvs_problem_t *p = dvs_problem_parse_text(b, text, strlen(text), &size, NULL, why,
                                              sizeof why);
    if (!p) fprintf(stderr, "parse: %s\n", why);
    dvs_handle_t *h = p ? dvs_handle_new(p, size) : NULL;
    if (p) dvs_builder_free_problem(b, p, size);
    dvs_builder_destroy(b);
    return h;
}

/* A scalar: each x drawn has its unsigned view in [lo, hi]. */
static void check_scalar(const char *what, const char *cons, uint32_t lo, uint32_t hi) {
    char text[512];
    snprintf(text, sizeof text,
             "(dvs 1 (flags explicit) (var s u1 state) (var x s32) (hard %s))", cons);
    dvs_handle_t *h = parse(text);
    CHECK(h != NULL, what);
    if (!h) return;
    int ok = 1;
    for (uint64_t seed = 1; seed <= 20 && ok; seed++) {
        uint8_t s = 0;
        int32_t x = 0;
        dvs_ref_t refs[2] = {{&s, 1, 0, DVS_REF_SCALAR, 0}, {&x, 32, 1, DVS_REF_SCALAR, 0}};
        ok = dvs_randomize(h, refs, NULL, seed) == DVS_RANDOMIZE_OK && (uint32_t)x >= lo
             && (uint32_t)x <= hi;
    }
    CHECK(ok, what);
    dvs_handle_free(h);
}

/* The problem Verilator writes for
 *   rand int q[]; constraint c { q.size() == 3; q.sum() with (item + item.index) <= 50; }
 * The sum is signed (an int plus a signed loop index), read unsigned. */
static void check_sum(void) {
    static const char text[] =
        "(dvs 1 (flags explicit)\n"
        "  (array q s32 size_random)\n"
        "  (hard (== (.size q) 32'sd3))\n"
        "  (hard (<= ([:] (.sum q 0 (+ ([] q (idx 0)) (idx 0))) 31 0) 32'd50))\n"
        "  (var state0 u1 state))\n";
    dvs_handle_t *h = parse(text);
    CHECK(h != NULL, "sum: handle");
    if (!h) return;
    int solved = 0, right = 0;
    const int n = 40;
    for (uint64_t seed = 1; seed <= (uint64_t)n; seed++) {
        uint8_t st = 0;
        dvs_ref_t refs[1] = {{&st, 1, 0, DVS_REF_SCALAR, 0}};
        uint32_t size = 0;
        int32_t q[3] = {0};
        dvs_array_ref_t arr[1];
        memset(arr, 0, sizeof arr);
        if (dvs_randomize_sizes(h, refs, &size, seed) != DVS_RANDOMIZE_OK || size != 3) continue;
        arr[0].data = q;
        arr[0].n_elems = size;
        if (dvs_randomize_arrays(h, refs, arr, NULL, seed) != DVS_RANDOMIZE_OK) continue;
        solved++;
        uint32_t sum = 0;
        for (uint32_t i = 0; i < 3; i++) sum += (uint32_t)q[i] + i;
        right += sum <= 50;
    }
    CHECK(solved == n, "sum: every call solves");
    CHECK(right == solved, "sum: every solution keeps the wrapped sum <= 50");
    dvs_handle_free(h);
}

int main(void) {
    /* A failing search gives up after 2 s, not 10. */
    setenv("DV_CDCL_TIME_LIMIT", "2", 0);
    check_scalar("scalar: unsigned view <= 50", "(<= ([:] x 31 0) 32'd50)", 0, 50);
    check_scalar("scalar: unsigned view >= 2^32 - 16 (x negative)",
                 "(>= ([:] x 31 0) 32'd4294967280)", 4294967280u, UINT32_MAX);
    /* Both signs: no bound passes, the search finds it */
    check_scalar("scalar: unsigned view in [2^31 - 4, 2^31 + 3]",
                 "(&& (>= ([:] x 31 0) 32'd2147483644) (<= ([:] x 31 0) 32'd2147483651))",
                 2147483644u, 2147483651u);
    check_sum();
    printf("test_signed_slice: %d checks, %d failed\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
