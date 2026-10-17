/*
 * CaDiCaL backend for the dvs_sat seam (see dvs_sat_backend.h).
 *
 * Compiled only when DVS_WITH_CADICAL is defined. Uses CaDiCaL's C API
 * (ccadical.h) so this translation unit stays C; the C++ dependency lives in
 * the linked static archive. Unlike the kissat backend, assumptions are real
 * per-solve IPASIR assumptions (cleared after each solve) and failed() reports
 * genuine unsat-core membership.
 *
 * NOTE: CaDiCaL manages its own memory; the ccadical API has no allocator
 * injection, so `alloc` is used only for this backend's own bookkeeping struct.
 * This is an intentional divergence from kissat's pool routing — CaDiCaL is not
 * part of the lightweight/embeddable build where that discipline matters.
 */

#include <stdlib.h>
#include <string.h>

#include "dvs_sat_backend.h"
#include "ccadical.h"

/*
 * Variable translation. Our variable ids are AIG node ids, and callers may use
 * any id at any time, including after a solve. CaDiCaL's bounded variable
 * addition ('factor') takes ids above the highest one it has seen for its own
 * extension variables, so passing our ids through would collide. Instead every
 * variable we use is declared with declare_more_variables(), whose ids BVA
 * never takes, and literals are translated both ways. A clause is buffered
 * until its terminating 0 because declaring needs the READY state, which a
 * half-added clause is not in.
 */
typedef struct {
    dvs_alloc_t *alloc;
    CCaDiCaL    *solver;
    int          configured;  /* left CONFIGURING: options are now fatal to set */
    int         *ext2cd;      /* our var -> CaDiCaL var; 0 = not declared */
    size_t       ext_cap;
    int         *clause;      /* literals (ours) of the clause being added */
    size_t       cl_n, cl_cap;
    int         *tmp;         /* translated literals, cap tmp_cap */
    size_t       tmp_cap;
} cadical_impl_t;

static void *cd_xalloc(dvs_alloc_t *a, size_t sz) {
    if (a) return DVS_ALLOC(a, sz);
    return malloc(sz);
}
static void cd_xfree(dvs_alloc_t *a, void *p, size_t sz) {
    if (a) { DVS_RELEASE(a, p, sz); return; }
    free(p);
}

static void cd_destroy(void *impl, dvs_alloc_t *alloc) {
    cadical_impl_t *c = (cadical_impl_t *)impl;
    if (!c) return;
    if (c->solver) ccadical_release(c->solver);
    if (c->ext2cd) cd_xfree(alloc, c->ext2cd, c->ext_cap * sizeof(int));
    if (c->clause) cd_xfree(alloc, c->clause, c->cl_cap * sizeof(int));
    if (c->tmp) cd_xfree(alloc, c->tmp, c->tmp_cap * sizeof(int));
    cd_xfree(alloc, c, sizeof(*c));
}

/* Grow an int array to hold at least `need` entries (doubling), zero-filling
 * the new part. Returns 0 on success. */
static int cd_grow(dvs_alloc_t *a, int **arr, size_t *cap, size_t need) {
    if (need <= *cap) return 0;
    size_t nc = *cap ? *cap : 256;
    while (nc < need) nc *= 2;
    int *nb = (int *)cd_xalloc(a, nc * sizeof(int));
    if (!nb) return -1;
    if (*arr) memcpy(nb, *arr, *cap * sizeof(int));
    memset(nb + *cap, 0, (nc - *cap) * sizeof(int));
    if (*arr) cd_xfree(a, *arr, *cap * sizeof(int));
    *arr = nb;
    *cap = nc;
    return 0;
}

/* CaDiCaL literal for one of ours, or 0 if its variable is not declared. */
static int cd_lookup(const cadical_impl_t *c, int lit) {
    int v = lit < 0 ? -lit : lit;
    if ((size_t)v >= c->ext_cap) return 0;
    int cv = c->ext2cd[v];
    return lit < 0 ? -cv : cv;
}

/* Declare every undeclared variable among lits[0..n) in one batch. Must be
 * called in the READY state (not between the literals of a clause). */
static void cd_declare(cadical_impl_t *c, const int *lits, size_t n) {
    int k = 0;
    for (size_t i = 0; i < n; i++) {
        int v = lits[i] < 0 ? -lits[i] : lits[i];
        if ((size_t)v >= c->ext_cap &&
            cd_grow(c->alloc, &c->ext2cd, &c->ext_cap, (size_t)v + 1) != 0)
            abort(); /* out of memory: a dropped literal would be unsound */
        if (c->ext2cd[v] == 0) {
            c->ext2cd[v] = -1; /* counted; assigned below */
            k++;
        }
    }
    if (k == 0) return;
    int next = ccadical_declare_more_variables(c->solver, k) - k + 1;
    for (size_t i = 0; i < n; i++) {
        int v = lits[i] < 0 ? -lits[i] : lits[i];
        if (c->ext2cd[v] == -1) c->ext2cd[v] = next++;
    }
}

static void cd_reserve(void *impl, dvs_sat_var_t max_var) {
    /* A sizing hint only. Variables are declared on first use, so CaDiCaL's
     * own tables grow as needed. */
    cadical_impl_t *c = (cadical_impl_t *)impl;
    c->configured = 1;
    if (max_var > 0 && cd_grow(c->alloc, &c->ext2cd, &c->ext_cap, (size_t)max_var + 1) != 0)
        abort();
}

static void cd_add(void *impl, dvs_sat_lit_t lit) {
    cadical_impl_t *c = (cadical_impl_t *)impl;
    c->configured = 1;
    if (lit != 0) {
        if (cd_grow(c->alloc, &c->clause, &c->cl_cap, c->cl_n + 1) != 0) abort();
        c->clause[c->cl_n++] = (int)lit;
        return;
    }
    /* End of clause (an empty buffer is the empty clause: pass the 0 on). */
    cd_declare(c, c->clause, c->cl_n);
    for (size_t i = 0; i < c->cl_n; i++)
        ccadical_add(c->solver, cd_lookup(c, c->clause[i]));
    ccadical_add(c->solver, 0);
    c->cl_n = 0;
}

static int cd_solve(void *impl, const dvs_sat_lit_t *assumps, size_t n) {
    cadical_impl_t *c = (cadical_impl_t *)impl;
    c->configured = 1;
    if (n) {
        /* Translate into a scratch copy: assumps is dvs_sat_lit_t, not int. */
        if (cd_grow(c->alloc, &c->tmp, &c->tmp_cap, n) != 0) abort();
        for (size_t i = 0; i < n; i++) c->tmp[i] = (int)assumps[i];
        cd_declare(c, c->tmp, n);
    }
    /* Real IPASIR assumptions: valid for this solve only, cleared afterward. */
    for (size_t i = 0; i < n; i++) {
        ccadical_assume(c->solver, cd_lookup(c, c->tmp[i]));
    }
    return ccadical_solve(c->solver); /* 10 SAT / 20 UNSAT / 0 UNKNOWN */
}

static dvs_sat_lit_t cd_value(void *impl, dvs_sat_var_t var) {
    cadical_impl_t *c = (cadical_impl_t *)impl;
    int cv = cd_lookup(c, (int)var);
    /* A variable CaDiCaL never saw is false, as ccadical_val reports for an
     * id above its maximum. */
    if (cv == 0) return -(dvs_sat_lit_t)var;
    /* ccadical_val(lit) returns +lit if true, -lit if false. */
    return ccadical_val(c->solver, cv) > 0 ? (dvs_sat_lit_t)var : -(dvs_sat_lit_t)var;
}

static int cd_failed(void *impl, dvs_sat_lit_t lit) {
    cadical_impl_t *c = (cadical_impl_t *)impl;
    int cl = cd_lookup(c, (int)lit);
    if (cl == 0) return 0; /* never assumed, so not in the core */
    return ccadical_failed(c->solver, cl) ? 1 : 0;
}

static void cd_set_seed(void *impl, uint64_t seed) {
    cadical_impl_t *c = (cadical_impl_t *)impl;
    /* CaDiCaL aborts on an option set once clauses exist; a re-solve of a live
     * instance (dvs_bbsolver_resolve) keeps the seed it started with. */
    if (!c->solver || seed == 0 || c->configured) return;
    int cs = (int)((seed ^ (seed >> 32)) & 0x7FFFFFFF);
    if (cs == 0) cs = 1;
    ccadical_set_option(c->solver, "seed", cs);
    /* CaDiCaL has no kissat-style "lucky"; the initial decision phase is the
     * available diversity knob. Contract is per-seed determinism only, so the
     * exact distribution may differ from kissat (documented). */
    ccadical_set_option(c->solver, "phase", (int)(seed & 1u));
}

static void cd_set_conflict_limit(void *impl, uint32_t limit) {
    cadical_impl_t *c = (cadical_impl_t *)impl;
    /* wrapper contract: 0 == unlimited; CaDiCaL uses -1 for no limit. */
    ccadical_limit(c->solver, "conflicts", limit == 0 ? -1 : (int)limit);
}
static void cd_set_decision_limit(void *impl, uint32_t limit) {
    cadical_impl_t *c = (cadical_impl_t *)impl;
    ccadical_limit(c->solver, "decisions", limit == 0 ? -1 : (int)limit);
}

static void cd_set_terminate(void *impl, void *state, int (*fn)(void *)) {
    cadical_impl_t *c = (cadical_impl_t *)impl;
    if (c && c->solver) ccadical_set_terminate(c->solver, state, fn);
}

/* CaDiCaL polls the set_terminate callback during solve, so a peer merely
 * raising the shared stop flag already aborts it — no separate interrupt call
 * is needed (and ccadical exposes no synchronous terminate). No-op. */
static void cd_interrupt(void *impl) { (void)impl; }

/* CaDiCaL exposes no kissat-style clause-arena words; telemetry returns 0. */
static size_t cd_arena_zero(void *impl) { (void)impl; return 0; }

static void cd_set_sampling(void *impl, int on) {
    cadical_impl_t *c = (cadical_impl_t *)impl;
    ccadical_set_option(c->solver, "lucky", on ? 0 : 1);
}

static void cd_phase(void *impl, dvs_sat_lit_t lit) {
    cadical_impl_t *c = (cadical_impl_t *)impl;
    int l = (int)lit;
    cd_declare(c, &l, 1);
    ccadical_phase(c->solver, cd_lookup(c, l));
}

static const dvs_sat_vtbl CADICAL_VTBL = {
    .incremental        = 1,   /* real assumptions + post-solve clause add */
    .destroy            = cd_destroy,
    .reserve            = cd_reserve,
    .add                = cd_add,
    .solve              = cd_solve,
    .value              = cd_value,
    .failed             = cd_failed,
    .set_seed           = cd_set_seed,
    .set_conflict_limit = cd_set_conflict_limit,
    .set_decision_limit = cd_set_decision_limit,
    .set_terminate      = cd_set_terminate,
    .set_sampling       = cd_set_sampling,
    .phase              = cd_phase,
    .arena_size_bytes     = cd_arena_zero,
    .arena_capacity_bytes = cd_arena_zero,
    .arena_save_mark      = cd_arena_zero,
};

void *dvs_sat_cadical_create(dvs_alloc_t *alloc, const dvs_sat_vtbl **vt_out) {
    cadical_impl_t *c = (cadical_impl_t *)cd_xalloc(alloc, sizeof(*c));
    if (!c) return NULL;
    memset(c, 0, sizeof(*c));
    c->alloc  = alloc;
    c->solver = ccadical_init();
    if (!c->solver) {
        cd_xfree(alloc, c, sizeof(*c));
        return NULL;
    }
    ccadical_set_option(c->solver, "quiet", 1);
    /* CaDiCaL 3.x defaults to checking that every variable is declared before
     * use (factorcheck=1, active while the 'factor' technique is on). Our seam
     * uses the classic IPASIR streaming contract where add() implicitly defines
     * variables, so disable the check (this does not disable 'factor' itself). */
    ccadical_set_option(c->solver, "factorcheck", 0);
    /* No bounded variable addition: 'factor' mints extension variables past
     * our max var during a solve, and our variable ids are AIG node ids, so the
     * next clause added after that solve (an incremental assert, an array
     * lemma) collides with one and CaDiCaL aborts. Every CaDiCaL user here is
     * incremental. DV_CADICAL_FACTOR=1 turns it on for A/B tests. */
    {
        const char *f = getenv("DV_CADICAL_FACTOR");
        ccadical_set_option(c->solver, "factor", f && f[0] == '1' ? 1 : 0);
    }
    *vt_out = &CADICAL_VTBL;
    return c;
}
