/*
 * dvs_reach.c -- reachability over an explicit transition graph.
 *
 * A chain of L layers. Layer k holds F field variables x[k][0..F-1]; step k
 * (between layers k-1 and k, k = 1..L-1) holds a label variable a[k]. The
 * graph is N states, each a tuple of F field values, and E labelled edges
 * (s, l, s'). The constraint holds when there are states s_0..s_{L-1} with
 * x[k] = state(s_k) for every k and an edge (s_{k-1}, a[k], s_k) for every
 * step.
 *
 * Domains are bounds, so the propagator keeps the exact sets itself: per
 * layer, the states that fit the layer's bounds and are reachable from layer
 * 0 (forward) and that reach the last layer (backward). Every variable is
 * narrowed to the hull of what survives. Holes stay in the sets. This is GAC
 * for the chain over the graph, as far as bounds can say it, and it is what
 * makes "too far to reach in k steps" a propagation rather than a search.
 *
 * Explanations are recomputed (the analysis rewinds the domains to the
 * narrowing first). The explainer tries reasons that cite fewer variables
 * first -- the end layers and the narrowed variable's own layer, the
 * distance argument -- and checks each by re-running the sets with every
 * uncited variable at its full representable range. A reason is therefore
 * sound by construction. Design: docs/design/growing-problems-design.md 4.2.
 */
#include <stdint.h>
#include <string.h>
#include "dvs_propagator.h"
#include "dvs_lcg.h"
#include "dvs_ctx.h"
#include "dvs_search.h"
#include "dvs_engine.h"
#include "dv_solve.h"
#include "dvs_alloc.h"

/* Layout in the pool, after the wide-watch arrays (var_ids[cap],
 * watcher_nexts[cap]) of Reach_t:
 *   ReachInfo
 *   uint32 xv[L*F], av[L-1]               variables (resolved ids)
 *   int64  st[N*F]                        state table
 *   uint32 ostart[N+1], oto[E]; int64 olab[E]  out-edges by source
 *   uint64 fwd[L*W], bwd[L*W]             scratch sets, W = ceil(N/64)
 *   int64  xlo,xhi,oxlo,oxhi [L*F]; alo,ahi,oalo,oahi [L-1]   scratch bounds
 *   uint8  cx[L*F], ca[L-1], own[L]       the explainer's citations
 */
typedef struct {
    Propagator hdr;
    uint32_t   n_vars;       /* unique watched variables */
    uint32_t   _capacity;
    uint32_t   var_ids[];    /* var_ids[cap], watcher_nexts[cap] */
} Reach_t;

typedef struct {
    uint32_t L, F, N, E, W;
    uint32_t has_dups;
    uint32_t off_xv, off_av, off_st, off_ostart, off_oto, off_olab;
    uint32_t off_fwd, off_bwd, off_b;      /* off_b: the scratch bounds */
    uint32_t off_cite;
} ReachInfo;

#define R_AT(r, off, T) ((T *)((char *)(r) + (off)))

static ReachInfo *_ri(Reach_t *r) {
    uint32_t o = (uint32_t)sizeof(Reach_t) + 2u * r->_capacity * (uint32_t)sizeof(uint32_t);
    o = (o + 7u) & ~7u;
    return (ReachInfo *)((char *)r + o);
}

typedef struct {
    const uint32_t *xv, *av, *ostart, *oto;
    const int64_t  *st, *olab;
    uint64_t       *fwd, *bwd;
    int64_t        *xlo, *xhi, *oxlo, *oxhi, *alo, *ahi, *oalo, *oahi;
} ReachView;

static void _view(Reach_t *r, const ReachInfo *ri, ReachView *v) {
    uint32_t LF = ri->L * ri->F, S = ri->L - 1;
    v->xv = R_AT(r, ri->off_xv, uint32_t);
    v->av = R_AT(r, ri->off_av, uint32_t);
    v->st = R_AT(r, ri->off_st, int64_t);
    v->ostart = R_AT(r, ri->off_ostart, uint32_t);
    v->oto = R_AT(r, ri->off_oto, uint32_t);
    v->olab = R_AT(r, ri->off_olab, int64_t);
    v->fwd = R_AT(r, ri->off_fwd, uint64_t);
    v->bwd = R_AT(r, ri->off_bwd, uint64_t);
    int64_t *b = R_AT(r, ri->off_b, int64_t);
    v->xlo = b; v->xhi = b + LF; v->oxlo = b + 2 * LF; v->oxhi = b + 3 * LF;
    b += 4 * LF;
    v->alo = b; v->ahi = b + S; v->oalo = b + 2 * S; v->oahi = b + 3 * S;
}

static int _fits(const ReachView *v, uint32_t F, uint32_t k, uint32_t s) {
    const int64_t *t = v->st + (size_t)s * F;
    const int64_t *lo = v->xlo + (size_t)k * F, *hi = v->xhi + (size_t)k * F;
    for (uint32_t f = 0; f < F; f++)
        if (t[f] < lo[f] || t[f] > hi[f]) return 0;
    return 1;
}

/* The layered sets under the bounds in v->xlo..v->ahi; the hulls of what
 * survives in v->oxlo..v->oahi. Returns 1 when nothing survives. Adds the
 * states and edges it looked at to *visits. */
static int _compute(const ReachInfo *ri, ReachView *v, uint64_t *visits) {
    const uint32_t L = ri->L, F = ri->F, N = ri->N, W = ri->W;
    memset(v->fwd, 0, (size_t)L * W * sizeof(uint64_t));
    memset(v->bwd, 0, (size_t)L * W * sizeof(uint64_t));

    uint64_t *f0 = v->fwd;
    int any = 0;
    *visits += (uint64_t)N + 2u * (uint64_t)L * W;
    for (uint32_t s = 0; s < N; s++)
        if (_fits(v, F, 0, s)) { f0[s >> 6] |= 1ull << (s & 63); any = 1; }
    if (!any) return 1;

    for (uint32_t k = 1; k < L; k++) {
        const uint64_t *prev = v->fwd + (size_t)(k - 1) * W;
        uint64_t *cur = v->fwd + (size_t)k * W;
        int64_t llo = v->alo[k - 1], lhi = v->ahi[k - 1];
        any = 0;
        for (uint32_t w = 0; w < W; w++) {
            for (uint64_t m = prev[w]; m; m &= m - 1) {
                uint32_t s = (w << 6) + (uint32_t)__builtin_ctzll(m);
                *visits += v->ostart[s + 1] - v->ostart[s];
                for (uint32_t e = v->ostart[s]; e < v->ostart[s + 1]; e++) {
                    if (v->olab[e] < llo || v->olab[e] > lhi) continue;
                    uint32_t t = v->oto[e];
                    uint64_t bit = 1ull << (t & 63);
                    if (cur[t >> 6] & bit) continue;
                    if (_fits(v, F, k, t)) { cur[t >> 6] |= bit; any = 1; }
                }
            }
        }
        if (!any) return 1;
    }

    /* Backward: B_{L-1} = F_{L-1}; a state of F_k survives if an edge in
     * the step's label bounds leads into B_{k+1}. Every such edge lies on a
     * whole path, so it also gives the step's label hull. */
    memcpy(v->bwd + (size_t)(L - 1) * W, v->fwd + (size_t)(L - 1) * W, W * sizeof(uint64_t));
    for (uint32_t k = 0; k + 1 < L; k++) { v->oalo[k] = INT64_MAX; v->oahi[k] = INT64_MIN; }
    for (uint32_t k = L - 1; k-- > 0; ) {
        const uint64_t *fk = v->fwd + (size_t)k * W;
        const uint64_t *bn = v->bwd + (size_t)(k + 1) * W;
        uint64_t *bk = v->bwd + (size_t)k * W;
        int64_t llo = v->alo[k], lhi = v->ahi[k];
        any = 0;
        for (uint32_t w = 0; w < W; w++) {
            for (uint64_t m = fk[w]; m; m &= m - 1) {
                uint32_t s = (w << 6) + (uint32_t)__builtin_ctzll(m);
                *visits += v->ostart[s + 1] - v->ostart[s];
                for (uint32_t e = v->ostart[s]; e < v->ostart[s + 1]; e++) {
                    int64_t l = v->olab[e];
                    if (l < llo || l > lhi) continue;
                    uint32_t t = v->oto[e];
                    if (!(bn[t >> 6] & (1ull << (t & 63)))) continue;
                    bk[s >> 6] |= 1ull << (s & 63);
                    any = 1;
                    if (l < v->oalo[k]) v->oalo[k] = l;
                    if (l > v->oahi[k]) v->oahi[k] = l;
                }
            }
        }
        if (!any) return 1;
    }

    for (uint32_t k = 0; k < L; k++) {
        int64_t *lo = v->oxlo + (size_t)k * F, *hi = v->oxhi + (size_t)k * F;
        for (uint32_t f = 0; f < F; f++) { lo[f] = INT64_MAX; hi[f] = INT64_MIN; }
        const uint64_t *bk = v->bwd + (size_t)k * W;
        for (uint32_t w = 0; w < W; w++) {
            for (uint64_t m = bk[w]; m; m &= m - 1) {
                uint32_t s = (w << 6) + (uint32_t)__builtin_ctzll(m);
                const int64_t *t = v->st + (size_t)s * F;
                for (uint32_t f = 0; f < F; f++) {
                    if (t[f] < lo[f]) lo[f] = t[f];
                    if (t[f] > hi[f]) hi[f] = t[f];
                }
            }
        }
    }
    return 0;
}

/* One firing here can cost as much as many thousand small ones: charge it to
 * the work count, and have the next firing check the budget once 1024 units
 * went by (dvs_solver_propagate looks every 1024th tick). */
#define REACH_VISITS_PER_WORK 8u
static void _charge(dvs_ctx_t *ctx, uint64_t visits) {
    const uint64_t w = visits / REACH_VISITS_PER_WORK;
    ctx->extra_work += w;
    if ((ctx->prop_ticks & 0x3FFu) + w >= 0x3FFu) ctx->prop_ticks |= 0x3FFu;
    else ctx->prop_ticks += (uint32_t)w;
}

/* Load the bounds: the current ones, or, where `cited` is given and says
 * no, the variable's whole representable range. */
static void _load(dvs_ctx_t *ctx, const ReachInfo *ri, ReachView *v, const uint8_t *cited_x,
                  const uint8_t *cited_a) {
    uint32_t LF = ri->L * ri->F;
    for (uint32_t i = 0; i < LF; i++) {
        const Variable *x = &ctx->vars[v->xv[i]];
        if (!cited_x || cited_x[i]) { v->xlo[i] = var_lo64(ctx, x); v->xhi[i] = var_hi64(ctx, x); }
        else { v->xlo[i] = var_repr_min(x); v->xhi[i] = var_repr_max(x); }
    }
    for (uint32_t k = 0; k + 1 < ri->L; k++) {
        const Variable *a = &ctx->vars[v->av[k]];
        if (!cited_a || cited_a[k]) { v->alo[k] = var_lo64(ctx, a); v->ahi[k] = var_hi64(ctx, a); }
        else { v->alo[k] = var_repr_min(a); v->ahi[k] = var_repr_max(a); }
    }
}

/* Empty: wipe out one variable, so that the conflict is analysed through
 * the explainer rather than seeded with every watched bound. A variable
 * whose wipe-out bound is representable is needed for that; failing one,
 * the plain conflict. */
static PropResult _wipe(dvs_ctx_t *ctx, const ReachInfo *ri, const ReachView *v) {
    uint32_t LF = ri->L * ri->F, n = LF + ri->L - 1;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t id = i < LF ? v->xv[i] : v->av[i - LF];
        const Variable *x = &ctx->vars[id];
        int64_t lo = var_lo64(ctx, x), hi = var_hi64(ctx, x);
        if (hi < var_repr_max(x)) { ctx_tighten_lb64(ctx, id, hi + 1); return PROP_CONFLICT; }
        if (lo > var_repr_min(x)) { ctx_tighten_ub64(ctx, id, lo - 1); return PROP_CONFLICT; }
    }
    return PROP_CONFLICT;
}

static PropResult _fire_reach(Propagator *self, dvs_ctx_t *ctx) {
    Reach_t *r = (Reach_t *)self;
    ReachInfo *ri = _ri(r);
    ReachView v;
    _view(r, ri, &v);
    _load(ctx, ri, &v, NULL, NULL);
    uint64_t visits = 0;
    const int none = _compute(ri, &v, &visits);
    _charge(ctx, visits);
    if (none) return _wipe(ctx, ri, &v);

    uint32_t LF = ri->L * ri->F;
    for (uint32_t i = 0; i < LF; i++) {
        if (v.oxlo[i] > v.xlo[i] && ctx_tighten_lb64(ctx, v.xv[i], v.oxlo[i]) == PROP_CONFLICT)
            return PROP_CONFLICT;
        if (v.oxhi[i] < v.xhi[i] && ctx_tighten_ub64(ctx, v.xv[i], v.oxhi[i]) == PROP_CONFLICT)
            return PROP_CONFLICT;
    }
    for (uint32_t k = 0; k + 1 < ri->L; k++) {
        if (v.oalo[k] > v.alo[k] && ctx_tighten_lb64(ctx, v.av[k], v.oalo[k]) == PROP_CONFLICT)
            return PROP_CONFLICT;
        if (v.oahi[k] < v.ahi[k] && ctx_tighten_ub64(ctx, v.av[k], v.oahi[k]) == PROP_CONFLICT)
            return PROP_CONFLICT;
    }
    return PROP_OK;
}

/* Does the computation under the cited bounds give `var is_lb bound`? An
 * empty result gives anything. */
static int _implies(const ReachInfo *ri, const ReachView *v, int empty, uint32_t var,
                    uint8_t is_lb, int64_t bound) {
    if (empty) return 1;
    uint32_t LF = ri->L * ri->F;
    int seen = 0;
    for (uint32_t i = 0; i < LF; i++) {
        if (v->xv[i] != var) continue;
        seen = 1;
        if (is_lb ? v->oxlo[i] >= bound : v->oxhi[i] <= bound) return 1;
    }
    for (uint32_t k = 0; k + 1 < ri->L; k++) {
        if (v->av[k] != var) continue;
        seen = 1;
        if (is_lb ? v->oalo[k] >= bound : v->oahi[k] <= bound) return 1;
    }
    (void)seen;
    return 0;
}

static int _cite(dvs_ctx_t *ctx, uint32_t id, Explanation *out) {
    const Variable *x = &ctx->vars[id];
    int64_t lo = var_lo64(ctx, x), hi = var_hi64(ctx, x);
    if (lo > var_repr_min(x)) {
        if (out->n_lits >= MAX_EXPLAIN_LITS) return -1;
        Literal l; memset(&l, 0, sizeof l);
        l.var_id = id; l.is_lb = 1; l.bound = lo;
        out->lits[out->n_lits++] = l;
    }
    if (hi < var_repr_max(x)) {
        if (out->n_lits >= MAX_EXPLAIN_LITS) return -1;
        Literal l; memset(&l, 0, sizeof l);
        l.var_id = id; l.is_lb = 0; l.bound = hi;
        out->lits[out->n_lits++] = l;
    }
    return 0;
}

/* Reasons, fewest variables first. Layers: 1 = cite the layer's fields. */
enum { R_FWD, R_BWD, R_ENDS, R_ENDS_LABELS, R_ALL, R_N };

static int _explain_reach(Propagator *self, dvs_ctx_t *ctx, uint32_t var_id, uint8_t is_lb,
                          int64_t new_bound, Explanation *out) {
    Reach_t *r = (Reach_t *)self;
    ReachInfo *ri = _ri(r);
    ReachView v;
    _view(r, ri, &v);
    const uint32_t L = ri->L, F = ri->F, LF = L * F;

    /* The narrowed variable's own layer(s): a field's layer, or both
     * layers of a label's step. */
    uint8_t *cx = R_AT(r, ri->off_cite, uint8_t), *ca = cx + LF, *own = ca + (L - 1);
    memset(own, 0, L);
    for (uint32_t i = 0; i < LF; i++) if (v.xv[i] == var_id) own[i / F] = 1;
    for (uint32_t k = 0; k + 1 < L; k++)
        if (v.av[k] == var_id) { own[k] = 1; own[k + 1] = 1; }

    for (int rk = R_FWD; rk < R_N; rk++) {
        for (uint32_t k = 0; k < L; k++) {
            int on;
            switch (rk) {
            case R_FWD:  on = k == 0 || own[k]; break;
            case R_BWD:  on = k == L - 1 || own[k]; break;
            case R_ALL:  on = 1; break;
            default:     on = k == 0 || k == L - 1 || own[k]; break;
            }
            for (uint32_t f = 0; f < F; f++) cx[k * F + f] = (uint8_t)on;
        }
        for (uint32_t k = 0; k + 1 < L; k++)
            ca[k] = (uint8_t)(rk >= R_ENDS_LABELS || v.av[k] == var_id);
        _load(ctx, ri, &v, cx, ca);
        uint64_t visits = 0;
        int empty = _compute(ri, &v, &visits);
        _charge(ctx, visits);
        if (!_implies(ri, &v, empty, var_id, is_lb, new_bound)) continue;

        out->n_lits = 0;
        int ok = 1;
        for (uint32_t i = 0; i < LF && ok; i++)
            if (cx[i]) ok = _cite(ctx, v.xv[i], out) == 0;
        for (uint32_t k = 0; k + 1 < L && ok; k++)
            if (ca[k]) ok = _cite(ctx, v.av[k], out) == 0;
        /* The narrowed variable is cited too: the sets read both its
         * bounds, and the analysis adds only the one being narrowed. */
        if (ok) return 0;
    }
    return -1;
}

PropResult dvs_reach_fire(Propagator *self, dvs_ctx_t *ctx) { return _fire_reach(self, ctx); }

/* Post the propagator. `compiling`: called by the problem compile (EXPR_REACH
 * as a top-level hard constraint): no engine switch, no discard of the
 * search, no propagation (the compile's own propagation follows). Returns
 * 0, -1 (bad arguments / no memory) or -2 (conflict on propagation). */
int dvs_reach_post(dvs_ctx_t *ctx, uint32_t n_layers, uint32_t n_fields,
                   const uint32_t *layer_vars, const uint32_t *label_vars,
                   uint32_t n_states, const int64_t *states,
                   uint32_t n_edges, const uint32_t *edge_from,
                   const int64_t *edge_label, const uint32_t *edge_to, int compiling) {
    if (!ctx || n_layers < 2 || n_fields == 0 || n_states == 0) return -1;
    if (!compiling && dvs_engine_need_cdcl(ctx) != 0) return -1;
    const uint32_t L = n_layers, F = n_fields, N = n_states, E = n_edges;
    const uint64_t LF64 = (uint64_t)L * F;
    if (LF64 > (1u << 20) || N > (1u << 24) || E > (1u << 26)) return -1;
    const uint32_t LF = (uint32_t)LF64, S = L - 1, W = (N + 63u) / 64u;
    for (uint32_t e = 0; e < E; e++)
        if (edge_from[e] >= N || edge_to[e] >= N) return -1;

    /* Variables: resolved, known, at most 63 bits (bounds compare as
     * int64). */
    uint32_t nv_all = LF + S;
    size_t tmp_sz = (size_t)nv_all * 2 * sizeof(uint32_t) + ctx->n_vars;
    uint32_t *ids = (uint32_t *)DVS_ALLOC(ctx->alloc, tmp_sz);
    if (!ids) return -1;
    uint32_t *uniq = ids + nv_all;
    uint8_t *mark = (uint8_t *)(uniq + nv_all);
    memset(mark, 0, ctx->n_vars);
    int rc = -1;
    for (uint32_t i = 0; i < nv_all; i++) {
        uint32_t id = i < LF ? layer_vars[i] : label_vars[i - LF];
        if (id >= ctx->n_vars) goto out;
        if (ctx->var_alias) while (ctx->var_alias[id] != id) id = ctx->var_alias[id];
        if (ctx->vars[id].width == 0 || ctx->vars[id].width > 63) goto out;
        ids[i] = id;
    }
    /* Unique watched set. */
    uint32_t nu = 0;
    int dups = 0;
    for (uint32_t i = 0; i < nv_all; i++) {
        if (mark[ids[i]]) { dups = 1; continue; }
        mark[ids[i]] = 1;
        uniq[nu++] = ids[i];
    }

    if (!compiling) {
        dvs_search_discard(ctx);
        ctx->problem_fp = 0;
        ctx->wmemo_epoch++;
    }

    uint64_t o = sizeof(Reach_t) + 2ull * nu * sizeof(uint32_t);
    o = (o + 7u) & ~7ull;
    uint64_t off_info = o;
    o += sizeof(ReachInfo);
    uint64_t off_xv = o;      o += (uint64_t)LF * 4;
    uint64_t off_av = o;      o += (uint64_t)S * 4;
    o = (o + 7u) & ~7ull;
    uint64_t off_st = o;      o += (uint64_t)N * F * 8;
    uint64_t off_olab = o;    o += (uint64_t)E * 8;
    uint64_t off_fwd = o;     o += (uint64_t)L * W * 8;
    uint64_t off_bwd = o;     o += (uint64_t)L * W * 8;
    uint64_t off_b = o;       o += (4ull * LF + 4ull * S) * 8;
    uint64_t off_ostart = o;  o += (uint64_t)(N + 1) * 4;
    uint64_t off_oto = o;     o += (uint64_t)E * 4;
    uint64_t off_cite = o;    o += (uint64_t)LF + S + L;
    o = (o + 7u) & ~7ull;
    if (o > UINT32_MAX / 2) goto out;

    if (dvs_ctx_room_prop(ctx) != 0) goto out;
    uint32_t ref = dvs_spool_alloc(&ctx->pool, (uint32_t)o, 8u);
    if (ref == EXPR_NULL) goto out;
    Reach_t *r = (Reach_t *)dvs_spool_ptr(&ctx->pool, ref);
    memset(r, 0, (size_t)o);
    r->hdr.fire = dvs_reach_fire;
    r->hdr.explain = _explain_reach;
    r->hdr.queue_next = EXPR_NULL;
    r->hdr.priority = 8;     /* after the cheap bounds propagators */
    r->hdr.flags = PROP_FLAG_WIDE_WATCH | (dups ? 0 : PROP_FLAG_IDEMPOTENT);
    r->n_vars = nu;
    r->_capacity = nu;

    ReachInfo *ri = (ReachInfo *)((char *)r + off_info);
    ri->L = L; ri->F = F; ri->N = N; ri->E = E; ri->W = W;
    ri->has_dups = (uint32_t)dups;
    ri->off_xv = (uint32_t)off_xv; ri->off_av = (uint32_t)off_av;
    ri->off_st = (uint32_t)off_st; ri->off_olab = (uint32_t)off_olab;
    ri->off_fwd = (uint32_t)off_fwd; ri->off_bwd = (uint32_t)off_bwd;
    ri->off_b = (uint32_t)off_b; ri->off_ostart = (uint32_t)off_ostart;
    ri->off_oto = (uint32_t)off_oto; ri->off_cite = (uint32_t)off_cite;

    uint32_t *xv = R_AT(r, off_xv, uint32_t), *av = R_AT(r, off_av, uint32_t);
    for (uint32_t i = 0; i < LF; i++) xv[i] = ids[i];
    for (uint32_t k = 0; k < S; k++) av[k] = ids[LF + k];
    memcpy(R_AT(r, off_st, int64_t), states, (size_t)N * F * sizeof(int64_t));

    /* Out-edges by source (counting sort, stable). */
    uint32_t *ostart = R_AT(r, off_ostart, uint32_t), *oto = R_AT(r, off_oto, uint32_t);
    int64_t *olab = R_AT(r, off_olab, int64_t);
    for (uint32_t e = 0; e < E; e++) ostart[edge_from[e] + 1]++;
    for (uint32_t s = 0; s < N; s++) ostart[s + 1] += ostart[s];
    {
        uint32_t *fill = (uint32_t *)DVS_ALLOC(ctx->alloc, (size_t)N * sizeof(uint32_t));
        if (!fill) goto out;     /* the pool block stays, unreferenced */
        memcpy(fill, ostart, (size_t)N * sizeof(uint32_t));
        for (uint32_t e = 0; e < E; e++) {
            uint32_t at = fill[edge_from[e]]++;
            oto[at] = edge_to[e];
            olab[at] = edge_label[e];
        }
        DVS_RELEASE(ctx->alloc, fill, (size_t)N * sizeof(uint32_t));
    }
    r->hdr.prop_id = ctx->n_props++;

    uint32_t *wv = r->var_ids, *wn = r->var_ids + nu;
    for (uint32_t i = 0; i < nu; i++) {
        wv[i] = uniq[i];
        wn[i] = ctx->watcher_heads[uniq[i]];
        ctx->watcher_heads[uniq[i]] = ref;
    }
    prop_enqueue(ctx, ref);
    if (ctx->prop_refs && r->hdr.prop_id < ctx->n_prop_refs_capacity)
        ctx->prop_refs[r->hdr.prop_id] = ref;

    DVS_RELEASE(ctx->alloc, ids, tmp_sz);
    ids = NULL;
    if (compiling) return 0;
    /* Not with soft constraints in the context (as _solver_add_constraint_body):
     * propagated now, the softs would be assumed active, and a conflict
     * read as a refutation (rc=-2) when relaxing a soft resolves it. The
     * narrowing would also sit below a later checkpoint, where relaxation
     * can't undo it (B138). The solve propagates it (it is queued). */
    if (ctx->n_assumptions > 0) return 0;
    PropResult pr = dvs_solver_propagate(ctx);
    if (pr == PROP_CONFLICT && ctx->prop_aborted) { ctx->prop_aborted = 0; return 0; }
    return pr == PROP_CONFLICT ? -2 : 0;
out:
    if (ids) DVS_RELEASE(ctx->alloc, ids, tmp_sz);
    return rc;
}

int dvs_solver_add_reach(dvs_ctx_t *ctx, uint32_t n_layers, uint32_t n_fields,
                         const uint32_t *layer_vars, const uint32_t *label_vars,
                         uint32_t n_states, const int64_t *states,
                         uint32_t n_edges, const uint32_t *edge_from,
                         const int64_t *edge_label, const uint32_t *edge_to) {
    return dvs_reach_post(ctx, n_layers, n_fields, layer_vars, label_vars, n_states,
                          states, n_edges, edge_from, edge_label, edge_to, 0);
}
