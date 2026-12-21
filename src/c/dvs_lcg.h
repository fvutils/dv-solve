#ifndef DVS_LCG_H
#define DVS_LCG_H

/*
 * Lazy Clause Generation (LCG) for zuspec-solver.
 *
 * Maps integer variable domain changes to Boolean literals and supports
 * conflict-driven clause learning (CDCL) with 1UIP analysis.
 *
 * Literal encoding:
 *   A literal encodes "x >= v" or "x <= v" for integer variable x.
 *   Literal = (var_id << 2) | (is_ub << 1) | sign
 *     var_id: the integer variable
 *     is_ub:  0 = lower-bound literal (x >= v), 1 = upper-bound literal (x <= v)
 *     sign:   0 = positive, 1 = negated
 *
 *   Positive literal (x >= v): true when var_lo(x) >= v
 *   Negated literal !(x >= v): true when var_hi(x) < v, i.e., x <= v-1
 *
 * Simplified encoding for this implementation:
 *   We use a compact representation where a literal is a (var_id, bound_kind, value)
 *   triple stored as a 16-byte struct. Clauses are arrays of literals.
 */

#include <stdint.h>
#include "dvs_alloc.h"
#include "dvs_spool.h"
#include "dvs_propagator.h"  /* PropResult */

#ifdef __cplusplus
extern "C" {
#endif

typedef struct dvs_ctx_s dvs_ctx_t;

#ifndef DVS_UNLIKELY
#if defined(__GNUC__)
#define DVS_UNLIKELY(x) __builtin_expect(!!(x), 0)
#else
#define DVS_UNLIKELY(x) (x)
#endif
#endif
typedef struct Propagator Propagator;

/* ================================================================== */
/* Literal: an integer bound assertion                                 */
/* ================================================================== */

typedef struct {
    uint32_t var_id;    /* integer variable ID */
    uint8_t  is_lb;     /* 1 = x >= bound, 0 = x <= bound */
    uint8_t  lflags;    /* LIT_*; 0 for every narrow literal */
    uint8_t  _pad[2];
    int64_t  bound;     /* bound value (Phase 4: widened from int32), or
                         * with LIT_WIDE a word offset into ctx->wlit */
} Literal;              /* 16 bytes */

/* A wide literal (tier-2 variable, > 64 bits): `bound` is the offset of the
 * bound's ceil(width/64) words in ctx->wlit (dvs_wide_lit). */
#define LIT_WIDE    0x1u
/* Strict: x > bound (is_lb) or x < bound (!is_lb). Only wide literals use
 * it, so negating one needs no arithmetic on the bound words. */
#define LIT_STRICT  0x2u

/* A literal is true under the current domains iff:
 *   is_lb && var_lo(x) >= bound, or
 *  !is_lb && var_hi(x) <= bound
 * A literal is false iff:
 *   is_lb && var_hi(x) < bound, or
 *  !is_lb && var_lo(x) > bound
 */
static inline int literal_is_true(const dvs_ctx_t *ctx, Literal lit);
static inline int literal_is_false(const dvs_ctx_t *ctx, Literal lit);

/* Negate a literal: (x >= v) becomes (x <= v-1), (x <= v) becomes (x >= v+1) */
static inline Literal literal_negate(Literal lit) {
    Literal neg;
    neg.var_id = lit.var_id;
    neg.is_lb  = !lit.is_lb;
    neg._pad[0] = neg._pad[1] = neg.lflags = 0;
    if (lit.lflags & LIT_WIDE) {
        /* (x >= b) -> (x < b), (x > b) -> (x <= b): same words. */
        neg.lflags = (uint8_t)(lit.lflags ^ LIT_STRICT);
        neg.bound  = lit.bound;
        return neg;
    }
    neg.bound  = lit.is_lb ? lit.bound - 1 : lit.bound + 1;
    return neg;
}

/* ================================================================== */
/* Clause: disjunction of literals                                     */
/* ================================================================== */

typedef struct {
    uint32_t n_lits;    /* number of literals */
    uint32_t lbd;       /* literal block distance (for clause quality) */
    uint32_t last_used; /* ClauseDB.epoch it was learnt, or last propagated
                         * or conflicted, in (see lcg_retain_used) */
    uint32_t _pad;      /* keeps the literals 8-byte aligned */
    /* Literal lits[n_lits] follow immediately */
} Clause;

/* ================================================================== */
/* ClauseDB: clause database with 2-watched literal scheme             */
/* ================================================================== */

#define CLAUSE_DB_INIT_CAP  4096u
#define MAX_CLAUSE_LITS     64u

/* A clause watching one bound literal. `key` is the literal's bound mapped
 * so that the literals a bound change makes false sort first (watch_mask). */
typedef struct {
    uint64_t key;
    uint32_t clause_idx;
} WatchEntry;

/* The watches on one variable's `x >= b` (or `x <= b`) literals, sorted by
 * key in e[0, n_sorted). Entries past n_sorted were added without a context
 * and hold the raw bound until the next check sorts them in. Every watch
 * with key < `done` has been checked since its literal became false; a
 * backtrack that frees literals lowers `done` (clause_db_unbound). */
typedef struct {
    WatchEntry *e;
    uint32_t    n, cap, n_sorted;
    uint64_t    done;
} WatchList;

/* A watch moved during a check, inserted once the check is over. */
typedef struct {
    Literal  lit;
    uint32_t clause_idx;
} WatchMove;

typedef struct {
    /* Clause storage: array of pointers to variable-length Clause structs */
    Clause  **clauses;
    uint32_t  n_clauses;
    uint32_t  clauses_cap;

    /* Per-variable watch lists: watch_lb[v] holds the watched `v >= b`
     * literals (made false by an upper-bound fall), watch_ub[v] the
     * `v <= b` ones (made false by a lower-bound rise). */
    WatchList   *watch_lb;
    WatchList   *watch_ub;
    uint32_t     n_watch_vars;
    WatchMove   *mv;         /* scratch for the watches one check moves */
    uint32_t     mv_cap;
    /* A clause notification is running: a tightening it makes does not start
     * another (clause_notify_lb / _ub) but is queued in `pend` and checked
     * when the running one finishes. Per database, not per process. */
    uint8_t      in_notify;
    uint8_t      pend_over;  /* the queue overflowed: rescan every clause */
    uint32_t    *pend;       /* queued events: var_id*2 + (1 = ub event)   */
    uint32_t     n_pend;
    uint32_t     pend_cap;
    /* The per-variable arrays above (watch_lb, watch_ub, pend) and the
     * watch lists come from here, so they grow with the context
     * (lcg_reserve_vars). */
    dvs_alloc_t *alloc;

    /* Allocation arena for clauses and watch entries. Clauses and watch
     * entries are held by pointer, so it grows in segments that never move
     * (dvs_spool_t); lcg_reset empties it back to arena_empty. */
    dvs_spool_t      arena;
    dvs_spool_mark_t arena_empty;

    /* Statistics */
    uint64_t  n_propagations;
    uint64_t  n_conflicts;

    uint32_t  epoch;         /* advanced by each lcg_retain_used */
} ClauseDB;

/** Initialize a clause database.
 *  @param n_vars  Number of integer variables (for watch list sizing). */
int clause_db_init(ClauseDB *db, uint32_t n_vars);
/** clause_db_init, with the per-variable arrays from `alloc`. */
int clause_db_init_alloc(ClauseDB *db, uint32_t n_vars, dvs_alloc_t *alloc);

/** Destroy the clause database and free all memory. */
void clause_db_destroy(ClauseDB *db);

/** Add a learned clause. Returns clause index, or UINT32_MAX on failure.
 *  The clause is copied into the arena. */
uint32_t clause_db_add(ClauseDB *db, uint32_t n_lits, const Literal *lits,
                        uint32_t lbd);

/** clause_db_add for a clause learnt under the current bounds: first moves
 *  the literals to watch to lits[0] and lits[1] (two that are not false,
 *  else the one made false last). */
uint32_t clause_db_add_watched(ClauseDB *db, const dvs_ctx_t *ctx, uint32_t n_lits,
                               Literal *lits, uint32_t lbd);

/** Watch `lit` for clause `ci`: sorted into its list with a context, else
 *  appended for the next check to sort in. Returns -1 out of memory. */
int clause_db_watch(ClauseDB *db, const dvs_ctx_t *ctx, Literal lit, uint32_t ci);

/** Choose every clause's watched literals again under the current bounds:
 *  clauses kept from an earlier solve (lcg_retain_used, a handle restore)
 *  were watched under other bounds. Returns how many clauses have fewer
 *  than two non-false literals (unit or false now: clause_propagate them). */
int clause_db_rewatch(ClauseDB *db, const dvs_ctx_t *ctx);

/** Remove clauses with LBD > threshold (garbage collection). */
void clause_db_gc(ClauseDB *db, uint32_t lbd_threshold);

/* ================================================================== */
/* Explanation callback                                                */
/*                                                                     */
/* Each propagator that supports LCG must provide an explain callback. */
/* Given a trail entry, it produces a set of literals that imply the   */
/* bound change recorded in the entry.                                 */
/*                                                                     */
/* The explanation is: if all literals in the clause are true, then    */
/* the bound change must hold.  Formally:                             */
/*   (lit1 AND lit2 AND ... AND litN) => (var_id >= new_bound)        */
/* which is equivalent to the clause:                                  */
/*   NOT(lit1) OR NOT(lit2) OR ... OR NOT(litN) OR (var_id >= new_bound) */
/* ================================================================== */

/* Maximum number of literals in a single explanation */
#define MAX_EXPLAIN_LITS 32u

typedef struct Explanation {
    uint32_t n_lits;
    Literal  lits[MAX_EXPLAIN_LITS];
} Explanation;

/**
 * Explanation callback type.
 *
 * @param self       The propagator being asked to explain.
 * @param ctx        Solver context.
 * @param var_id     Variable whose bound was tightened.
 * @param is_lb      1 if explaining a lower-bound tighten, 0 for upper-bound.
 * @param new_bound  The bound value that was inferred.
 * @param out        Output: the literals that imply this bound change.
 * @return 0 on success, -1 if the propagator cannot explain.
 */
typedef int (*ExplainFunc)(Propagator *self, dvs_ctx_t *ctx,
                            uint32_t var_id, uint8_t is_lb,
                            int64_t new_bound, Explanation *out);

/* ================================================================== */
/* VSIDS: Variable State Independent Decaying Sum                     */
/* ================================================================== */

typedef struct {
    double  *activity;    /* per-variable activity score (from alloc) */
    dvs_alloc_t *alloc;
    uint32_t n_vars;
    double   var_inc;     /* current increment (grows with decay) */
    double   var_decay;   /* decay factor (e.g. 0.95) */
    /* The decision scan's candidates: the non-aux variables below cand_lim,
     * in index order (vsids_cand), for the problem as it was at
     * (cand_epoch, cand_nv, cand_rgen). */
    uint32_t *cand;
    uint32_t  n_cand, cand_cap, cand_lim, cand_nv, cand_epoch, cand_rgen;
    uint8_t   cand_ok;
} VSIDS;

int  vsids_init(VSIDS *vs, uint32_t n_vars);
struct dvs_ctx_s;
/* The non-aux variables below `lim` in index order (built when the problem
 * changed), or NULL when out of memory. */
const uint32_t *vsids_cand(VSIDS *vs, const struct dvs_ctx_s *ctx, uint32_t lim,
                           uint32_t *n);
void vsids_destroy(VSIDS *vs);
void vsids_bump(VSIDS *vs, uint32_t var_id);
void vsids_decay(VSIDS *vs);
uint32_t vsids_pick(const VSIDS *vs, const dvs_ctx_t *ctx);

/* ================================================================== */
/* LCG context: aggregates clause DB, VSIDS, and conflict analysis    */
/* ================================================================== */

typedef struct {
    ClauseDB  clause_db;
    VSIDS     vsids;
    int       enabled;       /* 1 if LCG is active */

    /* Conflict analysis working storage */
    uint8_t  *seen;          /* per-variable: seen during analysis */
    Literal  *seen_lit;      /* the explanation literal for each seen variable */
    uint32_t *body_pos;      /* per (var, kind): 1 + index of its clause-body literal, or 0 */
    /* Index of the above-root bound tightenings, rebuilt per analysis:
     * bucket (var, kind) holds its trail entries oldest first, in
     * mk_ent[mk_start[slot] .. mk_start[slot + 1]). See _lit_maker. */
    struct TrailEntry **mk_ent;
    uint32_t  mk_cap;
    uint32_t *mk_start;      /* 2 * n_vars + 1 bucket offsets */
    uint32_t *mk_cur;        /* 2 * n_vars bucket ends (see _mk_index) */
    uint32_t *mk_touch;      /* the n_touch slots with a non-empty bucket */
    uint32_t  n_touch;
    struct TrailEntry *mk_root; /* newest level-0 trail entry (or NULL) */
    uint8_t   mk_live;       /* the index is of the analysis running now */
    /* Bounds temporarily rewound during analysis (see _rewind_before), to
     * be restored before it returns. One block: val[cap], var[cap],
     * kind[cap]. */
    uint32_t *undo_var;
    uint8_t  *undo_kind;
    int64_t  *undo_val;
    uint32_t  n_undo, undo_cap;
    Literal  *learnt_buf;    /* buffer for building learnt clause  */
    uint32_t  learnt_cap;

    /* Statistics */
    uint64_t  n_learnt;
    uint64_t  n_analyses;
} LCGCtx;

int  lcg_init(LCGCtx *lcg, uint32_t n_vars);
/** lcg_init, with every per-variable array from `alloc` (the context's). */
int  lcg_init_alloc(LCGCtx *lcg, uint32_t n_vars, dvs_alloc_t *alloc);
/** Make the per-variable arrays hold `n_vars` variables (never shrinks);
 *  new entries are empty. 0, or -1 on allocation failure (unchanged). */
int  lcg_reserve_vars(LCGCtx *lcg, dvs_alloc_t *alloc, uint32_t n_vars);
void lcg_destroy(LCGCtx *lcg);
/** Return `lcg` to the state lcg_init left it in: no clauses, no watches,
 *  an empty arena, zero activity, zero statistics. Keeps its allocations. */
void lcg_reset(LCGCtx *lcg);
/** Start a new epoch for a context solved again (a handle call): keep the
 *  learnt clauses learnt, propagated or conflicted in the epoch now ending
 *  and drop the rest; reset the activity and statistics as lcg_reset does.
 *  Only between solves (the trail must hold no clause reason). */
void lcg_retain_used(LCGCtx *lcg);
/** Has `lcg` learnt nothing since lcg_init / lcg_reset? */
int  lcg_is_pristine(const LCGCtx *lcg);

/* Diagnostic accessors */
uint64_t lcg_n_learnt(const LCGCtx *lcg);
uint64_t lcg_n_analyses(const LCGCtx *lcg);
uint32_t lcg_n_clauses(const LCGCtx *lcg);

/**
 * Perform 1UIP conflict analysis.
 *
 * Traces back from the conflict through trail entries, calling
 * propagator explain() callbacks, to derive a learnt clause.
 *
 * @param lcg        LCG context.
 * @param ctx        Solver context.
 * @param out_lits   Output: learned clause literals.
 * @param out_n      Output: number of literals in learned clause.
 * @param out_bt     Output: backtrack level.
 * @return 0 on success, -1 if analysis fails (e.g., no explanations).
 */
int lcg_analyze_conflict(LCGCtx *lcg, dvs_ctx_t *ctx,
                          Literal *out_lits, uint32_t *out_n,
                          uint32_t *out_bt, uint32_t *out_lbd);

/** var_id's bound at the root of the search (is_lb: its lower) while a
 *  conflict analysis runs, which explainers may cite as the weakest true
 *  bound (analysis drops it from the clause); otherwise its current one. */
int64_t lcg_root_bound(const dvs_ctx_t *ctx, uint32_t var_id, uint8_t is_lb);

/* ================================================================== */
/* Event-driven clause propagation                                     */
/*                                                                     */
/* Called by ctx_tighten_lb/ub when a variable bound changes.          */
/* Checks only clauses that watch the affected variable.               */
/* ================================================================== */

/**
 * Notify the clause DB that variable var_id's lower bound was raised.
 * Checks clauses watching "var_id <= v" literals that may have become false.
 * @return PROP_OK or PROP_CONFLICT.
 */
PropResult clause_notify_lb(ClauseDB *db, dvs_ctx_t *ctx,
                              uint32_t var_id, int64_t new_lb);

/**
 * Notify the clause DB that variable var_id's upper bound was lowered.
 * Checks clauses watching "var_id >= v" literals that may have become false.
 * @return PROP_OK or PROP_CONFLICT.
 */
PropResult clause_notify_ub(ClauseDB *db, dvs_ctx_t *ctx,
                              uint32_t var_id, int64_t new_ub);

/**
 * Hold notifications: until clause_notify_release, a bound change only queues
 * its clause checks. A propagator's fire runs under a hold, so the bounds it
 * reads do not move under it between its own tightenings (see
 * dvs_solver_propagate).
 * @return 1 if this call took the hold, 0 if one was already held (the
 *         holder releases it; do not call clause_notify_release).
 */
int clause_notify_hold(ClauseDB *db);

/**
 * End a hold taken by clause_notify_hold. With `check`, run the queued clause
 * checks (to completion, or the first conflict); without, discard them (the
 * caller is about to backtrack).
 * @return PROP_OK or PROP_CONFLICT (conflict_clause_idx set).
 */
PropResult clause_notify_release(ClauseDB *db, dvs_ctx_t *ctx, int check);

/**
 * Propagate unit clauses from the clause database.
 * Scans all learned clauses; enforces any that are unit.
 * @return PROP_OK or PROP_CONFLICT.
 */
PropResult clause_propagate(ClauseDB *db, dvs_ctx_t *ctx);

/**
 * Check one clause (one just added) and propagate it if unit, with the
 * clause checks that propagation queues.
 * @return PROP_OK or PROP_CONFLICT.
 */
PropResult clause_propagate_one(ClauseDB *db, dvs_ctx_t *ctx, uint32_t ci);

#ifdef __cplusplus
}
#endif

/* Inline implementations (need dvs_ctx_t definition) */
#include "dvs_ctx.h"

/* Literal evaluation must order bounds the way the VARIABLE's domain does,
 * not the way int64 does.  For an unsigned width-64 variable the top of the
 * domain is the bit pattern -1, so a bare signed compare reads a full domain
 * [0, 2^64-1] as hi < lo and declares literals like "v >= 1" FALSE — which
 * falsifies a just-learnt clause at level 0 and mints a wrong UNSAT (B26).
 * var_b_lt/var_b_gt switch to unsigned ordering exactly for that case. */
int literal_wide_is_true(const dvs_ctx_t *ctx, Literal lit);   /* dvs_wide.c */
int literal_wide_is_false(const dvs_ctx_t *ctx, Literal lit);
/* Does wide `lit` hold when its variable's bound in lit's direction is the
 * pattern `val`? Is `a` strictly stronger than `b` (same var, direction)? */
int literal_wide_holds(const dvs_ctx_t *ctx, Literal lit, const uint64_t *val);
int literal_wide_stronger(const dvs_ctx_t *ctx, Literal a, Literal b);
/* Is (A \/ B) a tautology, A a lower and B an upper wide bound on one
 * variable? Are two literals identical (wide words compared)? */
int literal_wide_taut(const dvs_ctx_t *ctx, Literal A, Literal B);
int literal_wide_same(const dvs_ctx_t *ctx, Literal a, Literal b);
/* Copy a tier-2 variable's current lower (is_lb) or upper bound to the end
 * of ctx->wlit; returns the word offset, or -1 when out of memory. */
int64_t dvs_wide_save(dvs_ctx_t *ctx, const Variable *v, int is_lb);
/* Enforce wide `lit` (a clause's unit literal): tighten its variable's bound
 * to the literal's (strict => +/-1), trail it, wake watchers and notify the
 * clause DB. PROP_CONFLICT when the domain empties. dvs_wide.c. */
PropResult clause_tighten_wide(dvs_ctx_t *ctx, Literal lit);
/* Set tier-2 `var_id`'s lower (is_lb) or upper bound to `val` (a tightening
 * the caller has checked), trail it under ctx->current_prop_ref, wake its
 * watchers and notify the clause DB. PROP_CONFLICT when the domain empties. */
PropResult dvs_wide_tighten(dvs_ctx_t *ctx, uint32_t var_id, int is_lb,
                            const uint64_t *val);
/* Make the wide literal `var_id >= words` (is_lb) or `<= words`, strict
 * (> / <) when `strict`; the words are copied into ctx->wlit. 0, or -1 when
 * out of memory. */
int dvs_wide_lit(dvs_ctx_t *ctx, uint32_t var_id, int is_lb, int strict,
                 const uint64_t *words, Literal *out);
/* The bound words of wide literal `lit`. */
static inline const uint64_t *literal_wide_words(const dvs_ctx_t *ctx, Literal lit);

static inline const uint64_t *literal_wide_words(const dvs_ctx_t *ctx, Literal lit) {
    return ctx->wlit + lit.bound;
}

static inline int literal_is_true(const dvs_ctx_t *ctx, Literal lit) {
    if (DVS_UNLIKELY(lit.lflags & LIT_WIDE)) return literal_wide_is_true(ctx, lit);
    const Variable *v = &ctx->vars[lit.var_id];
    if (lit.is_lb)
        return !var_b_lt(v, var_lo64(ctx, v), lit.bound);
    else
        return !var_b_gt(v, var_hi64(ctx, v), lit.bound);
}

static inline int literal_is_false(const dvs_ctx_t *ctx, Literal lit) {
    if (DVS_UNLIKELY(lit.lflags & LIT_WIDE)) return literal_wide_is_false(ctx, lit);
    const Variable *v = &ctx->vars[lit.var_id];
    if (lit.is_lb)
        return var_b_lt(v, var_hi64(ctx, v), lit.bound);
    else
        return var_b_gt(v, var_lo64(ctx, v), lit.bound);
}

/* A watch key is a bound XOR this mask: the key order is the variable's
 * value order (var_b_lt), reversed for `x >= b` literals. Then `x <= b` is
 * false exactly when key(b) < key(lo), and `x >= b` when key(b) < key(hi). */
static inline uint64_t watch_mask(const Variable *v, int is_lb) {
    uint64_t m = (!(v->flags & VAR_SIGNED) && v->width >= 64) ? 0 : 1ull << 63;
    return is_lb ? ~m : m;
}

/* A wide literal's watch key: its word offset and strictness. Wide watch
 * lists are not ordered by value; each check reads them in full. */
static inline uint64_t watch_key_wide(Literal l) {
    return ((uint64_t)l.bound << 1) | (uint64_t)((l.lflags & LIT_STRICT) != 0);
}

/* A backtrack restored `var`'s lower bound (`is_lb`) or upper bound to
 * `old`: the literals that frees are unchecked again. */
static inline void clause_db_unbound(ClauseDB *db, const Variable *v, uint32_t var,
                                     int is_lb, int64_t old) {
    if (var >= db->n_watch_vars) return;
    if (DVS_UNLIKELY(v->flags & VAR_TIER2)) return;  /* wide lists: no `done` */
    WatchList *wl = is_lb ? &db->watch_ub[var] : &db->watch_lb[var];
    uint64_t k = (uint64_t)old ^ watch_mask(v, !is_lb);
    if (k < wl->done) wl->done = k;
}

#endif /* DVS_LCG_H */
