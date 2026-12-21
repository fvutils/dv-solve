/*
 * dvs_relprop.c -- relations between variables that hold under a condition.
 * See dvs_relate.h for the relations, and why bounds do not see them clash.
 *
 * One propagator watches the guards of the relations that lie on a loop. Each
 * run takes the relations whose guards are set and builds, from nothing:
 *
 *   classes   the equalities' spanning forest: a variable's root and its
 *             distance from it. A point is a (root, distance) pair;
 *   order     <= and < as edges between points, signed and unsigned apart.
 *
 * It fails on an equality with the wrong distance, a cycle through a strict
 * edge, or a `!=` between equal points (the same, or <= both ways). Otherwise it
 * sets each undecided guard whose relation the others prove or refute. Every
 * outcome keeps the relations that led to it, for its explanation: their
 * guards, and nothing about the variables' values. That is what makes one
 * learnt clause cover all 2^width of them.
 *
 * It looks for new conflicts only through relations set since its last run,
 * and stops looking after RP_VISITS steps, a count and not a time: what it
 * misses, the other propagators and the search decide as they did before.
 */
#include <stdlib.h>
#include <string.h>
#include "dvs_ctx.h"
#include "dvs_propagator.h"
#include "dvs_lcg.h"
#include "dvs_pool.h"
#include "dvs_relate.h"

#define RP_MAX_RELS  1024u   /* per component; a larger one is left out      */
#define RP_WHY       15u     /* relations behind one conclusion, at most     */
#define RP_VISITS    16384u  /* edges looked at by one run                   */
#define RP_NONE      0xFFFFu
/* As DVS_REL_ALWAYS: past this many relations the propagator is rebuilt only
 * once they have grown by an eighth. */
#define RP_ALWAYS    64u

typedef struct {
    uint64_t c, mask;
    uint16_t a, b;           /* nodes                                        */
    uint16_t g;              /* index into the guards; RP_NONE: holds        */
    uint8_t  kind, neg, both, sg;
} RpRel;

/* What a guard's value says of its relation. */
enum { ST_OPEN = 0, ST_HOLDS = 1, ST_FAILS = 2, ST_IDLE = 3 /* says nothing */ };

typedef struct {
    uint16_t n;              /* RP_WHY + 1: too many to name                 */
    uint16_t rel[RP_WHY];    /* relation | 0x8000 when it was its negation   */
} RpWhy;

/* An active order edge, a <= b or a < b. */
typedef struct { uint16_t a, b, rel, next; uint8_t strict, sg, _p[2]; } RpEdge;

/* Wide-watch layout (see _wake_var), then this propagator's own data. */
typedef struct {
    Propagator hdr;
    uint32_t   n_vars;       /* the guards */
    uint32_t   _capacity;
    /* uint32_t var_ids[n_vars]; uint32_t watcher_nexts[n_vars]; */
} RpHead;

typedef struct {
    uint32_t n_rels, n_nodes;
    uint32_t rels, why, dist, st, prev, scratch;    /* byte offsets */
} RpData;

static inline uint32_t *_ids(RpHead *h)  { return (uint32_t *)(h + 1); }
static inline RpData   *_data(RpHead *h) { return (RpData *)(_ids(h) + 2u * h->_capacity); }
#define RP_AT(h, off, T) ((T *)((char *)(h) + (off)))

/* One run's view of it. */
typedef struct {
    uint32_t       nr, nn, ne;
    const RpRel   *rel;
    const uint8_t *st;
    uint16_t *root, *par, *prel, *depth;  /* the forest: node -> root, parent,
                                           * and the relation to the parent  */
    uint64_t *dist;                       /* value(x) == value(root) + dist  */
    uint16_t *pt;                         /* node -> its point (a node)      */
    uint16_t *adj, *anext;                /* equalities by node: 2r, 2r + 1  */
    uint16_t *queue;                      /* 2 nn                            */
    RpEdge   *edge;
    uint16_t *out;                        /* point -> its order edges        */
    /* The last search: from src, over sg edges. State 2p + s: point p was
     * reached, s through a strict edge. */
    uint16_t *via;                        /* state -> edge taken             */
    uint16_t *from;                       /* state -> state before           */
    uint32_t  src, src_sg;
    uint32_t  visits;
    int       offsets;                    /* some equality has a distance    */
    RpWhy    *w;                          /* the conclusion being explained  */
} Rp;

/* ---- Explanations ---- */

static void _why_rel(Rp *p, uint32_t r) {
    if (p->rel[r].g == RP_NONE) return;            /* holds: nothing to name */
    uint16_t v = (uint16_t)(r | (p->st[r] == ST_FAILS ? 0x8000u : 0u));
    RpWhy *w = p->w;
    if (w->n > RP_WHY) return;
    for (uint32_t i = 0; i < w->n; i++) if (w->rel[i] == v) return;
    if (w->n == RP_WHY) { w->n = RP_WHY + 1u; return; }
    w->rel[w->n++] = v;
}

/* Why x and y are in one class. */
static void _why_class(Rp *p, uint32_t x, uint32_t y) {
    while (x != y) {
        if (p->depth[x] < p->depth[y]) { uint32_t t = x; x = y; y = t; }
        _why_rel(p, p->prel[x]);
        x = p->par[x];
    }
}

/* Why node y was reached from node x (state t of the last search). */
static void _why_path(Rp *p, uint32_t x, uint32_t y, uint32_t t) {
    while (p->via[t] != RP_NONE) {
        const RpEdge *e = &p->edge[p->via[t]];
        _why_class(p, e->b, y);
        _why_rel(p, e->rel);
        y = e->a;
        t = p->from[t];
    }
    _why_class(p, x, y);
}

/* ---- Classes and order ---- */

static int _is_eq(const Rp *p, uint32_t r) {
    return (p->st[r] == ST_HOLDS && p->rel[r].kind == DVS_REL_EQ)
        || (p->st[r] == ST_FAILS && p->rel[r].kind == DVS_REL_NE);
}
static int _is_ne(const Rp *p, uint32_t r) {
    return (p->st[r] == ST_HOLDS && p->rel[r].kind == DVS_REL_NE)
        || (p->st[r] == ST_FAILS && p->rel[r].kind == DVS_REL_EQ);
}

/* a == b + c is off by this much, given a and b in one class. */
static uint64_t _off(const Rp *p, const RpRel *r) {
    return (p->dist[r->a] - p->dist[r->b] - r->c) & r->mask;
}

static void _build(Rp *p) {
    const uint32_t nn = p->nn;
    memset(p->adj, 0xFF, nn * sizeof *p->adj);
    memset(p->out, 0xFF, nn * sizeof *p->out);
    memset(p->root, 0xFF, nn * sizeof *p->root);
    for (uint32_t r = p->nr; r-- > 0;) {
        if (!_is_eq(p, r)) continue;
        const RpRel *q = &p->rel[r];
        p->anext[2u * r] = p->adj[q->a];      p->adj[q->a] = (uint16_t)(2u * r);
        p->anext[2u * r + 1u] = p->adj[q->b]; p->adj[q->b] = (uint16_t)(2u * r + 1u);
        p->offsets |= q->c != 0;
    }
    for (uint32_t s = 0; s < nn; s++) {
        if (p->root[s] != RP_NONE) continue;
        uint32_t h = 0, t = 0;
        p->root[s] = p->par[s] = (uint16_t)s;
        p->dist[s] = 0; p->depth[s] = 0;
        p->queue[t++] = (uint16_t)s;
        while (h < t) {
            uint32_t x = p->queue[h++];
            /* The class's first node at this distance stands for the point. */
            p->pt[x] = p->root[x];
            if (p->offsets && p->dist[x] != 0) {
                uint32_t k = 0;
                while (p->dist[p->queue[k]] != p->dist[x]) k++;
                p->pt[x] = p->queue[k];
                p->visits += k / 4u;
            }
            for (uint32_t l = p->adj[x]; l != RP_NONE; l = p->anext[l]) {
                const RpRel *q = &p->rel[l >> 1];
                uint32_t y = (l & 1u) ? q->a : q->b;
                if (p->root[y] != RP_NONE) continue;
                p->root[y]  = (uint16_t)s;
                p->par[y]   = (uint16_t)x;
                p->prel[y]  = (uint16_t)(l >> 1);
                p->depth[y] = (uint16_t)(p->depth[x] + 1u);
                p->dist[y]  = ((l & 1u) ? p->dist[x] + q->c : p->dist[x] - q->c) & q->mask;
                p->queue[t++] = (uint16_t)y;
            }
        }
    }
    p->ne = 0;
    for (uint32_t r = p->nr; r-- > 0;) {
        const RpRel *q = &p->rel[r];
        if (q->kind < DVS_REL_LE || (p->st[r] != ST_HOLDS && p->st[r] != ST_FAILS)) continue;
        int f = p->st[r] == ST_FAILS;               /* !(a <= b) is b < a */
        RpEdge *e = &p->edge[p->ne];
        e->a = f ? q->b : q->a;
        e->b = f ? q->a : q->b;
        e->strict = (uint8_t)((q->kind == DVS_REL_LT) != f);
        e->sg = q->sg;
        e->rel = (uint16_t)r;
        e->next = p->out[p->pt[e->a]];
        p->out[p->pt[e->a]] = (uint16_t)p->ne++;
    }
}

/* Reach every point above node x's. Its own strict state is reached when x
 * is on a strict cycle. */
static void _search(Rp *p, uint32_t x, uint32_t sg) {
    uint32_t s = p->pt[x];
    if (p->src == s && p->src_sg == sg) return;
    p->src = s; p->src_sg = sg;
    memset(p->from, 0xFF, 2u * p->nn * sizeof *p->from);
    p->visits += p->nn / 16u;
    uint32_t h = 0, t = 0;
    p->from[2u * s] = 0; p->via[2u * s] = RP_NONE;
    p->queue[t++] = (uint16_t)(2u * s);
    while (h < t) {
        uint32_t v = p->queue[h++];
        for (uint32_t i = p->out[v >> 1]; i != RP_NONE; i = p->edge[i].next) {
            const RpEdge *e = &p->edge[i];
            p->visits++;
            if (e->sg != sg) continue;
            uint32_t n = 2u * p->pt[e->b] + ((v & 1u) | e->strict);
            if (p->from[n] != RP_NONE) continue;
            p->from[n] = (uint16_t)v;
            p->via[n]  = (uint16_t)i;
            p->queue[t++] = (uint16_t)n;
        }
    }
}

/* The state in which node y was reached: strictly, or (strict 0) either way.
 * RP_NONE when it was not. */
static uint32_t _reached(const Rp *p, uint32_t y, int strict) {
    uint32_t n = 2u * p->pt[y];
    if (!strict && p->from[n] != RP_NONE) return n;
    return p->from[n + 1u] != RP_NONE ? n + 1u : RP_NONE;
}

/* Whether a < b (strict) or a <= b follows from the order, naming why. */
static int _above(Rp *p, uint32_t a, uint32_t b, uint32_t sg, int strict) {
    if (p->out[p->pt[a]] == RP_NONE) {
        if (strict || p->pt[a] != p->pt[b]) return 0;
        _why_class(p, a, b);
        return 1;
    }
    _search(p, a, sg);
    uint32_t t = _reached(p, b, strict);
    if (t == RP_NONE) return 0;
    _why_path(p, a, b, t);
    return 1;
}

/* Whether a relation just set contradicts the others. */
static int _clash(Rp *p, uint32_t r) {
    const RpRel *q = &p->rel[r];
    if (_is_eq(p, r) || _is_ne(p, r)) {
        if (p->root[q->a] == p->root[q->b] && (_off(p, q) != 0) == _is_eq(p, r)) {
            _why_rel(p, r);
            _why_class(p, q->a, q->b);
            return 1;
        }
        if (!p->ne) return 0;
        for (uint32_t sg = 0; sg < 2; sg++) {
            if (_is_eq(p, r)) {
                /* The merge closed a cycle through its point, or its other
                 * end's. */
                if (_above(p, q->a, q->a, sg, 1) || _above(p, q->b, q->b, sg, 1)) return 1;
            } else if (q->c == 0) {
                if (_above(p, q->a, q->b, sg, 0) && _above(p, q->b, q->a, sg, 0)) {
                    _why_rel(p, r);
                    return 1;
                }
                p->w->n = 0;
            }
        }
        return 0;
    }
    int f = p->st[r] == ST_FAILS;
    uint32_t a = f ? q->b : q->a, b = f ? q->a : q->b;
    if (_above(p, b, a, q->sg, (q->kind == DVS_REL_LT) == f)) { _why_rel(p, r); return 1; }
    return 0;
}

/* 1 or 0 when the relations set prove r or its negation, -1 when neither. */
static int _verdict(Rp *p, uint32_t r) {
    const RpRel *q = &p->rel[r];
    if (q->kind <= DVS_REL_NE) {
        const int ne = q->kind == DVS_REL_NE;
        if (p->root[q->a] == p->root[q->b]) {
            _why_class(p, q->a, q->b);
            return (_off(p, q) == 0) != ne;
        }
        /* A != between the same two classes at the same distance. */
        for (uint32_t k = 0; k < p->nr; k++) {
            if (!_is_ne(p, k)) continue;
            const RpRel *z = &p->rel[k];
            p->visits++;
            int same = p->root[z->a] == p->root[q->a] && p->root[z->b] == p->root[q->b];
            int turn = p->root[z->a] == p->root[q->b] && p->root[z->b] == p->root[q->a];
            if (!same && !turn) continue;
            uint64_t dz = z->c - p->dist[z->a] + p->dist[z->b];
            uint64_t dq = q->c - p->dist[q->a] + p->dist[q->b];
            if (((same ? dz - dq : dz + dq) & q->mask) != 0) continue;
            _why_rel(p, k);
            _why_class(p, q->a, same ? z->a : z->b);
            _why_class(p, q->b, same ? z->b : z->a);
            return ne;
        }
        if (!p->ne || q->c != 0) return -1;
        for (uint32_t sg = 0; sg < 2; sg++) {
            if (_above(p, q->a, q->b, sg, 1) || _above(p, q->b, q->a, sg, 1)) return ne;
            if (_above(p, q->a, q->b, sg, 0) && _above(p, q->b, q->a, sg, 0)) return !ne;
            p->w->n = 0;
        }
        return -1;
    }
    const int lt = q->kind == DVS_REL_LT;
    if (_above(p, q->a, q->b, q->sg, lt)) return 1;
    if (_above(p, q->b, q->a, q->sg, !lt)) return 0;
    return -1;
}

static uint32_t _scratch_bytes(uint32_t nr, uint32_t nn) {
    return nr * (uint32_t)sizeof(RpEdge)
         + (7u * nn + 2u * nr + 3u * 2u * nn) * (uint32_t)sizeof(uint16_t);
}

static PropResult _set_guard(dvs_ctx_t *ctx, uint32_t id, int one) {
    return one ? ctx_tighten_lb64(ctx, id, 1) : ctx_tighten_ub64(ctx, id, 0);
}

/* Edges looked at that cost about one firing (dvs_ctx_work). */
#define RP_VISITS_PER_WORK 8u

static PropResult _run(Propagator *self, dvs_ctx_t *ctx, uint32_t *visits) {
    if (ctx->relprop_ref == EXPR_NULL
            || (Propagator *)dvs_spool_ptr(&ctx->pool, ctx->relprop_ref) != self)
        return PROP_OK;                            /* one built later covers it */
    RpHead *h = (RpHead *)self;
    RpData *d = _data(h);
    const uint32_t *ids = _ids(h);
    const RpRel *rel = RP_AT(h, d->rels, const RpRel);
    uint8_t *st = RP_AT(h, d->st, uint8_t), *prev = RP_AT(h, d->prev, uint8_t);
    RpWhy *why = RP_AT(h, d->why, RpWhy);
    const uint32_t nr = d->n_rels, nn = d->n_nodes;

    for (uint32_t r = 0; r < nr; r++) {
        if (rel[r].g == RP_NONE) { st[r] = ST_HOLDS; continue; }
        const Variable *v = &ctx->vars[ids[rel[r].g]];
        int one = var_lo64(ctx, v) >= 1, zero = var_hi64(ctx, v) == 0;
        if (one && zero) return PROP_CONFLICT;
        st[r] = !one && !zero             ? ST_OPEN
              : one != (rel[r].neg != 0)  ? ST_HOLDS
              : rel[r].both               ? ST_FAILS : ST_IDLE;
    }
    if (memcmp(st, prev, nr) == 0) return PROP_OK;

    Rp p;
    memset(&p, 0, sizeof p);
    p.nr = nr; p.nn = nn; p.rel = rel; p.st = st;
    p.dist  = RP_AT(h, d->dist, uint64_t);
    p.edge  = RP_AT(h, d->scratch, RpEdge);
    p.root  = (uint16_t *)(p.edge + nr);
    p.par   = p.root + nn;
    p.prel  = p.par + nn;
    p.depth = p.prel + nn;
    p.pt    = p.depth + nn;
    p.adj   = p.pt + nn;
    p.out   = p.adj + nn;
    p.anext = p.out + nn;
    p.queue = p.anext + 2u * nr;
    p.via   = p.queue + 2u * nn;
    p.from  = p.via + 2u * nn;
    p.src   = UINT32_MAX;
    _build(&p);
    p.visits += nr + nn;           /* part of the solve's work, not of RP_VISITS */
    const uint32_t stop = p.visits + RP_VISITS;

    RpWhy w;
    p.w = &w;
    PropResult res = PROP_OK;
    /* What to look at: the relations just set. An equality or order among
     * them can also set two older ones against each other: any equality or !=,
     * and, when it moves points other than its own ends' (distances), any
     * strict edge. */
    int joined = 0, moved = 0;
    for (uint32_t r = 0; r < nr; r++)
        if (st[r] != prev[r] && (st[r] == ST_HOLDS || st[r] == ST_FAILS) && !_is_ne(&p, r)) {
            joined = 1;
            moved |= p.offsets && _is_eq(&p, r);
        }
    for (uint32_t r = 0; r < nr && p.visits < stop; r++) {
        if (st[r] != ST_HOLDS && st[r] != ST_FAILS) continue;
        if (st[r] == prev[r]) {
            if (!joined) continue;
            if (_is_eq(&p, r)) {
                if (_off(&p, &rel[r]) == 0) continue;
            } else if (!_is_ne(&p, r) && !moved) continue;
        }
        w.n = 0;
        if (!_clash(&p, r)) continue;
        /* Report it as one of the guards set against the others. */
        if (w.n == 0) { res = PROP_CONFLICT; goto out; }   /* they all hold always */
        uint32_t i = w.n > RP_WHY ? RP_WHY - 1u : w.n - 1u;
        uint32_t k = w.rel[i] & 0x7FFFu, g = rel[k].g;
        int one = var_lo64(ctx, &ctx->vars[ids[g]]) >= 1;
        /* Relations can share the guard (an ite's arms): leave them all out. */
        if (w.n <= RP_WHY) {
            uint32_t n = 0;
            for (uint32_t j = 0; j < w.n; j++)
                if (rel[w.rel[j] & 0x7FFFu].g != g) w.rel[n++] = w.rel[j];
            w.n = (uint16_t)n;
        }
        why[2u * g + (one ? 0u : 1u)] = w;
        (void)_set_guard(ctx, ids[g], !one);
        res = PROP_CONFLICT;
        goto out;
    }

    for (uint32_t r = 0; r < nr && p.visits < stop; r++) {
        if (st[r] != ST_OPEN) continue;
        uint32_t id = ids[rel[r].g];
        if (var_lo64(ctx, &ctx->vars[id]) >= 1 || var_hi64(ctx, &ctx->vars[id]) == 0)
            continue;                              /* set in this loop */
        w.n = 0;
        int v = _verdict(&p, r);
        if (v < 0 || (v && !rel[r].both) || w.n > RP_WHY) continue;
        int one = v != (rel[r].neg != 0);
        why[2u * rel[r].g + (one ? 1u : 0u)] = w;
        res = _set_guard(ctx, id, one);
        if (res != PROP_OK) goto out;
    }
    memcpy(prev, st, nr);
out:
    *visits = p.visits;
    return res;
}

PropResult dvs_relprop_fire(Propagator *self, dvs_ctx_t *ctx) {
    uint32_t visits = 0;
    PropResult r = _run(self, ctx, &visits);
    ctx->extra_work += visits / RP_VISITS_PER_WORK;
    return r;
}

static int _explain_relprop(Propagator *self, dvs_ctx_t *ctx, uint32_t var_id,
                            uint8_t is_lb, int64_t new_bound, Explanation *out) {
    (void)ctx; (void)new_bound;
    RpHead *h = (RpHead *)self;
    RpData *d = _data(h);
    const uint32_t *ids = _ids(h);
    const RpRel *rel = RP_AT(h, d->rels, const RpRel);
    uint32_t g = 0;
    while (g < h->n_vars && ids[g] != var_id) g++;
    if (g == h->n_vars) return -1;
    const RpWhy *w = &RP_AT(h, d->why, RpWhy)[2u * g + (is_lb ? 1u : 0u)];
    if (w->n > RP_WHY) return -1;
    out->n_lits = w->n;
    for (uint32_t i = 0; i < w->n; i++) {
        const RpRel *q = &rel[w->rel[i] & 0x7FFFu];
        int one = ((w->rel[i] & 0x8000u) == 0) != (q->neg != 0);
        Literal l;
        memset(&l, 0, sizeof l);
        l.var_id = ids[q->g];
        l.is_lb  = one ? 1 : 0;
        l.bound  = one ? 1 : 0;
        out->lits[i] = l;
    }
    return 0;
}

int prop_is_relate(const Propagator *p) { return p->fire == dvs_relprop_fire; }

/* ------------------------------------------------------------------ */
/* Construction                                                        */
/* ------------------------------------------------------------------ */

static uint32_t _uf_root(uint32_t *p, uint32_t x) {
    while (p[x] != x) { p[x] = p[p[x]]; x = p[x]; }
    return x;
}

/* Clear keep[] of the relations that are bridges of the graph of nodes
 * 0 .. nn-1: on no loop, they contradict nothing. */
static int _drop_bridges(const dvs_rel_t *rel, const uint32_t *a, const uint32_t *b,
                         uint32_t nr, uint32_t nn, uint8_t *keep) {
    (void)rel;
    uint32_t *m = (uint32_t *)malloc(((size_t)5u * nn + 2u * (size_t)nr) * sizeof *m);
    if (!m) return -1;
    uint32_t *head = m, *num = head + nn, *low = num + nn, *in = low + nn,
             *stk = in + nn, *next = stk + nn;
    memset(head, 0xFF, nn * sizeof *head);
    memset(num, 0xFF, nn * sizeof *num);
    for (uint32_t r = 0; r < nr; r++) {
        if (!keep[r]) continue;
        next[2u * r] = head[a[r]];      head[a[r]] = 2u * r;
        next[2u * r + 1u] = head[b[r]]; head[b[r]] = 2u * r + 1u;
    }
    uint32_t t = 0;
    for (uint32_t s = 0; s < nn; s++) {
        if (num[s] != UINT32_MAX) continue;
        uint32_t sp = 0;
        num[s] = low[s] = t++; in[s] = UINT32_MAX; stk[sp++] = s;
        while (sp) {
            uint32_t x = stk[sp - 1u], l = head[x];
            if (l != UINT32_MAX) {
                head[x] = next[l];
                uint32_t r = l >> 1, y = (l & 1u) ? a[r] : b[r];
                if (r == in[x]) continue;
                if (num[y] == UINT32_MAX) {
                    num[y] = low[y] = t++; in[y] = r; stk[sp++] = y;
                } else if (num[y] < low[x]) low[x] = num[y];
            } else {
                sp--;
                if (!sp) continue;
                uint32_t u = stk[sp - 1u];
                if (low[x] < low[u]) low[u] = low[x];
                if (low[x] > num[u]) keep[in[x]] = 0;
            }
        }
    }
    free(m);
    return 0;
}

/* Whether the relation can only ever say != (never relates two values
 * closely enough to close a loop: a loop takes at most one of those). */
static int _only_ne(const dvs_rel_t *r) { return r->kind == DVS_REL_NE && !r->both; }

static int _cmp_u32(const void *pa, const void *pb) {
    uint32_t a = *(const uint32_t *)pa, b = *(const uint32_t *)pb;
    return a < b ? -1 : a > b;
}
static uint32_t _index(const uint32_t *v, uint32_t n, uint32_t x) {
    return (uint32_t)((const uint32_t *)bsearch(&x, v, n, sizeof x, _cmp_u32) - v);
}
static uint32_t _uniq(uint32_t *v, uint32_t n) {
    qsort(v, n, sizeof *v, _cmp_u32);
    uint32_t m = 0;
    for (uint32_t i = 0; i < n; i++) if (!m || v[m - 1u] != v[i]) v[m++] = v[i];
    return m;
}

int dvs_relate_watch(dvs_ctx_t *ctx) {
    if (!ctx->rel_watch_dirty || !ctx->n_rels_guarded || !ctx->prop_refs) return 0;
    /* Not with groups (dvs_arrange.c): there every binding is a conditional
     * relation, and "exactly one of them" already prunes what this would. It
     * only cost time: test_arrange tree case 315 took 37 s with it, 2 without. */
    if (ctx->grp_pres) return 0;
    const uint32_t nr = ctx->n_rels;
    if (nr > RP_ALWAYS && ctx->rel_watched
            && nr - ctx->rel_watched < ctx->rel_watched / 8u) return 0;
    ctx->rel_watch_dirty = 0;
    ctx->rel_watched = nr;

    const dvs_rel_t *rel = ctx->rels;
    int rc = -1;
    uint32_t *ids  = (uint32_t *)malloc((size_t)nr * 2u * sizeof *ids);
    uint32_t *a    = (uint32_t *)malloc((size_t)nr * 2u * sizeof *a), *b = a ? a + nr : NULL;
    uint32_t *gid  = (uint32_t *)malloc((size_t)nr * sizeof *gid);
    uint8_t  *keep = (uint8_t *)malloc(nr);
    uint32_t *uf = NULL, *cnt = NULL;
    if (!ids || !a || !gid || !keep) goto out;
    for (uint32_t i = 0; i < nr; i++) { ids[2u * i] = rel[i].a; ids[2u * i + 1u] = rel[i].b; }
    uint32_t nn = _uniq(ids, 2u * nr);
    uf  = (uint32_t *)malloc((size_t)nn * sizeof *uf);
    cnt = (uint32_t *)calloc((size_t)nn * 2u, sizeof *cnt);
    if (!uf || !cnt) goto out;
    for (uint32_t i = 0; i < nn; i++) uf[i] = i;
    for (uint32_t i = 0; i < nr; i++) {
        a[i] = _index(ids, nn, rel[i].a);
        b[i] = _index(ids, nn, rel[i].b);
        keep[i] = 1;
        if (!_only_ne(&rel[i])) uf[_uf_root(uf, a[i])] = _uf_root(uf, b[i]);
    }
    for (uint32_t i = 0; i < nr; i++)
        if (_only_ne(&rel[i]) && _uf_root(uf, a[i]) != _uf_root(uf, b[i])) keep[i] = 0;
    if (_drop_bridges(rel, a, b, nr, nn, keep) != 0) goto out;

    /* What is left falls into components; one with no guard in it is
     * dvs_relate_check's. */
    for (uint32_t i = 0; i < nn; i++) uf[i] = i;
    for (uint32_t i = 0; i < nr; i++)
        if (keep[i]) uf[_uf_root(uf, a[i])] = _uf_root(uf, b[i]);
    for (uint32_t i = 0; i < nr; i++) {
        if (!keep[i]) continue;
        uint32_t r = _uf_root(uf, a[i]);
        cnt[2u * r]++;
        cnt[2u * r + 1u] += rel[i].guard != EXPR_NULL;
    }
    uint32_t nk = 0, ng = 0, total = 0;
    for (uint32_t i = 0; i < nr; i++) {
        if (!keep[i]) continue;
        uint32_t r = _uf_root(uf, a[i]);
        /* Node, relation and state numbers are 16 bits: take components in
         * order while they fit. */
        if (cnt[2u * r + 1u] && cnt[2u * r] != UINT32_MAX) {
            if (total + cnt[2u * r] > RP_MAX_RELS) cnt[2u * r + 1u] = 0;
            else { total += cnt[2u * r]; cnt[2u * r] = UINT32_MAX; }
        }
        if (!cnt[2u * r + 1u]) { keep[i] = 0; continue; }
        nk++;
    }
    if (!nk) { rc = 0; goto out; }

    /* Guards for the arms that have none. An arm's rows are together. */
    for (uint32_t i = 0; i < nr;) {
        uint32_t dj = rel[i].disj, e = i + 1u;
        if (dj == EXPR_NULL) { i = e; continue; }
        while (e < nr && rel[e].disj == dj) e++;
        uint8_t arms[MAX_DISJ_CLAUSES] = { 0 };
        uint32_t g[MAX_DISJ_CLAUSES];
        int any = 0;
        for (uint32_t k = i; k < e; k++)
            if (keep[k] && rel[k].guard == DVS_REL_UNOPENED) arms[rel[k].arm] = 1, any = 1;
        if (any) {
            if (dvs_relate_open_disj(ctx, dj, arms, g) != 0) goto out;
            for (uint32_t k = i; k < e; k++)
                if (arms[rel[k].arm]) ctx->rels[k].guard = g[rel[k].arm];
            ctx->rel_opened = 1;
        }
        i = e;
    }
    ng = 0;
    for (uint32_t i = 0; i < nr; i++)
        if (keep[i] && rel[i].guard != EXPR_NULL) gid[ng++] = rel[i].guard;
    ng = _uniq(gid, ng);
    memset(cnt, 0xFF, (size_t)nn * sizeof *cnt);      /* node -> its number here */
    uint32_t nl = 0;
    for (uint32_t i = 0; i < nr; i++) {
        if (!keep[i]) continue;
        if (cnt[a[i]] == UINT32_MAX) cnt[a[i]] = nl++;
        if (cnt[b[i]] == UINT32_MAX) cnt[b[i]] = nl++;
    }

    uint32_t off = (uint32_t)(sizeof(RpHead) + 2u * ng * sizeof(uint32_t) + sizeof(RpData));
    off = (off + 7u) & ~7u;
    uint32_t rels_at = off;    off += nk * (uint32_t)sizeof(RpRel);
    uint32_t dist_at = off;    off += nl * (uint32_t)sizeof(uint64_t);
    uint32_t why_at = off;     off += 2u * ng * (uint32_t)sizeof(RpWhy);
    uint32_t scratch_at = off; off += _scratch_bytes(nk, nl);
    uint32_t st_at = off;      off += nk;
    uint32_t prev_at = off;    off += nk;
    if (dvs_ctx_room_prop(ctx) != 0) goto out;
    uint32_t ref = dvs_spool_alloc(&ctx->pool, off, 8u);
    if (ref == EXPR_NULL) goto out;
    RpHead *h = (RpHead *)dvs_spool_ptr(&ctx->pool, ref);
    memset(h, 0, off);
    h->hdr.fire       = dvs_relprop_fire;
    h->hdr.explain    = _explain_relprop;
    h->hdr.queue_next = EXPR_NULL;
    h->hdr.prop_id    = ctx->n_props++;
    h->hdr.priority   = 0;      /* with the propagators that would crawl */
    h->hdr.flags      = PROP_FLAG_WIDE_WATCH;
    h->n_vars = h->_capacity = ng;
    RpData *d = _data(h);
    d->n_rels = nk; d->n_nodes = nl;
    d->rels = rels_at; d->dist = dist_at; d->why = why_at;
    d->scratch = scratch_at; d->st = st_at; d->prev = prev_at;
    memset(RP_AT(h, prev_at, uint8_t), 0xFF, nk);
    RpRel *q = RP_AT(h, rels_at, RpRel);
    for (uint32_t i = 0; i < nr; i++) {
        if (!keep[i]) continue;
        q->a = (uint16_t)cnt[a[i]];
        q->b = (uint16_t)cnt[b[i]];
        q->c = rel[i].c;
        q->mask = rel[i].width < 64u ? (1ull << rel[i].width) - 1u : ~0ull;
        q->g = rel[i].guard == EXPR_NULL ? (uint16_t)RP_NONE
                                         : (uint16_t)_index(gid, ng, rel[i].guard);
        q->kind = rel[i].kind; q->sg = rel[i].is_signed;
        q->neg = rel[i].neg;   q->both = rel[i].both;
        q++;
    }
    uint32_t *wv = _ids(h), *wn = wv + ng;
    for (uint32_t i = 0; i < ng; i++) {
        wv[i] = gid[i];
        wn[i] = ctx->watcher_heads[gid[i]];
        ctx->watcher_heads[gid[i]] = ref;
    }
    ctx->prop_refs[h->hdr.prop_id] = ref;
    ctx->relprop_ref = ref;
    prop_enqueue(ctx, ref);
    rc = 0;
out:
    free(ids); free(a); free(gid); free(keep); free(uf); free(cnt);
    return rc;
}
