#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "dvs_lcg.h"
#include "dvs_ctx.h"
#include "dvs_propagator.h"
#include "dvs_trail.h"

/* Unit wide literal of clause `ci`: enforce it with the clause as reason.
 * 1 = tightened, 0 = already true, -1 = conflict. Cold path. */
static int _unit_wide(ClauseDB *db, dvs_ctx_t *ctx, Clause *cl, uint32_t ci,
                      Literal unit) {
    if (literal_wide_is_true(ctx, unit)) return 0;
    uint32_t saved_pr   = ctx->current_prop_ref;
    uint32_t saved_flag = ctx->current_trail_flags;
    ctx->current_prop_ref    = ci;
    ctx->current_trail_flags = saved_flag | TRAIL_FLAG_FROM_CLAUSE;
    PropResult pr = clause_tighten_wide(ctx, unit);
    ctx->current_prop_ref    = saved_pr;
    ctx->current_trail_flags = saved_flag;
    cl->last_used = db->epoch;
    if (pr == PROP_CONFLICT) return -1;
    db->n_propagations++;
    return 1;
}

/* ------------------------------------------------------------------ */
/* Helper: check a single clause, propagate if unit.                  */
/* Returns PROP_OK, PROP_CONFLICT, or 2 if clause is satisfied.       */
/* ------------------------------------------------------------------ */
static PropResult _check_clause(ClauseDB *db, dvs_ctx_t *ctx,
                                 uint32_t ci) {
    Clause *cl = db->clauses[ci];
    if (!cl) return PROP_OK;

    Literal *lits = (Literal *)(cl + 1);
    uint32_t n = cl->n_lits;
    if (n == 0) return PROP_OK;

    uint32_t n_false = 0;
    uint32_t last_unresolved = 0;

    for (uint32_t i = 0; i < n; i++) {
        if (lits[i].var_id >= ctx->n_vars) return PROP_OK;
        if (literal_is_true(ctx, lits[i])) return PROP_OK; /* satisfied */
        if (literal_is_false(ctx, lits[i])) {
            n_false++;
        } else {
            last_unresolved = i;
        }
    }

    if (n_false == n) {
        db->n_conflicts++;
        cl->last_used = db->epoch;
        ctx->conflict_clause_idx = ci;
        return PROP_CONFLICT;
    }

    if (n_false == n - 1) {
        /* Unit clause: enforce */
        Literal unit = lits[last_unresolved];
        if (unit.var_id >= ctx->n_vars) return PROP_OK;
        if (DVS_UNLIKELY(unit.lflags & LIT_WIDE))
            return _unit_wide(db, ctx, cl, ci, unit) < 0 ? PROP_CONFLICT : PROP_OK;

        /* Sign-aware, for the same reason literal_is_true/false are: on an
         * unsigned width-64 var a bare signed compare reads hi == -1 (the
         * pattern 2^64-1) as below every bound and skips a real tightening. */
        const Variable *uv = &ctx->vars[unit.var_id];
        int64_t cur = unit.is_lb ? var_lo64(ctx, uv) : var_hi64(ctx, uv);
        int already_tight = unit.is_lb ? !var_b_lt(uv, cur, unit.bound)
                                       : !var_b_gt(uv, cur, unit.bound);
        if (already_tight) return PROP_OK;

        /* Stamp clause-reason on the trail entry so lcg_analyze_conflict
         * can resolve through this clause instead of treating the
         * tightening as a level-N decision. prop_ref is repurposed as
         * the clause index when TRAIL_FLAG_FROM_CLAUSE is set. */
        uint32_t saved_pr   = ctx->current_prop_ref;
        uint32_t saved_flag = ctx->current_trail_flags;
        ctx->current_prop_ref    = ci;
        ctx->current_trail_flags = saved_flag | TRAIL_FLAG_FROM_CLAUSE;
        PropResult pr;
        if (unit.is_lb)
            pr = ctx_tighten_lb64(ctx, unit.var_id, (int64_t)unit.bound);
        else
            pr = ctx_tighten_ub64(ctx, unit.var_id, (int64_t)unit.bound);
        ctx->current_prop_ref    = saved_pr;
        ctx->current_trail_flags = saved_flag;
        cl->last_used = db->epoch;
        if (pr == PROP_CONFLICT) return PROP_CONFLICT;
        db->n_propagations++;
    }

    return PROP_OK;
}

/* ------------------------------------------------------------------ */
/* Event-driven notifications                                          */
/* ------------------------------------------------------------------ */

/* A tightening made while a clause is being checked (a unit clause
 * propagating) does not start a nested notification: it is queued in
 * db->pend and its watch list is checked once the running notification
 * finishes, until the queue is empty. Dropping it instead -- as this did
 * until 2026-10-10 -- lost every clause-to-clause chain: a clause made unit
 * or false by another clause's propagation went unnoticed until some later
 * change to one of its variables, and conflict analysis then met clauses
 * that were false below the current level (no UIP: chronological
 * backtrack) or re-learnt clauses already in the database (plan 3.1;
 * qc_satadd_w4: 271,664 + 66,478 of 413k conflicts).
 *
 * The queue holds var_id*2 + (1 for an upper-bound event). If it fills,
 * pend_over makes the drain choose every clause's watches again and rescan
 * every clause instead. The flag and the
 * queue are per database (B115: a process-wide static once stayed set and
 * turned learnt-clause propagation off for every solver). */

PropResult clause_propagate(ClauseDB *db, dvs_ctx_t *ctx);

/* Two watched literals: a clause keeps its watched literals at lits[0] and
 * lits[1], and sits on the watch list of each. `wl` holds the watched
 * `var >= b` (`is_lb`) or `var <= b` literals, sorted so that the false ones
 * come first; the check visits only those made false since it last ran
 * (keys [done, now)). For each, the watch moves to a literal that is not
 * false, or else the clause is unit (or false) on its other watch.
 * Backtracking makes no watched literal false, so it needs no work beyond
 * lowering `done`. Until 2026-11-12 every literal was watched and every
 * clause on the list read in full: about 80% of a conflict-heavy solve
 * (simbench sum_partition). Then until 6c (2026-11-12) each list was
 * unsorted and read in full on every bound change of its variable: 90% of
 * verilator_operators under CDCL, whose learnt clauses `b != k` all watch b. */
static int _cmp_watch(const void *a, const void *b) {
    uint64_t x = ((const WatchEntry *)a)->key, y = ((const WatchEntry *)b)->key;
    return x < y ? -1 : x > y;
}

/* A wide (tier-2) variable's watch list: unordered, keyed by
 * watch_key_wide, and read in full on each check (no `done`). Wide
 * variables are rare; this keeps the narrow path's ordering untouched. */
static PropResult _check_watch_wide(ClauseDB *db, dvs_ctx_t *ctx, WatchList *wl,
                                    uint32_t var, uint8_t is_lb) {
    WatchEntry *e = wl->e;
    uint32_t r = 0, w = 0, n_mv = 0;
    uint64_t n_read = 0;      /* literals read */
    PropResult res = PROP_OK;
    for (; r < wl->n; r++) {
        WatchEntry we = e[r];
        Clause *cl = db->clauses[we.clause_idx];
        if (!cl) continue;                       /* dropped by clause_db_gc */
        Literal *lits = (Literal *)(cl + 1);
        uint32_t n = cl->n_lits;
        uint32_t x = 0;
        while (x < 2 && x < n && !(lits[x].var_id == var && lits[x].is_lb == is_lb
                                   && (lits[x].lflags & LIT_WIDE)
                                   && watch_key_wide(lits[x]) == we.key)) x++;
        if (x == 2 || x == n) continue;          /* stale: no longer watched */
        if (!literal_is_false(ctx, lits[x])) { e[w++] = we; continue; }
        if (n > 1 && literal_is_true(ctx, lits[1 - x])) { e[w++] = we; continue; }
        uint32_t k = 2;
        while (k < n && literal_is_false(ctx, lits[k])) k++;
        n_read += k;
        if (k < n) {
            Literal t = lits[x]; lits[x] = lits[k]; lits[k] = t;
            if (n_mv == db->mv_cap) {
                uint32_t cap = db->mv_cap ? 2u * db->mv_cap : 64u;
                WatchMove *p = (WatchMove *)DVS_RESIZE(db->alloc, db->mv,
                    db->mv_cap * sizeof(WatchMove), cap * sizeof(WatchMove));
                if (!p) { lits[k] = lits[x]; lits[x] = t; e[w++] = we; continue; }
                db->mv = p;
                db->mv_cap = cap;
            }
            db->mv[n_mv++] = (WatchMove){ lits[x], we.clause_idx };
            continue;
        }
        e[w++] = we;
        if (_check_clause(db, ctx, we.clause_idx) == PROP_CONFLICT) {
            res = PROP_CONFLICT;
            r++;
            break;
        }
    }
    ctx->extra_work += r + n_read / DVS_LITS_PER_WORK;
    if (w < r) {
        ctx->extra_work += (wl->n - r) / DVS_MOVES_PER_WORK;
        memmove(&e[w], &e[r], (wl->n - r) * sizeof(WatchEntry));
        wl->n -= r - w;
    }
    wl->n_sorted = wl->n;
    for (uint32_t i = 0; i < n_mv; i++)
        if (clause_db_watch(db, ctx, db->mv[i].lit, db->mv[i].clause_idx)) {
            db->clauses[db->mv[i].clause_idx] = NULL;   /* out of memory */
        }
    return res;
}

static PropResult _check_watch(ClauseDB *db, dvs_ctx_t *ctx, WatchList *wl,
                               uint32_t var, uint8_t is_lb) {
    if (!wl->n) return PROP_OK;
    const Variable *v = &ctx->vars[var];
    if (DVS_UNLIKELY(v->flags & VAR_TIER2))
        return _check_watch_wide(db, ctx, wl, var, is_lb);
    uint64_t m = watch_mask(v, is_lb);
    if (wl->n_sorted < wl->n) {
        /* Watches added without a context hold their bound: key them, sort
         * the whole list and check it from the start. */
        for (uint32_t i = wl->n_sorted; i < wl->n; i++) wl->e[i].key ^= m;
        qsort(wl->e, wl->n, sizeof(WatchEntry), _cmp_watch);
        wl->n_sorted = wl->n;
        wl->done = 0;
    }
    uint64_t now = (uint64_t)(is_lb ? var_hi64(ctx, v) : var_lo64(ctx, v)) ^ m;
    if (wl->done >= now) return PROP_OK;
    uint32_t lo = 0, hi = wl->n;
    while (lo < hi) {
        uint32_t mid = (lo + hi) / 2;
        if (wl->e[mid].key < wl->done) lo = mid + 1; else hi = mid;
    }
    WatchEntry *e = wl->e;
    uint32_t r = lo, w = lo, n_mv = 0;
    uint64_t n_read = 0;      /* literals read */
    PropResult res = PROP_OK;
    for (; r < wl->n && e[r].key < now; r++) {
        WatchEntry we = e[r];
        Clause *cl = db->clauses[we.clause_idx];
        if (!cl) continue;                       /* dropped by clause_db_gc */
        Literal *lits = (Literal *)(cl + 1);
        uint32_t n = cl->n_lits;
        /* Which watch this entry is for: the one with its bound. */
        uint32_t x = 0;
        while (x < 2 && x < n && !(lits[x].var_id == var && lits[x].is_lb == is_lb
                                   && ((uint64_t)lits[x].bound ^ m) == we.key)) x++;
        if (x == 2 || x == n) continue;          /* stale: no longer watched */
        if (n > 1 && literal_is_true(ctx, lits[1 - x])) { e[w++] = we; continue; }
        uint32_t k = 2;
        while (k < n && literal_is_false(ctx, lits[k])) k++;
        n_read += k;
        if (k < n) {
            Literal t = lits[x]; lits[x] = lits[k]; lits[k] = t;
            if (n_mv == db->mv_cap) {
                uint32_t cap = db->mv_cap ? 2u * db->mv_cap : 64u;
                WatchMove *p = (WatchMove *)DVS_RESIZE(db->alloc, db->mv,
                    db->mv_cap * sizeof(WatchMove), cap * sizeof(WatchMove));
                if (!p) { lits[k] = lits[x]; lits[x] = t; e[w++] = we; continue; }
                db->mv = p;
                db->mv_cap = cap;
            }
            db->mv[n_mv++] = (WatchMove){ lits[x], we.clause_idx };
            continue;
        }
        e[w++] = we;
        if (_check_clause(db, ctx, we.clause_idx) == PROP_CONFLICT) {
            res = PROP_CONFLICT;
            r++;
            break;
        }
    }
    ctx->extra_work += r - lo + n_read / DVS_LITS_PER_WORK;
    if (w < r) {
        ctx->extra_work += (wl->n - r) / DVS_MOVES_PER_WORK;
        memmove(&e[w], &e[r], (wl->n - r) * sizeof(WatchEntry));
        wl->n -= r - w;
        wl->n_sorted -= r - w;
    }
    /* After a conflict the rest is unchecked; the backtrack lowers `done`. */
    if (res != PROP_CONFLICT) wl->done = now;
    for (uint32_t i = 0; i < n_mv; i++)
        if (clause_db_watch(db, ctx, db->mv[i].lit, db->mv[i].clause_idx)) {
            db->clauses[db->mv[i].clause_idx] = NULL;   /* out of memory */
        }
    return res;
}

static PropResult _drain(ClauseDB *db, dvs_ctx_t *ctx, PropResult res);

PropResult clause_propagate_one(ClauseDB *db, dvs_ctx_t *ctx, uint32_t ci) {
    if (db->in_notify) return _check_clause(db, ctx, ci);
    db->in_notify = 1;
    return _drain(db, ctx, _check_clause(db, ctx, ci));
}

/* Check the queued events until none is left or one conflicts, then
 * release the queue. */
static PropResult _drain(ClauseDB *db, dvs_ctx_t *ctx, PropResult res) {
    while (res != PROP_CONFLICT && (db->n_pend || db->pend_over)) {
        if (db->n_pend) {
            uint32_t e = db->pend[--db->n_pend];
            uint32_t v = e >> 1;
            res = (e & 1u) ? _check_watch(db, ctx, &db->watch_lb[v], v, 1)
                           : _check_watch(db, ctx, &db->watch_ub[v], v, 0);
        } else {
            /* Events were lost, so watches may be false: choose them again. */
            db->pend_over = 0;
            clause_db_rewatch(db, ctx);
            res = clause_propagate(db, ctx);
        }
    }
    db->n_pend = 0;          /* after a conflict the search backtracks */
    db->pend_over = 0;
    db->in_notify = 0;
    return res;
}

static PropResult _notify(ClauseDB *db, dvs_ctx_t *ctx, uint32_t var_id, int ub_event) {
    if (var_id >= db->n_watch_vars) return PROP_OK;
    if (db->in_notify) {
        if (db->n_pend < db->pend_cap)
            db->pend[db->n_pend++] = var_id * 2u + (ub_event ? 1u : 0u);
        else
            db->pend_over = 1;
        return PROP_OK;
    }
    db->in_notify = 1;
    /* An LB rise falsifies `var <= v` literals (the UB watch list); a UB
     * fall falsifies `var >= v` literals (the LB watch list). */
    return _drain(db, ctx, ub_event ? _check_watch(db, ctx, &db->watch_lb[var_id], var_id, 1)
                                    : _check_watch(db, ctx, &db->watch_ub[var_id], var_id, 0));
}

int clause_notify_hold(ClauseDB *db) {
    if (db->in_notify) return 0;
    db->in_notify = 1;
    return 1;
}

PropResult clause_notify_release(ClauseDB *db, dvs_ctx_t *ctx, int check) {
    if (check) return _drain(db, ctx, PROP_OK);
    db->n_pend = 0;
    db->pend_over = 0;
    db->in_notify = 0;
    return PROP_OK;
}

PropResult clause_notify_lb(ClauseDB *db, dvs_ctx_t *ctx,
                              uint32_t var_id, int64_t new_lb) {
    (void)new_lb;
    return _notify(db, ctx, var_id, 0);
}

PropResult clause_notify_ub(ClauseDB *db, dvs_ctx_t *ctx,
                              uint32_t var_id, int64_t new_ub) {
    (void)new_ub;
    return _notify(db, ctx, var_id, 1);
}

/* ------------------------------------------------------------------ */
/* Full scan propagation (fallback, used less frequently now)          */
/* ------------------------------------------------------------------ */

PropResult clause_propagate(ClauseDB *db, dvs_ctx_t *ctx) {
    /* Fixed-point loop: keep scanning until no new propagations */
    int changed = 1;
    int iterations = 0;
    const int MAX_ITERS = 10;  /* limit iterations; most value is in first pass */

    while (changed && iterations < MAX_ITERS) {
        changed = 0;
        iterations++;
        ctx->extra_work += db->n_clauses;

        for (uint32_t ci = 0; ci < db->n_clauses; ci++) {
            Clause *cl = db->clauses[ci];
            if (!cl) continue;

            Literal *lits = (Literal *)(cl + 1);
            uint32_t n = cl->n_lits;
            if (n == 0) continue;

            uint32_t n_false = 0;
            uint32_t n_true = 0;
            uint32_t last_unresolved = 0;

            for (uint32_t i = 0; i < n; i++) {
                if (lits[i].var_id >= ctx->n_vars) { n_true = 1; break; }
                if (literal_is_true(ctx, lits[i])) {
                    n_true = 1;
                    break;
                } else if (literal_is_false(ctx, lits[i])) {
                    n_false++;
                } else {
                    last_unresolved = i;
                }
            }

            if (n_true) continue;

            if (n_false == n) {
                db->n_conflicts++;
                cl->last_used = db->epoch;
                ctx->conflict_clause_idx = ci;
                return PROP_CONFLICT;
            }

            if (n_false == n - 1) {
                /* Unit: enforce the single unresolved literal */
                Literal unit = lits[last_unresolved];
                if (unit.var_id >= ctx->n_vars) continue;
                if (DVS_UNLIKELY(unit.lflags & LIT_WIDE)) {
                    int w = _unit_wide(db, ctx, cl, ci, unit);
                    if (w < 0) return PROP_CONFLICT;
                    if (w > 0) changed = 1;
                    continue;
                }
                /* Check if this would actually tighten */
                const Variable *uv = &ctx->vars[unit.var_id];
                int64_t cur_bound;
                if (unit.is_lb)
                    cur_bound = var_lo64(ctx, uv);
                else
                    cur_bound = var_hi64(ctx, uv);
                int already_tight = unit.is_lb
                    ? !var_b_lt(uv, cur_bound, unit.bound)
                    : !var_b_gt(uv, cur_bound, unit.bound);
                if (already_tight) continue;

                uint32_t saved_pr   = ctx->current_prop_ref;
                uint32_t saved_flag = ctx->current_trail_flags;
                ctx->current_prop_ref    = ci;
                ctx->current_trail_flags = saved_flag | TRAIL_FLAG_FROM_CLAUSE;
                PropResult pr;
                if (unit.is_lb) {
                    pr = ctx_tighten_lb64(ctx, unit.var_id,
                                           (int64_t)unit.bound);
                } else {
                    pr = ctx_tighten_ub64(ctx, unit.var_id,
                                           (int64_t)unit.bound);
                }
                ctx->current_prop_ref    = saved_pr;
                ctx->current_trail_flags = saved_flag;
                cl->last_used = db->epoch;
                if (pr == PROP_CONFLICT) return PROP_CONFLICT;
                changed = 1;
                db->n_propagations++;
            }
        }
    }
    return PROP_OK;
}
