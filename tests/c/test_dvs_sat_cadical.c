/*
 * CaDiCaL backend tests for the dvs_sat seam.
 *
 * Validates (a) one-shot parity with kissat and (b) the *real* incremental
 * behavior kissat cannot provide: assumptions that are local to a single solve,
 * unsat-core membership via failed(), and clause addition between solves.
 *
 * Skips cleanly (reporting success) when built with -DDVS_WITH_CADICAL=OFF, so
 * the pure-C build still runs this test binary without a CaDiCaL dependency.
 */

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>

#include "dvs_sat.h"

static int failures = 0;
#define CHECK(c, msg) do { \
    if (!(c)) { fprintf(stderr, "FAIL %s\n", msg); failures++; } \
    else printf("PASS %s\n", msg); } while (0)

/* One-shot SAT / UNSAT, matching kissat semantics. */
static void test_one_shot(void) {
    dvs_sat_t *s = dvs_sat_new_backend(NULL, DVS_SAT_BACKEND_CADICAL);
    CHECK(dvs_sat_backend(s) == DVS_SAT_BACKEND_CADICAL, "backend is cadical");
    /* (x1) & (-x1 | x2)  =>  SAT with x1=T, x2=T */
    dvs_sat_add_unit(s, 1);
    dvs_sat_add_binary(s, -1, 2);
    CHECK(dvs_sat_solve(s) == DVS_SAT_SAT, "one-shot SAT");
    CHECK(dvs_sat_value(s, 1) == 1, "x1 true");
    CHECK(dvs_sat_value(s, 2) == 2, "x2 true");
    dvs_sat_free(s);

    s = dvs_sat_new_backend(NULL, DVS_SAT_BACKEND_CADICAL);
    dvs_sat_add_unit(s, 1);
    dvs_sat_add_unit(s, -1);
    CHECK(dvs_sat_solve(s) == DVS_SAT_UNSAT, "one-shot UNSAT");
    dvs_sat_free(s);
}

/* Assumptions are local to a solve: the same clause DB is SAT, then UNSAT under
 * conflicting assumptions, then SAT again once the assumptions are gone. kissat
 * cannot do this (its stub makes assumptions permanent unit clauses). */
static void test_incremental_assumptions(void) {
    dvs_sat_t *s = dvs_sat_new_backend(NULL, DVS_SAT_BACKEND_CADICAL);
    /* single clause (x1 | x2) */
    dvs_sat_add_binary(s, 1, 2);

    CHECK(dvs_sat_solve(s) == DVS_SAT_SAT, "clause SAT (no assumptions)");

    /* assume x1 false => x2 forced true */
    dvs_sat_assume(s, -1);
    CHECK(dvs_sat_solve(s) == DVS_SAT_SAT, "SAT under assume(-x1)");
    CHECK(dvs_sat_value(s, 2) == 2, "x2 forced true under assume(-x1)");

    /* assume x1 false AND x2 false => UNSAT (clause needs one true) */
    dvs_sat_assume(s, -1);
    dvs_sat_assume(s, -2);
    CHECK(dvs_sat_solve(s) == DVS_SAT_UNSAT, "UNSAT under assume(-x1,-x2)");
    /* both assumptions are in the core */
    CHECK(dvs_sat_failed(s, -1) == 1, "failed(-x1) reports core membership");
    CHECK(dvs_sat_failed(s, -2) == 1, "failed(-x2) reports core membership");

    /* assumptions cleared => SAT again (they were never permanent) */
    CHECK(dvs_sat_solve(s) == DVS_SAT_SAT, "SAT again after assumptions cleared");
    dvs_sat_free(s);
}

/* Adding clauses between solves (true incrementality). */
static void test_incremental_add(void) {
    dvs_sat_t *s = dvs_sat_new_backend(NULL, DVS_SAT_BACKEND_CADICAL);
    dvs_sat_add_binary(s, 1, 2);              /* (x1 | x2) */
    CHECK(dvs_sat_solve(s) == DVS_SAT_SAT, "add: initial SAT");

    dvs_sat_add_unit(s, -1);                  /* + (-x1) : x1 false */
    CHECK(dvs_sat_solve(s) == DVS_SAT_SAT, "add: SAT after (-x1)");
    CHECK(dvs_sat_value(s, 2) == 2, "add: x2 true after (-x1)");

    dvs_sat_add_unit(s, -2);                  /* + (-x2) : now UNSAT */
    CHECK(dvs_sat_solve(s) == DVS_SAT_UNSAT, "add: UNSAT after (-x1,-x2)");
    dvs_sat_free(s);
}

/* Selector-literal push/pop: base clauses persist; per-frame clauses are added
 * on push and disabled on pop. Mirrors a BMC-style unroll (assert base, then
 * push/assert-depth/check/pop per depth). */
static void test_push_pop_scoping(void) {
    dvs_sat_t *s = dvs_sat_new_backend(NULL, DVS_SAT_BACKEND_CADICAL);
    dvs_sat_add_binary(s, 1, 2);                 /* base: (x1 | x2), permanent */
    CHECK(dvs_sat_solve(s) == DVS_SAT_SAT, "scope: base SAT");

    /* frame that conflicts with the base */
    dvs_sat_push(s);
    dvs_sat_add_unit(s, -1);
    dvs_sat_add_unit(s, -2);                     /* x1=F, x2=F vs base => UNSAT */
    CHECK(dvs_sat_solve(s) == DVS_SAT_UNSAT, "scope: frame UNSAT");
    dvs_sat_pop(s);
    CHECK(dvs_sat_solve(s) == DVS_SAT_SAT, "scope: base restored after pop");

    /* frame that forces a value */
    dvs_sat_push(s);
    dvs_sat_add_unit(s, -1);                     /* x1=F => x2 forced true */
    CHECK(dvs_sat_solve(s) == DVS_SAT_SAT, "scope: forcing frame SAT");
    CHECK(dvs_sat_value(s, 2) == 2, "scope: x2 forced true in frame");
    dvs_sat_pop(s);
    CHECK(dvs_sat_solve(s) == DVS_SAT_SAT, "scope: SAT after second pop");
    dvs_sat_free(s);
}

/* Nested frames: popping an inner frame keeps the outer frame's clauses. */
static void test_nested_scoping(void) {
    dvs_sat_t *s = dvs_sat_new_backend(NULL, DVS_SAT_BACKEND_CADICAL);
    dvs_sat_add_binary(s, 1, 2);                 /* base: (x1 | x2) */

    dvs_sat_push(s);                             /* frame A */
    dvs_sat_add_unit(s, -1);                     /* x1=F => x2=T */
    dvs_sat_push(s);                             /* frame B */
    dvs_sat_add_unit(s, -2);                     /* x2=F => with A+base UNSAT */
    CHECK(dvs_sat_solve(s) == DVS_SAT_UNSAT, "nested: A+B UNSAT");
    dvs_sat_pop(s);                              /* drop B only */
    CHECK(dvs_sat_solve(s) == DVS_SAT_SAT, "nested: SAT with only A after inner pop");
    CHECK(dvs_sat_value(s, 2) == 2, "nested: x2 still forced by A");
    dvs_sat_pop(s);                              /* drop A */
    CHECK(dvs_sat_solve(s) == DVS_SAT_SAT, "nested: base-only SAT after outer pop");
    CHECK(!dvs_sat_is_tainted(s), "nested: never tainted on incremental backend");
    dvs_sat_free(s);
}

/* Bounded variable addition ('factor') mints extension variables above the
 * highest variable CaDiCaL has seen. Our variable ids are AIG node ids, and the
 * seam lets callers use any id at any time, so a variable first used after a
 * solve (an incremental assert, a push selector) can be one CaDiCaL already
 * took for itself. The formula below makes 'factor' fire during the first
 * solve: a complete bipartite block of binary clauses (x_a | x_b),
 * a in 1..8, b in 9..16, which BVA replaces by 16 binaries through one new
 * variable, plus random 3-SAT on 1..300 so the solve is not trivial. Checked
 * with ccadical_vars(): CaDiCaL reports 301 variables after the solve. */
#define FX_N 300
static uint32_t fx_state;
static uint32_t fx_rand(void) {
    fx_state ^= fx_state << 13; fx_state ^= fx_state >> 17; fx_state ^= fx_state << 5;
    return fx_state;
}
static dvs_sat_lit_t fx_clauses[64 + FX_N * 4 + 2][3];
static int fx_n;
static int fx_model_ok(dvs_sat_t *s) {
    for (int i = 0; i < fx_n; i++) {
        int sat = 0;
        for (int j = 0; j < 3 && fx_clauses[i][j]; j++) {
            dvs_sat_lit_t l = fx_clauses[i][j];
            dvs_sat_var_t v = l < 0 ? -l : l;
            if (dvs_sat_value(s, v) == l) sat = 1;
        }
        if (!sat) return 0;
    }
    return 1;
}
static void test_factor_extension_vars(void) {
    /* Force 'factor' on whatever the default is: this test is about it. */
    setenv("DV_CADICAL_FACTOR", "1", 1);
    dvs_sat_t *s = dvs_sat_new_backend(NULL, DVS_SAT_BACKEND_CADICAL);
    fx_state = 2;
    fx_n = 0;
    for (int a = 1; a <= 8; a++)
        for (int b = 9; b <= 16; b++) {
            fx_clauses[fx_n][0] = a; fx_clauses[fx_n][1] = b; fx_clauses[fx_n][2] = 0;
            fx_n++;
        }
    for (int i = 0; i < FX_N * 4; i++) {
        for (int j = 0; j < 3; j++) {
            dvs_sat_lit_t v = (dvs_sat_lit_t)(1 + fx_rand() % FX_N);
            fx_clauses[fx_n][j] = (fx_rand() & 1) ? v : -v;
        }
        fx_n++;
    }
    for (int i = 0; i < fx_n; i++) {
        for (int j = 0; j < 3 && fx_clauses[i][j]; j++) dvs_sat_add(s, fx_clauses[i][j]);
        dvs_sat_add(s, 0);
    }
    CHECK(dvs_sat_solve(s) == DVS_SAT_SAT, "factor: base SAT");
    CHECK(fx_model_ok(s), "factor: base model satisfies every clause");

    /* First use of FX_N+1 after the solve: the id BVA took for itself. */
    const dvs_sat_var_t x = FX_N + 1, y = FX_N + 2;
    dvs_sat_add_binary(s, (dvs_sat_lit_t)x, -1);
    dvs_sat_add_binary(s, -(dvs_sat_lit_t)x, 2);
    fx_clauses[fx_n][0] = (dvs_sat_lit_t)x; fx_clauses[fx_n][1] = -1; fx_clauses[fx_n][2] = 0; fx_n++;
    fx_clauses[fx_n][0] = -(dvs_sat_lit_t)x; fx_clauses[fx_n][1] = 2; fx_clauses[fx_n][2] = 0; fx_n++;
    int rc = dvs_sat_solve(s);
    CHECK(rc == DVS_SAT_SAT || rc == DVS_SAT_UNSAT, "factor: solve after new variable");
    if (rc == DVS_SAT_SAT)
        CHECK(fx_model_ok(s), "factor: model after new variable satisfies every clause");

    /* Push selectors are minted above the highest variable seen. */
    dvs_sat_push(s);
    dvs_sat_add_unit(s, (dvs_sat_lit_t)y);
    rc = dvs_sat_solve(s);
    CHECK(rc != DVS_SAT_UNKNOWN, "factor: solve inside a frame");
    if (rc == DVS_SAT_SAT) {
        CHECK(dvs_sat_value(s, y) == (dvs_sat_lit_t)y, "factor: frame unit holds");
        CHECK(fx_model_ok(s), "factor: frame model satisfies every clause");
    }
    dvs_sat_pop(s);

    /* An assumption on a variable never seen, and its core membership. */
    const dvs_sat_var_t z = FX_N + 10;
    dvs_sat_add_binary(s, -(dvs_sat_lit_t)z, -(dvs_sat_lit_t)y);
    dvs_sat_assume(s, (dvs_sat_lit_t)z);
    dvs_sat_assume(s, (dvs_sat_lit_t)y);
    CHECK(dvs_sat_solve(s) == DVS_SAT_UNSAT, "factor: UNSAT under assume(z, y)");
    CHECK(dvs_sat_failed(s, (dvs_sat_lit_t)z) || dvs_sat_failed(s, (dvs_sat_lit_t)y),
          "factor: core names z or y");
    dvs_sat_free(s);
    unsetenv("DV_CADICAL_FACTOR");
}

int main(void) {
    if (!dvs_sat_has_cadical()) {
        printf("SKIP: built without DVS_WITH_CADICAL (pure-C build)\n");
        return 0;
    }
    test_one_shot();
    test_incremental_assumptions();
    test_incremental_add();
    test_push_pop_scoping();
    test_nested_scoping();
    test_factor_extension_vars();
    if (failures) { fprintf(stderr, "%d failures\n", failures); return 1; }
    printf("all cadical backend tests passed\n");
    return 0;
}
