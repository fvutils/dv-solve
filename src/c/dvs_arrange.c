/**
 * dvs_arrange.c -- dv_solve.arrange's Arrangement in C (see dvs_arrange.h).
 *
 * Each function mirrors the Python method of the same name and makes the
 * same context calls in the same order, building each problem's
 * expressions in the same order: the context's search then sees the same
 * problem and draws the same solution for a seed.
 */
#include <stdlib.h>
#include <string.h>

#include "dvs_arrange.h"
#include "dvs_problem.h"

#define ARR_ERR     (-1003)     /* a context call failed otherwise */
#define ARR_NOTYET  (-1004)     /* not ported yet (level growth, share) */
#define SCRATCH     (1u << 20)

#define PUSH(arr, n, cap, val) do {                                        \
        if ((n) == (cap)) {                                                \
            uint32_t c_ = (cap) ? 2 * (cap) : 8;                           \
            void *p_ = realloc((arr), c_ * sizeof(*(arr)));                \
            if (!p_) return ARR_ERR;                                       \
            (arr) = p_; (cap) = c_;                                        \
        }                                                                  \
        (arr)[(n)++] = (val);                                              \
    } while (0)

/* an interval of a hull leaf; known 0: unbounded (Python's None) */
typedef struct {
    int64_t lo, hi;
    int known;
} iv_t;

typedef struct {
    uint32_t n_vars;
    uint32_t n_out, n_in;
    uint32_t *out_off, *out_len, *out_vars;
    uint32_t *in_off, *in_len, *in_vars;
    uint32_t *n_cand;               /* per input port */
    dvs_arr_port_t **cand;
    uint32_t *n_offers;             /* per input port (rows of in_len) */
    int64_t **offers;
    uint32_t n_fixed;
    uint32_t *fixed_vars;
    int64_t *fixed_vals;
    uint32_t n_ranges;
    uint32_t *range_vars;
    int64_t *range_lo, *range_hi;
    const dvs_problem_t *prob;      /* the caller's, kept for the reach hulls */
    dvs_ctx_t *tctx;                /* its own context (template_ctx) */
    int tctx_state;                 /* 0: not made, 1: made, 2: no solution */
    uint8_t *allow_state;           /* per input port: 0 not yet, 1 none, 2 allow[p] */
    iv_t **allow;                   /* _input_hull of each input port */
} tmpl_t;

/* a template's output hulls at one depth (Python's Dict[str, Hull]):
 * present 0 when no instance can be; out over out_vars, in their order */
typedef struct {
    int present;
    iv_t *out;
} reach_t;

typedef struct {
    uint32_t tid, presence, base, serves, level;
} inst_t;

typedef struct {
    uint32_t lit, demand, supplier;     /* supplier: instance, or NONE */
} bind_t;

typedef struct {
    uint32_t n_leaves;
    uint32_t *leaves;
    uint32_t owner;                     /* instance, or NONE */
    uint32_t n_ext;
    dvs_arr_port_t *ext;
    int exactly_one;
    uint32_t *bindings, n_bind, cap_bind;
    uint32_t grow;                      /* NONE: cannot grow */
    int grown, capped;
    uint32_t level;
    uint32_t n_ranges;                  /* leaf -> its declared range */
    uint32_t *range_vars;
    int64_t *range_lo, *range_hi;
    int has_offers;                     /* the union of its offers' hulls */
    iv_t *offer_hull;
    int hull_state;                     /* _demand_hull_of: 0 not yet, 1 none, 2 */
    iv_t *hull;
} demand_t;

/* an offer: n leaves (fixed values or variables) and a presence */
typedef struct {
    const dvs_arr_leaf_t *leaves;
    uint32_t pres;
} offer_t;

/* _mark: the growth state, for rewind */
typedef struct {
    uint32_t cp, n_inst, n_dem, n_bind, built, n_roots;
    uint32_t *free_of;
    uint32_t *root_d, *root_grow;
    uint8_t *root_grown, *root_capped;
} mark_t;

struct dvs_arrange {
    dvs_ctx_t *ctx;
    uint32_t limit;
    int levels;
    uint32_t short_restarts;
    int32_t max_levels;
    tmpl_t *tmpl; uint32_t n_tmpl, cap_tmpl;
    inst_t *inst; uint32_t n_inst, cap_inst;
    demand_t *dem; uint32_t n_dem, cap_dem;
    bind_t *bind; uint32_t n_bind, cap_bind;
    uint32_t *free_of;                  /* instance -> its "serves none yet" bit */
    uint32_t built;
    uint32_t rounds;
    int unsat, full;
    int64_t *values; uint32_t n_values;
    void *buf;                          /* scratch problem */
    reach_t **reach; uint32_t n_reach;  /* _reach: per depth, per template */
    int32_t fixpoint;                   /* -1: the hulls still grow */
    uint32_t skipped;
    int32_t unsat_d, unsat_j;           /* unsat_reach (-1: none / no leaf) */
    int32_t excl_d, excl_j;             /* _excluded */
    int pruned_done, pruned;            /* _pruned_done; _pruned: mark stands */
    int32_t pruned_from;                /* -1: None */
    mark_t mark;
};

/* ------------------------------------------------------------ problems */
static dvs_problem_t *scratch(dvs_arrange_t *a)
{
    return solve_problem_init(a->buf, SCRATCH);
}

static int add(dvs_arrange_t *a, dvs_problem_t *sp, uint32_t guard)
{
    int rc = guard == DVS_ARR_NONE ? dvs_solver_add_constraint(a->ctx, sp)
                                   : dvs_solver_add_constraint_guarded(a->ctx, sp, guard);
    if (rc == -2) return DVS_ARR_UNSAT;
    if (rc == -1) return DVS_ARR_FULL;
    return rc != 0 ? ARR_ERR : 0;
}

static int new_bit(dvs_arrange_t *a, int first, uint32_t *out)
{
    uint32_t v = dvs_solver_n_vars(a->ctx);
    dvs_problem_t *sp = scratch(a);
    int rc;
    problem_add_var(sp, v, 1, 0, 0, 1);
    if ((rc = add(a, sp, DVS_ARR_NONE)) != 0) return rc;
    if (first && dvs_solver_mark_first(a->ctx, v) != 0) return ARR_ERR;
    *out = v;
    return 0;
}

static int pin(dvs_arrange_t *a, uint32_t v, int64_t value)
{
    dvs_problem_t *sp = scratch(a);
    dvs_expr_t x = expr_var(sp, v);
    if (problem_add_constraint(sp, expr_binary(sp, DVS_BIN_EQ, x, expr_const(sp, value, 0)))
            == EXPR_NULL)
        return ARR_ERR;
    return add(a, sp, DVS_ARR_NONE);
}

static dvs_expr_t sum(dvs_problem_t *sp, uint32_t n, const uint32_t *lits)
{
    dvs_expr_t e = expr_const(sp, 0, 0);
    for (uint32_t i = 0; i < n; i++)
        e = expr_binary(sp, DVS_BIN_ADD, e, expr_var(sp, lits[i]));
    return e;
}

/* sum(lits) op rhs, rhs a variable or NONE for the constant 1 */
static int relate(dvs_arrange_t *a, uint32_t n, const uint32_t *lits, int op, uint32_t rhs)
{
    dvs_problem_t *sp = scratch(a);
    dvs_expr_t r = rhs == DVS_ARR_NONE ? expr_const(sp, 1, 0) : expr_var(sp, rhs);
    dvs_expr_t s = sum(sp, n, lits);
    if (problem_add_constraint(sp, expr_binary(sp, op, s, r)) == EXPR_NULL)
        return ARR_ERR;
    return add(a, sp, DVS_ARR_NONE);
}

/* ------------------------------------------------------------ building */
dvs_arrange_t *dvs_arrange_new(dvs_ctx_t *ctx, uint32_t limit, int growth,
                               uint32_t short_restarts, int32_t max_levels)
{
    dvs_arrange_t *a;
    if (growth != DVS_ARR_GROW_LEVELS && growth != DVS_ARR_GROW_PATH)
        return NULL;
    a = calloc(1, sizeof(*a));
    if (!a) return NULL;
    a->buf = malloc(SCRATCH);
    if (!a->buf) { free(a); return NULL; }
    a->ctx = ctx;
    a->limit = limit;
    a->levels = growth == DVS_ARR_GROW_LEVELS;
    a->short_restarts = short_restarts;
    a->max_levels = max_levels;
    a->fixpoint = a->unsat_d = a->unsat_j = a->excl_d = a->excl_j = -1;
    a->pruned_from = -1;
    return a;
}

void dvs_arrange_free(dvs_arrange_t *a)
{
    if (!a) return;
    for (uint32_t i = 0; i < a->n_tmpl; i++) {
        tmpl_t *t = &a->tmpl[i];
        for (uint32_t p = 0; p < t->n_in; p++) { free(t->cand[p]); free(t->offers[p]); }
        free(t->out_off); free(t->out_len); free(t->out_vars);
        free(t->in_off); free(t->in_len); free(t->in_vars);
        free(t->n_cand); free(t->cand); free(t->n_offers); free(t->offers);
        free(t->fixed_vars); free(t->fixed_vals);
        free(t->range_vars); free(t->range_lo); free(t->range_hi);
        if (t->tctx) dvs_solver_destroy(t->tctx);
        for (uint32_t p = 0; t->allow && p < t->n_in; p++) free(t->allow[p]);
        free(t->allow); free(t->allow_state);
    }
    for (uint32_t i = 0; i < a->n_dem; i++) {
        demand_t *d = &a->dem[i];
        free(d->leaves); free(d->ext); free(d->bindings);
        free(d->range_vars); free(d->range_lo); free(d->range_hi);
        free(d->offer_hull); free(d->hull);
    }
    for (uint32_t k = 0; k < a->n_reach; k++) {
        for (uint32_t i = 0; i < a->n_tmpl; i++) free(a->reach[k][i].out);
        free(a->reach[k]);
    }
    free(a->reach);
    free(a->mark.free_of); free(a->mark.root_d); free(a->mark.root_grow);
    free(a->mark.root_grown); free(a->mark.root_capped);
    free(a->tmpl); free(a->inst); free(a->dem); free(a->bind);
    free(a->free_of); free(a->values); free(a->buf);
    free(a);
}

static void *dup(const void *p, size_t n)
{
    void *q = malloc(n ? n : 1);
    if (q && n) memcpy(q, p, n);
    return q;
}

static int ports(uint32_t n, const uint32_t *len, const uint32_t *vars, uint32_t n_vars,
                 uint32_t **off_o, uint32_t **len_o, uint32_t **vars_o)
{
    uint32_t tot = 0;
    *off_o = malloc((n ? n : 1) * sizeof(uint32_t));
    if (!*off_o) return ARR_ERR;
    for (uint32_t j = 0; j < n; j++) { (*off_o)[j] = tot; tot += len[j]; }
    for (uint32_t i = 0; i < tot; i++)
        if (vars[i] >= n_vars) return -4;
    *len_o = dup(len, n * sizeof(uint32_t));
    *vars_o = dup(vars, tot * sizeof(uint32_t));
    return *len_o && *vars_o ? 0 : ARR_ERR;
}

int dvs_arrange_template(dvs_arrange_t *a, const dvs_problem_t *p,
                         uint32_t n_out, const uint32_t *out_len, const uint32_t *out_vars,
                         uint32_t n_in, const uint32_t *in_len, const uint32_t *in_vars,
                         uint32_t n_fixed, const uint32_t *fixed_vars,
                         const int64_t *fixed_vals,
                         uint32_t n_ranges, const uint32_t *range_vars,
                         const int64_t *range_lo, const int64_t *range_hi)
{
    tmpl_t t;
    int tid = dvs_solver_add_template(a->ctx, p), rc;
    if (tid < 0) return tid;
    memset(&t, 0, sizeof(t));
    t.n_vars = dvs_template_n_vars(a->ctx, (uint32_t)tid);
    for (uint32_t i = 0; i < n_fixed; i++)
        if (fixed_vars[i] >= t.n_vars) return -4;
    t.n_out = n_out;
    t.n_in = n_in;
    if ((rc = ports(n_out, out_len, out_vars, t.n_vars, &t.out_off, &t.out_len, &t.out_vars))
        || (rc = ports(n_in, in_len, in_vars, t.n_vars, &t.in_off, &t.in_len, &t.in_vars)))
        return rc;
    t.n_cand = calloc(n_in ? n_in : 1, sizeof(uint32_t));
    t.cand = calloc(n_in ? n_in : 1, sizeof(*t.cand));
    t.n_offers = calloc(n_in ? n_in : 1, sizeof(uint32_t));
    t.offers = calloc(n_in ? n_in : 1, sizeof(*t.offers));
    t.n_fixed = n_fixed;
    t.fixed_vars = dup(fixed_vars, n_fixed * sizeof(uint32_t));
    t.fixed_vals = dup(fixed_vals, n_fixed * sizeof(int64_t));
    t.n_ranges = n_ranges;
    t.range_vars = dup(range_vars, n_ranges * sizeof(uint32_t));
    t.range_lo = dup(range_lo, n_ranges * sizeof(int64_t));
    t.range_hi = dup(range_hi, n_ranges * sizeof(int64_t));
    t.prob = p;
    if ((uint32_t)tid != a->n_tmpl) return ARR_ERR;
    PUSH(a->tmpl, a->n_tmpl, a->cap_tmpl, t);
    return tid;
}

int dvs_arrange_candidates(dvs_arrange_t *a, uint32_t tid, uint32_t port,
                           uint32_t n, const dvs_arr_port_t *serving)
{
    tmpl_t *t;
    if (tid >= a->n_tmpl || port >= a->tmpl[tid].n_in) return -4;
    t = &a->tmpl[tid];
    for (uint32_t i = 0; i < n; i++) {
        const dvs_arr_port_t *s = &serving[i];
        if (s->tid >= a->n_tmpl || s->port >= a->tmpl[s->tid].n_out
            || a->tmpl[s->tid].out_len[s->port] != t->in_len[port])
            return -4;
    }
    free(t->cand[port]);
    t->cand[port] = dup(serving, n * sizeof(*serving));
    t->n_cand[port] = n;
    return 0;
}

int dvs_arrange_offer(dvs_arrange_t *a, uint32_t tid, uint32_t port,
                      uint32_t n_offers, const int64_t *values)
{
    tmpl_t *t;
    if (tid >= a->n_tmpl || port >= a->tmpl[tid].n_in) return -4;
    t = &a->tmpl[tid];
    free(t->offers[port]);
    t->offers[port] = dup(values, (size_t)n_offers * t->in_len[port] * sizeof(int64_t));
    t->n_offers[port] = n_offers;
    return 0;
}

int dvs_arrange_fix(dvs_arrange_t *a, uint32_t var, int64_t value)
{
    int rc = pin(a, var, value);
    return rc == DVS_ARR_UNSAT ? 0 : rc == 0 ? 1 : rc;
}

static int bind(dvs_arrange_t *a, uint32_t di, uint32_t supplier, uint32_t n,
                const dvs_arr_leaf_t *sup, const uint32_t *sup_vars, uint32_t presence)
{
    uint32_t b, own;
    dvs_problem_t *sp;
    bind_t rec;
    int rc;
    if ((rc = new_bit(a, 0, &b)) != 0) return rc;
    sp = scratch(a);
    for (uint32_t i = 0; i < n; i++) {
        dvs_expr_t rhs;
        if (sup_vars) rhs = expr_var(sp, sup_vars[i]);
        else rhs = sup[i].is_value ? expr_const(sp, sup[i].v, 0)
                                   : expr_var(sp, (uint32_t)sup[i].v);
        if (problem_add_constraint(sp, expr_binary(
                sp, DVS_BIN_EQ, expr_var(sp, a->dem[di].leaves[i]), rhs)) == EXPR_NULL)
            return ARR_ERR;
    }
    if ((rc = add(a, sp, b)) != 0) return rc;
    own = a->dem[di].owner == DVS_ARR_NONE ? DVS_ARR_NONE : a->inst[a->dem[di].owner].presence;
    if (presence != DVS_ARR_NONE && (rc = relate(a, 1, &b, DVS_BIN_LTE, presence)) != 0)
        return rc;
    if (own != DVS_ARR_NONE && (rc = relate(a, 1, &b, DVS_BIN_LTE, own)) != 0)
        return rc;
    rec.lit = b; rec.demand = di; rec.supplier = supplier;
    PUSH(a->bind, a->n_bind, a->cap_bind, rec);
    PUSH(a->dem[di].bindings, a->dem[di].n_bind, a->dem[di].cap_bind, a->n_bind - 1);
    return 0;
}

static int cmp_i64(const void *x, const void *y)
{
    int64_t a = *(const int64_t *)x, b = *(const int64_t *)y;
    return a < b ? -1 : a > b;
}

/* var in the sorted values, each run of three or more a range */
static dvs_expr_t in_values(dvs_problem_t *sp, uint32_t var, uint32_t n, const int64_t *v,
                            dvs_expr_t *elems)
{
    /* expressions are built in Python's order: the set (its variable,
     * then its elements), then the runs */
    dvs_expr_t root = EXPR_NULL, x;
    uint32_t n_single = 0, i = 0;
    for (int pass = 0; pass < 2; pass++) {
        for (i = 0, n_single = 0; i < n;) {
            uint32_t j = i;
            while (j + 1 < n && v[j + 1] == v[j] + 1) j++;
            if (!(j - i >= 2 && v[i] >= 0))
                for (uint32_t k = i; k <= j; k++, n_single++)
                    if (pass) elems[n_single] = expr_const(sp, v[k], 0);
            i = j + 1;
        }
        if (!n_single) break;
        if (!pass) x = expr_var(sp, var);
    }
    if (n_single)
        root = expr_in_set(sp, x, n_single, elems);
    for (i = 0; i < n;) {
        uint32_t j = i;
        while (j + 1 < n && v[j + 1] == v[j] + 1) j++;
        if (j - i >= 2 && v[i] >= 0) {
            dvs_expr_t lo, hi, e, c;
            x = expr_var(sp, var);
            c = expr_const(sp, v[i], 0);
            lo = expr_binary(sp, DVS_BIN_GTE, x, c);
            x = expr_var(sp, var);
            c = expr_const(sp, v[j], 0);
            hi = expr_binary(sp, DVS_BIN_LTE, x, c);
            e = expr_binary(sp, DVS_BIN_AND, lo, hi);
            root = root == EXPR_NULL ? e : expr_binary(sp, DVS_BIN_OR, root, e);
        }
        i = j + 1;
    }
    return root;
}

/* one binding for the fixed offers rows[k] (n_rows of n leaves) */
static int bind_table(dvs_arrange_t *a, uint32_t di, uint32_t n_rows,
                      const offer_t *rows)
{
    demand_t *d = &a->dem[di];
    uint32_t n = d->n_leaves, b, n_grp = 0, *grp_of = NULL, *grp_first = NULL;
    int64_t *last = NULL;
    dvs_expr_t *elems = NULL, root = EXPR_NULL;
    dvs_problem_t *sp;
    int rc;
    if ((rc = new_bit(a, 0, &b)) != 0) return rc;
    sp = scratch(a);
    grp_of = malloc(n_rows * sizeof(uint32_t));
    grp_first = malloc(n_rows * sizeof(uint32_t));
    last = malloc(n_rows * sizeof(int64_t));
    elems = malloc(n_rows * sizeof(dvs_expr_t));
    rc = ARR_ERR;
    if (!grp_of || !grp_first || !last || !elems) goto out;
    /* the groups by prefix, in the order of their first row */
    for (uint32_t r = 0; r < n_rows; r++) {
        uint32_t g = 0;
        for (; g < n_grp; g++) {
            const dvs_arr_leaf_t *x = rows[grp_first[g]].leaves, *y = rows[r].leaves;
            uint32_t k = 0;
            while (k + 1 < n && x[k].v == y[k].v) k++;
            if (k + 1 >= n) break;
        }
        if (g == n_grp) grp_first[n_grp++] = r;
        grp_of[r] = g;
    }
    for (uint32_t g = 0; g < n_grp; g++) {
        uint32_t m = 0;
        dvs_expr_t e;
        for (uint32_t r = 0; r < n_rows; r++)
            if (grp_of[r] == g) {
                int64_t v = rows[r].leaves[n - 1].v;
                uint32_t k = 0;
                while (k < m && last[k] != v) k++;
                if (k == m) last[m++] = v;          /* a set: no duplicates */
            }
        qsort(last, m, sizeof(int64_t), cmp_i64);
        e = in_values(sp, d->leaves[n - 1], m, last, elems);
        for (uint32_t k = 0; k + 1 < n; k++) {
            dvs_expr_t x = expr_var(sp, d->leaves[k]);
            dvs_expr_t c = expr_const(sp, rows[grp_first[g]].leaves[k].v, 0);
            e = expr_binary(sp, DVS_BIN_AND, expr_binary(sp, DVS_BIN_EQ, x, c), e);
        }
        root = root == EXPR_NULL ? e : expr_binary(sp, DVS_BIN_OR, root, e);
    }
    if (problem_add_constraint(sp, root) == EXPR_NULL) goto out;
    if ((rc = add(a, sp, b)) != 0) goto out;
    if (d->owner != DVS_ARR_NONE
        && (rc = relate(a, 1, &b, DVS_BIN_LTE, a->inst[d->owner].presence)) != 0)
        goto out;
    {
        bind_t rec = { b, di, DVS_ARR_NONE };
        rc = ARR_ERR;
        PUSH(a->bind, a->n_bind, a->cap_bind, rec);
        PUSH(a->dem[di].bindings, a->dem[di].n_bind, a->dem[di].cap_bind, a->n_bind - 1);
    }
    rc = 0;
out:
    free(grp_of); free(grp_first); free(last); free(elems);
    return rc;
}

static int bind_instance(dvs_arrange_t *a, uint32_t di, uint32_t xi, uint32_t port)
{
    const inst_t *x = &a->inst[xi];
    const tmpl_t *t = &a->tmpl[x->tid];
    uint32_t n = t->out_len[port], *leaves = malloc((n ? n : 1) * sizeof(uint32_t));
    int rc;
    if (!leaves) return ARR_ERR;
    for (uint32_t i = 0; i < n; i++) leaves[i] = x->base + t->out_vars[t->out_off[port] + i];
    rc = bind(a, di, xi, n, NULL, leaves, x->presence);
    free(leaves);
    if (rc == 0 && a->levels) {
        /* it serves at most one demand: b + free' == free (1 at first) */
        uint32_t lits[2], f;
        lits[0] = a->bind[a->n_bind - 1].lit;
        if ((rc = new_bit(a, 0, &f)) != 0) return rc;
        lits[1] = f;
        if ((rc = relate(a, 2, lits, DVS_BIN_EQ, a->free_of[xi])) != 0) return rc;
        a->free_of[xi] = f;
    }
    return rc;
}

/* ------------------------------------------------------------ reach hulls */
static int t_range(const tmpl_t *t, uint32_t var, int64_t *lo, int64_t *hi)
{
    for (uint32_t i = 0; i < t->n_ranges; i++)
        if (t->range_vars[i] == var) { *lo = t->range_lo[i]; *hi = t->range_hi[i]; return 1; }
    return 0;
}

static int d_range(const demand_t *d, uint32_t var, int64_t *lo, int64_t *hi)
{
    for (uint32_t i = 0; i < d->n_ranges; i++)
        if (d->range_vars[i] == var) { *lo = d->range_lo[i]; *hi = d->range_hi[i]; return 1; }
    return 0;
}

/* _template_ctx: t's own context, its fixed values pinned; NULL when it
 * has no solution at all */
static dvs_ctx_t *template_ctx(dvs_arrange_t *a, tmpl_t *t)
{
    dvs_ctx_t *ctx;
    if (t->tctx_state) return t->tctx;
    t->tctx_state = 2;
    if (!t->prob || !(ctx = dvs_solver_new(NULL))) return NULL;
    if (dvs_solver_compile(ctx, (dvs_problem_t *)t->prob) != 0) {
        dvs_solver_destroy(ctx);
        return NULL;
    }
    for (uint32_t i = 0; i < t->n_fixed; i++) {
        dvs_problem_t *sp = scratch(a);
        problem_add_constraint(sp, expr_binary(sp, DVS_BIN_EQ, expr_var(sp, t->fixed_vars[i]),
                                               expr_const(sp, t->fixed_vals[i], 0)));
        if (dvs_solver_add_constraint(ctx, sp) != 0) {
            dvs_solver_destroy(ctx);
            return NULL;
        }
    }
    t->tctx = ctx;
    t->tctx_state = 1;
    return ctx;
}

/* _range_sp: lo_ <= var <= hi_ in the scratch problem, each side left out
 * where the declared [lo, hi] gives it; NULL when both are */
static dvs_problem_t *range_sp(dvs_arrange_t *a, uint32_t var, int64_t lo_, int64_t hi_,
                               int64_t lo, int64_t hi)
{
    dvs_problem_t *sp = scratch(a);
    dvs_expr_t root = EXPR_NULL;
    uint8_t sg = lo < 0;
    if (lo_ > lo)
        root = expr_binary(sp, DVS_BIN_GTE, expr_var(sp, var), expr_const(sp, lo_, sg));
    if (hi_ < hi) {
        dvs_expr_t e = expr_binary(sp, DVS_BIN_LTE, expr_var(sp, var), expr_const(sp, hi_, sg));
        root = root == EXPR_NULL ? e : expr_binary(sp, DVS_BIN_AND, root, e);
    }
    if (root == EXPR_NULL) return NULL;
    problem_add_constraint(sp, root);
    return sp;
}

static int feasible(dvs_arrange_t *a, dvs_ctx_t *ctx, uint32_t var, int64_t x, int64_t y,
                    int64_t lo, int64_t hi)
{
    dvs_solve_opts_t o;
    int cp = dvs_solver_checkpoint(ctx), ok = 0;
    dvs_problem_t *sp = range_sp(a, var, x, y, lo, hi);
    memset(&o, 0, sizeof(o));
    if (!sp || dvs_solver_add_constraint(ctx, sp) == 0) {
        dvs_solver_reset(ctx);
        ok = dvs_solver_solve(ctx, &o) == DVS_SOLVE_OK;
    }
    dvs_solver_restore(ctx, (uint32_t)cp);
    return ok;
}

/* floor((x + y) / 2) and floor((x + y + 1) / 2) without overflow (MSVC has
 * no __int128); >> on a negative int64_t is arithmetic on every target */
static int64_t mid_down(int64_t x, int64_t y) { return (x >> 1) + (y >> 1) + (x & y & 1); }
static int64_t mid_up(int64_t x, int64_t y) { return (x >> 1) + (y >> 1) + ((x | y) & 1); }

static int64_t least_in(dvs_arrange_t *a, dvs_ctx_t *ctx, uint32_t var, int64_t x, int64_t y,
                        int64_t lo, int64_t hi)
{
    while (x < y) {
        int64_t mid = mid_down(x, y);
        if (feasible(a, ctx, var, x, mid, lo, hi)) y = mid; else x = mid + 1;
    }
    return x;
}

static int64_t greatest_in(dvs_arrange_t *a, dvs_ctx_t *ctx, uint32_t var, int64_t x, int64_t y,
                           int64_t lo, int64_t hi)
{
    while (x < y) {
        int64_t mid = mid_up(x, y);
        if (feasible(a, ctx, var, mid, y, lo, hi)) x = mid; else y = mid - 1;
    }
    return x;
}

/* _min_max: the least and greatest value var takes in a solution of ctx,
 * within [lo, hi]; known 0 when ctx has none. seed: an interval known
 * feasible, searched outward from (or NULL / not known) */
static iv_t min_max(dvs_arrange_t *a, dvs_ctx_t *ctx, uint32_t var, int64_t lo, int64_t hi,
                    const iv_t *seed)
{
    iv_t r = {0, 0, 0};
    if (!seed || !seed->known) {
        if (!feasible(a, ctx, var, lo, hi, lo, hi)) return r;
        r.lo = least_in(a, ctx, var, lo, hi, lo, hi);
        r.hi = greatest_in(a, ctx, var, r.lo, hi, lo, hi);
        r.known = 1;
        return r;
    }
    r.lo = seed->lo;
    if (seed->lo > lo && feasible(a, ctx, var, lo, seed->lo - 1, lo, hi)) {
        /* the window is [b - w + 1, b]; b - lo and w are exact in uint64_t */
        int64_t b = seed->lo - 1;
        uint64_t w = 1;
        while ((uint64_t)b - (uint64_t)lo >= w
               && feasible(a, ctx, var, lo, (int64_t)((uint64_t)b - w), lo, hi)) {
            b = (int64_t)((uint64_t)b - w);
            w = w > (UINT64_MAX >> 1) ? UINT64_MAX : w * 2;
        }
        r.lo = least_in(a, ctx, var,
                        (uint64_t)b - (uint64_t)lo >= w ? (int64_t)((uint64_t)b - w + 1) : lo,
                        b, lo, hi);
    }
    r.hi = seed->hi;
    if (seed->hi < hi && feasible(a, ctx, var, seed->hi + 1, hi, lo, hi)) {
        /* the window is [x, x + w - 1]; hi - x and w are exact in uint64_t */
        int64_t x = seed->hi + 1;
        uint64_t w = 1;
        while ((uint64_t)hi - (uint64_t)x >= w
               && feasible(a, ctx, var, (int64_t)((uint64_t)x + w), hi, lo, hi)) {
            x = (int64_t)((uint64_t)x + w);
            w = w > (UINT64_MAX >> 1) ? UINT64_MAX : w * 2;
        }
        r.hi = greatest_in(a, ctx, var, x,
                           (uint64_t)hi - (uint64_t)x >= w ? (int64_t)((uint64_t)x + w - 1) : hi,
                           lo, hi);
    }
    r.known = 1;
    return r;
}

/* _union, folding hull h (n leaves, present hp) into (u, *up) */
static void hull_union(iv_t *u, int *up, const iv_t *h, int hp, uint32_t n)
{
    if (!hp) return;
    if (!*up) { memcpy(u, h, n * sizeof(iv_t)); *up = 1; return; }
    for (uint32_t j = 0; j < n; j++) {
        if (!u[j].known || !h[j].known) { u[j].known = 0; continue; }
        if (h[j].lo < u[j].lo) u[j].lo = h[j].lo;
        if (h[j].hi > u[j].hi) u[j].hi = h[j].hi;
    }
}

/* _tmpl_hull: t's output hulls with its inputs in ins (over in_vars);
 * prior: its hull one depth up, or NULL */
static int tmpl_hull(dvs_arrange_t *a, uint32_t tid, const iv_t *ins, const reach_t *prior,
                     reach_t *out)
{
    tmpl_t *t = &a->tmpl[tid];
    uint32_t n_out = t->n_out ? t->out_off[t->n_out - 1] + t->out_len[t->n_out - 1] : 0;
    uint32_t n_in = t->n_in ? t->in_off[t->n_in - 1] + t->in_len[t->n_in - 1] : 0;
    int64_t lo, hi, any = 0;
    dvs_ctx_t *ctx;
    int cp;
    out->present = 0;
    out->out = calloc(n_out ? n_out : 1, sizeof(iv_t));
    if (!out->out) return ARR_ERR;
    for (uint32_t i = 0; i < n_out; i++) any |= t_range(t, t->out_vars[i], &lo, &hi);
    if (!any) { out->present = 1; return 0; }
    if (!(ctx = template_ctx(a, t))) return 0;
    cp = dvs_solver_checkpoint(ctx);
    for (uint32_t i = 0; i < n_in; i++) {
        dvs_problem_t *sp;
        if (!ins[i].known || !t_range(t, t->in_vars[i], &lo, &hi)) continue;
        sp = range_sp(a, t->in_vars[i], ins[i].lo, ins[i].hi, lo, hi);
        if (sp && dvs_solver_add_constraint(ctx, sp) != 0) goto done;
    }
    dvs_solver_reset(ctx);
    {
        dvs_solve_opts_t o;
        memset(&o, 0, sizeof(o));
        if (dvs_solver_solve(ctx, &o) != DVS_SOLVE_OK) goto done;
    }
    for (uint32_t i = 0; i < n_out; i++) {
        if (!t_range(t, t->out_vars[i], &lo, &hi)) continue;
        out->out[i] = min_max(a, ctx, t->out_vars[i], lo, hi,
                              prior && prior->present ? &prior->out[i] : NULL);
        if (!out->out[i].known) goto done;
    }
    out->present = 1;
done:
    dvs_solver_restore(ctx, (uint32_t)cp);
    return 0;
}

static int reach_same(const dvs_arrange_t *a, const reach_t *x, const reach_t *y)
{
    for (uint32_t i = 0; i < a->n_tmpl; i++) {
        const tmpl_t *t = &a->tmpl[i];
        uint32_t n = t->n_out ? t->out_off[t->n_out - 1] + t->out_len[t->n_out - 1] : 0;
        if (x[i].present != y[i].present) return 0;
        if (!x[i].present) continue;
        for (uint32_t j = 0; j < n; j++)
            if (x[i].out[j].known != y[i].out[j].known
                || (x[i].out[j].known && (x[i].out[j].lo != y[i].out[j].lo
                                          || x[i].out[j].hi != y[i].out[j].hi)))
                return 0;
    }
    return 1;
}

/* _reach_to: the templates' output hulls for chains of at most depth
 * levels (NULL on error) */
static reach_t *reach_to(dvs_arrange_t *a, uint32_t depth)
{
    while (a->n_reach <= depth) {
        uint32_t k = a->n_reach;
        reach_t *cur = calloc(a->n_tmpl ? a->n_tmpl : 1, sizeof(reach_t)), *prev;
        void *p = realloc(a->reach, (k + 1) * sizeof(*a->reach));
        if (!cur || !p) { free(cur); return NULL; }
        a->reach = p;
        if (k == 0) {
            a->reach[a->n_reach++] = cur;                       /* no instance */
            continue;
        }
        prev = a->reach[k - 1];
        if (a->fixpoint >= 0 && (uint32_t)a->fixpoint <= k - 1) {
            for (uint32_t i = 0; i < a->n_tmpl; i++) {          /* as before */
                const tmpl_t *t = &a->tmpl[i];
                uint32_t n = t->n_out ? t->out_off[t->n_out - 1] + t->out_len[t->n_out - 1] : 0;
                cur[i].present = prev[i].present;
                if (prev[i].out) cur[i].out = dup(prev[i].out, (n ? n : 1) * sizeof(iv_t));
            }
            a->reach[a->n_reach++] = cur;
            continue;
        }
        for (uint32_t ti = 0; ti < a->n_tmpl; ti++) {
            const tmpl_t *t = &a->tmpl[ti];
            uint32_t n_in = t->n_in ? t->in_off[t->n_in - 1] + t->in_len[t->n_in - 1] : 0;
            iv_t *ins = calloc(n_in ? n_in : 1, sizeof(iv_t));
            int ok = 1;
            if (!ins) return NULL;
            for (uint32_t p = 0; p < t->n_in && ok; p++) {
                iv_t *u = ins + t->in_off[p];
                uint32_t n = t->in_len[p];
                int up = 0;
                for (uint32_t r = 0; r < t->n_offers[p]; r++) {  /* _template_offer_hulls */
                    iv_t h[64];
                    for (uint32_t j = 0; j < n && j < 64; j++) {
                        h[j].lo = h[j].hi = t->offers[p][r * n + j];
                        h[j].known = 1;
                    }
                    hull_union(u, &up, h, 1, n < 64 ? n : 64);
                }
                for (uint32_t c = 0; c < t->n_cand[p]; c++) {
                    const dvs_arr_port_t *cp = &t->cand[p][c];
                    const tmpl_t *ct = &a->tmpl[cp->tid];
                    if (prev[cp->tid].present)
                        hull_union(u, &up, prev[cp->tid].out + ct->out_off[cp->port],
                                   1, n);
                }
                ok = up;
            }
            if (!ok) cur[ti].present = 0;               /* an input nothing can serve */
            else if (tmpl_hull(a, ti, ins, &prev[ti], &cur[ti]) != 0) { free(ins); return NULL; }
            free(ins);
        }
        a->reach[a->n_reach++] = cur;
        if (a->fixpoint < 0 && reach_same(a, cur, prev)) a->fixpoint = (int32_t)k - 1;
    }
    return a->reach[depth];
}

/* _port_hull: what may serve demand di within depth more levels, into u
 * (n_leaves); returns whether anything can, or ARR_ERR */
static int port_hull(dvs_arrange_t *a, uint32_t di, uint32_t depth, iv_t *u)
{
    demand_t *d = &a->dem[di];
    int up = 0;
    hull_union(u, &up, d->offer_hull, d->has_offers, d->n_leaves);
    if (depth > 0) {
        reach_t *r = reach_to(a, depth);
        if (!r) return ARR_ERR;
        d = &a->dem[di];
        for (uint32_t e = 0; e < d->n_ext; e++) {
            const tmpl_t *t = &a->tmpl[d->ext[e].tid];
            if (r[d->ext[e].tid].present)
                hull_union(u, &up, r[d->ext[e].tid].out + t->out_off[d->ext[e].port],
                           1, d->n_leaves);
        }
    }
    return up;
}

/* _demand_hull_of: each leaf's interval under the context's own
 * constraints, or NULL when no leaf has a range */
static const iv_t *demand_hull_of(dvs_arrange_t *a, uint32_t di)
{
    demand_t *d = &a->dem[di];
    if (d->hull_state) return d->hull;
    d->hull_state = 1;
    if (!d->n_ranges) return NULL;
    d->hull = calloc(d->n_leaves ? d->n_leaves : 1, sizeof(iv_t));
    if (!d->hull) return NULL;
    for (uint32_t j = 0; j < d->n_leaves; j++) {
        int64_t lo, hi;
        if (d_range(d, d->leaves[j], &lo, &hi))
            d->hull[j] = min_max(a, a->ctx, d->leaves[j], lo, hi, NULL);
    }
    d->hull_state = 2;
    return d->hull;
}

/* _closable: 0 when the hulls exclude a leaf of a scenario demand at
 * depth (noted in excl_d/excl_j), 1 otherwise, or ARR_ERR */
static int closable(dvs_arrange_t *a, uint32_t depth)
{
    for (uint32_t di = 0; di < a->n_dem; di++) {
        const iv_t *want;
        iv_t *have;
        int hp, any = 0;
        if (a->dem[di].owner != DVS_ARR_NONE || a->dem[di].grow == DVS_ARR_NONE) continue;
        if (!(want = demand_hull_of(a, di))) continue;
        have = calloc(a->dem[di].n_leaves ? a->dem[di].n_leaves : 1, sizeof(iv_t));
        if (!have) return ARR_ERR;
        if ((hp = port_hull(a, di, depth, have)) < 0) { free(have); return hp; }
        for (uint32_t j = 0; j < a->dem[di].n_leaves; j++) {
            any |= want[j].known;
            if (hp && want[j].known && have[j].known
                && (have[j].lo > want[j].hi || have[j].hi < want[j].lo)) {
                a->excl_d = (int32_t)di; a->excl_j = (int32_t)j;
                free(have);
                return 0;
            }
        }
        free(have);
        if (!hp && any) {
            a->excl_d = (int32_t)di; a->excl_j = -1;
            return 0;
        }
    }
    return 1;
}

/* _input_hull: each leaf of template tid's input port under its own
 * problem, into u; 0 when nothing is known */
static int input_hull(dvs_arrange_t *a, uint32_t tid, uint32_t port, iv_t *u)
{
    tmpl_t *t = &a->tmpl[tid];
    dvs_ctx_t *ctx = template_ctx(a, t);
    if (!ctx) return 0;
    for (uint32_t i = 0; i < t->in_len[port]; i++) {
        uint32_t v = t->in_vars[t->in_off[port] + i];
        int64_t lo, hi;
        u[i].known = 0;
        if (t_range(t, v, &lo, &hi)) u[i] = min_max(a, ctx, v, lo, hi, NULL);
    }
    return 1;
}

/* _input_hull of template tid's input port, kept per port (as Python's
 * _offer_split cache); NULL when nothing is known */
static const iv_t *allow_of(dvs_arrange_t *a, uint32_t tid, uint32_t port)
{
    tmpl_t *t = &a->tmpl[tid];
    if (!t->allow_state) {
        t->allow_state = calloc(t->n_in ? t->n_in : 1, 1);
        t->allow = calloc(t->n_in ? t->n_in : 1, sizeof(iv_t *));
        if (!t->allow_state || !t->allow) return NULL;
    }
    if (!t->allow_state[port]) {
        iv_t *u = calloc(t->in_len[port] ? t->in_len[port] : 1, sizeof(iv_t));
        t->allow_state[port] = 1;
        if (!u) return NULL;
        if (input_hull(a, tid, port, u)) {
            t = &a->tmpl[tid];
            t->allow[port] = u;
            t->allow_state[port] = 2;
        } else
            free(u);
    }
    return a->tmpl[tid].allow[port];
}

static int offer_fixed(const offer_t *o, uint32_t n)
{
    int fixed = o->pres == DVS_ARR_NONE;
    for (uint32_t i = 0; fixed && i < n; i++) fixed = o->leaves[i].is_value;
    return fixed;
}

/* a demand; owner an instance and port its input port, or owner NONE for
 * the scenario's; ranges: leaf -> its declared range. *out is its index
 * once it is added. */
static int demand(dvs_arrange_t *a, uint32_t n, const uint32_t *leaves, uint32_t owner,
                  uint32_t port, uint32_t n_ext, const dvs_arr_port_t *ext, int exactly_one,
                  uint32_t n_offers, const offer_t *offers, uint32_t n_ranges,
                  const uint32_t *range_vars, const int64_t *range_lo, const int64_t *range_hi,
                  uint32_t *out)
{
    demand_t d;
    uint32_t di, n_table = 0, *lits;
    const iv_t *allow = NULL;
    uint8_t *keep;
    iv_t *h;
    int rc, use_table;
    memset(&d, 0, sizeof(d));
    d.n_leaves = n;
    d.leaves = dup(leaves, n * sizeof(uint32_t));
    d.owner = owner;
    d.n_ext = n_ext;
    d.ext = dup(ext, n_ext * sizeof(*ext));
    d.exactly_one = exactly_one;
    d.grow = DVS_ARR_NONE;
    d.level = owner == DVS_ARR_NONE ? 0 : a->inst[owner].level;
    d.n_ranges = n_ranges;
    d.range_vars = dup(range_vars, n_ranges * sizeof(uint32_t));
    d.range_lo = dup(range_lo, n_ranges * sizeof(int64_t));
    d.range_hi = dup(range_hi, n_ranges * sizeof(int64_t));
    /* _split_offers: a fixed offer outside the hull the port's template
     * allows its input leaves on its own is left out (no solution binds
     * it); the fixed ones are bound as one table when there are
     * TABLE_MIN of them, the others one by one */
    if (owner != DVS_ARR_NONE && n_offers >= DVS_ARR_TABLE_MIN)
        allow = allow_of(a, a->inst[owner].tid, port);
    keep = malloc(n_offers ? n_offers : 1);
    d.offer_hull = calloc(n ? n : 1, sizeof(iv_t));
    h = malloc((n ? n : 1) * sizeof(iv_t));     /* one offer's hull (no VLA: MSVC) */
    if (!keep || !d.offer_hull || !h) { free(keep); free(h); return ARR_ERR; }
    for (uint32_t k = 0; k < n_offers; k++) {
        keep[k] = 1;
        if (offer_fixed(&offers[k], n)) {
            for (uint32_t i = 0; allow && i < n; i++)
                if (allow[i].known && (offers[k].leaves[i].v < allow[i].lo
                                       || offers[k].leaves[i].v > allow[i].hi))
                    keep[k] = 0;
            n_table += keep[k];
        }
        if (!keep[k]) continue;
        for (uint32_t i = 0; i < n; i++) {
            h[i].known = offers[k].leaves[i].is_value;
            h[i].lo = h[i].hi = offers[k].leaves[i].v;
        }
        hull_union(d.offer_hull, &d.has_offers, h, 1, n);
    }
    free(h);
    use_table = n_table >= DVS_ARR_TABLE_MIN;
    PUSH(a->dem, a->n_dem, a->cap_dem, d);
    di = a->n_dem - 1;
    *out = di;
    if (use_table) {
        offer_t *rows = malloc(n_table * sizeof(offer_t));
        uint32_t m = 0;
        if (!rows) { free(keep); return ARR_ERR; }
        for (uint32_t k = 0; k < n_offers; k++)
            if (keep[k] && offer_fixed(&offers[k], n)) rows[m++] = offers[k];
        rc = bind_table(a, di, m, rows);
        free(rows);
        if (rc) { free(keep); return rc; }
    }
    for (uint32_t k = 0; k < n_offers; k++) {
        if (!keep[k] || (use_table && offer_fixed(&offers[k], n))) continue;
        if ((rc = bind(a, di, DVS_ARR_NONE, n, offers[k].leaves, NULL, offers[k].pres)) != 0) {
            free(keep);
            return rc;
        }
    }
    free(keep);
    if (a->levels)
        for (uint32_t e = 0; e < n_ext; e++)
            for (uint32_t x = 0; x < a->n_inst; x++)
                if (a->inst[x].serves == DVS_ARR_NONE && a->inst[x].tid == ext[e].tid
                    && a->inst[x].level == a->dem[di].level + 1
                    && (rc = bind_instance(a, di, x, ext[e].port)) != 0)
                    return rc;
    if (n_ext) {
        uint32_t g;
        if ((rc = new_bit(a, !a->levels, &g)) != 0) return rc;
        a->dem[di].grow = g;
        /* at the deepest level: tried 0 first, but not decided first */
        if (a->levels && dvs_solver_set_mark(a->ctx, g, DVS_MARK_ZERO) != 0) return ARR_ERR;
    }
    lits = malloc((a->dem[di].n_bind + 1) * sizeof(uint32_t));
    if (!lits) return ARR_ERR;
    for (uint32_t i = 0; i < a->dem[di].n_bind; i++)
        lits[i] = a->bind[a->dem[di].bindings[i]].lit;
    n = a->dem[di].n_bind;
    if (a->dem[di].grow != DVS_ARR_NONE) lits[n++] = a->dem[di].grow;
    rc = relate(a, n, lits, exactly_one ? DVS_BIN_EQ : DVS_BIN_GTE,
                owner == DVS_ARR_NONE ? DVS_ARR_NONE : a->inst[owner].presence);
    free(lits);
    return rc;
}

int dvs_arrange_demand(dvs_arrange_t *a, uint32_t n_leaves, const uint32_t *leaves,
                       uint32_t n_ext, const dvs_arr_port_t *extends,
                       int exactly_one, uint32_t n_offers,
                       const dvs_arr_leaf_t *offers, const uint32_t *presence,
                       uint32_t n_ranges, const uint32_t *range_vars,
                       const int64_t *range_lo, const int64_t *range_hi)
{
    offer_t *offs = malloc((n_offers ? n_offers : 1) * sizeof(offer_t));
    uint32_t di = DVS_ARR_NONE;
    int rc;
    if (!offs) return ARR_ERR;
    for (uint32_t k = 0; k < n_offers; k++) {
        offs[k].leaves = offers + (size_t)k * n_leaves;
        offs[k].pres = presence ? presence[k] : DVS_ARR_NONE;
    }
    rc = demand(a, n_leaves, leaves, DVS_ARR_NONE, 0, n_ext, extends, exactly_one,
                n_offers, offs, n_ranges, range_vars, range_lo, range_hi, &di);
    free(offs);
    if (rc == DVS_ARR_UNSAT) {
        /* nothing can serve it: unsat at any size, which solve() reports */
        a->unsat = 1;
        return (int)a->n_dem - 1;
    }
    return rc ? rc : (int)di;
}

static int instantiate(dvs_arrange_t *a, uint32_t tid, uint32_t serves, uint32_t *out)
{
    inst_t x;
    const tmpl_t *t = &a->tmpl[tid];
    int rc = dvs_solver_instantiate(a->ctx, tid, &x.presence, &x.base);
    if (rc == -1) return DVS_ARR_FULL;
    if (rc != 0) return ARR_ERR;
    for (uint32_t i = 0; i < t->n_fixed; i++) {
        /* holds when the instance is present, as its own constraints do */
        dvs_problem_t *sp = scratch(a);
        dvs_expr_t v = expr_var(sp, x.base + t->fixed_vars[i]);
        if (problem_add_constraint(sp, expr_binary(sp, DVS_BIN_EQ, v,
                                                   expr_const(sp, t->fixed_vals[i], 0)))
                == EXPR_NULL)
            return ARR_ERR;
        if ((rc = add(a, sp, x.presence)) != 0) return rc;
    }
    x.tid = tid;
    x.serves = serves;
    x.level = serves == DVS_ARR_NONE ? a->built : a->dem[serves].level + 1;
    if (serves == DVS_ARR_NONE) {
        /* copies of one template: the later only when the earlier is
         * there, so their orderings are not searched apart */
        for (uint32_t y = a->n_inst; y-- > 0;) {
            const inst_t *p = &a->inst[y];
            if (p->serves == DVS_ARR_NONE && p->tid == tid && p->level == x.level) {
                if ((rc = relate(a, 1, &x.presence, DVS_BIN_LTE, p->presence)) != 0)
                    return rc;
                break;
            }
        }
    }
    {
        uint32_t *f = realloc(a->free_of, (a->n_inst + 1) * sizeof(uint32_t));
        if (!f) return ARR_ERR;
        a->free_of = f;
        f[a->n_inst] = DVS_ARR_NONE;
    }
    PUSH(a->inst, a->n_inst, a->cap_inst, x);
    *out = a->n_inst - 1;
    return 0;
}

/* instance xi's input ports become demands */
static int inputs(dvs_arrange_t *a, uint32_t xi)
{
    const tmpl_t *t = &a->tmpl[a->inst[xi].tid];
    for (uint32_t p = 0; p < t->n_in; p++) {
        uint32_t n = t->in_len[p], no = t->n_offers[p], di, nr = 0;
        uint32_t *leaves = malloc((n ? n : 1) * sizeof(uint32_t));
        uint32_t *rv = malloc((n ? n : 1) * sizeof(uint32_t));
        int64_t *rlo = malloc((n ? n : 1) * sizeof(int64_t));
        int64_t *rhi = malloc((n ? n : 1) * sizeof(int64_t));
        dvs_arr_leaf_t *vals = malloc(((size_t)no * n + 1) * sizeof(dvs_arr_leaf_t));
        offer_t *offs = malloc((no ? no : 1) * sizeof(offer_t));
        int rc = ARR_ERR;
        if (leaves && vals && offs && rv && rlo && rhi) {
            for (uint32_t i = 0; i < n; i++) {
                uint32_t v = t->in_vars[t->in_off[p] + i];
                leaves[i] = a->inst[xi].base + v;
                if (t_range(t, v, &rlo[nr], &rhi[nr])) rv[nr++] = leaves[i];
            }
            for (uint32_t k = 0; k < no; k++) {
                for (uint32_t i = 0; i < n; i++) {
                    vals[k * n + i].is_value = 1;
                    vals[k * n + i].v = t->offers[p][k * n + i];
                }
                offs[k].leaves = vals + (size_t)k * n;
                offs[k].pres = DVS_ARR_NONE;
            }
            rc = demand(a, n, leaves, xi, p, t->n_cand[p], t->cand[p], 1, no, offs,
                        nr, rv, rlo, rhi, &di);
        }
        free(leaves); free(vals); free(offs); free(rv); free(rlo); free(rhi);
        if (rc) return rc;
    }
    return 0;
}

static int grow(dvs_arrange_t *a, uint32_t di)
{
    uint32_t n = a->dem[di].n_ext, *lits = malloc((n ? n : 1) * sizeof(uint32_t));
    uint32_t *new_ = malloc((n ? n : 1) * sizeof(uint32_t));
    int rc = ARR_ERR;
    if (!lits || !new_) goto out;
    for (uint32_t e = 0; e < n; e++) {
        dvs_arr_port_t pt = a->dem[di].ext[e];
        if ((rc = instantiate(a, pt.tid, di, &new_[e])) != 0
            || (rc = bind_instance(a, di, new_[e], pt.port)) != 0)
            goto out;
        lits[e] = a->bind[a->n_bind - 1].lit;
    }
    /* g now means: one of the new instances serves d */
    if ((rc = relate(a, n, lits, a->dem[di].exactly_one ? DVS_BIN_EQ : DVS_BIN_GTE,
                     a->dem[di].grow)) != 0)
        goto out;
    a->dem[di].grown = 1;
    for (uint32_t e = 0; e < n; e++)
        if ((rc = inputs(a, new_[e])) != 0) goto out;
    rc = 0;
out:
    free(lits); free(new_);
    return rc;
}

static int live(const demand_t *d)
{
    return d->grow != DVS_ARR_NONE && !d->grown && !d->capped;
}

/* _level_copies: the templates a growing demand at `level` may extend, in
 * order of first mention, each with its number of copies: one shared by
 * the owners with one growing demand that extends it, plus one per such
 * demand of each owner with several. Returns how many templates. */
static int level_copies(dvs_arrange_t *a, uint32_t level, uint32_t **tids, uint32_t **copies,
                        uint32_t *n_out)
{
    uint32_t n = 0, *tv = NULL, *cv = NULL, *own = NULL, *cnt = NULL;
    for (uint32_t i = 0; i < a->n_dem; i++) {
        const demand_t *d = &a->dem[i];
        if (d->level != level || !live(d)) continue;
        for (uint32_t e = 0; e < d->n_ext; e++) {
            uint32_t j = 0;
            while (j < n && tv[j] != d->ext[e].tid) j++;
            if (j < n) continue;
            if (!(tv = realloc(tv, (n + 1) * sizeof(uint32_t)))) goto oom;
            tv[n++] = d->ext[e].tid;
        }
    }
    cv = malloc((n ? n : 1) * sizeof(uint32_t));
    own = malloc((a->n_dem ? a->n_dem : 1) * sizeof(uint32_t));
    cnt = malloc((a->n_dem ? a->n_dem : 1) * sizeof(uint32_t));
    if (!cv || !own || !cnt) goto oom;
    for (uint32_t j = 0; j < n; j++) {
        uint32_t m = 0, one = 0, sum = 0;
        for (uint32_t i = 0; i < a->n_dem; i++) {
            const demand_t *d = &a->dem[i];
            uint32_t e = 0, k = 0;
            if (d->level != level || !live(d)) continue;
            while (e < d->n_ext && d->ext[e].tid != tv[j]) e++;
            if (e == d->n_ext) continue;
            while (k < m && own[k] != d->owner) k++;
            if (k == m) { own[m] = d->owner; cnt[m++] = 0; }
            cnt[k]++;
        }
        for (uint32_t k = 0; k < m; k++) {
            one |= cnt[k] == 1;
            sum += cnt[k] > 1 ? cnt[k] : 0;
        }
        cv[j] = one + sum;
    }
    free(own); free(cnt);
    *tids = tv; *copies = cv; *n_out = n;
    return 0;
oom:
    free(tv); free(cv); free(own); free(cnt);
    return ARR_ERR;
}

/* _build_level: add level built+1, one instance (or its copies) of each
 * template a growing demand at level `built` may extend, offered to each
 * such demand; its g then also means none of them serves */
static int build_level(dvs_arrange_t *a, uint32_t n_only, const uint32_t *only)
{
    uint32_t level = a->built, n_t, *tids, *copies, n_g = 0, *grow_ = NULL, *new_ = NULL;
    uint32_t n_new = 0, *lits = NULL;
    int rc = level_copies(a, level, &tids, &copies, &n_t);
    if (rc) return rc;
    if (only) {
        /* a pruned level: only these templates, as many copies as the
         * level would have of each (one if none) */
        uint32_t *t2 = malloc((n_only ? n_only : 1) * sizeof(uint32_t));
        uint32_t *c2 = malloc((n_only ? n_only : 1) * sizeof(uint32_t));
        if (!t2 || !c2) { free(t2); free(c2); free(tids); free(copies); return ARR_ERR; }
        for (uint32_t i = 0; i < n_only; i++) {
            uint32_t j = 0;
            while (j < n_t && tids[j] != only[i]) j++;
            t2[i] = only[i];
            c2[i] = j < n_t ? copies[j] : 1;
        }
        free(tids); free(copies);
        tids = t2; copies = c2; n_t = n_only;
    }
    rc = ARR_ERR;
    if (!(grow_ = malloc((a->n_dem ? a->n_dem : 1) * sizeof(uint32_t)))) goto out;
    for (uint32_t i = 0; i < a->n_dem; i++)
        if (a->dem[i].level == level && live(&a->dem[i])) grow_[n_g++] = i;
    a->built++;
    for (uint32_t j = 0; j < n_t; j++) n_new += copies[j];
    if (!(new_ = malloc((n_new ? n_new : 1) * sizeof(uint32_t)))) goto out;
    n_new = 0;
    for (uint32_t j = 0; j < n_t; j++)
        for (uint32_t c = 0; c < copies[j]; c++)
            if ((rc = instantiate(a, tids[j], DVS_ARR_NONE, &new_[n_new++])) != 0) goto out;
    for (uint32_t i = 0; i < n_g; i++) {
        uint32_t di = grow_[i], n_l = 0, g;
        if (!(lits = realloc(lits, (a->n_inst + 1) * a->dem[di].n_ext * sizeof(uint32_t)
                                   + sizeof(uint32_t)))) { rc = ARR_ERR; goto out; }
        for (uint32_t e = 0; e < a->dem[di].n_ext; e++) {
            dvs_arr_port_t pt = a->dem[di].ext[e];
            for (uint32_t x = 0; x < a->n_inst; x++) {
                if (a->inst[x].serves != DVS_ARR_NONE || a->inst[x].tid != pt.tid
                    || a->inst[x].level != a->built)
                    continue;
                if ((rc = bind_instance(a, di, x, pt.port)) != 0) goto out;
                lits[n_l++] = a->bind[a->dem[di].bindings[a->dem[di].n_bind - 1]].lit;
            }
        }
        if ((rc = new_bit(a, 1, &g)) != 0) goto out;
        lits[n_l++] = g;
        if ((rc = relate(a, n_l, lits, a->dem[di].exactly_one ? DVS_BIN_EQ : DVS_BIN_GTE,
                         a->dem[di].grow)) != 0)
            goto out;
        /* the old g is now defined by the new level's bindings and g:
         * decided 0 first it would keep the new level out */
        if (dvs_solver_set_mark(a->ctx, a->dem[di].grow, DVS_MARK_NONE) != 0) {
            rc = ARR_ERR;
            goto out;
        }
        a->dem[di].grow = g;
    }
    for (uint32_t i = 0; i < n_new; i++)
        if ((rc = inputs(a, new_[i])) != 0) goto out;
    rc = 0;
out:
    free(tids); free(copies); free(grow_); free(new_); free(lits);
    return rc;
}

/* ------------------------------------------------------------- solving */
static int snapshot(dvs_arrange_t *a)
{
    uint32_t n = dvs_solver_n_vars(a->ctx), *ids = malloc((n ? n : 1) * sizeof(uint32_t));
    int64_t *v = realloc(a->values, (n ? n : 1) * sizeof(int64_t));
    if (!ids || !v) { free(ids); if (v) a->values = v; return ARR_ERR; }
    for (uint32_t i = 0; i < n; i++) ids[i] = i;
    dvs_solver_get_values(a->ctx, n, ids, v);
    free(ids);
    a->values = v;
    a->n_values = n;
    return 0;
}

static int solve_path(dvs_arrange_t *a, const dvs_solve_opts_t *opts)
{
    int capped = 0;
    for (;;) {
        int rc, any = 0;
        uint32_t n_dem;
        dvs_solver_reset(a->ctx);
        rc = (int)dvs_solver_solve(a->ctx, opts);
        a->rounds++;
        if (rc != DVS_SOLVE_OK)
            return rc == DVS_SOLVE_UNSAT && capped ? DVS_ARR_SOLVE_LIMIT : rc;
        if ((rc = snapshot(a)) != 0) return rc;
        n_dem = a->n_dem;               /* the demands that need growth now */
        for (uint32_t i = 0; i < n_dem; i++) {
            demand_t *d = &a->dem[i];
            any |= d->grow != DVS_ARR_NONE && !d->grown && !d->capped
                   && a->values[d->grow] == 1;
        }
        if (!any) return DVS_SOLVE_OK;
        dvs_solver_reset(a->ctx);       /* adds see the problem, not the solution */
        for (uint32_t i = 0; i < n_dem; i++) {
            demand_t *d = &a->dem[i];
            if (!(d->grow != DVS_ARR_NONE && !d->grown && !d->capped
                  && d->grow < a->n_values && a->values[d->grow] == 1))
                continue;
            if (a->n_inst + d->n_ext > a->limit) {
                d->capped = capped = 1;
                rc = pin(a, d->grow, 0);
            } else
                rc = grow(a, i);
            if (rc == DVS_ARR_UNSAT)
                /* an add unsat at once: what grew cannot serve, or the pin
                 * leaves nothing that can */
                return capped ? DVS_ARR_SOLVE_LIMIT : DVS_SOLVE_UNSAT;
            if (rc) return rc;
        }
    }
}

/* _demand_bounds and _bound_demands: for each demand with a grow literal
 * and a hull at the depth left to it, its ranged leaves lie in the hull's
 * interval (where tighter than the declared range) while its g is 0 and
 * its owner present. n_added: how many demands got bounds. */
static int bound_demands(dvs_arrange_t *a, uint32_t *n_added, int add_them)
{
    *n_added = 0;
    for (uint32_t di = 0; di < a->n_dem; di++) {
        demand_t *d = &a->dem[di];
        uint32_t n = d->n_leaves, ng, own, pair[2];
        iv_t *u;
        int hp, any = 0, rc = 0;
        if (d->grow == DVS_ARR_NONE || d->capped || !d->n_ranges) continue;
        if (!(u = calloc(n ? n : 1, sizeof(iv_t)))) return ARR_ERR;
        hp = port_hull(a, di, a->built > d->level ? a->built - d->level : 0, u);
        if (hp < 0) { free(u); return hp; }
        d = &a->dem[di];
        for (uint32_t j = 0; hp && j < n; j++) {
            int64_t lo, hi;
            if (u[j].known && d_range(d, d->leaves[j], &lo, &hi) && (u[j].lo > lo || u[j].hi < hi))
                any = 1;
            else
                u[j].known = 0;
        }
        if (!any) { free(u); continue; }
        ++*n_added;
        if (!add_them) { free(u); continue; }
        /* a guard holds its constraint while it is 1: ng is "served", g 0
         * with the owner present (an absent owner's g is 0 too, and its
         * leaves sit at their lower bound: no bound applies) */
        if ((rc = new_bit(a, 0, &ng)) != 0) { free(u); return rc; }
        d = &a->dem[di];
        pair[0] = ng; pair[1] = d->grow;
        own = d->owner == DVS_ARR_NONE ? DVS_ARR_NONE : a->inst[d->owner].presence;
        if ((rc = relate(a, 2, pair, DVS_BIN_EQ, own)) != 0) { free(u); return rc; }
        for (uint32_t j = 0; j < n && !rc; j++) {
            int64_t lo, hi;
            dvs_problem_t *sp;
            if (!u[j].known) continue;
            d = &a->dem[di];
            d_range(d, d->leaves[j], &lo, &hi);
            if ((sp = range_sp(a, d->leaves[j], u[j].lo, u[j].hi, lo, hi)) != NULL)
                rc = add(a, sp, ng);
        }
        free(u);
        if (rc) return rc;
    }
    return 0;
}

/* _solve_with: one solve with the g of each of zero[] pinned 0, every
 * served demand bounded by the hull of the levels left to it (the bounds
 * are this solve's: added after a checkpoint and taken back after it) */
static int solve_with(dvs_arrange_t *a, uint32_t n_zero, const uint32_t *zero,
                      const dvs_solve_opts_t *opts)
{
    int rc, cp;
    uint32_t n_b;
    dvs_solver_reset(a->ctx);
    a->rounds++;
    if ((rc = bound_demands(a, &n_b, 0)) != 0) return rc;
    if (!n_b) {
        /* nothing to add: solve in place, as the context learns across
         * rounds */
        for (uint32_t i = 0; i < n_zero; i++)
            if (dvs_solver_pin_var(a->ctx, a->dem[zero[i]].grow, 0) != 0)
                return DVS_SOLVE_UNSAT;
        rc = (int)dvs_solver_solve(a->ctx, opts);
        if (rc == DVS_SOLVE_OK && (rc = snapshot(a)) == 0) rc = DVS_SOLVE_OK;
        return rc;
    }
    if ((cp = dvs_solver_checkpoint(a->ctx)) < 0) return ARR_ERR;
    rc = bound_demands(a, &n_b, 1);
    if (rc == DVS_ARR_UNSAT) rc = DVS_SOLVE_UNSAT;
    else if (rc == 0) {
        for (uint32_t i = 0; i < n_zero && !rc; i++)
            if (dvs_solver_pin_var(a->ctx, a->dem[zero[i]].grow, 0) != 0)
                rc = DVS_SOLVE_UNSAT;
        if (!rc) {
            rc = (int)dvs_solver_solve(a->ctx, opts);
            if (rc == DVS_SOLVE_OK && (rc = snapshot(a)) == 0) rc = DVS_SOLVE_OK;
        }
    }
    dvs_solver_restore(a->ctx, (uint32_t)cp);
    return rc;
}

/* keep the demands of d[0..n) whose g is 1 in the last solution */
static uint32_t grown_1(const dvs_arrange_t *a, uint32_t n, uint32_t *d)
{
    uint32_t m = 0;
    for (uint32_t i = 0; i < n; i++)
        if (a->values[a->dem[d[i]].grow] == 1) d[m++] = d[i];
    return m;
}

/* ------------------------------------------------------------- pruning */
static int mark(dvs_arrange_t *a, mark_t *m)
{
    int cp = dvs_solver_checkpoint(a->ctx);
    uint32_t n = a->n_dem ? a->n_dem : 1;
    if (cp < 0) return ARR_ERR;
    m->cp = (uint32_t)cp;
    m->n_inst = a->n_inst; m->n_dem = a->n_dem; m->n_bind = a->n_bind; m->built = a->built;
    free(m->free_of); free(m->root_d); free(m->root_grow);
    free(m->root_grown); free(m->root_capped);
    m->free_of = dup(a->free_of, a->n_inst * sizeof(uint32_t));
    m->root_d = malloc(n * sizeof(uint32_t)); m->root_grow = malloc(n * sizeof(uint32_t));
    m->root_grown = malloc(n); m->root_capped = malloc(n);
    if (!m->free_of || !m->root_d || !m->root_grow || !m->root_grown || !m->root_capped)
        return ARR_ERR;
    m->n_roots = 0;
    for (uint32_t i = 0; i < a->n_dem; i++) {
        if (a->dem[i].owner != DVS_ARR_NONE) continue;
        m->root_d[m->n_roots] = i;
        m->root_grow[m->n_roots] = a->dem[i].grow;
        m->root_grown[m->n_roots] = (uint8_t)a->dem[i].grown;
        m->root_capped[m->n_roots++] = (uint8_t)a->dem[i].capped;
    }
    return 0;
}

/* _rewind: back to m, the levels built since gone, context and all */
static int rewind_to(dvs_arrange_t *a, const mark_t *m)
{
    dvs_solver_restore(a->ctx, m->cp);
    for (uint32_t i = m->n_dem; i < a->n_dem; i++) {
        demand_t *d = &a->dem[i];
        free(d->leaves); free(d->ext); free(d->bindings);
        free(d->range_vars); free(d->range_lo); free(d->range_hi);
        free(d->offer_hull); free(d->hull);
    }
    a->n_inst = m->n_inst; a->n_dem = m->n_dem; a->n_bind = m->n_bind; a->built = m->built;
    for (uint32_t i = 0; i < a->n_dem; i++) {
        demand_t *d = &a->dem[i];
        while (d->n_bind && d->bindings[d->n_bind - 1] >= m->n_bind) d->n_bind--;
    }
    memcpy(a->free_of, m->free_of, m->n_inst * sizeof(uint32_t));
    for (uint32_t r = 0; r < m->n_roots; r++) {
        demand_t *d = &a->dem[m->root_d[r]];
        d->grow = m->root_grow[r]; d->grown = m->root_grown[r]; d->capped = m->root_capped[r];
        if (d->grow != DVS_ARR_NONE
            && dvs_solver_set_mark(a->ctx, d->grow, DVS_MARK_ZERO) != 0)
            return ARR_ERR;
    }
    a->n_values = 0;
    return 0;
}

static int unprune(dvs_arrange_t *a)
{
    a->pruned = 0;
    a->pruned_from = -1;
    return rewind_to(a, &a->mark);
}

/* _need_hull: what template tid's inputs may be (u, over in_vars) when
 * its output port lies in want: 1, or 0 when no instance can output it */
static int need_hull(dvs_arrange_t *a, uint32_t tid, uint32_t port, const iv_t *want, iv_t *u)
{
    tmpl_t *t = &a->tmpl[tid];
    uint32_t n_in = 0, n = t->out_len[port];
    const uint32_t *outs = t->out_vars + t->out_off[port];
    int any_r = 0, any_w = 0, ok = 1, cp;
    dvs_ctx_t *ctx;
    dvs_solve_opts_t o;
    for (uint32_t p = 0; p < t->n_in; p++) n_in += t->in_len[p];
    for (uint32_t i = 0; i < n_in; i++) u[i].known = 0;
    if (!t->n_in) return 1;
    for (uint32_t j = 0; j < n; j++) {
        int64_t lo, hi;
        any_r |= t_range(t, outs[j], &lo, &hi);
        any_w |= want[j].known;
    }
    if (!any_r || !any_w) return 1;
    if (!(ctx = template_ctx(a, t))) return 0;
    t = &a->tmpl[tid];
    if ((cp = dvs_solver_checkpoint(ctx)) < 0) return ARR_ERR;
    for (uint32_t j = 0; j < n && ok; j++) {
        int64_t lo, hi;
        dvs_problem_t *sp;
        if (!want[j].known || !t_range(t, outs[j], &lo, &hi)) continue;
        sp = range_sp(a, outs[j], want[j].lo, want[j].hi, lo, hi);
        if (sp && dvs_solver_add_constraint(ctx, sp) != 0) ok = 0;
    }
    if (ok) {
        memset(&o, 0, sizeof(o));
        dvs_solver_reset(ctx);
        ok = dvs_solver_solve(ctx, &o) == DVS_SOLVE_OK;
    }
    for (uint32_t i = 0; ok && i < n_in; i++) {
        int64_t lo, hi;
        if (t_range(t, t->in_vars[i], &lo, &hi))
            u[i] = min_max(a, ctx, t->in_vars[i], lo, hi, NULL);
    }
    dvs_solver_restore(ctx, (uint32_t)cp);
    return ok;
}

/* need entries of _pruned_levels: output port -> what is needed of it,
 * in order of first mention */
typedef struct {
    uint32_t tid, port, n;
    int up;
    iv_t *iv;
} need_t;

static int need_add(need_t **v, uint32_t *n, uint32_t tid, uint32_t port, const iv_t *h,
                    uint32_t len)
{
    uint32_t i = 0;
    while (i < *n && !((*v)[i].tid == tid && (*v)[i].port == port)) i++;
    if (i == *n) {
        need_t *w = realloc(*v, (*n + 1) * sizeof(need_t));
        if (!w) return ARR_ERR;
        *v = w;
        w[i].tid = tid; w[i].port = port; w[i].n = len; w[i].up = 0;
        if (!(w[i].iv = calloc(len ? len : 1, sizeof(iv_t)))) return ARR_ERR;
        ++*n;
    }
    hull_union((*v)[i].iv, &(*v)[i].up, h, 1, len);
    return 0;
}

static void need_free(need_t *v, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++) free(v[i].iv);
    free(v);
}

/* _pruned_levels: the templates worth an instance at each of levels
 * 1..depth (keep[L-1], n_keep[L-1]); 0 when nothing is known to prune by */
static int pruned_levels(dvs_arrange_t *a, uint32_t depth, uint32_t **keep, uint32_t *n_keep)
{
    need_t *need = NULL, *below = NULL;
    uint32_t n_need = 0, n_below = 0;
    int known = 0, rc = 0;
    for (uint32_t di = 0; di < a->n_dem && !rc; di++) {
        const demand_t *d = &a->dem[di];
        const iv_t *want;
        iv_t *none;
        if (d->owner != DVS_ARR_NONE || d->grow == DVS_ARR_NONE) continue;
        want = demand_hull_of(a, di);
        d = &a->dem[di];
        if (!(none = calloc(d->n_leaves ? d->n_leaves : 1, sizeof(iv_t)))) { rc = ARR_ERR; break; }
        if (want) known = 1;
        for (uint32_t e = 0; e < d->n_ext && !rc; e++)
            rc = need_add(&need, &n_need, d->ext[e].tid, d->ext[e].port, want ? want : none,
                          d->n_leaves);
        free(none);
    }
    if (rc || !known) { need_free(need, n_need); return rc; }
    for (uint32_t L = 1; L <= depth && !rc; L++) {
        reach_t *r = reach_to(a, depth - L + 1);
        if (!r) { rc = ARR_ERR; break; }
        keep[L - 1] = malloc((n_need ? n_need : 1) * sizeof(uint32_t));
        n_keep[L - 1] = 0;
        if (!keep[L - 1]) { rc = ARR_ERR; break; }
        for (uint32_t i = 0; i < n_need && !rc; i++) {
            uint32_t tid = need[i].tid, port = need[i].port, k = 0, n_in = 0;
            const tmpl_t *t = &a->tmpl[tid];
            const iv_t *have, *want = need[i].iv;
            int miss = 0, got;
            iv_t *ins;
            if (!r[tid].present) continue;      /* cannot be present in the levels left */
            have = r[tid].out + t->out_off[port];
            for (uint32_t j = 0; j < need[i].n; j++)
                miss |= have[j].known && want[j].known
                        && (have[j].lo > want[j].hi || have[j].hi < want[j].lo);
            if (miss) continue;                 /* its reach misses the need */
            while (k < n_keep[L - 1] && keep[L - 1][k] != tid) k++;
            if (k == n_keep[L - 1]) keep[L - 1][n_keep[L - 1]++] = tid;
            for (uint32_t p = 0; p < t->n_in; p++) n_in += t->in_len[p];
            if (!(ins = calloc(n_in ? n_in : 1, sizeof(iv_t)))) { rc = ARR_ERR; break; }
            got = need_hull(a, tid, port, want, ins);
            t = &a->tmpl[tid];
            if (got < 0) rc = got;
            for (uint32_t p = 0; got > 0 && !rc && p < t->n_in; p++)
                for (uint32_t c = 0; c < t->n_cand[p] && !rc; c++)
                    rc = need_add(&below, &n_below, t->cand[p][c].tid, t->cand[p][c].port,
                                  ins + t->in_off[p], t->in_len[p]);
            free(ins);
        }
        need_free(need, n_need);
        need = below; n_need = n_below;
        below = NULL; n_below = 0;
    }
    need_free(need, n_need);
    need_free(below, n_below);
    return rc ? rc : 1;
}

/* _try_pruned: with nothing built, the first depth the hulls allow a chain
 * at, built with only the templates that can take part in one. 1 when the
 * hulls prove there is no depth (unsat), else 0 (or an error) */
static int try_pruned(dvs_arrange_t *a)
{
    uint32_t depth = 0, **keep, *n_keep;
    int rc;
    a->pruned_done = 1;
    for (;;) {
        if ((rc = closable(a, depth)) < 0) return rc;
        if (rc) break;
        if (a->fixpoint >= 0 && (uint32_t)a->fixpoint <= depth) {
            a->unsat_d = a->excl_d; a->unsat_j = a->excl_j;
            return 1;
        }
        depth++;
        if ((uint64_t)depth * a->n_tmpl > a->limit) return 0;  /* let growth say so */
    }
    if (depth == 0) return 0;
    keep = calloc(depth, sizeof(uint32_t *));
    n_keep = calloc(depth, sizeof(uint32_t));
    if (!keep || !n_keep) { free(keep); free(n_keep); return ARR_ERR; }
    rc = pruned_levels(a, depth, keep, n_keep);
    if (rc == 1) {
        if ((rc = mark(a, &a->mark)) == 0) {
            for (uint32_t L = 0; L < depth && !rc; L++)
                rc = build_level(a, n_keep[L], keep[L]);
            if (rc == DVS_ARR_UNSAT) {
                rc = rewind_to(a, &a->mark);
            } else if (rc == 0) {
                a->pruned = 1;
                a->skipped += depth;
                a->pruned_from = (int32_t)(depth * a->n_tmpl);
            }
        }
    }
    for (uint32_t L = 0; L < depth; L++) free(keep[L]);
    free(keep); free(n_keep);
    return rc;
}

/* _solve_levels (see arrange.py); TODO(3.1d-1c): pruned levels, hulls */
static int solve_levels(dvs_arrange_t *a, const dvs_solve_opts_t *opts)
{
    int capped = 0, rc = 0;
    dvs_solve_opts_t sh = *opts;
    uint32_t *lv = NULL, *deep = NULL, *above = NULL, *need = NULL;
    sh.max_restarts = opts->max_restarts && opts->max_restarts < a->short_restarts
                      ? opts->max_restarts : a->short_restarts;
    for (;;) {
        uint32_t n_lv = 0, n_deep = 0, n_above = 0, n_need = 0, sz;
        if (a->built == 0 && !a->pruned_done && !capped) {
            if ((rc = try_pruned(a)) != 0) {
                if (rc == 1) rc = DVS_SOLVE_UNSAT;
                break;
            }
        }
        /* sized after try_pruned: its levels add demands */
        sz = a->n_dem ? a->n_dem : 1;
        free(lv); free(deep); free(above); free(need);
        lv = malloc(sz * sizeof(uint32_t)); deep = malloc(sz * sizeof(uint32_t));
        above = malloc(sz * sizeof(uint32_t)); need = malloc(sz * sizeof(uint32_t));
        if (!lv || !deep || !above || !need) { rc = ARR_ERR; break; }
        for (uint32_t i = 0; i < a->n_dem; i++) {
            if (!live(&a->dem[i])) continue;
            lv[n_lv++] = i;
            if (a->dem[i].level >= a->built) deep[n_deep++] = i;
            else above[n_above++] = i;
        }
        if ((rc = closable(a, a->built)) < 0) break;
        if (rc == 0 && n_deep && !capped) {
            /* the hulls exclude the scenario's demand at this depth: no
             * solve can close a chain, so build the next level, unless the
             * hulls have stopped growing: then nothing can, at any depth */
            if (a->fixpoint >= 0 && (uint32_t)a->fixpoint <= a->built) {
                a->unsat_d = a->excl_d; a->unsat_j = a->excl_j;
                rc = DVS_SOLVE_UNSAT;
                break;
            }
            a->skipped++;
        } else if ((rc = solve_with(a, n_lv, lv, &sh)) == DVS_SOLVE_OK) {   /* 1 */
            break;
        } else if (rc != DVS_SOLVE_UNSAT && rc != DVS_SOLVE_TIMEOUT) {
            break;
        } else if ((rc = n_deep ? solve_with(a, n_above, above, opts)
                                : DVS_SOLVE_UNSAT) == DVS_SOLVE_OK) {            /* 2 */
            if (!(n_deep = grown_1(a, n_deep, deep))) break;
        } else if (rc == DVS_SOLVE_TIMEOUT) {
            /* says nothing: a level deeper */
        } else if (rc != DVS_SOLVE_UNSAT) {
            break;
        } else {
            rc = solve_with(a, 0, NULL, opts);                              /* 3 */
            if (rc != DVS_SOLVE_OK) {
                if (a->pruned) {
                    /* the pruned levels say nothing */
                    if ((rc = unprune(a)) != 0) break;
                    continue;
                }
                if (rc == DVS_SOLVE_UNSAT && capped) rc = DVS_ARR_SOLVE_LIMIT;
                break;
            }
            memcpy(need, above, n_above * sizeof(uint32_t));
            n_need = grown_1(a, n_above, need);
            n_deep = grown_1(a, n_deep, deep);
            if (!n_need && !n_deep) { rc = DVS_SOLVE_OK; break; }
        }
        if (a->pruned) {
            /* the pruned levels did not close at their depth (a hull is an
             * over-approximation): back to nothing built, and grow the full
             * levels */
            if ((rc = unprune(a)) != 0) break;
            continue;
        }
        if (n_deep && a->max_levels >= 0 && a->built >= (uint32_t)a->max_levels) {
            rc = DVS_ARR_SOLVE_DEEPER;
            break;
        }
        dvs_solver_reset(a->ctx);       /* adds see the problem, not the solution */
        rc = 0;
        if (n_deep) {
            uint32_t n_t, *tids, *copies, add = 0;
            if ((rc = level_copies(a, a->built, &tids, &copies, &n_t)) != 0) break;
            for (uint32_t j = 0; j < n_t; j++) add += copies[j];
            free(tids); free(copies);
            if (a->n_inst + add > a->limit) {
                for (uint32_t i = 0; i < n_deep && !rc; i++) {
                    a->dem[deep[i]].capped = capped = 1;
                    rc = pin(a, a->dem[deep[i]].grow, 0);
                }
            } else
                rc = build_level(a, 0, NULL);
        }
        for (uint32_t i = 0; i < n_need && !rc; i++) {
            demand_t *d = &a->dem[need[i]];
            if (a->n_inst + d->n_ext > a->limit) {
                d->capped = capped = 1;
                rc = pin(a, d->grow, 0);
            } else
                rc = grow(a, need[i]);
        }
        if (rc == DVS_ARR_UNSAT) {
            rc = capped ? DVS_ARR_SOLVE_LIMIT : DVS_SOLVE_UNSAT;
            break;
        }
        if (rc) break;
    }
    free(lv); free(deep); free(above); free(need);
    return rc;
}

int dvs_arrange_solve(dvs_arrange_t *a, const dvs_solve_opts_t *opts)
{
    int rc;
    if (a->unsat) return DVS_SOLVE_UNSAT;
    rc = a->levels ? solve_levels(a, opts) : solve_path(a, opts);
    if (rc == DVS_ARR_FULL) {
        /* the context can hold no more instances (reported as the limit) */
        a->full = 1;
        return DVS_ARR_SOLVE_LIMIT;
    }
    return rc;
}

int64_t dvs_arrange_get_value(const dvs_arrange_t *a, uint32_t var)
{
    return var < a->n_values ? a->values[var] : 0;
}

uint32_t dvs_arrange_n_instances(const dvs_arrange_t *a) { return a->n_inst; }
uint32_t dvs_arrange_n_demands(const dvs_arrange_t *a) { return a->n_dem; }

int dvs_arrange_supplier_of(const dvs_arrange_t *a, uint32_t d, uint32_t *inst)
{
    if (d >= a->n_dem) return 0;
    for (uint32_t i = 0; i < a->dem[d].n_bind; i++) {
        const bind_t *b = &a->bind[a->dem[d].bindings[i]];
        if (b->lit < a->n_values && a->values[b->lit] == 1) {
            if (b->supplier == DVS_ARR_NONE) return 2;
            if (inst) *inst = b->supplier;
            return 1;
        }
    }
    return 0;
}

int dvs_arrange_instance(const dvs_arrange_t *a, uint32_t i, uint32_t *tid, uint32_t *base)
{
    if (i >= a->n_inst) return -1;
    if (tid) *tid = a->inst[i].tid;
    if (base) *base = a->inst[i].base;
    return 0;
}

int32_t dvs_arrange_instance_input(const dvs_arrange_t *a, uint32_t i, uint32_t port)
{
    /* inputs() makes an instance's demands in port order */
    for (uint32_t d = 0, k = 0; d < a->n_dem; d++)
        if (a->dem[d].owner == i && k++ == port) return (int32_t)d;
    return -1;
}
int dvs_arrange_full(const dvs_arrange_t *a) { return a->full; }
uint32_t dvs_arrange_rounds(const dvs_arrange_t *a) { return a->rounds; }

int dvs_arrange_unsat_reach(const dvs_arrange_t *a, int32_t *demand, int32_t *leaf)
{
    if (a->unsat_d < 0) return 0;
    *demand = a->unsat_d;
    *leaf = a->unsat_j;
    return 1;
}
uint32_t dvs_arrange_skipped(const dvs_arrange_t *a) { return a->skipped; }
int32_t dvs_arrange_pruned_from(const dvs_arrange_t *a) { return a->pruned_from; }
