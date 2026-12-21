/*
 * dvs_relate.c -- conflicts between constraints that relate variables.
 * See dvs_relate.h.
 */
#include <stdlib.h>
#include <string.h>
#include "dvs_ctx.h"
#include "dvs_diffcycle.h"
#include "dvs_relate.h"

/* A session that keeps closing loops checks all its relations at each add.
 * Past this many, only once they have grown by an eighth since. */
#define REL_ALWAYS 2048u

/* ---- The connectivity filter: which variables relations connect, over all
 * relations ever added. A restore does not undo it, so it can say "maybe" too
 * often, never too seldom. ---- */

static uint32_t _uf_root(uint32_t *p, uint32_t x) {
    while (p[x] != x) { p[x] = p[p[x]]; x = p[x]; }
    return x;
}

static int _uf_reserve(dvs_ctx_t *ctx, uint32_t n) {
    if (n <= ctx->rel_uf_n) return 0;
    uint32_t cap = ctx->rel_uf_n ? 2u * ctx->rel_uf_n : 64u;
    if (cap < n) cap = n;
    uint32_t *p = (uint32_t *)dvs_ctx_resize(ctx, ctx->rel_uf,
        (size_t)ctx->rel_uf_n * sizeof *p, (size_t)cap * sizeof *p);
    if (!p) return -1;
    for (uint32_t i = ctx->rel_uf_n; i < cap; i++) p[i] = i;
    ctx->rel_uf = p;
    ctx->rel_uf_n = cap;
    return 0;
}

void dvs_relate_add(dvs_ctx_t *ctx, const dvs_rel_t *r) {
    if (ctx->n_rels == ctx->rels_cap) {
        uint32_t cap = ctx->rels_cap ? 2u * ctx->rels_cap : 16u;
        dvs_rel_t *t = (dvs_rel_t *)dvs_ctx_resize(ctx, ctx->rels,
            (size_t)ctx->rels_cap * sizeof *t, (size_t)cap * sizeof *t);
        if (!t) return;
        ctx->rels = t;
        ctx->rels_cap = cap;
    }
    if (_uf_reserve(ctx, (r->a > r->b ? r->a : r->b) + 1u) != 0) return;
    ctx->rels[ctx->n_rels++] = *r;
    if (r->guard != EXPR_NULL) ctx->n_rels_guarded++;
    uint32_t ra = _uf_root(ctx->rel_uf, r->a), rb = _uf_root(ctx->rel_uf, r->b);
    if (ra != rb) { ctx->rel_uf[ra] = rb; return; }
    ctx->rel_watch_dirty = 1;
    if (r->guard == EXPR_NULL) ctx->rel_dirty = 1;
}

void dvs_relate_truncate(dvs_ctx_t *ctx, uint32_t n, uint32_t n_vars) {
    while (ctx->n_rels > n)
        if (ctx->rels[--ctx->n_rels].guard != EXPR_NULL) ctx->n_rels_guarded--;
    if (ctx->rel_opened)
        for (uint32_t i = 0; i < ctx->n_rels; i++)
            if (ctx->rels[i].disj != EXPR_NULL && ctx->rels[i].guard >= n_vars)
                ctx->rels[i].guard = DVS_REL_UNOPENED;
    if (ctx->rel_conflict > ctx->n_rels) ctx->rel_conflict = 0;
    if (ctx->rel_checked > ctx->n_rels) ctx->rel_checked = ctx->n_rels;
    if (ctx->rel_watched > ctx->n_rels) ctx->rel_watched = ctx->n_rels;
    if (n == 0)
        for (uint32_t i = 0; i < ctx->rel_uf_n; i++) ctx->rel_uf[i] = i;
}

void dvs_relate_free(dvs_ctx_t *ctx) {
    dvs_ctx_free(ctx, ctx->rels, (size_t)ctx->rels_cap * sizeof(dvs_rel_t));
    dvs_ctx_free(ctx, ctx->rel_uf, (size_t)ctx->rel_uf_n * sizeof(uint32_t));
    ctx->rels = NULL; ctx->rel_uf = NULL;
    ctx->n_rels = ctx->rels_cap = ctx->rel_uf_n = 0;
    ctx->rel_conflict = ctx->rel_checked = 0;
    ctx->rel_dirty = ctx->rel_watch_dirty = 0;
    ctx->n_rels_guarded = ctx->rel_watched = 0;
}

/* ---- Classes: a union-find whose links carry distances ---- */

typedef struct {
    uint32_t *parent;    /* local variable -> its class link               */
    uint64_t *off;       /* value(x) == value(parent[x]) + off[x]          */
    uint64_t *mask;      /* 2^width - 1 (all ones for a wide variable,     */
                         /* whose distances are all 0)                     */
} RelClasses;

static uint32_t _find(RelClasses *k, uint32_t x, uint64_t *d) {
    uint32_t r = x;
    uint64_t sum = 0;
    while (k->parent[r] != r) { sum += k->off[r]; r = k->parent[r]; }
    *d = sum & k->mask[x];
    /* Compress: every link on the way now names the root. */
    while (k->parent[x] != r && x != r) {
        uint32_t nx = k->parent[x];
        uint64_t o = k->off[x];
        k->parent[x] = r;
        k->off[x] = sum;
        sum -= o;
        x = nx;
    }
    return r;
}

/* a == b + c. Returns 1 if the classes contradict it, 2 if it merged two. */
static int _merge(RelClasses *k, uint32_t a, uint32_t b, uint64_t c) {
    uint64_t da, db;
    uint32_t ra = _find(k, a, &da), rb = _find(k, b, &db);
    if (ra == rb) return ((da - db - c) & k->mask[a]) != 0;
    k->parent[ra] = rb;                       /* ra == a - da == rb + db + c - da */
    k->off[ra] = db + c - da;
    return 2;
}

typedef struct { uint32_t root; uint64_t d; uint32_t x; } RelPoint;

static int _cmp_point(const void *pa, const void *pb) {
    const RelPoint *a = (const RelPoint *)pa, *b = (const RelPoint *)pb;
    if (a->root != b->root) return a->root < b->root ? -1 : 1;
    if (a->d != b->d) return a->d < b->d ? -1 : 1;
    return a->x < b->x ? -1 : a->x > b->x;
}

static int _cmp_u32(const void *pa, const void *pb) {
    uint32_t a = *(const uint32_t *)pa, b = *(const uint32_t *)pb;
    return a < b ? -1 : a > b;
}

static uint32_t _local(const uint32_t *ids, uint32_t n, uint32_t x) {
    uint32_t lo = 0, hi = n;
    while (lo < hi) { uint32_t m = (lo + hi) / 2u; if (ids[m] < x) lo = m + 1u; else hi = m; }
    return lo;
}

/* Whether the unconditional relations have no solution (0 also when memory
 * runs out). */
static int _infeasible(const dvs_ctx_t *ctx) {
    const uint32_t nr = ctx->n_rels - ctx->n_rels_guarded;
    if (nr == 0) return 0;
    int bad = 0;
    uint32_t n = 0;
    dvs_rel_t *rel = (dvs_rel_t *)malloc((size_t)nr * sizeof *rel);
    if (!rel) return 0;
    for (uint32_t i = 0, j = 0; i < ctx->n_rels; i++)
        if (ctx->rels[i].guard == EXPR_NULL) rel[j++] = ctx->rels[i];
    uint32_t *ids = (uint32_t *)malloc((size_t)nr * 2u * sizeof *ids);
    uint32_t *e   = (uint32_t *)malloc((size_t)nr * 4u * sizeof *e);
    if (!ids || !e) { free(ids); free(e); free(rel); return 0; }
    for (uint32_t i = 0; i < nr; i++) { ids[n++] = rel[i].a; ids[n++] = rel[i].b; }
    qsort(ids, n, sizeof *ids, _cmp_u32);
    uint32_t m = 0;
    for (uint32_t i = 0; i < n; i++) if (!m || ids[m - 1u] != ids[i]) ids[m++] = ids[i];
    n = m;
    /* a, b as local indices; eu, ev the edges of one pass. */
    uint32_t *a = e, *b = e + nr, *eu = b + nr, *ev = eu + nr;
    RelClasses k = { (uint32_t *)malloc((size_t)n * sizeof(uint32_t)),
                     (uint64_t *)calloc(n, sizeof(uint64_t)),
                     (uint64_t *)malloc((size_t)n * sizeof(uint64_t)) };
    RelPoint *pt   = (RelPoint *)malloc((size_t)n * sizeof *pt);
    uint32_t *node = (uint32_t *)malloc((size_t)n * sizeof *node);
    uint32_t *comp = (uint32_t *)malloc((size_t)n * sizeof *comp);
    uint32_t *rep  = (uint32_t *)malloc((size_t)n * sizeof *rep);
    if (!k.parent || !k.off || !k.mask || !pt || !node || !comp || !rep) goto out;

    for (uint32_t i = 0; i < nr; i++) {
        a[i] = _local(ids, n, rel[i].a);
        b[i] = _local(ids, n, rel[i].b);
        k.mask[a[i]] = k.mask[b[i]] =
            rel[i].width < 64u ? (1ull << rel[i].width) - 1u : ~0ull;
    }
    for (uint32_t i = 0; i < n; i++) k.parent[i] = i;
    for (uint32_t i = 0; i < nr; i++)
        if (rel[i].kind == DVS_REL_EQ && _merge(&k, a[i], b[i], rel[i].c) == 1) {
            bad = 1;
            goto out;
        }

    /* The points of a cycle of <= are equal. A merge can close further
     * cycles, in either order, so repeat until none merges: each round that
     * does leaves fewer classes. */
    for (int merged = 1; merged;) {
        merged = 0;
        for (int sg = 0; sg < 2; sg++) {
            for (uint32_t i = 0; i < n; i++) {
                pt[i].root = _find(&k, i, &pt[i].d);
                pt[i].x = i;
            }
            qsort(pt, n, sizeof *pt, _cmp_point);
            uint32_t np = 0;
            for (uint32_t i = 0; i < n; i++) {
                if (i && (pt[i].root != pt[i - 1u].root || pt[i].d != pt[i - 1u].d)) np++;
                node[pt[i].x] = np;
                rep[np] = pt[i].x;
            }
            np++;
            uint32_t ne = 0;
            for (uint32_t i = 0; i < nr; i++) {
                if (rel[i].kind < DVS_REL_LE || rel[i].is_signed != sg) continue;
                eu[ne] = node[a[i]]; ev[ne++] = node[b[i]];
            }
            if (!ne) continue;
            if (dvs_scc(np, ne, eu, ev, comp) != 0) goto out;
            for (uint32_t i = 0, j = 0; i < nr; i++) {
                if (rel[i].kind < DVS_REL_LE || rel[i].is_signed != sg) continue;
                uint32_t u = eu[j], v = ev[j++];
                if (comp[u] != comp[v]) continue;
                if (rel[i].kind == DVS_REL_LT) { bad = 1; goto out; }
                if (u == v) continue;
                /* Two points of one class at different distances: _merge
                 * reports it. */
                int r = _merge(&k, rep[u], rep[v], 0);
                if (r == 1) { bad = 1; goto out; }
                if (r == 2) merged = 1;
            }
        }
    }
    for (uint32_t i = 0; i < nr && !bad; i++) {
        if (rel[i].kind != DVS_REL_NE) continue;
        uint64_t da, db;
        bad = _find(&k, a[i], &da) == _find(&k, b[i], &db)
           && ((da - db - rel[i].c) & k.mask[a[i]]) == 0;
    }
out:
    free(k.parent); free(k.off); free(k.mask);
    free(pt); free(node); free(comp); free(rep);
    free(ids); free(e); free(rel);
    return bad;
}

int dvs_relate_check(dvs_ctx_t *ctx) {
    if (ctx->rel_conflict) return 1;
    if (!ctx->rel_dirty) return 0;
    if (ctx->n_rels > REL_ALWAYS && ctx->rel_checked
            && ctx->n_rels - ctx->rel_checked < ctx->rel_checked / 8u) return 0;
    ctx->rel_dirty = 0;
    ctx->rel_checked = ctx->n_rels;
    if (ctx->n_rels && _infeasible(ctx)) ctx->rel_conflict = ctx->n_rels;
    return ctx->rel_conflict != 0;
}
