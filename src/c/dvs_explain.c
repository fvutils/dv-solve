/*
 * LCG explanation functions for propagators.
 *
 * Each explain function produces a set of literals that, when all true,
 * imply the bound change. The clause form is:
 *   NOT(antecedent_1) OR NOT(antecedent_2) OR ... OR consequent
 *
 * For BoundsLE (x <= y):
 *   When x's UB was tightened to y_hi: reason is "y <= y_hi"
 *   When y's LB was tightened to x_lo: reason is "x >= x_lo"
 *
 * For BoundsLT (x < y):
 *   Same but shifted by 1.
 *
 * For BoundsEQ (x == y):
 *   When x's LB was tightened to y_lo: reason is "y >= y_lo"
 *   When x's UB was tightened to y_hi: reason is "y <= y_hi"
 *   (and symmetrically)
 *
 * For BoundsAdd (r = a + b):
 *   When r's LB was tightened: reason is "a >= a_lo" AND "b >= b_lo"
 *   When a's UB was tightened: reason is "r <= r_hi" AND "b >= b_lo"
 *   etc.
 */

#include <stdint.h>
#include "dvs_kb.h"
#include "dvs_propagator.h"
#include "dvs_lcg.h"
#include "dvs_ctx.h"

#define PROP_WS(p) ((PropWatchSect *)((char *)(p) + sizeof(Propagator)))

/* Resolve a var_id through the alias table to its root representative. */
static inline uint32_t _resolve_var(const dvs_ctx_t *ctx, uint32_t var_id) {
    if (!ctx->var_alias) return var_id;
    uint32_t root = var_id;
    while (ctx->var_alias[root] != root) root = ctx->var_alias[root];
    return root;
}

static Literal _mk_lb(uint32_t var_id, int64_t bound) {
    Literal l;
    l.var_id = var_id;
    l.is_lb = 1;
    l._pad[0] = l._pad[1] = l.lflags = 0;
    l.bound = bound;
    return l;
}

static Literal _mk_ub(uint32_t var_id, int64_t bound) {
    Literal l;
    l.var_id = var_id;
    l.is_lb = 0;
    l._pad[0] = l._pad[1] = l.lflags = 0;
    l.bound = bound;
    return l;
}

/* ------------------------------------------------------------------ */
/* BoundsLE: x <= y                                                    */
/* ------------------------------------------------------------------ */

int explain_bounds_le(Propagator *self, dvs_ctx_t *ctx,
                       uint32_t var_id, uint8_t is_lb,
                       int64_t new_bound, Explanation *out) {
    PropWatchSect *ws = PROP_WS(self);
    uint32_t xid = ws->var_ids[0];
    uint32_t yid = ws->var_ids[1];
    out->n_lits = 0;

    if (var_id == xid && !is_lb) {
        /* x's UB was tightened to y_hi. Reason: y <= y_hi */
        out->lits[out->n_lits++] = _mk_ub(yid, new_bound);
    } else if (var_id == yid && is_lb) {
        /* y's LB was tightened to x_lo. Reason: x >= x_lo */
        out->lits[out->n_lits++] = _mk_lb(xid, new_bound);
    } else {
        return -1;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* BoundsLT: x < y                                                    */
/* ------------------------------------------------------------------ */

int explain_bounds_lt(Propagator *self, dvs_ctx_t *ctx,
                       uint32_t var_id, uint8_t is_lb,
                       int64_t new_bound, Explanation *out) {
    PropWatchSect *ws = PROP_WS(self);
    uint32_t xid = ws->var_ids[0];
    uint32_t yid = ws->var_ids[1];
    out->n_lits = 0;

    if (var_id == xid && !is_lb) {
        /* x's UB tightened to y_hi - 1. Reason: y <= y_hi (where y_hi = new_bound + 1) */
        out->lits[out->n_lits++] = _mk_ub(yid, new_bound + 1);
    } else if (var_id == yid && is_lb) {
        /* y's LB tightened to x_lo + 1. Reason: x >= x_lo (where x_lo = new_bound - 1) */
        out->lits[out->n_lits++] = _mk_lb(xid, new_bound - 1);
    } else {
        return -1;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* BoundsEQ: x == y                                                    */
/* ------------------------------------------------------------------ */

int explain_bounds_eq(Propagator *self, dvs_ctx_t *ctx,
                       uint32_t var_id, uint8_t is_lb,
                       int64_t new_bound, Explanation *out) {
    PropWatchSect *ws = PROP_WS(self);
    uint32_t xid = ws->var_ids[0];
    uint32_t yid = ws->var_ids[1];
    uint32_t other = (var_id == xid) ? yid : xid;
    out->n_lits = 0;

    if (is_lb) {
        /* var's LB tightened. Reason: other >= new_bound */
        out->lits[out->n_lits++] = _mk_lb(other, new_bound);
    } else {
        /* var's UB tightened. Reason: other <= new_bound */
        out->lits[out->n_lits++] = _mk_ub(other, new_bound);
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* BoundsNE: x != y                                                    */
/* ------------------------------------------------------------------ */

int explain_bounds_ne(Propagator *self, dvs_ctx_t *ctx,
                       uint32_t var_id, uint8_t is_lb,
                       int64_t new_bound, Explanation *out) {
    PropWatchSect *ws = PROP_WS(self);
    uint32_t xid = ws->var_ids[0];
    uint32_t yid = ws->var_ids[1];
    uint32_t other = (var_id == xid) ? yid : xid;
    out->n_lits = 0;

    /* x != y propagates when one is singleton at v and v is an ENDPOINT of
     * the other's domain: that endpoint is shaved off. The reason is
     * "other == v" AND "var's bound was at v" -- without the second literal
     * the learnt clause says `other == v -> var != v .. its old bound`,
     * which is false whenever var's domain was wider (8-queens: LCG learnt
     * `v3 != 1` from `v2 != v3` shaving v2 in [0, 1] to [0, 0], and reported
     * a satisfiable board UNSAT on 9 of 200 seeds).
     *
     * v is recovered from the new bound (lb: v + 1, ub: v - 1), not read
     * from `other`'s domain now: the explanation must describe the state the
     * bound was set in. */
    (void)ctx;
    int64_t v = is_lb ? new_bound - 1 : new_bound + 1;
    out->lits[out->n_lits++] = _mk_lb(other, v);
    out->lits[out->n_lits++] = _mk_ub(other, v);
    out->lits[out->n_lits++] = is_lb ? _mk_lb(var_id, v) : _mk_ub(var_id, v);
    return 0;
}

/* ------------------------------------------------------------------ */
/* BoundsAdd: r = a + b                                                */
/* ------------------------------------------------------------------ */

int explain_bounds_add(Propagator *self, dvs_ctx_t *ctx,
                        uint32_t var_id, uint8_t is_lb,
                        int64_t new_bound, Explanation *out) {
    PropWatchSect *ws = PROP_WS(self);
    uint32_t rid = ws->var_ids[0];
    uint32_t aid = ws->var_ids[1];
    uint32_t bid = ws->var_ids[2];
    out->n_lits = 0;

    if (var_id == rid) {
        if (is_lb) {
            /* r_lo tightened. Reason: a >= a_lo AND b >= b_lo */
            out->lits[out->n_lits++] = _mk_lb(aid, var_lo64(ctx, &ctx->vars[aid]));
            out->lits[out->n_lits++] = _mk_lb(bid, var_lo64(ctx, &ctx->vars[bid]));
        } else {
            /* r_hi tightened. Reason: a <= a_hi AND b <= b_hi */
            out->lits[out->n_lits++] = _mk_ub(aid, var_hi64(ctx, &ctx->vars[aid]));
            out->lits[out->n_lits++] = _mk_ub(bid, var_hi64(ctx, &ctx->vars[bid]));
        }
    } else if (var_id == aid) {
        if (is_lb) {
            /* a_lo tightened. Reason: r >= r_lo AND b <= b_hi */
            out->lits[out->n_lits++] = _mk_lb(rid, var_lo64(ctx, &ctx->vars[rid]));
            out->lits[out->n_lits++] = _mk_ub(bid, var_hi64(ctx, &ctx->vars[bid]));
        } else {
            /* a_hi tightened. Reason: r <= r_hi AND b >= b_lo */
            out->lits[out->n_lits++] = _mk_ub(rid, var_hi64(ctx, &ctx->vars[rid]));
            out->lits[out->n_lits++] = _mk_lb(bid, var_lo64(ctx, &ctx->vars[bid]));
        }
    } else if (var_id == bid) {
        if (is_lb) {
            out->lits[out->n_lits++] = _mk_lb(rid, var_lo64(ctx, &ctx->vars[rid]));
            out->lits[out->n_lits++] = _mk_ub(aid, var_hi64(ctx, &ctx->vars[aid]));
        } else {
            out->lits[out->n_lits++] = _mk_ub(rid, var_hi64(ctx, &ctx->vars[rid]));
            out->lits[out->n_lits++] = _mk_lb(aid, var_lo64(ctx, &ctx->vars[aid]));
        }
    } else {
        return -1;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* Remaining explain callbacks (Sprint 3)                              */
/*                                                                     */
/* Each function follows the same pattern: given (var_id, is_lb,       */
/* new_bound), return the set of antecedent literals that imply the    */
/* bound change. Uses current variable bounds from ctx->vars[].        */
/* ------------------------------------------------------------------ */

/* ---- BoundsMul: r = a * b ---- */

int explain_bounds_mul(Propagator *self, dvs_ctx_t *ctx,
                        uint32_t var_id, uint8_t is_lb,
                        int64_t new_bound, Explanation *out) {
    PropWatchSect *ws = PROP_WS(self);
    uint32_t rid = ws->var_ids[0], aid = ws->var_ids[1], bid = ws->var_ids[2];
    out->n_lits = 0;
    /* Conservative: both operand bounds are antecedents */
    out->lits[out->n_lits++] = _mk_lb(aid, var_lo64(ctx, &ctx->vars[aid]));
    out->lits[out->n_lits++] = _mk_ub(aid, var_hi64(ctx, &ctx->vars[aid]));
    out->lits[out->n_lits++] = _mk_lb(bid, var_lo64(ctx, &ctx->vars[bid]));
    out->lits[out->n_lits++] = _mk_ub(bid, var_hi64(ctx, &ctx->vars[bid]));
    if (var_id != rid) {
        out->lits[out->n_lits++] = _mk_lb(rid, var_lo64(ctx, &ctx->vars[rid]));
        out->lits[out->n_lits++] = _mk_ub(rid, var_hi64(ctx, &ctx->vars[rid]));
    }
    (void)new_bound; (void)is_lb;
    return 0;
}

/* ---- BoundsDiv: r = a / b ---- */

int explain_bounds_div(Propagator *self, dvs_ctx_t *ctx,
                        uint32_t var_id, uint8_t is_lb,
                        int64_t new_bound, Explanation *out) {
    PropWatchSect *ws = PROP_WS(self);
    uint32_t rid = ws->var_ids[0], aid = ws->var_ids[1], bid = ws->var_ids[2];
    out->n_lits = 0;
    out->lits[out->n_lits++] = _mk_lb(aid, var_lo64(ctx, &ctx->vars[aid]));
    out->lits[out->n_lits++] = _mk_ub(aid, var_hi64(ctx, &ctx->vars[aid]));
    out->lits[out->n_lits++] = _mk_lb(bid, var_lo64(ctx, &ctx->vars[bid]));
    out->lits[out->n_lits++] = _mk_ub(bid, var_hi64(ctx, &ctx->vars[bid]));
    if (var_id != rid) {
        out->lits[out->n_lits++] = _mk_lb(rid, var_lo64(ctx, &ctx->vars[rid]));
        out->lits[out->n_lits++] = _mk_ub(rid, var_hi64(ctx, &ctx->vars[rid]));
    }
    (void)new_bound; (void)is_lb;
    return 0;
}

/* ---- BoundsMod: r = a % b ---- */

int explain_bounds_mod(Propagator *self, dvs_ctx_t *ctx,
                        uint32_t var_id, uint8_t is_lb,
                        int64_t new_bound, Explanation *out) {
    PropWatchSect *ws = PROP_WS(self);
    uint32_t rid = ws->var_ids[0], aid = ws->var_ids[1], bid = ws->var_ids[2];
    out->n_lits = 0;
    out->lits[out->n_lits++] = _mk_lb(aid, var_lo64(ctx, &ctx->vars[aid]));
    out->lits[out->n_lits++] = _mk_ub(aid, var_hi64(ctx, &ctx->vars[aid]));
    out->lits[out->n_lits++] = _mk_lb(bid, var_lo64(ctx, &ctx->vars[bid]));
    out->lits[out->n_lits++] = _mk_ub(bid, var_hi64(ctx, &ctx->vars[bid]));
    /* The backward rule (r and b singletons -> tighten a) reads r's bounds,
     * so a bound on a (or b) must cite r too. Omitting it produced a learned
     * clause that did not follow from its antecedents. */
    if (var_id != rid) {
        out->lits[out->n_lits++] = _mk_lb(rid, var_lo64(ctx, &ctx->vars[rid]));
        out->lits[out->n_lits++] = _mk_ub(rid, var_hi64(ctx, &ctx->vars[rid]));
    }
    (void)new_bound; (void)is_lb;
    return 0;
}

/* ---- UnaryNeg: r = -a ---- */

int explain_unary_neg(Propagator *self, dvs_ctx_t *ctx,
                       uint32_t var_id, uint8_t is_lb,
                       int64_t new_bound, Explanation *out) {
    PropWatchSect *ws = PROP_WS(self);
    uint32_t rid = ws->var_ids[0], aid = ws->var_ids[1];
    out->n_lits = 0;
    if (var_id == rid) {
        if (is_lb) {
            /* r_lo = -a_hi. Reason: a <= a_hi */
            out->lits[out->n_lits++] = _mk_ub(aid, var_hi64(ctx, &ctx->vars[aid]));
        } else {
            /* r_hi = -a_lo. Reason: a >= a_lo */
            out->lits[out->n_lits++] = _mk_lb(aid, var_lo64(ctx, &ctx->vars[aid]));
        }
    } else {
        if (is_lb) {
            out->lits[out->n_lits++] = _mk_ub(rid, var_hi64(ctx, &ctx->vars[rid]));
        } else {
            out->lits[out->n_lits++] = _mk_lb(rid, var_lo64(ctx, &ctx->vars[rid]));
        }
    }
    (void)new_bound;
    return 0;
}

/* ---- Implication: guard=1 -> var bound ---- */

int explain_implication(Propagator *self, dvs_ctx_t *ctx,
                         uint32_t var_id, uint8_t is_lb,
                         int64_t new_bound, Explanation *out) {
    PropWatchSect *ws = PROP_WS(self);
    uint32_t guard_id = ws->var_ids[0];
    out->n_lits = 0;
    /* The implication fires because guard >= 1 */
    out->lits[out->n_lits++] = _mk_lb(guard_id, 1);
    (void)var_id; (void)is_lb; (void)new_bound; (void)ctx;
    return 0;
}

/* ---- ITE: r = cond ? a : b ---- */

int explain_ite_value(Propagator *self, dvs_ctx_t *ctx,
                       uint32_t var_id, uint8_t is_lb,
                       int64_t new_bound, Explanation *out) {
    /* r = c ? a : b. Each operand is narrowed from different bounds:
     *   r: from c and the selected branch (or the hull of both while c is
     *      undecided);
     *   a / b: from r, once c selects that branch;
     *   c: from r being disjoint from one branch.
     * This once explained every narrowing as if it were r's, citing a and b
     * for a narrowed c, a or b -- invisible while explainers read the bounds
     * after the step (an explanation could cite the bound it explained),
     * wrong once analysis rewound to the state the propagator saw (B56). A
     * variable in two roles (`r = c ? a : r`) is refused. */
    PropWatchSect *ws = PROP_WS(self);
    uint32_t rid = ws->var_ids[0], cid = ws->var_ids[1];
    uint32_t aid = ws->var_ids[2], bid = ws->var_ids[3];
    out->n_lits = 0;
    int roles = (var_id == rid) + (var_id == cid) + (var_id == aid) + (var_id == bid);
    if (roles != 1 || rid == cid || aid == cid || bid == cid) return -1;

    int64_t clo = var_lo64(ctx, &ctx->vars[cid]);
    int64_t chi = var_hi64(ctx, &ctx->vars[cid]);
#define BOTH(id) do { \
        out->lits[out->n_lits++] = _mk_lb(id, var_lo64(ctx, &ctx->vars[id])); \
        out->lits[out->n_lits++] = _mk_ub(id, var_hi64(ctx, &ctx->vars[id])); } while (0)
#define SAME(id) (out->lits[out->n_lits++] = is_lb \
        ? _mk_lb(id, var_lo64(ctx, &ctx->vars[id])) : _mk_ub(id, var_hi64(ctx, &ctx->vars[id])))

    if (var_id == rid) {
        if (clo >= 1)      { out->lits[out->n_lits++] = _mk_lb(cid, 1); SAME(aid); }
        else if (chi <= 0) { out->lits[out->n_lits++] = _mk_ub(cid, 0); SAME(bid); }
        else               { BOTH(aid); BOTH(bid); SAME(rid); }   /* hull ∩ r's own range */
    } else if (var_id == aid) {
        if (clo < 1) return -1;
        out->lits[out->n_lits++] = _mk_lb(cid, 1);
        SAME(rid);
    } else if (var_id == bid) {
        if (chi > 0) return -1;
        out->lits[out->n_lits++] = _mk_ub(cid, 0);
        SAME(rid);
    } else {
        BOTH(rid); BOTH(aid); BOTH(bid);
    }
#undef BOTH
#undef SAME
    (void)new_bound;
    return 0;
}

/* ---- InSet: x in {elems}; also InRanges: x in [lo0,hi0] U ... ---- */

int explain_in_set(Propagator *self, dvs_ctx_t *ctx,
                    uint32_t var_id, uint8_t is_lb,
                    int64_t new_bound, Explanation *out) {
    /* For InSet, the bound change is implied by set membership itself.
     * We produce the current bounds of the variable as antecedents. */
    PropWatchSect *ws = PROP_WS(self);
    uint32_t xid = ws->var_ids[0];
    out->n_lits = 0;
    out->lits[out->n_lits++] = _mk_lb(xid, var_lo64(ctx, &ctx->vars[xid]));
    out->lits[out->n_lits++] = _mk_ub(xid, var_hi64(ctx, &ctx->vars[xid]));
    (void)var_id; (void)is_lb; (void)new_bound;
    return 0;
}

/* ---- DisjClause: x1 op1 c1 OR x2 op2 c2 OR ... ---- */

int explain_disj_clause(Propagator *self, dvs_ctx_t *ctx,
                         uint32_t var_id, uint8_t is_lb,
                         int64_t new_bound, Explanation *out) {
    /* When enforcing a survivor, the reason is that all other clauses
     * are falsified. We use their current bounds as antecedents. An
     * explanation that does not fit is refused, never truncated: a
     * learnt clause missing an antecedent is stronger than the truth. */
    uint32_t nw;
    const uint32_t *vids = prop_watched_vars(self, &nw);
    out->n_lits = 0;
    for (uint32_t i = 0; i < nw; i++) {
        uint32_t vid = vids[i];
        if (vid == var_id) continue;
        if (out->n_lits + 2 > MAX_EXPLAIN_LITS) return -1;
        out->lits[out->n_lits++] = _mk_lb(vid, var_lo64(ctx, &ctx->vars[vid]));
        out->lits[out->n_lits++] = _mk_ub(vid, var_hi64(ctx, &ctx->vars[vid]));
    }
    (void)is_lb; (void)new_bound;
    return 0;
}

/* ---- SumEq: r = sum(vars) ---- */

int explain_sum_eq(Propagator *self, dvs_ctx_t *ctx,
                    uint32_t var_id, uint8_t is_lb,
                    int64_t new_bound, Explanation *out) {
    /* r = s1 + ... + sk, watched as [r, s1, ..., sk]. The forward rule
     * bounds r from the summands in the same direction; the backward rule
     * bounds a summand from r and the OTHER summands in the opposite
     * direction: sj <= r.hi - sum(others.lo), sj >= r.lo - sum(others.hi).
     * Citing the summands' same-direction bounds for a summand (as this once
     * did) explained `v3 <= 1` by `v0 <= 1` and `v0 <= 1` by `v3 <= 1`, and
     * the learnt clause removed real solutions (B54). A variable watched
     * twice (`x + x`) keeps its other occurrence, which is its own bound.
     * Refused, not truncated, when the literals don't fit (see
     * explain_disj_clause), and when var_id is both the result and a
     * summand, since which rule fired is then unknown. */
    uint32_t nw;
    const uint32_t *vids = prop_watched_vars(self, &nw);
    out->n_lits = 0;
    if (nw < 2) return -1;
    uint32_t rid = vids[0];
    int as_summand = 0;
    for (uint32_t i = 1; i < nw; i++)
        if (vids[i] == var_id) { as_summand = 1; break; }
    if (var_id == rid && as_summand) return -1;
    if (nw > MAX_EXPLAIN_LITS) return -1;
    if (var_id == rid) {
        for (uint32_t i = 1; i < nw; i++) {
            uint32_t vid = vids[i];
            out->lits[out->n_lits++] = is_lb
                ? _mk_lb(vid, var_lo64(ctx, &ctx->vars[vid]))
                : _mk_ub(vid, var_hi64(ctx, &ctx->vars[vid]));
        }
    } else {
        out->lits[out->n_lits++] = is_lb
            ? _mk_lb(rid, var_lo64(ctx, &ctx->vars[rid]))
            : _mk_ub(rid, var_hi64(ctx, &ctx->vars[rid]));
        int skipped = 0;
        for (uint32_t i = 1; i < nw; i++) {
            uint32_t vid = vids[i];
            if (vid == var_id && !skipped) { skipped = 1; continue; }
            out->lits[out->n_lits++] = is_lb
                ? _mk_ub(vid, var_hi64(ctx, &ctx->vars[vid]))
                : _mk_lb(vid, var_lo64(ctx, &ctx->vars[vid]));
        }
    }
    (void)new_bound;
    return 0;
}

/* ---- AllDifferent: singleton exclusion ---- */

int explain_all_different(Propagator *self, dvs_ctx_t *ctx,
                           uint32_t var_id, uint8_t is_lb,
                           int64_t new_bound, Explanation *out) {
    uint32_t nw;
    const uint32_t *vids = prop_watched_vars(self, &nw);
    out->n_lits = 0;
    /* A value is excluded because another var is singleton at it, but the
     * pigeonhole and Hall-interval rules also tighten on the bounds of
     * NON-singleton vars. Citing only singletons would leave those out and
     * make the learnt clause stronger than the truth, so cite every other
     * var's bounds. Refuse rather than truncate (see explain_disj_clause). */
    for (uint32_t i = 0; i < nw; i++) {
        uint32_t vid = vids[i];
        if (vid == var_id) continue;
        if (out->n_lits + 2 > MAX_EXPLAIN_LITS) return -1;
        out->lits[out->n_lits++] = _mk_lb(vid, var_lo64(ctx, &ctx->vars[vid]));
        out->lits[out->n_lits++] = _mk_ub(vid, var_hi64(ctx, &ctx->vars[vid]));
    }
    (void)is_lb; (void)new_bound;
    return 0;
}

/* ---- Reification: guard <-> (x <= y) ---- */

/* The guard literal the x/y tightening rests on. */
static void _explain_guard_lits(dvs_ctx_t *ctx, uint32_t gid, Explanation *out) {
    out->lits[out->n_lits++] = _mk_lb(gid, var_lo64(ctx, &ctx->vars[gid]));
    out->lits[out->n_lits++] = _mk_ub(gid, var_hi64(ctx, &ctx->vars[gid]));
}

/* An x/y tightening depends on the guard AND on the other operand's bound
 * (g=1: x <= y.hi, y >= x.lo; g=0: x >= y.lo+1, y <= x.hi-1). Citing only the
 * guard -- as this once did -- makes the learnt clause claim the bound follows
 * from the guard alone, which is unsound as soon as the operand bound came from
 * a decision. The operand literal is recovered exactly from new_bound, the same
 * way explain_bounds_le/lt do. */
int explain_reification(Propagator *self, dvs_ctx_t *ctx,
                         uint32_t var_id, uint8_t is_lb,
                         int64_t new_bound, Explanation *out) {
    PropWatchSect *ws = PROP_WS(self);
    uint32_t gid = ws->var_ids[0], xid = ws->var_ids[1], yid = ws->var_ids[2];
    out->n_lits = 0;

    if (var_id == gid) {
        /* Guard was tightened based on x and y bounds */
        out->lits[out->n_lits++] = _mk_lb(xid, var_lo64(ctx, &ctx->vars[xid]));
        out->lits[out->n_lits++] = _mk_ub(xid, var_hi64(ctx, &ctx->vars[xid]));
        out->lits[out->n_lits++] = _mk_lb(yid, var_lo64(ctx, &ctx->vars[yid]));
        out->lits[out->n_lits++] = _mk_ub(yid, var_hi64(ctx, &ctx->vars[yid]));
        return 0;
    }
    _explain_guard_lits(ctx, gid, out);
    if (var_id == xid && !is_lb)       /* g=1: x <= y.hi   */
        out->lits[out->n_lits++] = _mk_ub(yid, new_bound);
    else if (var_id == xid && is_lb)   /* g=0: x >= y.lo+1 */
        out->lits[out->n_lits++] = _mk_lb(yid, new_bound - 1);
    else if (var_id == yid && is_lb)   /* g=1: y >= x.lo   */
        out->lits[out->n_lits++] = _mk_lb(xid, new_bound);
    else if (var_id == yid && !is_lb)  /* g=0: y <= x.hi-1 */
        out->lits[out->n_lits++] = _mk_ub(xid, new_bound + 1);
    else
        return -1;
    return 0;
}

/* ---- ReificationEq: guard <-> (x == y) ---- */

/* Same defect as explain_reification had: the x/y tightenings depend on the
 * other operand, not just the guard. */
int explain_reification_eq(Propagator *self, dvs_ctx_t *ctx,
                            uint32_t var_id, uint8_t is_lb,
                            int64_t new_bound, Explanation *out) {
    PropWatchSect *ws = PROP_WS(self);
    uint32_t gid = ws->var_ids[0], xid = ws->var_ids[1], yid = ws->var_ids[2];
    out->n_lits = 0;

    if (var_id == gid) {
        out->lits[out->n_lits++] = _mk_lb(xid, var_lo64(ctx, &ctx->vars[xid]));
        out->lits[out->n_lits++] = _mk_ub(xid, var_hi64(ctx, &ctx->vars[xid]));
        out->lits[out->n_lits++] = _mk_lb(yid, var_lo64(ctx, &ctx->vars[yid]));
        out->lits[out->n_lits++] = _mk_ub(yid, var_hi64(ctx, &ctx->vars[yid]));
        return 0;
    }
    if (var_id != xid && var_id != yid) return -1;
    uint32_t oid = (var_id == xid) ? yid : xid;
    _explain_guard_lits(ctx, gid, out);
    if (var_lo64(ctx, &ctx->vars[gid]) == 1) {
        /* g=1: bounds intersection; the new bound is the other operand's. */
        out->lits[out->n_lits++] = is_lb ? _mk_lb(oid, new_bound)
                                         : _mk_ub(oid, new_bound);
    } else {
        /* g=0: a boundary value v was excluded because the other operand is
         * pinned to v and this var's bound sat at v. */
        int64_t v = is_lb ? new_bound - 1 : new_bound + 1;
        out->lits[out->n_lits++] = _mk_lb(oid, v);
        out->lits[out->n_lits++] = _mk_ub(oid, v);
        out->lits[out->n_lits++] = is_lb ? _mk_lb(var_id, v) : _mk_ub(var_id, v);
    }
    return 0;
}

/* ---- BitSlice: r = a[hi:lo] ---- */

int explain_bit_slice(Propagator *self, dvs_ctx_t *ctx,
                       uint32_t var_id, uint8_t is_lb,
                       int64_t new_bound, Explanation *out) {
    PropWatchSect *ws = PROP_WS(self);
    uint32_t rid = ws->var_ids[0], aid = ws->var_ids[1];
    out->n_lits = 0;
    uint32_t src = (var_id == rid) ? aid : rid;
    out->lits[out->n_lits++] = _mk_lb(src, var_lo64(ctx, &ctx->vars[src]));
    out->lits[out->n_lits++] = _mk_ub(src, var_hi64(ctx, &ctx->vars[src]));
    /* A signed a narrowed from r: the monotone rule holds while a >= 0, or
     * while r's bounds keep a's sign bit, r's top bit, to one value. */
    if (var_id == aid && (ctx->vars[aid].flags & VAR_SIGNED)) {
        const BitSlice_64_t *bs = (const BitSlice_64_t *)self;   /* as BitSlice_32_t */
        const uint32_t w = ctx->vars[aid].width;
        const uint64_t rl = (uint64_t)var_lo64(ctx, &ctx->vars[rid]);
        const uint64_t rh = (uint64_t)var_hi64(ctx, &ctx->vars[rid]);
        const uint32_t top = (uint32_t)(bs->hi_bit - bs->lo_bit);
        const int one_sign = bs->hi_bit + 1u == w && w < 64 && rl <= rh
                             && (rl >> top) == (rh >> top);
        if (!one_sign) out->lits[out->n_lits++] = _mk_lb(aid, 0);
    }
    (void)is_lb; (void)new_bound;
    return 0;
}

/* ---- Bitwise: BAND, BOR, BXOR, BNOT, SHL, LSHR, Concat ---- */
/* All use conservative "both operand bounds" as antecedents. */

static int _explain_binary_bitwise(Propagator *self, dvs_ctx_t *ctx,
                                    uint32_t var_id, uint8_t is_lb,
                                    int64_t new_bound, Explanation *out) {
    PropWatchSect *ws = PROP_WS(self);
    uint32_t rid = ws->var_ids[0], aid = ws->var_ids[1], bid = ws->var_ids[2];
    out->n_lits = 0;
    out->lits[out->n_lits++] = _mk_lb(aid, var_lo64(ctx, &ctx->vars[aid]));
    out->lits[out->n_lits++] = _mk_ub(aid, var_hi64(ctx, &ctx->vars[aid]));
    out->lits[out->n_lits++] = _mk_lb(bid, var_lo64(ctx, &ctx->vars[bid]));
    out->lits[out->n_lits++] = _mk_ub(bid, var_hi64(ctx, &ctx->vars[bid]));
    if (var_id != rid) {
        out->lits[out->n_lits++] = _mk_lb(rid, var_lo64(ctx, &ctx->vars[rid]));
        out->lits[out->n_lits++] = _mk_ub(rid, var_hi64(ctx, &ctx->vars[rid]));
    }
    (void)is_lb; (void)new_bound;
    return 0;
}

/* An unsigned bitwise op with a 64-bit var: its propagator reasons in
 * uint64 (dvs_prop_templates.c, _bitwise_u64), not by the int64 rules the
 * rule-aware explanations below mirror, so it gets the conservative one. */
static int _bitwise_u64(const dvs_ctx_t *ctx, uint32_t r, uint32_t a, uint32_t b) {
    const uint32_t ids[3] = { r, a, b };
    int wide = 0;
    for (int i = 0; i < 3; i++) {
        if (ctx->vars[ids[i]].flags & VAR_SIGNED) return 0;
        if (ctx->vars[ids[i]].width >= 64) wide = 1;
    }
    return wide;
}

/* Rule-aware bvand explanation. Mirrors _fire_bounds_band_64's six
 * propagation rules and cites only the antecedents the actually-fired
 * rule needed. Soundness arguments per rule:
 *
 *   r.ub  (is_lb=0): rules 1 (r<=min(a.ub,b.ub)), 3 (a sing -> r<=a),
 *     4 (b sing -> r<=b). For all three, "a.ub<=ahi AND b.ub<=bhi"
 *     implies "r=a&b <= min(ahi,bhi) <= new_bound". Cite both ub's.
 *   r.ub from both-singletons exact (rule 0): need full singletons.
 *   r.lb=0 (is_lb=1, new_bound<=0): rule 2 needs a>=0 AND b>=0.
 *   r.lb from both-singletons exact: need full singletons.
 *   a.lb (var_id==aid): rule 5 needs r and b as singletons.
 */
int explain_bounds_band(Propagator *self, dvs_ctx_t *ctx,
                         uint32_t var_id, uint8_t is_lb,
                         int64_t new_bound, Explanation *out) {
    if (kb_enabled(ctx))   /* the firing may have used known bits */
        return kb_explain(ctx, PROP_WS(self)->var_ids, 3, out);
    PropWatchSect *ws = PROP_WS(self);
    uint32_t rid = ws->var_ids[0], aid = ws->var_ids[1], bid = ws->var_ids[2];
    if (_bitwise_u64(ctx, rid, aid, bid))
        return _explain_binary_bitwise(self, ctx, var_id, is_lb, new_bound, out);
    int64_t alo = var_lo64(ctx, &ctx->vars[aid]);
    int64_t ahi = var_hi64(ctx, &ctx->vars[aid]);
    int64_t blo = var_lo64(ctx, &ctx->vars[bid]);
    int64_t bhi = var_hi64(ctx, &ctx->vars[bid]);
    int both_singleton = (alo == ahi && blo == bhi);
    out->n_lits = 0;

    if (var_id == rid) {
        if (is_lb) {
            if (both_singleton) {
                out->lits[out->n_lits++] = _mk_lb(aid, alo);
                out->lits[out->n_lits++] = _mk_ub(aid, alo);
                out->lits[out->n_lits++] = _mk_lb(bid, blo);
                out->lits[out->n_lits++] = _mk_ub(bid, blo);
            } else if (new_bound <= 0 && alo >= 0 && blo >= 0) {
                out->lits[out->n_lits++] = _mk_lb(aid, 0);
                out->lits[out->n_lits++] = _mk_lb(bid, 0);
            } else {
                return -1;
            }
        } else {
            if (both_singleton) {
                out->lits[out->n_lits++] = _mk_lb(aid, alo);
                out->lits[out->n_lits++] = _mk_ub(aid, alo);
                out->lits[out->n_lits++] = _mk_lb(bid, blo);
                out->lits[out->n_lits++] = _mk_ub(bid, blo);
            } else {
                out->lits[out->n_lits++] = _mk_ub(aid, ahi);
                out->lits[out->n_lits++] = _mk_ub(bid, bhi);
            }
        }
    } else if (var_id == aid) {
        /* rule 5: a.lb |= r.val when r and b singletons */
        int64_t rlo = var_lo64(ctx, &ctx->vars[rid]);
        int64_t rhi = var_hi64(ctx, &ctx->vars[rid]);
        out->lits[out->n_lits++] = _mk_lb(rid, rlo);
        out->lits[out->n_lits++] = _mk_ub(rid, rhi);
        out->lits[out->n_lits++] = _mk_lb(bid, blo);
        out->lits[out->n_lits++] = _mk_ub(bid, bhi);
    } else if (var_id == bid) {
        /* symmetric of rule 5 (not currently fired by band fire) */
        int64_t rlo = var_lo64(ctx, &ctx->vars[rid]);
        int64_t rhi = var_hi64(ctx, &ctx->vars[rid]);
        out->lits[out->n_lits++] = _mk_lb(rid, rlo);
        out->lits[out->n_lits++] = _mk_ub(rid, rhi);
        out->lits[out->n_lits++] = _mk_lb(aid, alo);
        out->lits[out->n_lits++] = _mk_ub(aid, ahi);
    } else {
        return -1;
    }
    return 0;
}

/* Rule-aware bvor explanation. _fire_bounds_bor_64 only forward-props.
 *
 *   r.lb (is_lb=1) when both non-negative: r >= max(alo, blo). Citing
 *     a.lb>=alo AND b.lb>=blo suffices because a|b >= a >= alo and
 *     a|b >= b >= blo (when both non-negative).
 *   r.lb / r.ub from both-singletons exact: full singletons.
 */
int explain_bounds_bor(Propagator *self, dvs_ctx_t *ctx,
                        uint32_t var_id, uint8_t is_lb,
                        int64_t new_bound, Explanation *out) {
    if (kb_enabled(ctx))   /* the firing may have used known bits */
        return kb_explain(ctx, PROP_WS(self)->var_ids, 3, out);
    PropWatchSect *ws = PROP_WS(self);
    uint32_t rid = ws->var_ids[0], aid = ws->var_ids[1], bid = ws->var_ids[2];
    if (_bitwise_u64(ctx, rid, aid, bid))
        return _explain_binary_bitwise(self, ctx, var_id, is_lb, new_bound, out);
    int64_t alo = var_lo64(ctx, &ctx->vars[aid]);
    int64_t ahi = var_hi64(ctx, &ctx->vars[aid]);
    int64_t blo = var_lo64(ctx, &ctx->vars[bid]);
    int64_t bhi = var_hi64(ctx, &ctx->vars[bid]);
    int both_singleton = (alo == ahi && blo == bhi);
    out->n_lits = 0;
    (void)new_bound;

    if (var_id == rid) {
        if (both_singleton) {
            out->lits[out->n_lits++] = _mk_lb(aid, alo);
            out->lits[out->n_lits++] = _mk_ub(aid, alo);
            out->lits[out->n_lits++] = _mk_lb(bid, blo);
            out->lits[out->n_lits++] = _mk_ub(bid, blo);
        } else if (is_lb && alo >= 0 && blo >= 0) {
            /* r.lb >= max(alo, blo) — cite both LBs */
            out->lits[out->n_lits++] = _mk_lb(aid, alo);
            out->lits[out->n_lits++] = _mk_lb(bid, blo);
        } else {
            return -1;
        }
    } else {
        /* bor fire has no backward propagation */
        return -1;
    }
    return 0;
}

/* Rule-aware bvxor explanation. _fire_bounds_bxor_64 only tightens
 * exact values (both-singletons or one-singleton-and-r-singleton).
 * Every rule needs both operands fully pinned, so cite full bounds. */
int explain_bounds_bxor(Propagator *self, dvs_ctx_t *ctx,
                         uint32_t var_id, uint8_t is_lb,
                         int64_t new_bound, Explanation *out) {
    if (kb_enabled(ctx))   /* the firing may have used known bits */
        return kb_explain(ctx, PROP_WS(self)->var_ids, 3, out);
    PropWatchSect *ws = PROP_WS(self);
    uint32_t rid = ws->var_ids[0], aid = ws->var_ids[1], bid = ws->var_ids[2];
    if (_bitwise_u64(ctx, rid, aid, bid))
        return _explain_binary_bitwise(self, ctx, var_id, is_lb, new_bound, out);
    int64_t alo = var_lo64(ctx, &ctx->vars[aid]);
    int64_t ahi = var_hi64(ctx, &ctx->vars[aid]);
    int64_t blo = var_lo64(ctx, &ctx->vars[bid]);
    int64_t bhi = var_hi64(ctx, &ctx->vars[bid]);
    int64_t rlo = var_lo64(ctx, &ctx->vars[rid]);
    int64_t rhi = var_hi64(ctx, &ctx->vars[rid]);
    out->n_lits = 0;
    (void)is_lb; (void)new_bound;

    if (var_id == rid) {
        out->lits[out->n_lits++] = _mk_lb(aid, alo);
        out->lits[out->n_lits++] = _mk_ub(aid, ahi);
        out->lits[out->n_lits++] = _mk_lb(bid, blo);
        out->lits[out->n_lits++] = _mk_ub(bid, bhi);
    } else if (var_id == aid) {
        out->lits[out->n_lits++] = _mk_lb(rid, rlo);
        out->lits[out->n_lits++] = _mk_ub(rid, rhi);
        out->lits[out->n_lits++] = _mk_lb(bid, blo);
        out->lits[out->n_lits++] = _mk_ub(bid, bhi);
    } else if (var_id == bid) {
        out->lits[out->n_lits++] = _mk_lb(rid, rlo);
        out->lits[out->n_lits++] = _mk_ub(rid, rhi);
        out->lits[out->n_lits++] = _mk_lb(aid, alo);
        out->lits[out->n_lits++] = _mk_ub(aid, ahi);
    } else {
        return -1;
    }
    return 0;
}

int explain_bounds_bnot(Propagator *self, dvs_ctx_t *ctx,
                         uint32_t var_id, uint8_t is_lb,
                         int64_t new_bound, Explanation *out) {
    if (kb_enabled(ctx))   /* the firing may have used known bits */
        return kb_explain(ctx, PROP_WS(self)->var_ids, 2, out);
    PropWatchSect *ws = PROP_WS(self);
    uint32_t rid = ws->var_ids[0], aid = ws->var_ids[1];
    out->n_lits = 0;
    uint32_t src = (var_id == rid) ? aid : rid;
    if (is_lb)
        out->lits[out->n_lits++] = _mk_ub(src, var_hi64(ctx, &ctx->vars[src]));
    else
        out->lits[out->n_lits++] = _mk_lb(src, var_lo64(ctx, &ctx->vars[src]));
    (void)new_bound;
    return 0;
}

int explain_bounds_shl(Propagator *self, dvs_ctx_t *ctx,
                        uint32_t var_id, uint8_t is_lb,
                        int64_t new_bound, Explanation *out) {
    return _explain_binary_bitwise(self, ctx, var_id, is_lb, new_bound, out);
}

int explain_bounds_lshr(Propagator *self, dvs_ctx_t *ctx,
                         uint32_t var_id, uint8_t is_lb,
                         int64_t new_bound, Explanation *out) {
    return _explain_binary_bitwise(self, ctx, var_id, is_lb, new_bound, out);
}

/* r = {h, l}, l of lo_w bits: r = h * 2^lo_w + l with 0 <= l <= mask. Cites
 * the weakest bounds that imply the bound asked for, not the operands'
 * current ones: a conflict on r's range then learns a range of h, not h's
 * one value (02-mem-map learnt `base_hi != 16052484` per conflict; it now
 * learns `base_hi` outside [4093, 16777211]). The analysis rewinds the
 * domains to the propagation's, so the bounds read here are the ones the
 * propagator read. The 64-bit or signed regime (_concat_u64) gets the
 * conservative explanation. */
int explain_bounds_concat(Propagator *self, dvs_ctx_t *ctx,
                           uint32_t var_id, uint8_t is_lb,
                           int64_t new_bound, Explanation *out) {
    PropWatchSect *ws = PROP_WS(self);
    const uint32_t rid = ws->var_ids[0], hid = ws->var_ids[1], lid = ws->var_ids[2];
    const uint32_t w = ((const BoundsConcat_64_t *)self)->lo_width;
    const uint32_t ids[3] = { rid, hid, lid };
    for (int i = 0; i < 3; i++) {
        const Variable *v = &ctx->vars[ids[i]];
        if ((v->flags & VAR_SIGNED) || v->width >= 64 || w >= 63 || new_bound < 0)
            return _explain_binary_bitwise(self, ctx, var_id, is_lb, new_bound, out);
    }
    const int64_t mask = ((int64_t)1 << w) - 1;
    const int64_t H = new_bound >> w, L = new_bound & mask;
    const int64_t hlo = var_lo64(ctx, &ctx->vars[hid]), hhi = var_hi64(ctx, &ctx->vars[hid]);
    out->n_lits = 0;
    if (var_id == rid) {
        /* Forward: r >= (h.lo << w) | l.lo, r <= (h.hi << w) | l.hi. */
        if (is_lb) {
            if (hlo > H) {
                out->lits[out->n_lits++] = _mk_lb(hid, H + 1);
            } else {
                out->lits[out->n_lits++] = _mk_lb(hid, H);
                if (L) out->lits[out->n_lits++] = _mk_lb(lid, L);
            }
        } else {
            if (hhi < H) {
                out->lits[out->n_lits++] = _mk_ub(hid, H - 1);
            } else {
                out->lits[out->n_lits++] = _mk_ub(hid, H);
                if (L != mask) out->lits[out->n_lits++] = _mk_ub(lid, L);
            }
        }
    } else if (var_id == hid) {
        /* Backward: h = r >> w. */
        if (new_bound > (INT64_MAX >> w))
            return _explain_binary_bitwise(self, ctx, var_id, is_lb, new_bound, out);
        if (is_lb) out->lits[out->n_lits++] = _mk_lb(rid, new_bound << w);
        else       out->lits[out->n_lits++] = _mk_ub(rid, (new_bound << w) | mask);
    } else if (var_id == lid) {
        /* l's own range needs nothing; otherwise h is one value and l is r's
         * low bits at that end of r. */
        if (is_lb ? new_bound <= 0 : new_bound >= mask) return 0;
        if (hlo != hhi)
            return _explain_binary_bitwise(self, ctx, var_id, is_lb, new_bound, out);
        out->lits[out->n_lits++] = _mk_lb(hid, hlo);
        out->lits[out->n_lits++] = _mk_ub(hid, hlo);
        if (is_lb) out->lits[out->n_lits++] = _mk_lb(rid, (hlo << w) + new_bound);
        else       out->lits[out->n_lits++] = _mk_ub(rid, (hlo << w) + new_bound);
    } else {
        return -1;
    }
    return 0;
}

int explain_countones(Propagator *self, dvs_ctx_t *ctx,
                       uint32_t var_id, uint8_t is_lb,
                       int64_t new_bound, Explanation *out) {
    PropWatchSect *ws = PROP_WS(self);
    uint32_t rid = ws->var_ids[0], aid = ws->var_ids[1];
    out->n_lits = 0;
    uint32_t src = (var_id == rid) ? aid : rid;
    out->lits[out->n_lits++] = _mk_lb(src, var_lo64(ctx, &ctx->vars[src]));
    out->lits[out->n_lits++] = _mk_ub(src, var_hi64(ctx, &ctx->vars[src]));
    (void)is_lb; (void)new_bound;
    return 0;
}

int explain_clog2(Propagator *self, dvs_ctx_t *ctx,
                   uint32_t var_id, uint8_t is_lb,
                   int64_t new_bound, Explanation *out) {
    PropWatchSect *ws = PROP_WS(self);
    uint32_t rid = ws->var_ids[0], aid = ws->var_ids[1];
    out->n_lits = 0;
    uint32_t src = (var_id == rid) ? aid : rid;
    out->lits[out->n_lits++] = _mk_lb(src, var_lo64(ctx, &ctx->vars[src]));
    out->lits[out->n_lits++] = _mk_ub(src, var_hi64(ctx, &ctx->vars[src]));
    (void)is_lb; (void)new_bound;
    return 0;
}

/* ---- T-21: Explanation soundness verifier ---- */

#ifndef NDEBUG
#include <assert.h>

/**
 * Verify that an explanation is sound:
 * (a) All antecedent literals are currently true.
 * (b) The number of literals is within bounds.
 *
 * Called in debug builds after every explain callback during
 * proof extraction. Triggers an assertion on failure.
 */
void _verify_explanation(const dvs_ctx_t *ctx,
                          uint32_t var_id, uint8_t is_lb,
                          int64_t new_bound, const Explanation *expl) {
    assert(expl->n_lits <= MAX_EXPLAIN_LITS);

    for (uint32_t i = 0; i < expl->n_lits; i++) {
        const Literal *lit = &expl->lits[i];
        assert(lit->var_id < ctx->n_vars);

        /* Check that the literal is true under current bounds */
        const Variable *v = &ctx->vars[lit->var_id];
        if (lit->lflags & LIT_WIDE) {
            assert(literal_wide_is_true(ctx, *lit));
            continue;
        }
        if (lit->is_lb) {
            /* x >= bound should be true: var_lo >= bound */
            int64_t lo = var_lo64(ctx, v);
            assert(lo >= lit->bound);
        } else {
            /* x <= bound should be true: var_hi <= bound */
            int64_t hi = var_hi64(ctx, v);
            assert(hi <= lit->bound);
        }
    }

    (void)var_id; (void)is_lb; (void)new_bound;
}
#endif /* NDEBUG */
