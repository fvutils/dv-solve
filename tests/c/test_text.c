/*
 * test_text.c -- the text form (dvs_text.c, docs/text_form.md): every
 * expression kind and every record type, built with the builder, printed,
 * parsed back and printed again. The two texts must match, the parsed image
 * must validate as the built one does, and -- since these problems are built
 * in the order the text lists them -- be byte for byte the built one.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dvs_builder.h"
#include "dvs_problem.h"
#include "dv_solve.h"

static int g_fail, g_checks;

#define CHECK(c) do { g_checks++; if (!(c)) { g_fail++; \
    fprintf(stderr, "%s:%d: FAIL: %s\n", __FILE__, __LINE__, #c); } } while (0)

static char *print(const dvs_problem_t *p, size_t size, const dvs_text_meta_t *m) {
    size_t len = 0;
    char why[256];
    if (dvs_problem_write_text(p, size, m, NULL, 0, &len, why, sizeof why)) {
        fprintf(stderr, "print failed: %s\n", why);
        return NULL;
    }
    char *s = malloc(len + 1);
    size_t len2 = 0;
    if (!s || dvs_problem_write_text(p, size, m, s, len + 1, &len2, why, sizeof why)
            || len2 != len || strlen(s) != len) {
        free(s);
        return NULL;
    }
    return s;
}

/* Print, parse, print: the texts match, the validation outcome matches, the
 * bytes match (when `same_bytes`). Returns the parsed metadata. */
static dvs_text_meta_t *roundtrip(const char *what, dvs_problem_t *p, size_t size,
                                  const dvs_text_meta_t *m, int same_bytes, int show) {
    char *t1 = print(p, size, m);
    CHECK(t1 != NULL);
    if (!t1) return NULL;
    if (show) printf("---- %s\n%s", what, t1);
    dvs_builder_t *b = dvs_builder_create(0, NULL);
    size_t size2 = 0;
    dvs_text_meta_t *m2 = NULL;
    char why[256];
    dvs_problem_t *p2 = dvs_problem_parse_text(b, t1, strlen(t1), &size2, &m2, why, sizeof why);
    if (!p2) fprintf(stderr, "%s: parse failed: %s\n", what, why);
    CHECK(p2 != NULL);
    if (p2) {
        char *t2 = print(p2, size2, m2);
        CHECK(t2 && !strcmp(t1, t2));
        if (t2 && strcmp(t1, t2)) fprintf(stderr, "%s: reprint differs:\n%s", what, t2);
        char w1[256], w2[256];
        int v1 = dvs_problem_validate(p, w1, sizeof w1);
        int v2 = dvs_problem_validate(p2, w2, sizeof w2);
        CHECK(v1 == v2);
        if (v1 != v2) fprintf(stderr, "%s: validate %d (%s) vs %d (%s)\n", what, v1, w1, v2, w2);
        if (same_bytes) {
            CHECK(size == size2);
            CHECK(size == size2 && !memcmp(p, p2, size));
            CHECK(dvs_problem_fingerprint(p) == dvs_problem_fingerprint(p2));
            if (size == size2 && memcmp(p, p2, size)) {
                for (size_t i = 0; i < size; i++)
                    if (((uint8_t *)p)[i] != ((uint8_t *)p2)[i]) {
                        fprintf(stderr, "%s: first byte difference at %zu\n", what, i);
                        break;
                    }
            }
        }
        free(t2);
        dvs_builder_free_problem(b, p2, size2);
    }
    dvs_builder_destroy(b);
    free(t1);
    return m2;
}

/* Builder calls with their operands built left to right, as the text lists
 * them (C leaves the order of a call's arguments unspecified). */
#define V(i)          dvs_builder_expr_var(b, i)
#define K(v, s, w)    dvs_builder_expr_const_sized(b, v, s, w)
#define BIN(op, l, r) ({ dvs_expr_t l_ = (l); dvs_expr_t r_ = (r); \
                         dvs_builder_expr_binary(b, op, l_, r_); })
#define ITE(c, t, e)  ({ dvs_expr_t c_ = (c); dvs_expr_t t_ = (t); dvs_expr_t e_ = (e); \
                         dvs_builder_expr_ite(b, c_, t_, e_); })
#define INR(v, l, h)  ({ dvs_expr_t v_ = (v); dvs_expr_t l_ = (l); dvs_expr_t h_ = (h); \
                         dvs_builder_expr_in_range(b, v_, l_, h_); })
#define CAT(h, l, w)  ({ dvs_expr_t h_ = (h); dvs_expr_t l_ = (l); \
                         dvs_builder_expr_concat(b, h_, l_, w); })
#define POP(r, e)     ({ dvs_expr_t r_ = (r); dvs_expr_t e_ = (e); \
                         dvs_builder_expr_countones(b, r_, e_); })
#define CLOG(r, e)    ({ dvs_expr_t r_ = (r); dvs_expr_t e_ = (e); \
                         dvs_builder_expr_clog2(b, r_, e_); })
#define SEL(v, n, r, i) ({ dvs_expr_t r_ = (r); dvs_expr_t i_ = (i); \
                         dvs_builder_expr_array_select(b, v, n, r_, i_); })
#define LI(l)         dvs_builder_expr_loop_index(b, l)
#define EL(a, i)      dvs_builder_expr_elem(b, a, i)

/* Problem A: scalar variables and every expression kind but the array ones. */
static void test_scalars(int show) {
    dvs_builder_t *b = dvs_builder_create(0, NULL);
    dvs_builder_set_explicit(b);
    dvs_builder_set_n_slots(b, 3);
    dvs_builder_add_var(b, 0, 8, 0, 0, 255);
    dvs_builder_add_var(b, 1, 32, 1, -100, 100);            /* bounds */
    dvs_builder_add_var(b, 3, 16, 0, 0, 65535);             /* ids out of order */
    dvs_builder_add_var(b, 2, 100, 0, 0, INT64_MAX);        /* wide */
    dvs_builder_add_var(b, 4, 64, 1, INT64_MIN, INT64_MAX);
    dvs_builder_add_var(b, 5, 4, 0, 0, 15);
    dvs_builder_add_var(b, 6, 8, 0, 0, 255);
    dvs_builder_add_var(b, 7, 8, 0, 0, 255);
    dvs_builder_add_var(b, 8, 1, 0, 0, 1);
    dvs_builder_add_var(b, 9, 64, 0, 0, -1);
    CHECK(dvs_builder_set_var_kind(b, 5, DVS_VAR_STATE) == 0);
    CHECK(dvs_builder_set_var_kind(b, 6, DVS_VAR_RANDC) == 0);
    CHECK(dvs_builder_set_var_kind(b, 7, DVS_VAR_AUX) == 0);
    CHECK(dvs_builder_set_var_order(b, 0, 2) == 0);
    CHECK(dvs_builder_set_var_order(b, 3, 300) == 0);
    dvs_expr_t x = V(0);                          /* shared below */
    dvs_expr_t zx = dvs_builder_expr_extend(b, x, 8, 32, 0);
    dvs_builder_add_constraint(b, BIN(DVS_BIN_GT, zx, K(10, 0, 32)));
    dvs_builder_add_constraint(b, BIN(DVS_BIN_AND, BIN(DVS_BIN_LT, zx, K(20, 0, 32)),
                                      BIN(DVS_BIN_NEQ, zx, K(15, 0, 32))));
    /* every binary operator but the typed ones, which an image cannot hold */
    for (int op = DVS_BIN_ADD; op <= DVS_BIN_ASHR; op++) {
        dvs_expr_t e = BIN((dvs_binop_t)op, V(1), K(-3, 1, 32));
        dvs_builder_add_constraint(b, BIN(DVS_BIN_NEQ, e, K(7, 1, 32)));
    }
    dvs_builder_add_constraint(b, dvs_builder_expr_unary(b, DVS_UN_NOT, V(8)));
    dvs_expr_t y = V(1);                          /* shared below */
    dvs_builder_add_constraint(b, BIN(DVS_BIN_EQ, dvs_builder_expr_unary(b, DVS_UN_NEG, y),
                                      dvs_builder_expr_unary(b, DVS_UN_INVERT, y)));
    dvs_builder_add_constraint(b, ITE(V(8), BIN(DVS_BIN_EQ, x, K(1, 0, 8)),
                                      BIN(DVS_BIN_EQ, x, K(2, 0, 8))));
    dvs_builder_add_constraint(b, INR(x, K(1, 0, 8), K(9, 0, 8)));
    dvs_expr_t el[3];
    el[0] = K(1, 0, 8); el[1] = K(5, 0, 8); el[2] = V(6);
    dvs_builder_add_constraint(b, dvs_builder_expr_in_set(b, x, 3, el));
    dvs_expr_t los[2], his[2];
    los[0] = K(0, 0, 8); his[0] = K(10, 0, 8); los[1] = K(100, 0, 8); his[1] = K(200, 0, 8);
    dvs_builder_add_constraint(b, dvs_builder_expr_in_ranges(b, x, 2, los, his));
    /* extends: inferred and explicit source widths; sv casts; casts */
    dvs_builder_add_constraint(b, BIN(DVS_BIN_GT, dvs_builder_expr_extend(b, y, 32, 64, 1),
                                      K(-5, 1, 64)));
    dvs_expr_t sum8 = BIN(DVS_BIN_ADD, x, V(6));
    dvs_builder_add_constraint(b, BIN(DVS_BIN_LT, dvs_builder_expr_extend(b, sum8, 8, 16, 0),
                                      V(3)));
    dvs_builder_add_constraint(b, BIN(DVS_BIN_LT, dvs_builder_expr_sv_cast(b, x, 8, 32, 0, 1),
                                      y));
    dvs_builder_add_constraint(b, BIN(DVS_BIN_LT, dvs_builder_expr_sv_cast(b, sum8, 8, 8, 1, 1),
                                      K(3, 1, 8)));
    dvs_builder_add_constraint(b, BIN(DVS_BIN_NEQ, dvs_builder_expr_cast(b, y, 16, 0), V(3)));
    dvs_builder_add_constraint(b, BIN(DVS_BIN_EQ, dvs_builder_expr_extract(b, y, 7, 0), x));
    dvs_builder_add_constraint(b, BIN(DVS_BIN_EQ, CAT(x, x, 8), V(3)));
    dvs_builder_add_constraint(b, BIN(DVS_BIN_EQ, CAT(x, sum8, 8), V(3)));
    /* wide constants and an unsized one */
    uint64_t limbs[2] = { 0x0123456789abcdefull, 0xfedcba987ull };
    dvs_builder_add_constraint(b, BIN(DVS_BIN_NEQ, V(2),
                                      dvs_builder_expr_const_wide(b, 2, limbs, 100, 0)));
    uint64_t sl[2] = { 1, 0 };
    dvs_builder_add_constraint(b, BIN(DVS_BIN_NEQ, V(2),
                                      dvs_builder_expr_const_wide(b, 2, sl, 100, 1)));
    dvs_builder_add_constraint(b, BIN(DVS_BIN_NEQ, V(4), K(INT64_MIN, 1, 64)));
    dvs_builder_add_constraint(b, BIN(DVS_BIN_NEQ, V(9), K(-1, 0, 64)));
    /* n-ary and result forms */
    dvs_expr_t res = V(0), terms[3];
    terms[0] = V(5); terms[1] = V(5); terms[2] = V(8);
    dvs_builder_add_constraint(b, dvs_builder_expr_sum(b, res, 3, terms));
    dvs_builder_add_constraint(b, POP(V(5), V(6)));
    dvs_builder_add_constraint(b, CLOG(V(5), V(7)));
    dvs_builder_add_constraint(b, BIN(DVS_BIN_EQ, SEL(6, 2, V(0), V(8)), K(3, 0, 8)));
    /* soft, with a priority and a constraint id */
    dvs_expr_t s1 = dvs_builder_add_soft_constraint(b, BIN(DVS_BIN_EQ, x, K(12, 0, 8)), 0);
    dvs_expr_t s2 = dvs_builder_add_soft_constraint(b, BIN(DVS_BIN_EQ, zx, K(13, 0, 32)), 4);
    dvs_builder_set_constraint_id(b, s2, 1, 77);
    dvs_expr_t c1 = dvs_builder_add_constraint(b, BIN(DVS_BIN_NEQ, x, K(0, 0, 8)));
    dvs_builder_set_constraint_id(b, c1, 0, 5);
    /* distributions */
    dvs_dist_entry_t de[2] = { { 1, 1, 3, 1, {0} }, { 10, 20, 5, 0, {0} } };
    dvs_builder_add_dist(b, 0, 2, de);
    dvs_dist_entry_ex_t dx[2];
    memset(dx, 0, sizeof dx);
    dvs_expr_t guard = BIN(DVS_BIN_NEQ, V(5), K(0, 0, 4));
    dvs_expr_t lo0 = BIN(DVS_BIN_ADD, V(5), K(1, 0, 4));
    dx[0].lo = lo0; dx[0].hi = lo0; dx[0].weight = K(2, 0, 32); dx[0].is_per_value = 1;
    dx[1].lo = K(4, 0, 8); dx[1].hi = K(8, 0, 8); dx[1].weight = V(5); dx[1].is_per_value = 0;
    dvs_builder_add_dist_ex(b, 3, guard, 2, dx);
    dvs_builder_add_dist_ex(b, 3, EXPR_NULL, 1, dx);
    /* the other records */
    uint32_t src[2] = { 0, 1 };
    dvs_builder_add_source(b, 2, src);
    uint32_t ad[3] = { 0, 6, 7 };
    dvs_builder_add_all_different(b, 3, ad);
    CHECK(dvs_builder_add_export(b, 0) == 0);
    CHECK(dvs_builder_add_export(b, 3) == 1);
    uint32_t path[2] = { 1, 2 };
    CHECK(dvs_builder_add_import(b, 7, 2, path, 4) == 0);
    dvs_expr_t bl = V(0), br = V(1);
    CHECK(dvs_builder_add_before(b, bl, br) == 0);
    size_t size;
    dvs_problem_t *p = dvs_builder_finalize(b, &size);
    CHECK(p != NULL);

    /* metadata: names (one escaped, one repeated, one type-like), a file
     * table, locations and sources */
    const char *vn[10] = { "x", "y", "big", "z", "\\odd.name ", "st", "rc", "x", "u8", NULL };
    const char *files[2] = { "a/b.sv", "inc/c \"q\".svh" };
    dvs_text_cons_t cons[3] = {
        { .spec = c1, .file = 0, .line = 15, .source = "x != 0;" },
        { .spec = s1, .file = 1, .line = 30, .source = "soft x == 12;\n" },
        { .spec = s2, .line = 0, .source = NULL },
    };
    dvs_text_meta_t m = { .var_names = vn, .n_var_names = 10, .files = files, .n_files = 2,
                          .line = 14, .cons = cons, .n_cons = 3 };
    dvs_text_meta_t *m2 = roundtrip("scalars", p, size, &m, 1, show);
    CHECK(m2 != NULL);
    if (m2) {
        CHECK(m2->n_var_names == 10 && m2->n_files == 2 && m2->line == 14);
        CHECK(!strcmp(m2->var_names[0], "x") && !strcmp(m2->var_names[4], "odd.name"));
        CHECK(!strcmp(m2->var_names[7], "x_1") && !strcmp(m2->var_names[9], "v9"));
        CHECK(!strcmp(m2->var_names[8], "u8"));
        CHECK(!strcmp(m2->files[1], files[1]));
        uint32_t found = 0;
        for (uint32_t i = 0; i < m2->n_cons; i++) {
            const dvs_text_cons_t *c = &m2->cons[i];
            if (c->line == 15 && c->file == 0 && c->source && !strcmp(c->source, "x != 0;")
                    && c->constraint_id == 5 && !c->soft) found |= 1;
            if (c->line == 30 && c->file == 1 && c->source && !strcmp(c->source, cons[1].source)
                    && c->soft) found |= 2;
            if (c->soft && c->constraint_id == 77) found |= 4;
        }
        CHECK(found == 7);
        CHECK(m2->n_cons == p->n_constraints + p->n_softs);
        dvs_text_meta_free(m2);
    }
    /* no metadata at all */
    m2 = roundtrip("scalars, no metadata", p, size, NULL, 1, 0);
    dvs_text_meta_free(m2);
    dvs_builder_free_problem(b, p, size);
    dvs_builder_destroy(b);
}

/* Problem B: arrays, foreachs (nested), reductions, array exports and
 * imports, solve-before on elements and whole arrays. */
static void test_arrays(int show) {
    dvs_builder_t *b = dvs_builder_create(0, NULL);
    dvs_builder_set_explicit(b);
    dvs_builder_set_soft_iter(b);
    dvs_builder_set_n_slots(b, 2);
    dvs_builder_add_var(b, 0, 32, 1, INT32_MIN, INT32_MAX);
    dvs_builder_add_var(b, 1, 8, 0, 0, 255);
    CHECK(dvs_builder_add_array(b, 0, 8, 0, DVS_VAR_RAND) == 0);
    CHECK(dvs_builder_add_array(b, 1, 16, 1, DVS_VAR_STATE) == 0);
    CHECK(dvs_builder_add_slot_array(b, 2, 1) == 0);
    CHECK(dvs_builder_add_array(b, 3, 8, 0, DVS_VAR_RAND) == 0);
    CHECK(dvs_builder_add_array(b, 4, 8, 0, DVS_VAR_STATE) == 0);
    CHECK(dvs_builder_set_array_order(b, 0, 3) == 0);
    CHECK(dvs_builder_set_array_size_random(b, 0) == 0);
    CHECK(dvs_builder_set_array_size_random(b, 2) == 0);
    CHECK(dvs_builder_add_array_export(b, 3) == 0);
    uint32_t path[1] = { 0 };
    CHECK(dvs_builder_add_array_import(b, 4, 1, path, 2) == 0);
    dvs_expr_t sz0 = dvs_builder_expr_array_size(b, 0);
    dvs_builder_add_constraint(b, BIN(DVS_BIN_LTE, sz0, K(10, 1, 32)));
    /* every reduction */
    static const dvs_binop_t rops[5] = { DVS_BIN_ADD, DVS_BIN_MUL, DVS_BIN_BAND, DVS_BIN_BOR,
                                         DVS_BIN_BXOR };
    for (int i = 0; i < 5; i++) {
        dvs_expr_t body = dvs_builder_expr_extend(b, EL(0, LI(1)), 8, 32, 0);
        dvs_expr_t red = dvs_builder_expr_reduce(b, rops[i], 0, 1, body);
        dvs_builder_add_constraint(b, BIN(DVS_BIN_NEQ, red, K(1000 + i, 0, 32)));
    }
    /* a foreach with a nested one */
    CHECK(dvs_builder_foreach_begin(b, 0, 0) == 0);
    dvs_expr_t e0 = EL(0, LI(0));
    dvs_builder_add_constraint(b, BIN(DVS_BIN_LT, e0, K(100, 0, 8)));
    dvs_builder_add_soft_constraint(b, BIN(DVS_BIN_EQ, e0, K(7, 0, 8)), 2);
    dvs_dist_entry_t de[1] = { { 0, 9, 1, 0, {0} } };
    CHECK(dvs_builder_add_dist_elem(b, 0, LI(0), 1, de) != EXPR_NULL);
    dvs_dist_entry_ex_t dx[1];
    memset(dx, 0, sizeof dx);
    dvs_expr_t dix = LI(0);
    dvs_expr_t dguard = BIN(DVS_BIN_GT, EL(1, LI(0)), K(0, 1, 16));
    dx[0].lo = K(0, 0, 8); dx[0].hi = K(3, 0, 8);
    dx[0].weight = dvs_builder_expr_extend(b, EL(1, LI(0)), 16, 32, 1);
    CHECK(dvs_builder_add_dist_elem_ex(b, 0, dix, dguard, 1, dx) != EXPR_NULL);
    CHECK(dvs_builder_add_before(b, EL(0, LI(0)), DVS_ARRAY_MEMBER(3)) == 0);
    CHECK(dvs_builder_foreach_begin(b, 3, 1) == 0);
    dvs_builder_add_constraint(b, BIN(DVS_BIN_NEQ, EL(3, LI(1)), e0));     /* e0 shared */
    CHECK(dvs_builder_foreach_end(b) == 0);
    CHECK(dvs_builder_foreach_end(b) == 0);
    /* a foreach over the slot array */
    CHECK(dvs_builder_foreach_begin(b, 2, 0) == 0);
    dvs_builder_add_constraint(b, BIN(DVS_BIN_OR, BIN(DVS_BIN_EQ, EL(2, LI(0)), K(0, 0, 1)),
                                      BIN(DVS_BIN_GT, V(1), K(0, 0, 8))));
    CHECK(dvs_builder_foreach_end(b) == 0);
    uint32_t ad[2] = { 1, DVS_ARRAY_MEMBER(3) };
    CHECK(dvs_builder_add_all_different(b, 2, ad) != EXPR_NULL);
    dvs_expr_t v1 = V(1);
    CHECK(dvs_builder_add_before(b, DVS_ARRAY_MEMBER(0), v1) == 0);
    uint32_t ipath[3] = { 1, DVS_PATH_LOOP(0), 0 };
    CHECK(dvs_builder_add_import(b, 0, 3, ipath, 1) == 0);
    size_t size;
    dvs_problem_t *p = dvs_builder_finalize(b, &size);
    CHECK(p != NULL);
    const char *an[5] = { "q", "st", "hs", "ex", "im" };
    dvs_text_meta_t m = { .array_names = an, .n_array_names = 5 };
    char *t = print(p, size, &m);
    CHECK(t && !strncmp(t, "(dvs 1 (flags explicit soft-iter) (slots 2)\n", 44));
    free(t);
    dvs_text_meta_t *m2 = roundtrip("arrays", p, size, &m, 1, show);
    CHECK(m2 && m2->n_array_names == 5 && !strcmp(m2->array_names[2], "hs"));
    dvs_text_meta_free(m2);
    dvs_builder_free_problem(b, p, size);
    dvs_builder_destroy(b);
}

/* Problem C: not EXPLICIT: unsized constants, a cast. */
static void test_unsized(int show) {
    dvs_builder_t *b = dvs_builder_create(0, NULL);
    dvs_builder_add_var(b, 0, 8, 0, 0, 255);
    dvs_builder_add_var(b, 1, 16, 1, -32768, 32767);
    dvs_builder_add_constraint(b, BIN(DVS_BIN_GT, V(0), dvs_builder_expr_const(b, 5, 1)));
    dvs_builder_add_constraint(b, BIN(DVS_BIN_GT, V(1), dvs_builder_expr_const(b, -5, 1)));
    dvs_builder_add_constraint(b, BIN(DVS_BIN_LT, V(0), dvs_builder_expr_const(b, 200, 0)));
    dvs_builder_add_constraint(b, BIN(DVS_BIN_LT, dvs_builder_expr_cast(b, V(1), 8, 0),
                                      dvs_builder_expr_const(b, 0x1ffffffffll, 0)));
    /* an extend of an unsized constant: its width must be given */
    dvs_builder_add_constraint(b, BIN(DVS_BIN_LT, V(1),
        dvs_builder_expr_extend(b, dvs_builder_expr_const(b, 3, 1), 32, 64, 1)));
    size_t size;
    dvs_problem_t *p = dvs_builder_finalize(b, &size);
    dvs_text_meta_free(roundtrip("unsized", p, size, NULL, 1, show));
    dvs_builder_free_problem(b, p, size);
    dvs_builder_destroy(b);
}

/* Hand-written text: comments, any order of declarations, errors. */
static void test_parse(void) {
    dvs_builder_t *b = dvs_builder_create(0, NULL);
    char why[256];
    size_t size;
    dvs_text_meta_t *m = NULL;
    const char *ok =
        "; a comment\n"
        "(dvs 1 (flags explicit)\n"
        "  (hard (< (zext 32 |a b|) 32'h10) @3 \"a < 16;\")  ; used before declared\n"
        "  (var |a b| u8 state)\n"
        "  (hard %0=(== y 4'b1010) (id 9))\n"
        "  (hard (! %0))\n"
        "  (var y u4 (bounds 0 12)))\n";
    dvs_problem_t *p = dvs_problem_parse_text(b, ok, strlen(ok), &size, &m, why, sizeof why);
    if (!p) fprintf(stderr, "parse failed: %s\n", why);
    CHECK(p != NULL);
    if (p) {
        CHECK(p->n_vars == 2 && p->n_constraints == 3);
        CHECK(m && m->n_cons == 3 && m->cons[0].line == 3 && m->cons[1].constraint_id == 9);
        CHECK(m && !strcmp(m->var_names[0], "a b"));
        CHECK(dvs_problem_validate(p, why, sizeof why) == 0);
        dvs_text_meta_free(roundtrip("hand-written", p, size, m, 0, 0));
        dvs_text_meta_free(m);
        dvs_builder_free_problem(b, p, size);
    }
    static const struct { const char *text, *why; } bad[] = {
        { "(dvs 2)", "1:6: text version 2" },
        { "(dvs 1 (var x u8) (hard (== x z)))", "1:31: variable 'z' is not declared" },
        { "(dvs 1 (var x u8)\n (hard (== x %3)))", "2:14: label %3 is not defined" },
        { "(dvs 1 (var x u8) (hard (frob x)))", "1:26: unknown operator 'frob'" },
        { "(dvs 1 (var x u8) (var x u4))", "1:24: 'x' is declared twice" },
        { "(dvs 1 (var x u8) (hard \"oops))", "1:25: unterminated string" },
        { "(dvs 1 (var x u8) (hard (== x 8'd1))", "1:37: expected an item, found end" },
        { "(dvs 1 (var x u8) (hard (== x 8'q1)))", "1:31: bad literal base" },
        { "(dvs 1 (var x u8) (hard (== x 1) @2:4))", "1:34: file 2 is not in" },
        { "(dvs 1 (array a u8) (hard (== a 1)))", "1:31: 'a' is an array" },
        { "(dvs 1 (flags explicit soft-iterx))", "1:24: unknown flag" },
    };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        why[0] = 0;
        p = dvs_problem_parse_text(b, bad[i].text, strlen(bad[i].text), &size, &m, why, sizeof why);
        CHECK(p == NULL && m == NULL);
        CHECK(!strncmp(why, bad[i].why, strlen(bad[i].why)));
        if (strncmp(why, bad[i].why, strlen(bad[i].why)))
            fprintf(stderr, "bad text %zu: got \"%s\", want \"%s...\"\n", i, why, bad[i].why);
    }
    /* the builder is usable after a failure */
    p = dvs_problem_parse_text(b, "(dvs 1)", 7, &size, NULL, why, sizeof why);
    CHECK(p != NULL && p->n_vars == 0);
    if (p) dvs_builder_free_problem(b, p, size);
    dvs_builder_destroy(b);
}

/* A printer given a short buffer: truncated, NUL-terminated, the full
 * length reported; a bad image refused. */
static void test_print_api(void) {
    dvs_builder_t *b = dvs_builder_create(0, NULL);
    dvs_builder_add_var(b, 0, 8, 0, 0, 255);
    dvs_builder_add_constraint(b, BIN(DVS_BIN_GT, V(0), K(3, 0, 8)));
    size_t size, len = 0;
    dvs_problem_t *p = dvs_builder_finalize(b, &size);
    char buf[8], why[128];
    CHECK(dvs_problem_write_text(p, size, NULL, buf, sizeof buf, &len, why, sizeof why) == 0);
    CHECK(len > sizeof buf && strlen(buf) == sizeof buf - 1);
    /* unaligned */
    char *u = malloc(size + 1);
    memcpy(u + 1, p, size);
    char *t1 = print(p, size, NULL), *t2 = print((const dvs_problem_t *)(u + 1), size, NULL);
    CHECK(t1 && t2 && !strcmp(t1, t2));
    free(t1); free(t2); free(u);
    /* a broken image */
    ((dvs_problem_t *)p)->magic = 0;
    CHECK(dvs_problem_write_text(p, size, NULL, NULL, 0, &len, why, sizeof why) == -1);
    CHECK(strstr(why, "magic") != NULL);
    /* a location in a file the table does not have */
    p->magic = DVS_PROBLEM_MAGIC;
    dvs_text_cons_t c = { .spec = p->constraints_head, .file = 3, .line = 9 };
    dvs_text_meta_t m = { .cons = &c, .n_cons = 1 };
    CHECK(dvs_problem_write_text(p, size, &m, NULL, 0, &len, why, sizeof why) == -1);
    dvs_builder_free_problem(b, p, size);
    dvs_builder_destroy(b);
}

/* dvs_handle_var(): what a program that has only the text learns of each
 * variable from the handle of the parsed problem */
static void test_handle_var(void) {
    static const char text[] = "(dvs 1 (flags explicit) (var a u8) (var b s32 state)"
                               " (var c u16) (hard (> a 8'd3)))";
    dvs_builder_t *b = dvs_builder_create(0, NULL);
    size_t size = 0;
    char why[128];
    dvs_problem_t *p = dvs_problem_parse_text(b, text, strlen(text), &size, NULL, why,
                                              sizeof why);
    CHECK(p != NULL);
    dvs_handle_t *h = p ? dvs_handle_new(p, size) : NULL;
    CHECK(h != NULL);
    uint32_t w = 0;
    uint8_t sg = 9, k = 9;
    CHECK(dvs_handle_var(h, 0, &w, &sg, &k) == 0 && w == 8 && sg == 0 && k == DVS_VAR_RAND);
    CHECK(dvs_handle_var(h, 1, &w, &sg, &k) == 0 && w == 32 && sg == 1 && k == DVS_VAR_STATE);
    CHECK(dvs_handle_var(h, 2, &w, NULL, NULL) == 0 && w == 16);
    CHECK(dvs_handle_var(h, 3, &w, &sg, &k) == -1);
    CHECK(dvs_handle_var(h, 4, &w, &sg, &k) == -1);
    CHECK(dvs_handle_var(NULL, 0, &w, &sg, &k) == -1);
    dvs_handle_free(h);
    if (p) dvs_builder_free_problem(b, p, size);
    dvs_builder_destroy(b);
}

int main(int argc, char **argv) {
    int show = argc > 1 && !strcmp(argv[1], "-v");
    test_scalars(show);
    test_arrays(show);
    test_unsized(show);
    test_parse();
    test_print_api();
    test_handle_var();
    printf("test_text: %d checks, %d failed\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
