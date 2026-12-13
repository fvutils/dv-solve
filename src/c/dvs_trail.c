#include <string.h>
#include "dvs_trail.h"
#include "dvs_ctx.h"
#include "dvs_lcg.h"
#include "dvs_kb.h"
#include "dvs_wide.h"

/* ------------------------------------------------------------------ */
/* Internal helpers                                                    */
/* ------------------------------------------------------------------ */

static TrailEntry *_alloc_entry(dvs_ctx_t *ctx) {
    return (TrailEntry *)dvs_stack_alloc(
        ctx->dynamic, sizeof(TrailEntry), _Alignof(TrailEntry));
}

static void _push_entry(dvs_ctx_t *ctx, TrailEntry *e) {
    e->prev        = ctx->trail_top;
    ctx->trail_top = e;
    ctx->trail_count++;
}

/* ------------------------------------------------------------------ */
/* Decision-level push                                                 */
/* ------------------------------------------------------------------ */

void trail_push_level(dvs_ctx_t *ctx) {
    uint32_t lvl = ctx->decision_level;
    LevelMark *mark = &ctx->level_marks[lvl];
    mark->stack_mark  = dvs_stack_push(ctx->dynamic);
    mark->trail_top   = ctx->trail_top;
    mark->trail_count = ctx->trail_count;
    mark->entail_top  = ctx->entail_top;
    /* Phase B.1 step 5 (plumbing slice): SAT-arena top defaults to 0 —
     * dvs_ctx_t does not hold a dvs_sat handle yet. Future step 6 will
     * set this from dvs_sat_arena_save_mark. */
    mark->sat_arena_top = 0;
    ctx->decision_level = lvl + 1;
}

/* ------------------------------------------------------------------ */
/* Record lower-bound tightening                                       */
/* ------------------------------------------------------------------ */

int trail_record_lb(dvs_ctx_t *ctx, uint32_t var_id, int64_t new_lb) {
    Variable *v = &ctx->vars[var_id];

    int64_t old_lb;
    uint8_t vsize;

    if (VAR_IS_TIER0(v->flags)) {
        old_lb = (int64_t)v->lo;
        vsize  = TRAIL_VALUE_32;
        v->lo  = (int32_t)new_lb;
    } else if (VAR_IS_TIER1(v->flags)) {
        WideBounds64 *wb =
            (WideBounds64 *)dvs_spool_ptr(&ctx->pool, v->holes_offset);
        old_lb  = wb->lo;
        vsize   = TRAIL_VALUE_64;
        wb->lo  = new_lb;
    } else {
        return -1; /* tier-2: trail_record_lb_wide/ub_wide */
    }

    TrailEntry *e = _alloc_entry(ctx);
    if (!e) return -1;

    e->var_id         = var_id;
    e->kind           = TRAIL_LB;
    e->value_size     = vsize;
    e->decision_level = (uint16_t)ctx->decision_level;
    e->old_value      = old_lb;
    e->prop_ref       = ctx->current_prop_ref;
    e->flags          = ctx->current_trail_flags;
    _push_entry(ctx, e);
    if (ctx->mrv_valid) dvs_mrv_touch(ctx, var_id);
    return 0;
}

/* ------------------------------------------------------------------ */
/* Record upper-bound tightening                                       */
/* ------------------------------------------------------------------ */

int trail_record_ub(dvs_ctx_t *ctx, uint32_t var_id, int64_t new_ub) {
    Variable *v = &ctx->vars[var_id];

    int64_t old_ub;
    uint8_t vsize;

    if (VAR_IS_TIER0(v->flags)) {
        old_ub = (int64_t)v->hi;
        vsize  = TRAIL_VALUE_32;
        v->hi  = (int32_t)new_ub;
    } else if (VAR_IS_TIER1(v->flags)) {
        WideBounds64 *wb =
            (WideBounds64 *)dvs_spool_ptr(&ctx->pool, v->holes_offset);
        old_ub  = wb->hi;
        vsize   = TRAIL_VALUE_64;
        wb->hi  = new_ub;
    } else {
        return -1; /* tier-2: trail_record_lb_wide/ub_wide */
    }

    TrailEntry *e = _alloc_entry(ctx);
    if (!e) return -1;

    e->var_id         = var_id;
    e->kind           = TRAIL_UB;
    e->value_size     = vsize;
    e->decision_level = (uint16_t)ctx->decision_level;
    e->old_value      = old_ub;
    e->prop_ref       = ctx->current_prop_ref;
    e->flags          = ctx->current_trail_flags;
    _push_entry(ctx, e);
    if (ctx->mrv_valid) dvs_mrv_touch(ctx, var_id);
    return 0;
}

/* ------------------------------------------------------------------ */
/* Record a tier-2 bound tightening                                    */
/* ------------------------------------------------------------------ */

static int _record_wide(dvs_ctx_t *ctx, uint32_t var_id, int is_lb,
                        const uint64_t *new_val) {
    Variable *v = &ctx->vars[var_id];
    if (!VAR_IS_TIER2(v->flags)) return -1;
    uint32_t nl = var_wide_nl(v);
    TrailEntry *e = _alloc_entry(ctx);
    if (!e) return -1;
    uint64_t *old = (uint64_t *)dvs_stack_alloc(
        ctx->dynamic, nl * sizeof(uint64_t), _Alignof(uint64_t));
    if (!old) return -1;
    uint64_t *cur = is_lb ? var_lo_wide_mut(ctx, v) : var_hi_wide_mut(ctx, v);
    memcpy(old, cur, nl * sizeof(uint64_t));
    memcpy(cur, new_val, nl * sizeof(uint64_t));

    e->var_id         = var_id;
    e->kind           = is_lb ? TRAIL_LB : TRAIL_UB;
    e->value_size     = TRAIL_VALUE_WIDE;
    e->decision_level = (uint16_t)ctx->decision_level;
    e->old_value      = (int64_t)(intptr_t)old;
    e->prop_ref       = ctx->current_prop_ref;
    e->flags          = ctx->current_trail_flags;
    _push_entry(ctx, e);
    if (ctx->mrv_valid) dvs_mrv_touch(ctx, var_id);
    return 0;
}

int trail_record_lb_wide(dvs_ctx_t *ctx, uint32_t var_id, const uint64_t *new_val) {
    return _record_wide(ctx, var_id, 1, new_val);
}

int trail_record_ub_wide(dvs_ctx_t *ctx, uint32_t var_id, const uint64_t *new_val) {
    return _record_wide(ctx, var_id, 0, new_val);
}

/* ------------------------------------------------------------------ */
/* Record known bits                                                   */
/* ------------------------------------------------------------------ */

int trail_record_bits(dvs_ctx_t *ctx, uint32_t var_id, KbRec *rec) {
    TrailEntry *e = _alloc_entry(ctx);
    if (!e) return -1;
    e->var_id         = var_id;
    e->kind           = TRAIL_BITS;
    e->value_size     = TRAIL_VALUE_64;
    e->decision_level = (uint16_t)ctx->decision_level;
    e->old_value      = (int64_t)(intptr_t)rec->prev;
    e->prop_ref       = ctx->current_prop_ref;
    e->flags          = ctx->current_trail_flags;
    ctx->kb[var_id]   = rec;
    _push_entry(ctx, e);
    return 0;
}

/* ------------------------------------------------------------------ */
/* Record hole                                                         */
/* ------------------------------------------------------------------ */

int trail_record_hole(dvs_ctx_t *ctx, uint32_t var_id, int64_t removed_val) {
    TrailEntry *e = _alloc_entry(ctx);
    if (!e) return -1;

    e->var_id         = var_id;
    e->kind           = TRAIL_HOLE;
    e->value_size     = TRAIL_VALUE_32; /* holes always 32-bit for now */
    e->decision_level = (uint16_t)ctx->decision_level;
    e->old_value      = removed_val;
    e->prop_ref       = ctx->current_prop_ref;
    e->flags          = ctx->current_trail_flags;
    _push_entry(ctx, e);
    return 0;
    /* Phase 6 will remove the value from the variable's domain here */
}

/* ------------------------------------------------------------------ */
/* Entailment                                                          */
/* ------------------------------------------------------------------ */

void trail_mark_entailed(dvs_ctx_t *ctx, uint32_t prop_ref) {
    EntailEntry *x = (EntailEntry *)dvs_stack_alloc(
        ctx->dynamic, sizeof(EntailEntry), _Alignof(EntailEntry));
    if (!x) return;
    Propagator *p = (Propagator *)dvs_spool_ptr(&ctx->pool, prop_ref);
    p->flags |= PROP_FLAG_ENTAILED;
    x->prop_ref     = prop_ref;
    x->prev         = ctx->entail_top;
    ctx->entail_top = x;
}

/* ------------------------------------------------------------------ */
/* Backtrack                                                           */
/* ------------------------------------------------------------------ */

void trail_backtrack(dvs_ctx_t *ctx, uint32_t target_level) {
    ctx->mrv_valid = 0;
    LevelMark *mark = &ctx->level_marks[target_level];
    TrailEntry *stop = mark->trail_top;
    TrailEntry *e    = ctx->trail_top;
    /* Learnt-clause watches on the literals a restored bound frees are
     * checked again at the next bound change. */
    ClauseDB *cdb = ctx->lcg ? &((LCGCtx *)ctx->lcg)->clause_db : NULL;
    if (cdb && !cdb->n_clauses) cdb = NULL;

    /* Walk the trail backward and undo each change */
    while (e != stop) {
        Variable *v = &ctx->vars[e->var_id];
        if (cdb && (e->kind == TRAIL_LB || e->kind == TRAIL_UB) &&
            e->value_size != TRAIL_VALUE_WIDE)   /* wide lits: item 3.1b */
            clause_db_unbound(cdb, v, e->var_id, e->kind == TRAIL_LB, e->old_value);

        switch ((TrailKind)e->kind) {
        case TRAIL_LB:
            if (VAR_IS_TIER0(v->flags)) {
                v->lo = (int32_t)e->old_value;
            } else if (VAR_IS_TIER1(v->flags)) {
                WideBounds64 *wb =
                    (WideBounds64 *)dvs_spool_ptr(&ctx->pool, v->holes_offset);
                wb->lo = e->old_value;
            } else {
                dvs_var_set_wide(ctx, v, 1, (const uint64_t *)(intptr_t)e->old_value);
            }
            break;

        case TRAIL_UB:
            if (VAR_IS_TIER0(v->flags)) {
                v->hi = (int32_t)e->old_value;
            } else if (VAR_IS_TIER1(v->flags)) {
                WideBounds64 *wb =
                    (WideBounds64 *)dvs_spool_ptr(&ctx->pool, v->holes_offset);
                wb->hi = e->old_value;
            } else {
                dvs_var_set_wide(ctx, v, 0, (const uint64_t *)(intptr_t)e->old_value);
            }
            break;

        case TRAIL_HOLE:
            /* Phase 6: restore removed value to the hole list */
            break;

        case TRAIL_BITS:
            ctx->kb[e->var_id] = (KbRec *)(intptr_t)e->old_value;
            break;
        }

        e = e->prev;
    }

    /* Clear ENTAILED on the propagators found entailed since the mark:
     * their entailment rested on bounds just restored. Propagators that
     * fired and returned PROP_ENTAILED during the backtracked levels were
     * dequeued, so the queue walk below does not reach them. One entailed
     * before the mark still holds, over the bounds the backtrack keeps.
     *
     * Exception: stale post-cp propagators left in watcher chains by
     * dvs_solver_restore (marked ENTAILED + their prop_refs[] slot NULL'd
     * but not detached from the chain) MUST stay ENTAILED. Their
     * underlying var ids may have been rolled back and re-bound to a
     * new variable in the post-pop scope; firing them again would
     * mis-propagate against the unrelated new var. Identify them by
     * the prop_refs[prop_id] != ref check: live props point back to
     * themselves through prop_refs; dead post-cp props don't. */
    for (EntailEntry *x = ctx->entail_top; x && x != mark->entail_top; x = x->prev) {
        Propagator *p = (Propagator *)dvs_spool_ptr(&ctx->pool, x->prop_ref);
        int is_live = 1;
        if (ctx->prop_refs && p->prop_id < ctx->n_prop_refs_capacity) {
            if (ctx->prop_refs[p->prop_id] != x->prop_ref) is_live = 0;
        }
        if (is_live) p->flags &= (uint8_t)~PROP_FLAG_ENTAILED;
    }
    ctx->entail_top = mark->entail_top;   /* records freed by the pop below */

    /* Recover all dynamic-stack memory from this level onward */
    dvs_stack_pop(ctx->dynamic, mark->stack_mark);

    /* Restore trail state */
    ctx->trail_top      = mark->trail_top;
    ctx->trail_count    = mark->trail_count;
    ctx->decision_level = target_level;

    /* Rebuild unassigned_mask from restored domains (skip VAR_AUX) */
    if (ctx->n_vars <= 64) {
        uint64_t mask = 0;
        for (uint32_t i = 0; i < ctx->n_vars; i++) {
            if (ctx->vars[i].flags & VAR_AUX) continue;
            if (var_lo64(ctx, &ctx->vars[i]) != var_hi64(ctx, &ctx->vars[i]))
                mask |= (1ULL << i);
        }
        ctx->unassigned_mask = mask;
    }

    /* Clear the propagation queue — any entries left from the conflicting
     * level are stale (they reference tightened domains that have been
     * restored).  Clear IN_QUEUE flags too so propagators can be re-woken. */
    /* Clear the propagation queue — any entries left from the conflicting
     * level are stale (they reference tightened domains that have been
     * restored).  Clear IN_QUEUE flags too so propagators can be re-woken. */
    for (uint32_t lvl = 0; lvl < 16; lvl++) {
        uint32_t ref = ctx->queue.heads[lvl];
        while (ref != EXPR_NULL) {
            Propagator *p = (Propagator *)dvs_spool_ptr(&ctx->pool, ref);
            uint32_t next = p->queue_next;
            p->flags &= (uint8_t)~PROP_FLAG_IN_QUEUE;
            p->flags &= (uint8_t)~PROP_FLAG_ENTAILED;
            p->queue_next = EXPR_NULL;
            ref = next;
        }
        ctx->queue.heads[lvl] = EXPR_NULL;
        ctx->queue.tails[lvl] = EXPR_NULL;
    }
    ctx->queue.non_empty_mask = 0;


}
