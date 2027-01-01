/* dvs_expr_truth_at (dvs_validate.c): the model evaluator judges a
 * constraint at given values of its vars, not the model's. A compile pass
 * tabulates a small constraint with it (bench/seqgen/PLAN.md). A var with
 * no given value makes it -1, as does a node the evaluator skips. */
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>

#include "dv_solve.h"
#include "dvs_ctx.h"
#include "dvs_problem.h"

static int failures = 0;
#define CHECK(c, msg) do { if (!(c)) { fprintf(stderr,"FAIL %s\n",msg); failures++; } else printf("PASS %s\n",msg); } while(0)

static dvs_builder_t *B;
static dvs_expr_t bin(dvs_binop_t op, dvs_expr_t a, dvs_expr_t b) {
    return dvs_builder_expr_binary(B, op, a, b);
}
static dvs_expr_t var(uint32_t v) { return dvs_builder_expr_var(B, v); }
static dvs_expr_t k(int64_t v, int s, uint32_t w) { return dvs_builder_expr_const_sized(B, v, s, w); }

int main(void) {
    B = dvs_builder_create(0, NULL);
    dvs_builder_add_var(B, 0, 8, 0, 0, 255);                 /* a: u8   */
    dvs_builder_add_var(B, 1, 8, 1, -128, 127);              /* b: s8   */
    dvs_builder_add_var(B, 2, 64, 0, 0, -1);                 /* c: u64  */
    /* (a == 3) -> (b < -5) */
    dvs_expr_t imp = bin(DVS_BIN_OR, bin(DVS_BIN_NEQ, var(0), k(3, 0, 8)),
                         bin(DVS_BIN_LT, var(1), k(-5, 1, 8)));
    /* c > 2^63 */
    dvs_expr_t big = bin(DVS_BIN_GT, var(2), dvs_builder_expr_const_sized(B, INT64_MIN, 0, 64));
    dvs_expr_t ite_e = dvs_builder_expr_ite(B, bin(DVS_BIN_EQ, var(0), k(1, 0, 8)),
                                            bin(DVS_BIN_ADD, var(1), k(1, 1, 8)), k(7, 1, 8));
    /* ite(a == 1, b < -5, b > 5) */
    dvs_expr_t blt = bin(DVS_BIN_LT, var(1), k(-5, 1, 8));
    dvs_expr_t bite = dvs_builder_expr_ite(B, bin(DVS_BIN_EQ, var(0), k(1, 0, 8)), blt,
                                           bin(DVS_BIN_GT, var(1), k(5, 1, 8)));
    dvs_builder_add_constraint(B, bite);
    dvs_builder_add_constraint(B, imp);
    dvs_builder_add_constraint(B, big);
    dvs_builder_add_constraint(B, bin(DVS_BIN_NEQ, ite_e, k(100, 1, 8)));
    size_t sz;
    dvs_problem_t *p = dvs_builder_finalize(B, &sz);
    void *buf = malloc(1u << 20);
    dvs_block_alloc_t *ba = dvs_block_alloc_create(NULL, 1u << 16);
    dvs_ctx_t *ctx = dvs_solver_create(buf, 1u << 20, ba);
    int ok = dvs_solver_compile(ctx, p) == DVS_COMPILE_OK;
    CHECK(ok, "compile");
    if (ok) {
        uint32_t v01[2] = { 0, 1 };
        int64_t  x[2];
        x[0] = 3; x[1] = -6;   CHECK(dvs_expr_truth_at(ctx, p, imp, v01, x, 2) == 1, "a=3 b=-6 holds");
        x[0] = 3; x[1] = -5;   CHECK(dvs_expr_truth_at(ctx, p, imp, v01, x, 2) == 0, "a=3 b=-5 fails");
        x[0] = 4; x[1] = 100;  CHECK(dvs_expr_truth_at(ctx, p, imp, v01, x, 2) == 1, "a=4 holds");
        x[0] = 259; x[1] = 250; /* wrap to own type: a=3, b=-6 */
        CHECK(dvs_expr_truth_at(ctx, p, imp, v01, x, 2) == 1, "values wrap to the var's type");
        CHECK(dvs_expr_truth_at(ctx, p, imp, v01, x, 1) == -1, "a var without a value: -1");
        CHECK(dvs_expr_truth_at(ctx, p, imp, NULL, NULL, 0) == -1, "no values: -1");
        uint32_t v2 = 2;
        int64_t  c = -1;       /* 2^64 - 1 */
        CHECK(dvs_expr_truth_at(ctx, p, big, &v2, &c, 1) == 1, "u64 all-ones > 2^63");
        c = 5;
        CHECK(dvs_expr_truth_at(ctx, p, big, &v2, &c, 1) == 0, "u64 5 > 2^63 fails");
        /* Kleene: a alone decides when a != 3; a == 3 leaves it to b. */
        uint32_t va = 0; int64_t xa = 4;
        CHECK(dvs_expr_truth3_at(ctx, p, imp, &va, &xa, 1) == 1, "3v: a=4 alone holds");
        xa = 3;
        CHECK(dvs_expr_truth3_at(ctx, p, imp, &va, &xa, 1) == 2, "3v: a=3 alone unknown");
        uint32_t vb = 1; int64_t xb = 0;
        CHECK(dvs_expr_truth3_at(ctx, p, imp, &vb, &xb, 1) == 2, "3v: b=0 alone unknown");
        xb = -9;
        CHECK(dvs_expr_truth3_at(ctx, p, imp, &vb, &xb, 1) == 1, "3v: b=-9 alone holds");
        x[0] = 3; x[1] = 0;
        CHECK(dvs_expr_truth3_at(ctx, p, imp, v01, x, 2) == 0, "3v: a=3 b=0 fails");
        /* residuals: the open side of the OR, the taken ITE branch */
        dvs_expr_t rs = EXPR_NULL;
        xa = 3;
        CHECK(dvs_expr_truth3r_at(ctx, p, imp, &va, &xa, 1, &rs) == 2 &&
              rs == ((const ExprBinary *)dvs_pool_ptr(&p->pool, imp))->rhs, "3r: a=3 leaves b < -5");
        xa = 1;
        CHECK(dvs_expr_truth3r_at(ctx, p, bite, &va, &xa, 1, &rs) == 2 &&
              rs == ((const ExprITE *)dvs_pool_ptr(&p->pool, bite))->then_e, "3r: ite a=1 leaves then");
        xb = 0;
        CHECK(dvs_expr_truth3r_at(ctx, p, bite, &vb, &xb, 1, &rs) == 0 && rs == bite, "3r: b=0 decides ite");
        x[0] = 1; x[1] = -9;
        CHECK(dvs_expr_truth3r_at(ctx, p, rs, v01, x, 2, &rs) == 1, "3r: decided, res kept");
        /* ite(a == 1, b + 1, 7) */
        dvs_expr_t lk = ite_e;
        int64_t r = 0;
        x[0] = 1; x[1] = 4;
        CHECK(dvs_expr_value_at(ctx, p, lk, v01, x, 2, &r) == 0 && r == 5, "value: ite then");
        x[0] = 2;
        CHECK(dvs_expr_value_at(ctx, p, lk, v01, x, 1, &r) == 0 && r == 7, "value: ite else, b unread");
        x[0] = 1;
        CHECK(dvs_expr_value_at(ctx, p, lk, v01, x, 1, &r) == -1, "value: b needed, missing");
        CHECK(ctx->ev_vids == NULL, "override cleared after");
    }
    dvs_solver_destroy(ctx);
    dvs_block_alloc_destroy(ba);
    free(buf);
    dvs_builder_free_problem(B, p, sz);
    dvs_builder_destroy(B);
    return failures ? 1 : 0;
}
