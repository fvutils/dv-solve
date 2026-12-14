/* `0 + b1 + ... + bN == own` over 1-bit b: the unsized 0 makes the sum
 * 32-bit, at every N. The sum is left-nested, its width is its deepest
 * node's, and width inference capped at 32 levels lost it past N = 32: the
 * sum was 1-bit, and three 1s made `== 1` (dv_solve.arrange's "exactly one
 * binding" with 97 bindings returned three). */
#include <stdio.h>
#include <stdint.h>

#include "dv_solve.h"

static int failures = 0;
#define CHECK(c, msg, n) do { if (!(c)) { fprintf(stderr, "FAIL %s N=%u\n", msg, n); failures++; } \
    else printf("PASS %s N=%u\n", msg, n); } while (0)

/* Is the sum, with the first `ones` b set and the rest 0, equal to own = 1? */
static int sum_is_one(uint32_t n, uint32_t ones) {
    dvs_builder_t *b = dvs_builder_create(0, NULL);
    for (uint32_t i = 0; i <= n; i++) dvs_builder_add_var(b, i, 1, 0, 0, 1);
    dvs_expr_t e = dvs_builder_expr_const(b, 0, 0);
    for (uint32_t i = 0; i < n; i++)
        e = dvs_builder_expr_binary(b, DVS_BIN_ADD, e, dvs_builder_expr_var(b, i));
    dvs_builder_add_constraint(b, dvs_builder_expr_binary(b, DVS_BIN_EQ, e,
                                                          dvs_builder_expr_var(b, n)));
    size_t sz;
    dvs_problem_t *p = dvs_builder_finalize(b, &sz);
    dvs_ctx_t *ctx = dvs_solver_new(NULL);
    int ok = dvs_solver_compile(ctx, p) == 0;
    for (uint32_t i = 0; ok && i < n; i++) ok = dvs_solver_pin_var(ctx, i, i < ones) == 0;
    ok = ok && dvs_solver_pin_var(ctx, n, 1) == 0 && dvs_solver_solve(ctx, NULL) == DVS_SOLVE_OK;
    dvs_solver_free(ctx);
    dvs_builder_free_problem(b, p, sz);
    dvs_builder_destroy(b);
    return ok;
}

int main(void) {
    const uint32_t ns[] = { 3, 32, 33, 97 };
    for (unsigned k = 0; k < sizeof ns / sizeof ns[0]; k++) {
        CHECK(sum_is_one(ns[k], 1), "one 1 sums to 1", ns[k]);
        CHECK(!sum_is_one(ns[k], 3), "three 1s do not sum to 1", ns[k]);
    }
    printf("%s (%d failures)\n", failures ? "FAILED" : "ALL PASSED", failures);
    return failures ? 1 : 0;
}
