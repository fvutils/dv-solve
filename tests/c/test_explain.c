/* dvs_explain_unsat: the caller's constraints that cannot all hold, by id,
 * for a scalar call, a call with a STATE value and an array call; an empty
 * set when only an all-different fails; a size call whose probes find sizes
 * too large; objects solved together; nothing written back; a call that
 * solves is not explained. dvs_explain_range: the range some constraints
 * allow a variable, unsigned and signed. Problems are EXPLICIT, as Verilator
 * builds them. */
#include <stdio.h>
#include <stdint.h>
#include <string.h>

#include "dv_solve.h"

static int failures = 0;
#define CHECK(c) do { if (!(c)) { \
    fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #c); \
    failures++; } } while (0)

static dvs_builder_t *B;

static dvs_expr_t c8(int64_t v) { return dvs_builder_expr_const_sized(B, v, 0, 8); }
static dvs_expr_t var(uint32_t id) { return dvs_builder_expr_var(B, id); }
static dvs_expr_t bin(dvs_binop_t op, dvs_expr_t l, dvs_expr_t r) {
    return dvs_builder_expr_binary(B, op, l, r);
}
static void begin(void) {
    B = dvs_builder_create(0, NULL);
    dvs_builder_set_explicit(B);
}
static dvs_handle_t *finish(void) {
    size_t sz = 0;
    dvs_problem_t *p = dvs_builder_finalize(B, &sz);
    dvs_handle_t *h = p ? dvs_handle_new(p, sz) : NULL;
    if (p) dvs_builder_free_problem(B, p, sz);
    dvs_builder_destroy(B);
    return h;
}
static dvs_ref_t ref8(uint8_t *addr) {
    dvs_ref_t r;
    memset(&r, 0, sizeof r);
    r.addr = addr;
    r.width = 8;
    r.layout = DVS_REF_SCALAR;
    return r;
}

/* 1: x > 100; 2: y < 5; 3: x < 50; 4: y > 10 -> {2, 4} and {1, 3} */
static void check_scalar(void) {
    begin();
    dvs_builder_add_var(B, 0, 8, 0, 0, 255);
    dvs_builder_add_var(B, 1, 8, 0, 0, 255);
    dvs_builder_add_constraint(B, bin(DVS_BIN_GT, var(0), c8(100)));
    dvs_builder_add_constraint(B, bin(DVS_BIN_LT, var(1), c8(5)));
    dvs_builder_add_constraint(B, bin(DVS_BIN_LT, var(0), c8(50)));
    dvs_builder_add_constraint(B, bin(DVS_BIN_GT, var(1), c8(10)));
    dvs_handle_t *h = finish();
    CHECK(h && dvs_handle_n_constraints(h) == 4);
    if (!h) return;
    uint8_t x = 7, y = 9;
    dvs_ref_t refs[2] = {ref8(&x), ref8(&y)};
    CHECK(dvs_randomize(h, refs, NULL, 1) == DVS_RANDOMIZE_UNSAT);
    uint32_t ids[8], n = 99;
    CHECK(dvs_explain_unsat(h, refs, NULL, NULL, 1, 0, ids, &n) == DVS_EXPLAIN_MINIMAL);
    CHECK(n == 5 && ids[0] == 2 && ids[1] == 4 && ids[2] == 0 && ids[3] == 1 && ids[4] == 3);
    CHECK(x == 7 && y == 9);  /* nothing written */
    /* What x > 100 alone, x < 50 alone, and no constraint allow x */
    const uint32_t c1[] = {1}, c3[] = {3}, c13[] = {1, 3}, c5[] = {5};
    int64_t lo = 0, hi = 0;
    CHECK(dvs_explain_range(h, refs, NULL, NULL, 1, 0, c1, 1, 0, &lo, &hi) == DVS_RANDOMIZE_OK);
    CHECK(lo == 101 && hi == 255);
    CHECK(dvs_explain_range(h, refs, NULL, NULL, 1, 0, c3, 1, 0, &lo, &hi) == DVS_RANDOMIZE_OK);
    CHECK(lo == 0 && hi == 49);
    CHECK(dvs_explain_range(h, refs, NULL, NULL, 1, 0, NULL, 0, 0, &lo, &hi) == DVS_RANDOMIZE_OK);
    CHECK(lo == 0 && hi == 255);
    CHECK(dvs_explain_range(h, refs, NULL, NULL, 1, 0, c13, 2, 0, &lo, &hi)
          == DVS_RANDOMIZE_UNSAT);
    CHECK(dvs_explain_range(h, refs, NULL, NULL, 1, 0, c5, 1, 0, &lo, &hi)
          == DVS_RANDOMIZE_ERROR);
    CHECK(x == 7 && y == 9);
    /* The handle still solves as before */
    CHECK(dvs_randomize(h, refs, NULL, 2) == DVS_RANDOMIZE_UNSAT);
    dvs_handle_free(h);
}

/* s STATE; 1: x == s; 2: x > 10; 3: y != x -> with s = 5, {1, 2}; with
 * s = 20 the call solves, and is not explained. */
static void check_state(void) {
    begin();
    dvs_builder_add_var(B, 0, 8, 0, 0, 255);
    dvs_builder_add_var(B, 1, 8, 0, 0, 255);
    dvs_builder_add_var(B, 2, 8, 0, 0, 255);
    dvs_builder_set_var_kind(B, 2, DVS_VAR_STATE);
    dvs_builder_add_constraint(B, bin(DVS_BIN_EQ, var(0), var(2)));
    dvs_builder_add_constraint(B, bin(DVS_BIN_GT, var(0), c8(10)));
    dvs_builder_add_constraint(B, bin(DVS_BIN_NEQ, var(1), var(0)));
    dvs_handle_t *h = finish();
    CHECK(h != NULL);
    if (!h) return;
    uint8_t x = 1, y = 2, s = 5;
    dvs_ref_t refs[3] = {ref8(&x), ref8(&y), ref8(&s)};
    CHECK(dvs_randomize(h, refs, NULL, 1) == DVS_RANDOMIZE_UNSAT);
    uint32_t ids[6], n = 0;
    CHECK(dvs_explain_unsat(h, refs, NULL, NULL, 1, 0, ids, &n) == DVS_EXPLAIN_MINIMAL);
    CHECK(n == 2 && ids[0] == 1 && ids[1] == 2);
    s = 20;
    CHECK(dvs_explain_unsat(h, refs, NULL, NULL, 1, 0, ids, &n) == DVS_EXPLAIN_NOT_UNSAT);
    CHECK(n == 0 && x == 1 && y == 2);
    dvs_handle_free(h);
}

/* 1: x < 3; foreach (a[i]) { 2: a[i] > 20; 3: a[i] < x }; 4: y == 1.
 * a[i] > 20 and a[i] < x < 3 conflict through x: {1, 2, 3}. */
/* x signed; 1: x > -20; 2: x < 7 -> x in [-19, 6]; 1 alone: [-19, 127] */
static void check_range_signed(void) {
    begin();
    dvs_builder_add_var(B, 0, 8, 1, -128, 127);
    dvs_builder_add_constraint(
        B, bin(DVS_BIN_GT, var(0), dvs_builder_expr_const_sized(B, -20, 1, 8)));
    dvs_builder_add_constraint(B, bin(DVS_BIN_LT, var(0), dvs_builder_expr_const_sized(B, 7, 1, 8)));
    dvs_handle_t *h = finish();
    CHECK(h != NULL);
    if (!h) return;
    int8_t x = 0;
    dvs_ref_t refs[1] = {ref8((uint8_t *)&x)};
    refs[0].is_signed = 1;
    const uint32_t c12[] = {1, 2}, c1[] = {1};
    int64_t lo = 0, hi = 0;
    CHECK(dvs_explain_range(h, refs, NULL, NULL, 1, 0, c12, 2, 0, &lo, &hi) == DVS_RANDOMIZE_OK);
    CHECK(lo == -19 && hi == 6);
    CHECK(dvs_explain_range(h, refs, NULL, NULL, 1, 0, c1, 1, 0, &lo, &hi) == DVS_RANDOMIZE_OK);
    CHECK(lo == -19 && hi == 127);
    CHECK(x == 0);
    dvs_handle_free(h);
}

static void check_arrays(void) {
    begin();
    dvs_builder_add_var(B, 0, 8, 0, 0, 255);
    dvs_builder_add_var(B, 1, 8, 0, 0, 255);
    dvs_builder_add_array(B, 0, 8, 0, DVS_VAR_RAND);
    dvs_builder_add_constraint(B, bin(DVS_BIN_LT, var(0), c8(3)));
    dvs_builder_foreach_begin(B, 0, 0);
    dvs_expr_t el = dvs_builder_expr_elem(B, 0, dvs_builder_expr_loop_index(B, 0));
    dvs_builder_add_constraint(B, bin(DVS_BIN_GT, el, c8(20)));
    el = dvs_builder_expr_elem(B, 0, dvs_builder_expr_loop_index(B, 0));
    dvs_builder_add_constraint(B, bin(DVS_BIN_LT, el, var(0)));
    dvs_builder_foreach_end(B);
    dvs_builder_add_constraint(B, bin(DVS_BIN_EQ, var(1), c8(1)));
    dvs_handle_t *h = finish();
    CHECK(h && dvs_handle_n_constraints(h) == 4);
    if (!h) return;
    uint8_t x = 0, y = 0, data[4] = {9, 9, 9, 9};
    dvs_ref_t refs[2] = {ref8(&x), ref8(&y)};
    dvs_array_ref_t arr = {data, 4, 0};
    CHECK(dvs_randomize_arrays(h, refs, &arr, NULL, 1) == DVS_RANDOMIZE_UNSAT);
    uint32_t ids[8], n = 0;
    CHECK(dvs_explain_unsat(h, refs, NULL, &arr, 1, 0, ids, &n) == DVS_EXPLAIN_MINIMAL);
    CHECK(n == 3 && ids[0] == 1 && ids[1] == 2 && ids[2] == 3);
    CHECK(data[0] == 9 && data[3] == 9 && x == 0 && y == 0);
    /* With no elements the arrays call solves */
    arr.n_elems = 0;
    arr.data = NULL;
    CHECK(dvs_explain_unsat(h, refs, NULL, &arr, 1, 0, ids, &n) == DVS_EXPLAIN_NOT_UNSAT);
    dvs_handle_free(h);
}

/* A random size: 1: size > 5; 2: size <= 4 -> {1, 2}. Without 2 the size
 * call finds a size too large (TOO_LARGE), a solution all the same. */
static void check_size(void) {
    begin();
    dvs_builder_add_var(B, 0, 8, 0, 0, 255);
    dvs_builder_add_array(B, 0, 8, 0, DVS_VAR_RAND);
    dvs_builder_set_array_size_random(B, 0);
    dvs_expr_t size = dvs_builder_expr_array_size(B, 0);
    dvs_builder_add_constraint(B, bin(DVS_BIN_GT, size,
                                      dvs_builder_expr_const_sized(B, 5, 1, 32)));
    size = dvs_builder_expr_array_size(B, 0);
    dvs_builder_add_constraint(B, bin(DVS_BIN_LTE, size,
                                      dvs_builder_expr_const_sized(B, 4, 1, 32)));
    dvs_handle_t *h = finish();
    CHECK(h != NULL);
    if (!h) return;
    uint8_t x = 0;
    dvs_ref_t refs[1] = {ref8(&x)};
    uint32_t sizes[1] = {0};
    CHECK(dvs_randomize_sizes(h, refs, sizes, 1) == DVS_RANDOMIZE_UNSAT);
    uint32_t ids[4], n = 0;
    CHECK(dvs_explain_unsat(h, refs, sizes, NULL, 1, 0, ids, &n) == DVS_EXPLAIN_MINIMAL);
    CHECK(n == 2 && ids[0] == 1 && ids[1] == 2);
    dvs_handle_free(h);
}

/* Three 1-bit variables all different, and no constraint: the set is empty,
 * and `ids` may be NULL. */
static void check_unique(void) {
    begin();
    for (uint32_t v = 0; v < 3; v++) dvs_builder_add_var(B, v, 1, 0, 0, 1);
    const uint32_t vars[3] = {0, 1, 2};
    dvs_builder_add_all_different(B, 3, vars);
    dvs_handle_t *h = finish();
    CHECK(h && dvs_handle_n_constraints(h) == 0);
    if (!h) return;
    uint8_t v[3] = {0, 0, 0};
    dvs_ref_t refs[3] = {ref8(&v[0]), ref8(&v[1]), ref8(&v[2])};
    for (int i = 0; i < 3; i++) refs[i].width = 1;
    CHECK(dvs_randomize(h, refs, NULL, 1) == DVS_RANDOMIZE_UNSAT);
    uint32_t n = 7;
    CHECK(dvs_explain_unsat(h, refs, NULL, NULL, 1, 0, NULL, &n) == DVS_EXPLAIN_MINIMAL);
    CHECK(n == 0);
    dvs_handle_free(h);
}

/* Two objects solved together. child: 1: v < 10; 2: v != 3 (v its export);
 * 3: w < 5; 4: w > 9. root: r; x, the child's v; 1: x > 20; 2: r == 1.
 * -> two conflicts: child's 3 and 4; root's 1 and child's 1, in walk
 * order. */
static void check_parts(void) {
    begin();
    dvs_builder_add_var(B, 0, 8, 0, 0, 255);
    dvs_builder_add_export(B, 0);
    dvs_builder_add_constraint(B, bin(DVS_BIN_LT, var(0), c8(10)));
    dvs_builder_add_constraint(B, bin(DVS_BIN_NEQ, var(0), c8(3)));
    dvs_builder_add_var(B, 1, 8, 0, 0, 255);
    dvs_builder_add_constraint(B, bin(DVS_BIN_LT, var(1), c8(5)));
    dvs_builder_add_constraint(B, bin(DVS_BIN_GT, var(1), c8(9)));
    dvs_handle_t *C = finish();
    begin();
    dvs_builder_set_n_slots(B, 1);
    dvs_builder_add_var(B, 0, 8, 0, 0, 255);
    dvs_builder_add_var(B, 1, 8, 0, 0, 255);
    const uint32_t path[1] = {0};
    dvs_builder_add_import(B, 1, 1, path, 0);
    dvs_builder_add_constraint(B, bin(DVS_BIN_GT, var(1), c8(20)));
    dvs_builder_add_constraint(B, bin(DVS_BIN_EQ, var(0), c8(1)));
    dvs_handle_t *R = finish();
    CHECK(C && R);
    if (!C || !R) return;
    uint8_t v = 0, w = 0, r = 0;
    dvs_ref_t crefs[2] = {ref8(&v), ref8(&w)}, rrefs[2] = {ref8(&r), {0}};
    dvs_part_t child = {C, crefs, NULL, NULL};
    dvs_slot_t slots[1] = {{DVS_SLOT_ACTIVE, 0, &child, NULL}};
    dvs_part_t root = {R, rrefs, NULL, slots};
    CHECK(dvs_randomize_parts(&root, 1) == DVS_RANDOMIZE_UNSAT);
    dvs_part_id_t ids[12];
    uint32_t n = 0;
    CHECK(dvs_explain_unsat_parts(&root, 0, 1, 0, ids, 12, &n) == DVS_EXPLAIN_MINIMAL);
    CHECK(n == 5 && ids[0].part == &child && ids[0].id == 3 && ids[1].part == &child
          && ids[1].id == 4 && !ids[2].part && !ids[2].id && ids[3].part == &root
          && ids[3].id == 1 && ids[4].part == &child && ids[4].id == 1);
    CHECK(dvs_explain_unsat_parts(&root, 0, 1, 0, ids, 4, &n) == DVS_EXPLAIN_ERROR);
    CHECK(v == 0 && r == 0);
    /* The child's slot inactive: x is v's value, 30, and the call solves */
    slots[0].state = DVS_SLOT_INACTIVE;
    v = 30;
    CHECK(dvs_explain_unsat_parts(&root, 0, 1, 0, ids, 12, &n) == DVS_EXPLAIN_NOT_UNSAT);
    dvs_handle_free(R);
    dvs_handle_free(C);
}

int main(void) {
    check_scalar();
    check_state();
    check_range_signed();
    check_arrays();
    check_size();
    check_unique();
    check_parts();
    if (failures) {
        fprintf(stderr, "test_explain: %d failure(s)\n", failures);
        return 1;
    }
    printf("test_explain: all passed\n");
    return 0;
}
