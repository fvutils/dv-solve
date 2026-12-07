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
} tmpl_t;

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
} demand_t;

/* an offer: n leaves (fixed values or variables) and a presence */
typedef struct {
    const dvs_arr_leaf_t *leaves;
    uint32_t pres;
} offer_t;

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
    }
    for (uint32_t i = 0; i < a->n_dem; i++) {
        free(a->dem[i].leaves); free(a->dem[i].ext); free(a->dem[i].bindings);
    }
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

/* a demand; owner an instance and port its input port, or owner NONE for
 * the scenario's. *out is its index once it is added. */
static int demand(dvs_arrange_t *a, uint32_t n, const uint32_t *leaves, uint32_t owner,
                  uint32_t n_ext, const dvs_arr_port_t *ext, int exactly_one,
                  uint32_t n_offers, const offer_t *offers, uint32_t *out)
{
    demand_t d;
    uint32_t di, n_table = 0, *lits;
    int rc;
    memset(&d, 0, sizeof(d));
    d.n_leaves = n;
    d.leaves = dup(leaves, n * sizeof(uint32_t));
    d.owner = owner;
    d.n_ext = n_ext;
    d.ext = dup(ext, n_ext * sizeof(*ext));
    d.exactly_one = exactly_one;
    d.grow = DVS_ARR_NONE;
    d.level = owner == DVS_ARR_NONE ? 0 : a->inst[owner].level;
    /* _split_offers; TODO(3.1d-1c): leave out the fixed offers outside the
     * template's input hull */
    for (uint32_t k = 0; k < n_offers; k++) {
        int fixed = offers[k].pres == DVS_ARR_NONE;
        for (uint32_t i = 0; fixed && i < n; i++) fixed = offers[k].leaves[i].is_value;
        n_table += fixed;
    }
    PUSH(a->dem, a->n_dem, a->cap_dem, d);
    di = a->n_dem - 1;
    *out = di;
    if (n_table >= DVS_ARR_TABLE_MIN) {
        offer_t *rows = malloc(n_table * sizeof(offer_t));
        uint32_t m = 0;
        if (!rows) return ARR_ERR;
        for (uint32_t k = 0; k < n_offers; k++) {
            int fixed = offers[k].pres == DVS_ARR_NONE;
            for (uint32_t i = 0; fixed && i < n; i++) fixed = offers[k].leaves[i].is_value;
            if (fixed) rows[m++] = offers[k];
        }
        rc = bind_table(a, di, m, rows);
        free(rows);
        if (rc) return rc;
    }
    for (uint32_t k = 0; k < n_offers; k++) {
        if (n_table >= DVS_ARR_TABLE_MIN) {
            int fixed = offers[k].pres == DVS_ARR_NONE;
            for (uint32_t i = 0; fixed && i < n; i++) fixed = offers[k].leaves[i].is_value;
            if (fixed) continue;
        }
        if ((rc = bind(a, di, DVS_ARR_NONE, n, offers[k].leaves, NULL, offers[k].pres)) != 0)
            return rc;
    }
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
    (void)n_ranges; (void)range_vars; (void)range_lo; (void)range_hi;   /* 3.1d-1c */
    if (!offs) return ARR_ERR;
    for (uint32_t k = 0; k < n_offers; k++) {
        offs[k].leaves = offers + (size_t)k * n_leaves;
        offs[k].pres = presence ? presence[k] : DVS_ARR_NONE;
    }
    rc = demand(a, n_leaves, leaves, DVS_ARR_NONE, n_ext, extends, exactly_one,
                n_offers, offs, &di);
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
        uint32_t n = t->in_len[p], no = t->n_offers[p], di;
        uint32_t *leaves = malloc((n ? n : 1) * sizeof(uint32_t));
        dvs_arr_leaf_t *vals = malloc(((size_t)no * n + 1) * sizeof(dvs_arr_leaf_t));
        offer_t *offs = malloc((no ? no : 1) * sizeof(offer_t));
        int rc = ARR_ERR;
        if (leaves && vals && offs) {
            for (uint32_t i = 0; i < n; i++)
                leaves[i] = a->inst[xi].base + t->in_vars[t->in_off[p] + i];
            for (uint32_t k = 0; k < no; k++) {
                for (uint32_t i = 0; i < n; i++) {
                    vals[k * n + i].is_value = 1;
                    vals[k * n + i].v = t->offers[p][k * n + i];
                }
                offs[k].leaves = vals + (size_t)k * n;
                offs[k].pres = DVS_ARR_NONE;
            }
            rc = demand(a, n, leaves, xi, t->n_cand[p], t->cand[p], 1, no, offs, &di);
        }
        free(leaves); free(vals); free(offs);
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
static int build_level(dvs_arrange_t *a)
{
    uint32_t level = a->built, n_t, *tids, *copies, n_g = 0, *grow_ = NULL, *new_ = NULL;
    uint32_t n_new = 0, *lits = NULL;
    int rc = level_copies(a, level, &tids, &copies, &n_t);
    if (rc) return rc;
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

/* _solve_with: one solve with the g of each of zero[] pinned 0.
 * TODO(3.1d-1c): demand bounds from the hulls (a checkpointed solve) */
static int solve_with(dvs_arrange_t *a, uint32_t n_zero, const uint32_t *zero,
                      const dvs_solve_opts_t *opts)
{
    int rc;
    dvs_solver_reset(a->ctx);
    a->rounds++;
    /* nothing to add: solve in place, as the context learns across rounds */
    for (uint32_t i = 0; i < n_zero; i++)
        if (dvs_solver_pin_var(a->ctx, a->dem[zero[i]].grow, 0) != 0)
            return DVS_SOLVE_UNSAT;
    rc = (int)dvs_solver_solve(a->ctx, opts);
    if (rc == DVS_SOLVE_OK && (rc = snapshot(a)) == 0) rc = DVS_SOLVE_OK;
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

/* _solve_levels (see arrange.py); TODO(3.1d-1c): pruned levels, hulls */
static int solve_levels(dvs_arrange_t *a, const dvs_solve_opts_t *opts)
{
    int capped = 0, rc = 0;
    dvs_solve_opts_t sh = *opts;
    uint32_t *lv = NULL, *deep = NULL, *above = NULL, *need = NULL;
    sh.max_restarts = opts->max_restarts && opts->max_restarts < a->short_restarts
                      ? opts->max_restarts : a->short_restarts;
    for (;;) {
        uint32_t n_lv = 0, n_deep = 0, n_above = 0, n_need = 0, sz = a->n_dem ? a->n_dem : 1;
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
        rc = solve_with(a, n_lv, lv, &sh);                                  /* 1 */
        if (rc == DVS_SOLVE_OK) break;
        if (rc != DVS_SOLVE_UNSAT && rc != DVS_SOLVE_TIMEOUT) break;
        rc = n_deep ? solve_with(a, n_above, above, opts) : DVS_SOLVE_UNSAT; /* 2 */
        if (rc == DVS_SOLVE_OK) {
            if (!(n_deep = grown_1(a, n_deep, deep))) break;
        } else if (rc == DVS_SOLVE_TIMEOUT) {
            /* says nothing: a level deeper */
        } else if (rc != DVS_SOLVE_UNSAT) {
            break;
        } else {
            rc = solve_with(a, 0, NULL, opts);                              /* 3 */
            if (rc != DVS_SOLVE_OK) {
                if (rc == DVS_SOLVE_UNSAT && capped) rc = DVS_ARR_SOLVE_LIMIT;
                break;
            }
            memcpy(need, above, n_above * sizeof(uint32_t));
            n_need = grown_1(a, n_above, need);
            n_deep = grown_1(a, n_deep, deep);
            if (!n_need && !n_deep) { rc = DVS_SOLVE_OK; break; }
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
                rc = build_level(a);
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
int dvs_arrange_full(const dvs_arrange_t *a) { return a->full; }
uint32_t dvs_arrange_rounds(const dvs_arrange_t *a) { return a->rounds; }
