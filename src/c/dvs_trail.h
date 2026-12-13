#ifndef DVS_TRAIL_H
#define DVS_TRAIL_H

#include <stddef.h>
#include <stdint.h>
#include "dvs_stack.h"   /* dvs_stack_mark_t */

#ifdef __cplusplus
extern "C" {
#endif

/* forward declaration — dvs_ctx_t is defined in dvs_ctx.h */
typedef struct dvs_ctx_s dvs_ctx_t;

/* ------------------------------------------------------------------ */
/* TrailKind — what kind of domain change was recorded                 */
/* ------------------------------------------------------------------ */
typedef enum {
    TRAIL_LB   = 0,  /* lower bound tightened  */
    TRAIL_UB   = 1,  /* upper bound tightened  */
    TRAIL_HOLE = 2,  /* value removed from interior (hole) */
    TRAIL_BITS = 3,  /* known bits changed: old_value is the previous
                      * KbRec pointer (dvs_kb.h) */
} TrailKind;

/* ------------------------------------------------------------------ */
/* TrailValueSize — size of old_value stored in the entry             */
/* ------------------------------------------------------------------ */
typedef enum {
    TRAIL_VALUE_32   = 0,  /* old_value is a 32-bit quantity */
    TRAIL_VALUE_64   = 1,  /* old_value is a 64-bit quantity */
    TRAIL_VALUE_WIDE = 2,  /* tier-2 (>64-bit) variable: old_value is a
                            * pointer to the old bound's words */
} TrailValueSize;

/* ------------------------------------------------------------------ */
/* TrailEntry — singly-linked list node allocated in the dynamic stack */
/*                                                                     */
/* Entries are allocated newest-first; prev points toward older        */
/* entries.  Backtracking walks the chain from trail_top backward.     */
/* ------------------------------------------------------------------ */
/* TrailEntry.flags bits */
#define TRAIL_FLAG_FROM_CLAUSE 0x2u /* tightening came from a learnt
                                     * clause's unit propagation. When
                                     * set, prop_ref holds the clause
                                     * index (not a pool offset), and
                                     * the analyzer must resolve by
                                     * walking the clause's other
                                     * literals rather than calling a
                                     * propagator's explain callback.
                                     * Without this discriminator,
                                     * clause-prop entries would look
                                     * like decisions (prop_ref ==
                                     * EXPR_NULL) and the analyzer
                                     * would emit a 1-literal learnt
                                     * clause forcing a bound at
                                     * level 0 — over-strong and
                                     * potentially unsound. */

typedef struct TrailEntry {
    struct TrailEntry *prev;          /* 8: previous entry (or NULL)   */
    uint32_t           var_id;        /* 4: which variable changed     */
    uint8_t            kind;          /* 1: TrailKind                  */
    uint8_t            value_size;    /* 1: TrailValueSize             */
    uint16_t           decision_level;/* 2: level at time of recording */
    int64_t            old_value;     /* 8: old bound (LB or UB)       */
    uint32_t           prop_ref;      /* 4: pool offset of causing propagator
                                       *    EXPR_NULL = decision (no propagator) */
    uint32_t           flags;         /* 4: TRAIL_FLAG_* bits          */
} TrailEntry;                         /* 32 bytes                      */

/* EntailEntry — a propagator propagation found entailed, newest first,
 * allocated in the dynamic stack beside the trail entries. A backtrack
 * clears PROP_FLAG_ENTAILED on the entries newer than the level's mark:
 * an entailment found before the mark rests on bounds the backtrack
 * keeps. */
typedef struct EntailEntry {
    struct EntailEntry *prev;
    uint32_t            prop_ref;
} EntailEntry;

/* ------------------------------------------------------------------ */
/* LevelMark — checkpoint recorded at each decision push              */
/* ------------------------------------------------------------------ */
typedef struct {
    dvs_stack_mark_t   stack_mark;   /* dynamic-stack checkpoint       */
    TrailEntry        *trail_top;    /* trail_top at time of push      */
    uint64_t           trail_count;  /* trail_count at time of push    */
    EntailEntry       *entail_top;   /* entail_top at time of push     */
    /* Phase B.1 step 5 (plumbing slice): SAT clause-arena position at
     * the time of the push, expressed in `ward` units (see
     * dvs_sat_arena_mark_t). Zero today — no dvs_ctx_t→dvs_sat handle
     * exists; the field is populated when step 6 wires the bbsolver
     * to re-use a kissat instance across check-sat. The matching
     * "rewind kissat arena to this mark on restore" is intentionally
     * not implemented — sound rewind requires the deep kissat
     * refactor (invalidate watches/occurrences). */
    size_t             sat_arena_top;
} LevelMark;

/* ------------------------------------------------------------------ */
/* Public API                                                          */
/* ------------------------------------------------------------------ */

/**
 * Record a known-bits change on `var_id` (ctx->kb[var_id] := rec, whose
 * prev is the old record). -1 if the dynamic stack is full.
 */
struct KbRec;
int trail_record_bits(dvs_ctx_t *ctx, uint32_t var_id, struct KbRec *rec);

/**
 * Record a decision-level push.
 *
 * Must be called before making any propagation changes at the new level.
 * Saves the current dynamic-stack position and trail_top into
 * ctx->level_marks[ctx->decision_level], then increments decision_level.
 */
void trail_push_level(dvs_ctx_t *ctx);

/**
 * Record (and apply) a lower-bound tightening on `var_id`.
 *
 * Saves the current lower bound, applies `new_lb`, and pushes a trail entry.
 *
 * @return 0 on success, -1 if the dynamic stack is full or tier-2 (unsupported).
 */
int trail_record_lb(dvs_ctx_t *ctx, uint32_t var_id, int64_t new_lb);

/**
 * Record (and apply) an upper-bound tightening on `var_id`.
 */
int trail_record_ub(dvs_ctx_t *ctx, uint32_t var_id, int64_t new_ub);

/**
 * Record (and apply) a bound tightening on a tier-2 (> 64-bit) variable.
 * `new_val` is a width-bit pattern of ceil(width/64) words (see dvs_wide.h).
 * The entry has value_size TRAIL_VALUE_WIDE and old_value points at a copy
 * of the old bound's words, allocated in the dynamic stack just after the
 * entry, so the backtrack that drops the entry frees it too.
 *
 * @return 0, or -1 if the dynamic stack is full or the variable is not tier-2.
 */
int trail_record_lb_wide(dvs_ctx_t *ctx, uint32_t var_id, const uint64_t *new_val);
int trail_record_ub_wide(dvs_ctx_t *ctx, uint32_t var_id, const uint64_t *new_val);

/**
 * Record (and mark) a value removal (hole) on `var_id`.
 *
 * Phase 5: records the trail entry; hole restoration is a no-op until
 * Phase 6 implements the hole list.
 *
 * @return 0 on success, -1 on allocation failure.
 */
int trail_record_hole(dvs_ctx_t *ctx, uint32_t var_id, int64_t removed_val);

/**
 * Mark propagator `prop_ref` entailed (PROP_FLAG_ENTAILED) and record it
 * for the backtrack that undoes the bounds it was judged on. Leaves the
 * flag clear when the dynamic stack is full: the propagator then fires
 * again, which costs time, not soundness.
 */
void trail_mark_entailed(dvs_ctx_t *ctx, uint32_t prop_ref);

/**
 * Backtrack to `target_level`.
 *
 * Undoes all trail entries recorded after the push at `target_level`,
 * then pops the dynamic stack to recover trail memory.
 * Sets ctx->decision_level = target_level.
 *
 * Requires target_level <= ctx->decision_level.
 */
void trail_backtrack(dvs_ctx_t *ctx, uint32_t target_level);

#ifdef __cplusplus
}
#endif

#endif /* DVS_TRAIL_H */
