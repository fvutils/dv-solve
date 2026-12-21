#include <string.h>
#include "dvs_relate.h"
#include "dvs_ctx.h"
#include "dvs_search.h"
#include "dvs_oracle_hooks.h"
#include "dvs_lcg.h"
#include "dvs_propagator.h"
#include "dvs_trail.h"
#include "dvs_engine.h"

/* ------------------------------------------------------------------ */
/* dvs_solver_checkpoint -- save solver state                              */
/* ------------------------------------------------------------------ */

static int _solver_checkpoint(dvs_ctx_t *ctx);

int dvs_solver_checkpoint(dvs_ctx_t *ctx) {
    /* Only CDCL serves this (dvs_engine.h). */
    if (dvs_engine_need_cdcl(ctx) != 0) return -1;
    int cp = _solver_checkpoint(ctx);
    if (ctx->oracle) dvs_oracle_on_checkpoint(ctx, cp);
    return cp;
}

/* Room for one more checkpoint: its mark, the level it holds, and a full
 * search (MAX_DECISION_DEPTH) above that. A fixed pool cannot grow. */
static int _checkpoint_room(dvs_ctx_t *ctx) {
    uint32_t n = ctx->n_checkpoints;
    if (n >= DVS_MAX_CHECKPOINTS) return -1;
    if (n == ctx->checkpoints_cap) {
        if (!ctx->pool.alloc) return -1;
        uint32_t cap = n ? 2u * n : 8u;
        if (cap > DVS_MAX_CHECKPOINTS) cap = DVS_MAX_CHECKPOINTS;
        CheckpointMark *c = (CheckpointMark *)dvs_ctx_resize(ctx, ctx->checkpoints,
            (size_t)n * sizeof(CheckpointMark), (size_t)cap * sizeof(CheckpointMark));
        if (!c) return -1;
        ctx->checkpoints = c;
        ctx->checkpoints_cap = cap;
    }
    uint32_t need = ctx->decision_level + 1u + MAX_DECISION_DEPTH;
    if (need > ctx->level_cap && dvs_ctx_reserve_levels(ctx, need) != 0
            && ctx->decision_level + 1u >= ctx->level_cap)
        return -1;
    return 0;
}

static int _solver_checkpoint(dvs_ctx_t *ctx) {
    dvs_search_discard(ctx);
    if (_checkpoint_room(ctx) != 0) return -1;

    uint32_t cp = ctx->n_checkpoints++;
    CheckpointMark *m = &ctx->checkpoints[cp];

    m->decision_level = ctx->decision_level;
    m->n_vars_at_cp   = ctx->n_vars;
    m->n_props_at_cp  = ctx->n_props;
    m->n_clauses_at_cp = ctx->lcg ? ((LCGCtx *)ctx->lcg)->clause_db.n_clauses : 0;
    m->lcg_pristine   = ctx->lcg ? (uint8_t)lcg_is_pristine((LCGCtx *)ctx->lcg) : 1;
    m->trail_top      = ctx->trail_top;
    m->trail_count    = ctx->trail_count;
    m->entail_top     = ctx->entail_top;
    /* Phase B.1 step 5 (plumbing slice): SAT-arena top is zero today —
     * dvs_ctx_t does not hold a dvs_sat handle yet. The future step 6
     * wiring will set this to `dvs_sat_arena_save_mark(ctx->sat)`. The
     * matching rewind on dvs_solver_restore is deferred to the deep kissat
     * refactor (see dvs_trail.h:LevelMark for the full note). */
    m->sat_arena_top  = 0;
    m->pool_mark        = dvs_spool_mark(&ctx->pool);
    m->initial_vars     = ctx->initial_vars;
    m->initial_n_vars   = ctx->initial_n_vars;
    m->initial_vars_cap = ctx->initial_vars_cap;
    m->assumption_var_ids     = ctx->assumption_var_ids;
    m->assumption_priorities  = ctx->assumption_priorities;
    m->assumption_active      = ctx->assumption_active;
    m->assumption_active0     = ctx->n_assumptions ? ctx->assumption_active[0] : 0;
    m->assumption_active_saved = EXPR_NULL;
    m->n_assumptions          = ctx->n_assumptions;
    m->n_rels_at_cp           = ctx->n_rels;
    m->relprop_at_cp          = ctx->relprop_ref;
    if (DVS_SOFT_WORDS(ctx->n_assumptions) > 1) {
        /* A solve in the scope changes the active set in place: copy it,
         * after pool_mark, so the restore frees the copy. */
        uint32_t bytes = DVS_SOFT_WORDS(ctx->n_assumptions) * (uint32_t)sizeof(uint64_t);
        uint32_t ref = dvs_spool_alloc(&ctx->pool, bytes, (uint32_t)_Alignof(uint64_t));
        if (ref == EXPR_NULL) {
            dvs_spool_release(&ctx->pool, m->pool_mark);
            ctx->n_checkpoints = cp;
            return -1;
        }
        memcpy(dvs_spool_ptr(&ctx->pool, ref), ctx->assumption_active, bytes);
        m->assumption_active_saved = ref;
    }

    if (ctx->dynamic)
        m->stack_mark = dvs_stack_push(ctx->dynamic);

    /* Push a trail level to isolate subsequent domain changes */
    trail_push_level(ctx);

    return (int)cp;
}

/* ------------------------------------------------------------------ */
/* Pool rewind on restore                                              */
/* ------------------------------------------------------------------ */

/* The next propagator after `p` on var_id's watcher chain. Watches are
 * pushed at the head of the chain, so the first slot naming var_id holds
 * the link (as in _wake_var). */
static uint32_t _watch_next(const Propagator *p, uint32_t var_id) {
    if (p->flags & PROP_FLAG_WIDE_WATCH) {
        const uint32_t *nv_ptr = (const uint32_t *)((const char *)p + sizeof(Propagator));
        uint32_t nv = nv_ptr[0], cap = nv_ptr[1];
        const uint32_t *vids = nv_ptr + 2, *wnexts = vids + cap;
        for (uint32_t i = 0; i < nv; i++)
            if (vids[i] == var_id) return wnexts[i];
    } else {
        const PropWatchSect *ws =
            (const PropWatchSect *)((const char *)p + sizeof(Propagator));
        for (uint32_t i = 0; i < ws->n_watches; i++)
            if (ws->var_ids[i] == var_id) return ws->next_watchers[i];
    }
    return EXPR_NULL;
}

typedef struct { uint32_t var; int64_t value; } _HoleCarry;

/* Free the pool memory the scope of checkpoint `m` allocated. Called at the
 * end of the restore, when the scope's propagators are already out of
 * prop_refs and its variables are gone (n_vars rolled back from n_vars_was).
 *
 * Everything at or above offset `first` dies, so every reference into it
 * from what survives is dropped first:
 *   - watcher chains: the scope's propagators were pushed at the head of
 *     each chain after the checkpoint, so they form a prefix of it;
 *   - hole lists: an exclusion made in the scope outlives the restore
 *     (dvs_solver_exclude_value lasts across resets), so its value is
 *     carried over and re-inserted after the rewind;
 *   - the reset snapshot returns to what it was at the checkpoint;
 *   - the scope's variables' chains and hole lists are cleared.
 * Never frees below pool_floor, the end of compile. */
static void _rewind_pool(dvs_ctx_t *ctx, const CheckpointMark *m,
                         uint32_t n_vars_was) {
    dvs_spool_mark_t mark = m->pool_mark;
    if (mark.top < ctx->pool_floor.top) {
        mark          = ctx->pool_floor;
        mark.overflow = ctx->pool.overflow;
    }
    uint32_t first = dvs_spool_mark_offset(mark);
    uint32_t n_keep = m->n_vars_at_cp;
    if (n_vars_was > ctx->n_vars_capacity) n_vars_was = ctx->n_vars_capacity;

    if (ctx->watcher_heads) {
        for (uint32_t v = 0; v < n_keep; v++) {
            uint32_t ref = ctx->watcher_heads[v];
            while (ref != EXPR_NULL && ref >= first)
                ref = _watch_next((const Propagator *)dvs_spool_ptr(&ctx->pool, ref), v);
            ctx->watcher_heads[v] = ref;
        }
        for (uint32_t v = n_keep; v < n_vars_was; v++)
            ctx->watcher_heads[v] = EXPR_NULL;
    }

    /* A distribution an add in the scope set lives in the freed memory (an
     * add only fills an empty slot, so the slot was empty before). */
    if (ctx->dist_offsets) {
        for (uint32_t v = 0; v < n_keep; v++)
            if (ctx->dist_offsets[v] != 0 && ctx->dist_offsets[v] >= first)
                ctx->dist_offsets[v] = 0;
        for (uint32_t v = n_keep; v < n_vars_was; v++)
            ctx->dist_offsets[v] = 0;
    }

    _HoleCarry *carry = NULL;
    uint32_t n_carry = 0, carry_cap = 0;
    if (ctx->var_holes_head) {
        for (uint32_t v = 0; v < n_keep; v++) {
            HoleEntry *prev = NULL;
            for (HoleEntry *he = dvs_hole_first(ctx, v), *next; he; he = next) {
                next = he->next;
                if (he->self < first) { prev = he; continue; }
                if (n_carry == carry_cap) {
                    uint32_t cap = carry_cap ? 2 * carry_cap : 16;
                    _HoleCarry *nc = (_HoleCarry *)DVS_RESIZE(
                        ctx->alloc, carry, carry_cap * sizeof *carry, cap * sizeof *carry);
                    if (!nc) {
                        /* Out of memory: keep the scope's pool memory
                         * rather than lose an exclusion. */
                        if (carry) DVS_RELEASE(ctx->alloc, carry, carry_cap * sizeof *carry);
                        return;
                    }
                    carry = nc; carry_cap = cap;
                }
                carry[n_carry].var   = v;
                carry[n_carry].value = he->value;
                n_carry++;
                if (prev) prev->next = next;            /* unlink he */
                else ctx->var_holes_head[v] = next ? next->self : 0;
            }
        }
        for (uint32_t v = n_keep; v < n_vars_was; v++)
            ctx->var_holes_head[v] = 0;
    }

    ctx->initial_vars     = m->initial_vars;
    ctx->initial_n_vars   = m->initial_n_vars;
    ctx->initial_vars_cap = m->initial_vars_cap;
    if (ctx->current_prop_ref != EXPR_NULL && ctx->current_prop_ref >= first)
        ctx->current_prop_ref = EXPR_NULL;
    if (ctx->conflict_prop_ref != EXPR_NULL && ctx->conflict_prop_ref >= first)
        ctx->conflict_prop_ref = EXPR_NULL;

    dvs_spool_release(&ctx->pool, mark);

    /* The rewind freed at least as much as the carried holes held. */
    for (uint32_t i = 0; i < n_carry; i++)
        dvs_search_insert_hole(ctx, carry[i].var, carry[i].value);
    if (carry) DVS_RELEASE(ctx->alloc, carry, carry_cap * sizeof *carry);
}

/* ------------------------------------------------------------------ */
/* dvs_solver_restore -- restore solver state to checkpoint               */
/* ------------------------------------------------------------------ */

static void _solver_restore(dvs_ctx_t *ctx, uint32_t cp);

void dvs_solver_restore(dvs_ctx_t *ctx, uint32_t cp) {
    int valid = cp < ctx->n_checkpoints;
    _solver_restore(ctx, cp);
    dvs_grp_trim(ctx);
    if (valid && ctx->oracle) dvs_oracle_on_restore(ctx, cp);
}

static void _solver_restore(dvs_ctx_t *ctx, uint32_t cp) {
    if (cp >= ctx->n_checkpoints) return;
    ctx->search_sealed = 0;            /* the backtrack below undoes it */
    ctx->restore_gen++;                /* propagators go: see _enum_covers */

    CheckpointMark *m = &ctx->checkpoints[cp];
    uint32_t n_vars_was = ctx->n_vars;
    dvs_relate_truncate(ctx, m->n_rels_at_cp, m->n_vars_at_cp);
    ctx->relprop_ref = m->relprop_at_cp;

    /* Bounds the scope established after this checkpoint go with it. */
    {
        uint32_t k = 0;
        for (uint32_t i = 0; i < ctx->n_scope_log; i++) {
            if (ctx->scope_log_depth[i] <= cp) {
                ctx->scope_log_var[k]   = ctx->scope_log_var[i];
                ctx->scope_log_bound[k] = ctx->scope_log_bound[i];
                ctx->scope_log_depth[k] = ctx->scope_log_depth[i];
                ctx->scope_log_is_lb[k] = ctx->scope_log_is_lb[i];
                k++;
            }
        }
        ctx->n_scope_log = k;
    }

    /* trail_backtrack walks ctx->trail_top backward, stopping when it
     * reaches ctx->level_marks[target_level].trail_top. A solve seals the
     * level it starts at as its root (dvs_search.c, ctx->search_base) and
     * overwrites that level's mark with the trail state at its start, and
     * a dvs_solver_reset() in the scope re-opens the checkpoint's level.
     * Either can leave level_marks[m->decision_level] pointing past this
     * checkpoint, so that trail_backtrack would stop there instead of
     * walking all the way back to m->trail_top. Restore the mark from the
     * saved checkpoint values so the backtrack undoes every trail entry
     * recorded after dvs_solver_checkpoint(). */
    ctx->level_marks[m->decision_level].trail_top   = m->trail_top;
    ctx->level_marks[m->decision_level].trail_count = m->trail_count;
    ctx->level_marks[m->decision_level].entail_top  = m->entail_top;
    /* The stack mark too: the seal's push stands past every trail entry
     * made between the checkpoint and the solve (its pins, its initial
     * propagation), so popping to it kept their blocks. A context reused
     * by checkpoint/pin/solve/restore then grew with every solve. */
    if (ctx->dynamic)
        ctx->level_marks[m->decision_level].stack_mark = m->stack_mark;

    /* Backtrack trail to undo all domain changes since checkpoint */
    trail_backtrack(ctx, m->decision_level);

    /* Remove propagators added after checkpoint. NULL'ing the
     * prop_refs[] slot is enough — watcher chains may still point
     * at the (now-dead) propagator memory, but neither _wake_var nor
     * dvs_solver_propagate iterate prop_refs slots that are NULL.
     * Marking ENTAILED alone wasn't sufficient: dvs_solver_reset()
     * clears the ENTAILED bit on every slot in prop_refs, which
     * silently re-activated post-checkpoint props after a pop +
     * subsequent check-sat. The new vars at reused IDs would then
     * be constrained by stale propagators from the popped scope
     * and search returned spurious unsat. */
    if (ctx->prop_refs) {
        uint32_t lim = ctx->n_props < ctx->n_prop_refs_capacity
                       ? ctx->n_props : ctx->n_prop_refs_capacity;
        for (uint32_t i = m->n_props_at_cp; i < lim; i++) {
            uint32_t pref = ctx->prop_refs[i];
            if (pref != EXPR_NULL) {
                Propagator *p = (Propagator *)dvs_spool_ptr(&ctx->pool, pref);
                /* Mark entailed too in case the watcher chain still
                 * iterates the propagator before its slot is checked.
                 * trail_backtrack's watcher-chain walk skips clearing
                 * ENTAILED on dead props (prop_refs[prop_id] != ref),
                 * so this bit is durable across subsequent backtracks. */
                p->flags |= PROP_FLAG_ENTAILED;
                ctx->prop_refs[i] = EXPR_NULL;
            }
        }
    }
    /* Roll back n_props as well so future allocations get fresh
     * slots rather than colliding with the dead entries. */
    ctx->n_props = m->n_props_at_cp;
    while (ctx->n_mod_links && ctx->mod_links[ctx->n_mod_links - 1].prop >= ctx->n_props)
        ctx->n_mod_links--;
    while (ctx->n_mul_links && ctx->mul_links[ctx->n_mul_links - 1].prop >= ctx->n_props)
        ctx->n_mul_links--;
    while (ctx->n_slice_memo && ctx->slice_memo[ctx->n_slice_memo - 1].prop >= ctx->n_props)
        ctx->n_slice_memo--;
    while (ctx->n_in_sets && ctx->in_sets[ctx->n_in_sets - 1].prop >= ctx->n_props)
        ctx->n_in_sets--;

    /* Restore variable count */
    ctx->n_vars = m->n_vars_at_cp;
    while (ctx->n_ext_memo && ctx->ext_memo[ctx->n_ext_memo - 1].r >= ctx->n_vars)
        ctx->n_ext_memo--;

    /* The backtrack above rebuilt unassigned_mask over the scope's
     * variables too; the search would decide on one of them, gone now. */
    if (ctx->n_vars <= 64) {
        uint64_t mask = 0;
        for (uint32_t i = 0; i < ctx->n_vars; i++) {
            if (ctx->vars[i].flags & VAR_AUX) continue;
            if (var_lo64(ctx, &ctx->vars[i]) != var_hi64(ctx, &ctx->vars[i]))
                mask |= (1ULL << i);
        }
        ctx->unassigned_mask = mask;
    }

    /* Drop learnt clauses added between checkpoint and now. Their
     * literals reference var IDs that may be reused for fresh aux
     * vars in the post-pop scope — keeping the clauses around would
     * mis-interpret them against the new vars and produce spurious
     * unsat results. Set to NULL (the arena memory stays; clause_db
     * scans skip NULL entries).
     *
     * When the LCG had learnt nothing at the checkpoint -- the
     * checkpoint/pin/solve/restore pattern, checkpointing a freshly
     * compiled context -- restore it to exactly that: lcg_reset also
     * clears the watch lists, the arena and the VSIDS activity. Leaving
     * those made the next solve on the context pick decisions by the
     * previous solve's activity (a reused context then answered
     * differently from a fresh one), and the arena, never reclaimed,
     * filled after enough solves and silently stopped learning. */
    if (ctx->lcg && m->lcg_pristine) {
        lcg_reset((LCGCtx *)ctx->lcg);
    } else if (ctx->lcg) {
        ClauseDB *db = &((LCGCtx *)ctx->lcg)->clause_db;
        for (uint32_t i = m->n_clauses_at_cp; i < db->n_clauses; i++) {
            db->clauses[i] = NULL;
        }
        db->n_clauses = m->n_clauses_at_cp;
    }

    /* Pop this and all later checkpoints */
    ctx->n_checkpoints = cp;

    /* Clear entailed flag on pre-checkpoint propagators and re-enqueue.
     * During solving, propagators may have been marked ENTAILED; this
     * flag must be cleared so they fire again after domain restoration. */
    ctx->queue.non_empty_mask = 0;
    for (int i = 0; i < 16; i++) {
        ctx->queue.heads[i] = EXPR_NULL;
        ctx->queue.tails[i] = EXPR_NULL;
    }
    if (ctx->prop_refs) {
        uint32_t lim = m->n_props_at_cp < ctx->n_prop_refs_capacity
                       ? m->n_props_at_cp : ctx->n_prop_refs_capacity;
        for (uint32_t i = 0; i < lim; i++) {
            uint32_t pref = ctx->prop_refs[i];
            if (pref != EXPR_NULL) {
                Propagator *p = (Propagator *)dvs_spool_ptr(&ctx->pool, pref);
                p->flags &= (uint8_t)~(PROP_FLAG_ENTAILED | PROP_FLAG_IN_QUEUE);
                prop_enqueue(ctx, pref);
            }
        }
    }

    /* The soft constraints an add in the scope appended go with it. */
    ctx->assumption_var_ids     = m->assumption_var_ids;
    ctx->assumption_priorities  = m->assumption_priorities;
    ctx->assumption_active      = m->assumption_active;
    ctx->n_assumptions          = m->n_assumptions;
    if (m->assumption_active_saved != EXPR_NULL)
        memcpy(ctx->assumption_active,
               dvs_spool_ptr(&ctx->pool, m->assumption_active_saved),
               DVS_SOFT_WORDS(m->n_assumptions) * sizeof(uint64_t));
    else if (m->n_assumptions)
        ctx->assumption_active[0] = m->assumption_active0;

    _rewind_pool(ctx, m, n_vars_was);
}
