/* dvs_explain_unsat: the caller's constraints that cannot all hold, by id,
 * for a scalar call, a call with a STATE value and an array call; an empty
 * set when only an all-different fails; a size call whose probes find sizes
 * too large; objects solved together; nothing written back; a call that
 * solves is not explained. dvs_explain_range: the range some constraints
 * allow a variable, unsigned and signed. Values over 64 bits; a search that
 * gives up; a budget; a reach constraint and a chain the compiler turns into
 * one. Problems are EXPLICIT, as Verilator builds them. */
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "dv_solve.h"

#ifdef _WIN32
#define SETENV(k, v) _putenv_s(k, v)
#else
#define SETENV(k, v) setenv(k, v, 1)
#endif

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

/* x, y of 128 bits and z of 8. 1: x > 5 * 2^64; 2: z < 5; 3: x < 3 * 2^64;
 * 4: z > 10; 5: x != 9 -> {2, 4} and {1, 3}, also beside a soft constraint
 * and a dist, which are in no conflict. */
static dvs_expr_t c128(uint64_t hi, uint64_t lo) {
    const uint64_t l[2] = {lo, hi};
    return dvs_builder_expr_const_wide(B, 2, l, 128, 0);
}
static dvs_ref_t ref128(uint32_t *addr) {
    dvs_ref_t r = {0};
    r.addr = addr;
    r.width = 128;
    r.layout = DVS_REF_WORDS;
    return r;
}
static void check_wide(int with) {
    begin();
    dvs_builder_add_var(B, 0, 128, 0, 0, INT64_MAX);
    dvs_builder_add_var(B, 1, 8, 0, 0, 255);
    dvs_builder_add_constraint(B, bin(DVS_BIN_GT, var(0), c128(5, 0)));
    dvs_builder_add_constraint(B, bin(DVS_BIN_LT, var(1), c8(5)));
    dvs_builder_add_constraint(B, bin(DVS_BIN_LT, var(0), c128(3, 0)));
    dvs_builder_add_constraint(B, bin(DVS_BIN_GT, var(1), c8(10)));
    dvs_builder_add_constraint(B, bin(DVS_BIN_NEQ, var(0), c128(0, 9)));
    if (with == 1) dvs_builder_add_soft_constraint(B, bin(DVS_BIN_EQ, var(1), c8(3)), 0);
    if (with == 2) {
        dvs_dist_entry_t e[2];
        memset(e, 0, sizeof e);
        e[0].hi = 4;
        e[1].lo = 20;
        e[1].hi = 30;
        e[0].weight = e[1].weight = 1;
        dvs_builder_add_dist(B, 1, 2, e);
    }
    dvs_handle_t *h = finish();
    CHECK(h != NULL);
    if (!h) return;
    uint32_t x[4] = {1, 2, 3, 4}, ids[10], n = 0;
    uint8_t z = 9;
    dvs_ref_t refs[2] = {ref128(x), ref8(&z)};
    CHECK(dvs_randomize(h, refs, NULL, 1) == DVS_RANDOMIZE_UNSAT);
    CHECK(dvs_explain_unsat(h, refs, NULL, NULL, 1, 0, ids, &n) == DVS_EXPLAIN_MINIMAL);
    CHECK(n == 5 && ids[0] == 2 && ids[1] == 4 && ids[2] == 0 && ids[3] == 1 && ids[4] == 3);
    const uint32_t c4 = 4;
    int64_t lo = 0, hi = 0;
    CHECK(dvs_explain_range(h, refs, NULL, NULL, 1, 0, &c4, 1, 1, &lo, &hi) == DVS_RANDOMIZE_OK);
    CHECK(lo == 11 && hi == 255);
    CHECK(x[0] == 1 && x[3] == 4 && z == 9);
    dvs_handle_free(h);
}

/* A search over 64 bits that stops at its limit gave up; it is no error. */
static void check_wide_gave_up(void) {
    begin();
    dvs_builder_add_var(B, 0, 128, 0, 0, INT64_MAX);
    dvs_builder_add_var(B, 1, 128, 0, 0, INT64_MAX);
    /* x * y == 4294967291 * 4294967279, both factors over 1 and in 33 bits */
    dvs_builder_add_constraint(B, bin(DVS_BIN_EQ, bin(DVS_BIN_MUL, var(0), var(1)),
                                      c128(0, 4294967291ull * 4294967279ull)));
    for (uint32_t v = 0; v < 2; v++) {
        dvs_builder_add_constraint(B, bin(DVS_BIN_GT, var(v), c128(0, 1)));
        dvs_builder_add_constraint(B, bin(DVS_BIN_LT, var(v), c128(0, 1ull << 33)));
    }
    dvs_handle_t *h = finish();
    CHECK(h != NULL);
    if (!h) return;
    uint32_t x[4] = {0}, y[4] = {0};
    dvs_ref_t refs[2] = {ref128(x), ref128(y)};
    SETENV("DV_BB_MAX_CONFLICTS", "1");
    CHECK(dvs_randomize(h, refs, NULL, 1) == DVS_RANDOMIZE_GAVE_UP);
    SETENV("DV_BB_MAX_CONFLICTS", "");
    dvs_handle_free(h);
}

/* x0 < x1 < ... < x59 < x0: more solves than 1 ms of work pays for, so the
 * answer is partial, and the same each time. */
static void check_budget(void) {
    enum { N = 60 };
    begin();
    for (uint32_t i = 0; i < N; i++) dvs_builder_add_var(B, i, 8, 0, 0, 255);
    for (uint32_t i = 0; i < N; i++)
        dvs_builder_add_constraint(B, bin(DVS_BIN_LT, var(i), var((i + 1) % N)));
    for (uint32_t i = 0; i < N; i++)
        dvs_builder_add_constraint(B, bin(DVS_BIN_NEQ, var(i), c8(7)));
    dvs_handle_t *h = finish();
    CHECK(h != NULL);
    if (!h) return;
    uint8_t x[N] = {0};
    dvs_ref_t refs[N];
    for (uint32_t i = 0; i < N; i++) refs[i] = ref8(&x[i]);
    uint32_t a[4 * N], b[4 * N], na = 0, nb = 0;
    CHECK(dvs_explain_unsat(h, refs, NULL, NULL, 1, 1, a, &na) == DVS_EXPLAIN_PARTIAL);
    CHECK(dvs_explain_unsat(h, refs, NULL, NULL, 1, 1, b, &nb) == DVS_EXPLAIN_PARTIAL);
    CHECK(na > N && na == nb && !memcmp(a, b, na * sizeof *a));
    CHECK(dvs_explain_unsat(h, refs, NULL, NULL, 1, 0, a, &na) == DVS_EXPLAIN_MINIMAL);
    CHECK(na == N);
    dvs_handle_free(h);
}

/* A walk 0 -> 1 -> 2 -> 3 -> 0 over x0..x3, labels all 0. 1: the walk;
 * 2: x0 == 0; 3: x1 < 200; 4: x3 == 1 -> {1, 2, 4}; 1 and 2 allow x3 only 3. */
static void check_reach(void) {
    begin();
    for (uint32_t v = 0; v < 7; v++) dvs_builder_add_var(B, v, 8, 0, 0, 255);
    dvs_expr_t layers[4], labels[3];
    for (uint32_t v = 0; v < 4; v++) layers[v] = var(v);
    for (uint32_t v = 0; v < 3; v++) labels[v] = var(4 + v);
    const int64_t states[4] = {0, 1, 2, 3}, edge_labels[4] = {0, 0, 0, 0};
    const uint32_t from[4] = {0, 1, 2, 3}, to[4] = {1, 2, 3, 0};
    dvs_builder_add_constraint(B, dvs_builder_expr_reach(B, 4, 1, layers, labels, 4, states, 4,
                                                         from, edge_labels, to));
    dvs_builder_add_constraint(B, bin(DVS_BIN_EQ, var(0), c8(0)));
    dvs_builder_add_constraint(B, bin(DVS_BIN_LT, var(1), c8(200)));
    dvs_builder_add_constraint(B, bin(DVS_BIN_EQ, var(3), c8(1)));
    dvs_handle_t *h = finish();
    CHECK(h != NULL);
    if (!h) return;
    uint8_t x[7] = {9, 9, 9, 9, 9, 9, 9};
    dvs_ref_t refs[7];
    for (uint32_t v = 0; v < 7; v++) refs[v] = ref8(&x[v]);
    uint32_t ids[8], n = 0;
    CHECK(dvs_randomize(h, refs, NULL, 1) == DVS_RANDOMIZE_UNSAT);
    CHECK(dvs_explain_unsat(h, refs, NULL, NULL, 1, 0, ids, &n) == DVS_EXPLAIN_MINIMAL);
    CHECK(n == 3 && ids[0] == 1 && ids[1] == 2 && ids[2] == 4);
    const uint32_t c12[] = {1, 2};
    int64_t lo = 0, hi = 0;
    CHECK(dvs_explain_range(h, refs, NULL, NULL, 1, 0, c12, 2, 3, &lo, &hi) == DVS_RANDOMIZE_OK);
    CHECK(lo == 3 && hi == 3);
    dvs_handle_free(h);
}

/* x[k+1] is x[k] + 1 mod 8, as eight implications in one constraint per step
 * (ids 1..6), which the compiler joins into one reach; 7: x0 == 0;
 * 8: x3 < 200; 9: x6 == 1 -> every constraint but 8. */
static void check_chain(void) {
    enum { STEPS = 6 };
    begin();
    for (uint32_t v = 0; v <= STEPS; v++) dvs_builder_add_var(B, v, 8, 0, 0, 7);
    for (uint32_t k = 0; k < STEPS; k++) {
        dvs_expr_t all = 0;
        for (int64_t v = 0; v < 8; v++) {
            dvs_expr_t arm = bin(DVS_BIN_OR, bin(DVS_BIN_NEQ, var(k), c8(v)),
                                 bin(DVS_BIN_EQ, var(k + 1), c8((v + 1) % 8)));
            all = v ? bin(DVS_BIN_AND, all, arm) : arm;
        }
        dvs_builder_add_constraint(B, all);
    }
    dvs_builder_add_constraint(B, bin(DVS_BIN_EQ, var(0), c8(0)));
    dvs_builder_add_constraint(B, bin(DVS_BIN_LT, var(3), c8(200)));
    dvs_builder_add_constraint(B, bin(DVS_BIN_EQ, var(STEPS), c8(1)));
    dvs_handle_t *h = finish();
    CHECK(h != NULL);
    if (!h) return;
    uint8_t x[STEPS + 1] = {0};
    dvs_ref_t refs[STEPS + 1];
    for (uint32_t v = 0; v <= STEPS; v++) refs[v] = ref8(&x[v]);
    uint32_t ids[16], n = 0;
    CHECK(dvs_randomize(h, refs, NULL, 1) == DVS_RANDOMIZE_UNSAT);
    CHECK(dvs_explain_unsat(h, refs, NULL, NULL, 1, 0, ids, &n) == DVS_EXPLAIN_MINIMAL);
    CHECK(n == STEPS + 2);
    for (uint32_t i = 0; i < n; i++) CHECK(ids[i] == (i < 7 ? i + 1 : 9));
    dvs_handle_free(h);
}

int main(void) {
    check_scalar();
    check_state();
    check_range_signed();
    check_arrays();
    check_size();
    check_unique();
    check_parts();
    for (int with = 0; with < 3; with++) check_wide(with);
    check_wide_gave_up();
    check_budget();
    check_reach();
    check_chain();
    if (failures) {
        fprintf(stderr, "test_explain: %d failure(s)\n", failures);
        return 1;
    }
    printf("test_explain: all passed\n");
    return 0;
}
