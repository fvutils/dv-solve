/* Conflicts through a concat learn a range, not a value (dvs_explain.c
 * explain_bounds_concat). verilator-dvs-examples 02-mem-map: eight 256-byte
 * aligned regions in 1 MB, pairwise disjoint. `base[7:0] == 0` makes base
 * {hi, 8'd0}, and the 32-bit `base + size <= 1 MB` also holds for a base
 * just below 2^32 (the sum wraps), so hi's interval stays [0, 2^24) and a
 * draw lands in the dead range between. Citing hi's value, each conflict
 * removed that one value: about 260 conflicts a call, 1.7 ms, and 46% of the
 * bases in the wrap zone, which holds about 1% of the solutions. Citing the
 * bound the clause needs, a conflict removes the dead range at that size. */
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "dv_solve.h"
#include "dvs_ctx.h"
#include "dvs_tmpl.h"

static int failures = 0;
#define CHECK(c, msg) do { if (!(c)) { fprintf(stderr,"FAIL %s\n",msg); failures++; } else printf("PASS %s\n",msg); } while(0)

static const char TEXT[] =
    "(dvs 1 (flags explicit)\n"
    "  (array base u32)\n"
    "  (foreach base 0\n"
    "    (hard (== (zext 32 ([:] ([] base (idx 0)) 7 0)) 32'd0))\n"
    "    (hard (&& (>= ([] size (idx 0)) 32'd256) (<= ([] size (idx 0)) 32'd16384)))\n"
    "    (hard (<= (+ ([] base (idx 0)) ([] size (idx 0))) 32'd1048576)))\n"
    "  (array size u32)\n"
    "  (foreach base 0\n"
    "    (foreach base 1\n"
    "      (hard (|| (! (< (idx 0) (idx 1)))\n"
    "                (|| (<= (+ ([] base (idx 0)) ([] size (idx 0))) ([] base (idx 1)))\n"
    "                    (<= (+ ([] base (idx 1)) ([] size (idx 1))) ([] base (idx 0)))))))))\n";

int main(void) {
    dvs_builder_t *b = dvs_builder_create(0, NULL);
    size_t sz = 0;
    char why[256] = "";
    dvs_problem_t *p = dvs_problem_parse_text(b, TEXT, sizeof TEXT - 1, &sz, NULL, why, sizeof why);
    if (!p) { fprintf(stderr, "FAIL parse: %s\n", why); return 1; }
    dvs_handle_t *h = dvs_handle_new(p, sz);
    dvs_builder_free_problem(b, p, sz);
    dvs_builder_destroy(b);
    CHECK(h != NULL, "mem-map: handle");
    if (!h) return 1;

    enum { N = 8, CALLS = 200 };
    uint32_t base[N], size[N];
    dvs_array_ref_t arr[2] = {{base, N, 0}, {size, N, 0}};
    int ok = 1;
    uint64_t conflicts = 0;
    unsigned wrapped = 0;
    for (int s = 1; s <= CALLS; s++) {
        if (dvs_randomize_arrays(h, NULL, arr, NULL, (uint64_t)s) != DVS_RANDOMIZE_OK) { ok = 0; continue; }
        dvs_handle_t *e = dvs_tmpl_last_expansion(dvs_handle_tmpl(h));
        conflicts += e ? dvs_handle_n_conflicts(e) : 1000;
        for (int i = 0; i < N; i++) {
            wrapped += base[i] >= 0x80000000u;
            if ((base[i] & 0xff) || size[i] < 256 || size[i] > 16384
                    || (uint32_t)(base[i] + size[i]) > 0x100000u) ok = 0;
            for (int j = 0; j < i; j++)
                if (!((uint32_t)(base[i] + size[i]) <= base[j]
                      || (uint32_t)(base[j] + size[j]) <= base[i])) ok = 0;
        }
    }
    printf("mem-map: %.1f conflicts a call, %.1f%% of bases in the wrap zone\n",
           (double)conflicts / CALLS, 100.0 * wrapped / (CALLS * N));
    CHECK(ok, "mem-map: every call solved, every region aligned, sized, inside and disjoint");
    /* 260 a call when a conflict removed one value of hi; about 40 now. */
    CHECK(conflicts < 100u * CALLS, "mem-map: under 100 conflicts a call");
    CHECK(wrapped * 5u < CALLS * N, "mem-map: under 20% of the bases in the wrap zone");
    dvs_handle_free(h);
    printf("%s\n", failures ? "FAILED" : "ALL PASSED");
    return failures ? 1 : 0;
}
