/* Constraint ids: dvs_builder_add_constraint numbers the caller's constraints
 * 1, 2, ... in add order, across the top level and every foreach, so an
 * unsat core can name them as the caller does. A rewind takes the numbering
 * back with the constraints, and the image carries the count. */
#include <stdio.h>
#include <stdint.h>

#include "dv_solve.h"
#include "dvs_builder.h"
#include "dvs_problem.h"

static int failures = 0;
#define CHECK(c) do { if (!(c)) { \
    fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #c); \
    failures++; } } while (0)

static dvs_builder_t *B;

static dvs_expr_t lt(dvs_expr_t l, int64_t v) {
    return dvs_builder_expr_binary(B, DVS_BIN_LT, l, dvs_builder_expr_const_sized(B, v, 0, 8));
}
/* The id of the constraint at `ref`. */
static uint32_t id_at(dvs_expr_t ref) {
    return ref == EXPR_NULL ? 0 : ((const ConstraintSpec *)dvs_builder_ref_ptr(B, ref))->constraint_id;
}
static uint32_t id_in(const dvs_problem_t *p, dvs_expr_t ref) {
    return ((const ConstraintSpec *)POOL_PTR(p, ref))->constraint_id;
}

int main(void) {
    B = dvs_builder_create(0, NULL);
    dvs_builder_add_var(B, 0, 8, 0, 0, 255);
    dvs_builder_add_array(B, 0, 8, 0, DVS_VAR_RAND);
    dvs_expr_t x = dvs_builder_expr_var(B, 0);

    CHECK(id_at(dvs_builder_add_constraint(B, lt(x, 10))) == 1);
    dvs_builder_foreach_begin(B, 0, 0);
    dvs_expr_t el = dvs_builder_expr_elem(B, 0, dvs_builder_expr_loop_index(B, 0));
    CHECK(id_at(dvs_builder_add_constraint(B, lt(el, 20))) == 2);
    dvs_builder_foreach_end(B);
    CHECK(id_at(dvs_builder_add_constraint(B, lt(x, 30))) == 3);

    dvs_builder_mark_t m = dvs_builder_mark(B);
    CHECK(id_at(dvs_builder_add_constraint(B, lt(x, 40))) == 4);
    CHECK(dvs_builder_rewind(B, &m) == 0);
    CHECK(id_at(dvs_builder_add_constraint(B, lt(x, 50))) == 4);

    size_t sz = 0;
    dvs_problem_t *p = dvs_builder_finalize(B, &sz);
    CHECK(p != NULL);
    if (p) {
        CHECK(p->next_constraint_id == 4);
        /* The top level, newest first: 4, 3, 1; the foreach: 2. */
        dvs_expr_t r = p->constraints_head;
        const uint32_t top[] = {4, 3, 1};
        for (unsigned i = 0; i < 3; i++, r = ((const ConstraintSpec *)POOL_PTR(p, r))->next) {
            CHECK(r != EXPR_NULL);
            if (r == EXPR_NULL) break;
            CHECK(id_in(p, r) == top[i]);
        }
        CHECK(r == EXPR_NULL);
        const ForeachSpec *fe = POOL_PTR(p, p->foreachs_head);
        CHECK(fe->n_constraints == 1 && id_in(p, fe->constraints_head) == 2);
        dvs_builder_free_problem(B, p, sz);
    }
    dvs_builder_destroy(B);

    if (failures) {
        fprintf(stderr, "test_constraint_ids: %d failure(s)\n", failures);
        return 1;
    }
    printf("test_constraint_ids: all passed\n");
    return 0;
}
