#ifndef DVS_CTX_H
#define DVS_CTX_H

#include <assert.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include "dvs_variable.h"
#include "dvs_pool.h"
#include "dvs_spool.h"
#include "dvs_stack.h"
#include "dvs_block_alloc.h"
#include "dvs_problem.h"
#include "dvs_trail.h"   /* TrailEntry, LevelMark */
#include "dvs_propagator.h"  /* PropQueue */
#include "dvs_search.h"      /* DecisionRecord */
#include "dvs_stackinfo.h"   /* dvs_stack_guard_t */
#include "dvs_numth.h"       /* DvsDivisors */

/** Decision depth a search may use beyond one level per variable, counted
 *  from its root (the level the open checkpoints hold). The search pushes
 *  one level per decided variable, and splits push more. A growable context
 *  sizes its level arrays at the start of each search to the root plus
 *  n_vars plus this (up to the 16-bit level limit); a fixed pool keeps the
 *  root plus this. Past the limit the search bails with DVS_SOLVE_TIMEOUT. */
#define MAX_DECISION_DEPTH  256u

#ifdef __cplusplus
extern "C" {
#endif

/* ------------------------------------------------------------------ */
/* dvs_ctx_t — the top-level solver context                            */
/*                                                                     */
/* Memory layout:                                                      */
/*   [ dvs_ctx_t header | pool's fixed region ... ]  (caller's buffer) */
/*   + pool slots from ctx->alloc as the pool grows (dvs_spool.h)      */
/*                                                                     */
/* The pool (ctx->pool, offsets via dvs_spool_ptr) is used for:       */
/*   - Variable[] array                                               */
/*   - WideBounds64/WideBoundsN for tier-1/2 variables                */
/*   - Propagators (Phase 6)                                          */
/*                                                                     */
/* The dynamic stack is backed by block_alloc and holds:              */
/*   - Trail entries (Phase 5)                                        */
/*   - Decision-level markers (Phase 5)                               */
/*   - Scratch allocations during search (Phase 7)                    */
/* ------------------------------------------------------------------ */
/* ------------------------------------------------------------------ */
/* CheckpointMark -- saved state for incremental checkpoint/restore   */
/* ------------------------------------------------------------------ */
/* A context with a fixed pool holds at most DVS_FIXED_CHECKPOINTS open
 * checkpoints; a growable one grows its checkpoint stack (and its level
 * arrays) up to DVS_MAX_CHECKPOINTS. Each open checkpoint holds a decision
 * level, and trail entries record their level in 16 bits. */
#define DVS_FIXED_CHECKPOINTS 32u
#define DVS_MAX_CHECKPOINTS   (0xFFFFu - MAX_DECISION_DEPTH - 1u)

typedef struct {
    uint32_t         decision_level;
    uint32_t         n_vars_at_cp;
    uint32_t         n_props_at_cp;
    uint32_t         n_clauses_at_cp;  /* learnt-clause count at checkpoint */
    TrailEntry      *trail_top;
    uint64_t         trail_count;
    EntailEntry     *entail_top;
    dvs_stack_mark_t stack_mark;
    /* Phase B.1 step 5 (plumbing slice): SAT clause-arena position at
     * the time of the checkpoint. Zero today; populated once step 6
     * wires bbsolver to re-use a kissat instance across check-sat
     * calls. See LevelMark.sat_arena_top for the rationale. */
    size_t           sat_arena_top;
    /* The LCG had learnt nothing yet (or did not exist): a restore returns
     * it to its initial state (lcg_reset), so a context reused across
     * checkpoint/solve/restore searches exactly as a freshly compiled one. */
    uint8_t          lcg_pristine;
    /* The pool position: dvs_solver_restore frees everything the scope
     * allocated (its propagators, its variables' wide bounds, a regrown
     * reset snapshot), so push/pop sessions hold pool use flat. */
    dvs_spool_mark_t pool_mark;
    /* The reset snapshot as it stood: an add in the scope extends it, and
     * may regrow it into memory the restore frees. */
    Variable        *initial_vars;
    uint32_t         initial_n_vars;
    uint32_t         initial_vars_cap;
    /* The soft-constraint assumptions as they stood: an add in the scope
     * appends to them, in arrays the restore frees. The active set is
     * copied, as a solve in the scope changes it in place: its first word
     * here, and the whole set, when it has more than one, at pool offset
     * assumption_active_saved (allocated after pool_mark, so the restore
     * frees it too; EXPR_NULL: none). */
    uint32_t        *assumption_var_ids;
    uint32_t        *assumption_priorities;
    uint64_t        *assumption_active;
    uint64_t         assumption_active0;
    uint32_t         assumption_active_saved;
    uint32_t         n_assumptions;
    uint32_t         n_rels_at_cp;     /* dvs_relate.h */
    uint32_t         relprop_at_cp;
} CheckpointMark;

/* `r == a % b` with b a positive constant, all unsigned: the value picker
 * draws `a` with a remainder r still allows (see _pick_value). */
typedef struct {
    uint32_t a, r;
    uint32_t prop;     /* its propagator's id: dropped with it on restore */
    int64_t  b;
} DvsModLink;

/* `r == a * b` (a == b: a square), recorded for the value picker and the
 * decision order (see DvsMulLink in dvs_prop_templates.c). */
typedef struct {
    uint32_t r, a, b;
    uint32_t prop;     /* its propagator's id: dropped with it on restore */
    uint8_t  width;
    uint8_t  _pad[3];
} DvsMulLink;

/* A variable compile made for a value-preserving extension of `src`: an
 * aux var that IS src's value at width `to` (see _value_to_var). Kept so a
 * second extension of the same value reuses it, which is what lets `c * c`
 * over extended operands be seen as a square. */
typedef struct {
    uint32_t src, r;
    uint32_t to;
    uint8_t  sgn;
    uint8_t  _pad;
} DvsExtMemo;

/* A variable that IS bits [hi:lo] of src's value, unsigned: the var compile
 * made for an extract, or a declared one a top-level `r == src[hi:lo]`
 * defines. Kept so a second select of the same bits reuses it, and so
 * selects of one word that share bits are linked (_link_slices). prop is
 * its defining propagator's id: the entry goes with it on restore. */
typedef struct {
    uint32_t src, r;
    uint32_t prop;
    uint8_t  hi, lo;
    uint8_t  _pad[2];
    uint32_t snext, rnext;  /* next entry, in index order, with this src / r
                             * (slice_ix; EXPR_NULL ends the chain) */
} DvsSliceMemo;

/* A wide (> 64-bit) variable used only through constant selects that each
 * lie within one 64-bit limb (item B2): it is solved as narrow limb
 * variables. Limb 0 (bits 63:0) is the variable's own slot; limb i >= 1 is
 * variable first + i - 1. dvs_solver_get_value_wide assembles the value. */
typedef struct {
    uint32_t var, first;
    uint32_t width, n_limbs;
} DvsWideSplit;

/* g <-> x is one of the n variables at spool ref `elems` (`x inside {q}`,
 * an OR of `x == t`): the value picker draws x from their values while g is
 * 1 and they are fixed, and avoids them while g is 0 (_pick_in_set). prop
 * is the propagator count before g's definition: a restore to that count
 * drops the entry. */
typedef struct {
    uint32_t x, g;
    uint32_t elems, n;
    uint32_t prop;
} DvsInSet;

/* A pin made outside any checkpoint (dvs_solver_pin_var). */
typedef struct {
    uint32_t var;
    uint32_t _pad;
    int64_t  value;
} DvsRootPin;

/* The bucket probes _pick_value_weighted made for a variable in one search
 * state, keyed by a hash of that state (dvs_search.c, _wmemo_find): the
 * first DVS_WMEMO_KEPT slots are kept across solves, the rest serve one. */
#define DVS_WPICK_BUCKETS 16u
#define DVS_WMEMO_KEPT    32u
#define DVS_WMEMO_SLOTS   64u
typedef struct DvsWMemo {
    uint64_t k1, k2;          /* state hash; k1 == 0: empty slot          */
    uint32_t solve;           /* wmemo_solve of the solve that made it     */
    uint16_t known;           /* buckets probed with no learnt clause      */
    uint16_t seen;            /* buckets probed in this solve              */
    uint8_t  nb;              /* buckets                                   */
    uint8_t  hits;            /* reuses, less the newcomers it turned away */
    uint8_t  has_ub;          /* ub[] and emax are set                     */
    uint8_t  _pad;
    int32_t  emax;            /* wt[k] is the box / 2^(DVS_WPICK_SCALE*emax) */
    double   ub[DVS_WPICK_BUCKETS];   /* bound on wt[k] from the state alone */
    uint32_t fires[DVS_WPICK_BUCKETS];  /* propagator firings of each probe */
    int64_t  blo[DVS_WPICK_BUCKETS], bhi[DVS_WPICK_BUCKETS];
    double   wt[DVS_WPICK_BUCKETS];   /* 0: bucket refuted                 */
} DvsWMemo;

typedef struct dvs_ctx_s {
    Variable          *vars;          /* pointer into static pool      */
    uint32_t           n_vars;        /* number of compiled variables  */
    uint32_t           n_vars_capacity; /* entries in every per-variable
                                       * table; grown by
                                       * dvs_ctx_reserve_vars        */
    uint32_t           decision_level;
    /* The decision level a solve started at: its root. Each open checkpoint
     * holds a level of its own, so a solve under checkpoints (and the pins
     * made in them) starts above 0, and nothing the search does may undo
     * what lies at or below this level. Set by the search at entry. */
    uint32_t           search_base;
    /* A solve sealed search_base and left its search on the trail: the
     * decisions of a model (kept for get_value), or of a search that timed
     * out. That state is not the caller's: the next call that builds on the
     * caller's state (solve, pin, checkpoint, add, exclude, propagate_only)
     * first backtracks to search_base (dvs_search_discard). Cleared by reset
     * and restore, which undo it themselves. Left in place, a solve after a
     * timed-out solve sealed the dead search as its root and answered unsat
     * on a satisfiable problem (B109). */
    uint8_t            search_sealed;
    uint64_t           trail_count;
    uint64_t           conflict_count;
    uint64_t           rng_state;
    uint8_t            fair_pick;     /* dvs_solve_opts_t.fair_pick for this solve */
    /* Propagation guard (B61). A self-referential strict compare can climb one
     * value per round for 2^w rounds, growing the trail until memory runs out,
     * with no budget check reached. dvs_solver_propagate checks work_limit
     * (set for the duration of a solve; 0 = none) and a trail-size cap, and on
     * either sets prop_aborted and returns PROP_CONFLICT. Whoever acts on a
     * propagation result must check prop_aborted first: that conflict proves
     * nothing, so the answer is a timeout, never unsat, and nothing is learnt
     * from it. */
    uint8_t            prop_aborted;
    uint64_t           steps;         /* decision steps this search has left
                                       * (while work_limit is set)           */
    uint32_t           prop_ticks;
    uint8_t            bail_reason;   /* DVS_BAIL_*: why the last solve returned
                                       * DVS_SOLVE_TIMEOUT. Purely diagnostic -- a
                                       * silent `unknown` used to give no clue
                                       * whether CDCL ran out of time, ran out
                                       * of decision depth, or never compiled
                                       * the constraint at all. Read it via
                                       * DV_LOG=1 / --stats. */
    /* Thrash memory for this compiled problem (see _solver_solve). A reset
     * keeps it, so a randomize() loop that re-solves the problem pays a
     * search that cannot finish once, not on every call; a compile clears it. */
    uint64_t           prop_fires;    /* propagator firings, ever: the work count */
    uint64_t           prop_call_fires; /* prop_fires when the running
                                       * dvs_solver_propagate began       */
    uint8_t            trail_hit;     /* this solve's trail passed
                                       * DVS_TRAIL_TOTAL_CAP (see
                                       * DVS_BAIL_TRAIL)                  */
    uint64_t           extra_work;    /* work of firings that cost many, beyond
                                       * the one prop_fires counts; as it, never
                                       * reset                                */
    uint64_t           diffcycle_at;  /* its firings at which it next queues
                                       * the cycle check                   */
    uint32_t           diffcycle_ref; /* the cycle check (dvs_diffcycle.h),
                                       * EXPR_NULL: none                   */
    uint64_t           ok_fires_max;  /* most firings a solve that answered
                                       * (sat or unsat) needed               */
    uint64_t           thrash_limit;  /* prop_fires past which this solve
                                       * gives up, 0: none                   */
    uint8_t            thrashed;      /* a default-budget solve gave up       */
    uint8_t            thrash_hit;    /* this solve reached thrash_limit      */
    uint64_t           problem_fp;    /* the compiled problem's fingerprint, the
                                       * key of the process-wide memory; 0 once
                                       * an incremental add changed it        */
    dvs_block_alloc_t *block_alloc;   /* source of dynamic blocks      */
    uint8_t            own_header;    /* made by dvs_solver_new: the
                                       * header is from ctx->alloc      */
    dvs_block_alloc_t *own_block_alloc; /* made by dvs_solver_create when
                                       * given none (fixed pool): the
                                       * trail stack still needs blocks */
    dvs_alloc_t       *alloc;         /* source of the context's heap
                                       * tables: block_alloc's backing
                                       * allocator, else dvs_malloc_alloc */
    dvs_spool_mark_t   pool_floor;    /* pool position after compile: a
                                       * restore never frees below it   */
    dvs_stack_t       *dynamic;       /* dynamic stack (trail etc.)    */
    TrailEntry        *trail_top;     /* newest trail entry, or NULL   */
    EntailEntry       *entail_top;    /* newest entailment record (dvs_trail.h) */
    LevelMark         *level_marks;   /* array[level_cap]              */
    uint32_t           max_depth;     /* the search's level limit: its
                                       * root + MAX_DECISION_DEPTH     */
    uint32_t           level_cap;     /* entries in level_marks and
                                       * decisions; grown by
                                       * dvs_ctx_reserve_levels       */
    uint32_t           n_props;       /* total propagators created     */
    uint32_t          *watcher_heads; /* per variable: first watcher  */
    DecisionRecord    *decisions;     /* array[level_cap]              */
    int64_t           *phase_save;    /* last tried value per var;
                                       * from ctx->alloc, created lazily */
    uint8_t           *phase_set;     /* phase_save[v] holds a value: a
                                       * var with none takes the seeded
                                       * pick (dvs_search.c, _pick_value) */
    uint32_t           phase_save_cap;
    /* A seeded solve's first draw per var, kept for the rest of the solve
     * (see _pick_value). keep_state: KEEP_NONE / KEEP_SET / KEEP_DEAD. */
    int64_t           *keep_val;
    uint8_t           *keep_state;
    uint32_t           keep_cap;
    uint8_t            keep_on;       /* keeping applies to this solve now */
    /* A seeded solve's count of failed value decisions per var (saturating),
     * which gates bound decisions (see _bound_decision). */
    uint8_t           *value_fails;
    uint32_t           value_fails_cap;
    uint8_t            value_fails_on; /* counting applies to this solve now */
    /* Box-rejection tier (see _box_sample): drawn values, and whether the
     * tier suits this problem (0 not yet probed, 1 yes, 2 no). */
    int64_t           *box_val;
    uint32_t           box_cap;
    uint8_t            box_state;
    uint8_t           *box_skip;      /* [n_decl_vars] 1: defined by an
                                       * equality (`v == <expr>`): not drawn
                                       * by the box tier, and decided by the
                                       * search only after every other var */
    uint32_t           box_skip_n;    /* its length                    */
    /* Linear equalities over two or more declared variables (`a + b + c
     * == 200`): eq_grp[eq_grp_off[g] .. eq_grp_off[g+1]) are group g's
     * variables. A domain product counts each such equality's variables
     * as independent, one dimension too many (_pick_value_weighted). */
    uint32_t          *eq_grp;
    uint32_t          *eq_grp_off;    /* [n_eq_grp + 1]                */
    uint32_t           n_eq_grp;
    /* Enumeration tier (see _enum_sample): every solution of a problem the
     * box tier gives up on, when it has few, so a solve can draw one
     * uniformly. Valid for the root state hashed in enum_key. */
    uint32_t          *enum_vars;     /* [enum_nv] the enumerated vars */
    int64_t           *enum_vals;     /* [enum_nsol][enum_nv]          */
    uint32_t           enum_nv;
    uint32_t           enum_nsol;
    uint32_t           enum_cap;      /* int64 slots in enum_vals      */
    uint64_t           enum_key;
    uint8_t            enum_state;    /* 0 not yet tried, 1 on, 2 off  */
    uint8_t            box_probe_acc; /* the box probe's accepts, and   */
    uint8_t            box_probe_n;   /* tries: an estimate of how many
                                       * solutions there are            */
    uint8_t            enum_redo;     /* rebuilds left on a new root   */
    /* The list's root, for a later root that can only have lost solutions
     * (_enum_covers): every var's root bounds [enum_root_n][2], the
     * propagator count and restore_gen then. enum_root_n == 0: not kept. */
    int64_t           *enum_root;
    uint32_t           enum_root_n;
    uint32_t           enum_root_cap; /* vars enum_root has room for   */
    uint32_t           enum_n_props;
    uint32_t           enum_n_decl;
    uint32_t           enum_restore_gen;
    uint32_t           restore_gen;   /* dvs_solver_restore calls: each
                                       * removes propagators            */
    uint32_t           n_decl_vars;   /* vars the problem declared; compile
                                       * adds its own after them         */
    uint16_t          *var_order;     /* [n_decl_vars] solve-order stage
                                       * (VarSpec.order), NULL: none     */
    uint32_t           var_order_n;   /* its length                    */
    DvsModLink        *mod_links;
    uint32_t           n_mod_links;
    uint32_t           mod_links_cap;
    DvsMulLink        *mul_links;
    uint32_t           n_mul_links;
    uint32_t           mul_links_cap;
    /* What each expression node compiled to, during one compile or add only
     * (_node_get, dvs_compile.c): open addressing, a power of two, key 0 is
     * free. NULL outside a compile. Plain heap memory. */
    struct DvsNodeMemo *node_memo;
    uint32_t           node_memo_cap;
    uint32_t           n_node_memo;
    /* Its nodes by content: equal ones share a memo entry (_node_first). */
    struct DvsNodeSeen *node_seen;
    uint32_t           node_seen_cap;
    uint32_t           n_node_seen;
    DvsExtMemo        *ext_memo;
    uint32_t           n_ext_memo;
    uint32_t           ext_memo_cap;
    DvsSliceMemo      *slice_memo;
    uint32_t           n_slice_memo;
    uint32_t           slice_memo_cap;
    /* slice_memo indexed by var (item E4): open addressing, SLICE_IX_W
     * uint32 per slot {var, src head, src tail, r head, r tail}; covers
     * entries [0, slice_ix_n). Rebuilt when the memo shrank (restore). */
    uint32_t          *slice_ix;
    uint32_t           slice_ix_cap, slice_ix_keys, slice_ix_n;
    DvsWideSplit      *wide_split;
    uint32_t           n_wide_split;
    uint32_t           wide_split_cap;
    DvsInSet          *in_sets;
    uint32_t           n_in_sets;
    uint32_t           in_sets_cap;
    DvsDivisors        divisors;      /* last fixed product factored     */
    uint8_t           *dec_tier;      /* [dec_tier_n] decision tier from the
                                       * multiply links; NULL: all equal  */
    uint32_t           dec_tier_n;
    /* Groups (dvs_solver_add_constraint_guarded). grp_of[v] is the presence
     * variable of the group v belongs to, or EXPR_NULL; grp_pres[v] is 1 for
     * a presence variable. A member is a decision only once its presence is
     * 1, and is fixed to its lower bound when it is 0. NULL: no groups. */
    uint32_t          *grp_of;
    uint8_t           *grp_pres;
    uint32_t           grp_n;
    /* Templates (dvs_instance.c, dvs_solver_add_template): each a copy of its
     * problem image. They outlive checkpoints; dvs_solver_destroy frees
     * them. */
    struct dvs_template_s *tmpl;
    uint32_t           n_tmpl, tmpl_cap;
    /* Static known bits [sk_n]: bit i of var v is sk_val[v]'s bit i wherever
     * sk_mask[v] has it set, in every solution (a top-level constraint of the
     * initial compile says so: _static_known_bits). Need no explanation. */
    uint64_t          *sk_mask;
    uint64_t          *sk_val;
    uint32_t           sk_n;
    /* Known bits in the search [kb_cap] (dvs_kb.h): each variable's current
     * record, NULL for the static bits only. kb_state: 0 unread, 1 on,
     * -1 off (DVS_KB=0). */
    struct KbRec     **kb;
    uint32_t           kb_cap;
    int8_t             kb_state;
    /* Power-of-two links [n_p2 pairs]: p2_link[2i] == 1 << p2_link[2i+1] in
     * every solution (an aux var defined by a shift of 1, or a fact of the
     * initial compile: _pow2_facts). A product with such a factor is
     * propagated as a shift by its index (_mul_as_shift). */
    uint32_t          *p2_link;
    uint32_t           n_p2, p2_cap;
    uint8_t            p2_on;         /* recording links (initial compile) */
    /* Pinned values [pin_n], during the initial compile's constraint walk
     * only: pin_has[v] when a hard top-level `v == c` holds, c in
     * pin_val[v] (_pin_facts). Lets a select or ITE chain over pinned vars
     * compile as a constant-table lookup (_table_lookup). */
    int64_t           *pin_val;
    uint8_t           *pin_has;
    uint32_t           pin_n;
    uint8_t            early_bounds;  /* _early_bounds has run in this walk */
    uint64_t           mul_count_max; /* largest leftover-product count
                                       * seen (_mul_count_accept); kept
                                       * across solves of the problem    */
    uint8_t            mul_count_probed;
    uint32_t           wpick_left;    /* bucket probes left in this solve
                                       * for _pick_value_weighted        */
    struct DvsWMemo   *wmemo;         /* its weights by search state
                                       * [DVS_WMEMO_SLOTS], made on use  */
    uint32_t           wmemo_solve;   /* solves so far: the memo's
                                       * entries of this solve           */
    uint32_t           wmemo_epoch;   /* bumped when the problem changes
                                       * other than through bounds       */
    CheckpointMark    *checkpoints;   /* array[checkpoints_cap]: from
                                       * the fixed pool, else ctx->alloc */
    uint32_t           n_checkpoints;
    uint32_t           checkpoints_cap;
    uint32_t          *prop_refs;     /* pool offsets of propagators   */
    uint32_t           n_prop_refs_capacity;
    uint32_t          *prop_guard_vars; /* guard var per prop, EXPR_NULL=unconditional */
    /* prop_guard_vars inverted, for waking a guard's propagators without a
     * scan of every propagator (_wake_var): guard_ix[v]..guard_ix[v+1] index
     * guard_ix_props, the prop ids guarded by v in id order. Built lazily
     * from ctx->alloc; rebuilt when the var or prop count it was built for
     * changes or a guard is written (guard_ix_dirty). Props created since
     * the build (ids >= guard_ix_nprops) are scanned on each wake instead,
     * until that scanning has cost as much as a rebuild (guard_ix_scan):
     * compile wakes vars while it adds props, and a rebuild per wake made
     * compile quadratic (item E4). A guard written on such a prop needs no
     * rebuild. guard_ix_orphans: some indexed prop's guard is a var the
     * index does not cover; then any count change rebuilds, as before. */
    uint32_t          *guard_ix;
    uint32_t          *guard_ix_props;
    uint32_t           guard_ix_nvars;
    uint32_t           guard_ix_nprops;
    size_t             guard_ix_bytes;
    uint8_t            guard_ix_dirty;
    uint8_t            guard_ix_orphans;
    uint64_t           guard_ix_scan;
    uint64_t           guard_visits;  /* guard entries looked at by wakes and
                                       * index builds so far (for tests)    */
    uint32_t          *prop_constraint_id; /* constraint_id for each propagator */
    PropQueue          queue;         /* 16-level priority queue       */
    uint64_t           unassigned_mask; /* bit i set = var i unassigned */
    /* The undecided variables as a heap in the order the MRV scan picks
     * them (dvs_search.c _select_unassigned): a scan per decision made a
     * solve O(N^2). Narrowed bounds sift a variable up (dvs_mrv_touch); a
     * backtrack, or bounds set other than through the trail, drop it
     * (mrv_valid = 0), and the next decision rebuilds it. */
    uint32_t          *mrv_heap, *mrv_pos;
    uint32_t           mrv_n, mrv_cap;
    uint8_t            mrv_valid;
    Variable          *initial_vars;  /* saved copy at post-compile,
                                         * extended by incremental adds */
    uint32_t           initial_n_vars; /* entries of initial_vars in use */
    uint32_t           initial_vars_cap; /* entries allocated            */
    uint32_t          *assumption_var_ids;   /* var_id per assumption  */
    uint32_t          *assumption_priorities;/* priority per assumption*/
    uint32_t           n_assumptions;        /* number of assumptions  */
    /* The active assumptions: bit i % 64 of word i / 64 set = assumption i
     * is active. DVS_SOFT_WORDS(n_assumptions) words of pool memory, like
     * assumption_var_ids; NULL without assumptions. */
    uint64_t          *assumption_active;
    /* The pins since the last dvs_solver_reset() outside any checkpoint.
     * Relaxing a soft constraint resets the context to its compiled state,
     * so they are re-applied (a checkpoint's scope_log does the same for
     * the pins made in it). */
    DvsRootPin        *root_pins;
    uint32_t           n_root_pins, root_pins_cap;
    /* The soft constraints the last relaxing solve kept, when every one it
     * dropped was refuted; the next solve starts from them. DVS_SOFT_WORDS(
     * soft_kept_n) words and the soft_kept_np root pins it was found under.
     * soft_kept_n 0: none. See _soft_kept_usable (dvs_search.c). */
    uint64_t          *soft_kept;
    DvsRootPin        *soft_kept_pins;
    uint32_t           soft_kept_n, soft_kept_np;
    uint32_t           soft_kept_cap, soft_kept_pins_cap; /* allocated */
    /* A pin conflicted while soft constraints were assumed: the next solve
     * starts by relaxing them (see dvs_solver_pin_var). */
    uint8_t            pin_conflict;
    /* Distribution constraint metadata (Sprint 7) */
    uint32_t          *dist_offsets;  /* pool offset per var -> DistMeta, 0=none */
    /* With a distribution read per call (DistSpec has_exprs): every record,
     * newest first, as DistDyn[n_dist_dyn] at this pool offset; set into
     * dist_offsets by dvs_solver_eval_dists. */
    uint32_t           dist_dyn, n_dist_dyn;
    int                dist_unread;   /* one could not be evaluated: the draw
                                       * does not follow it */
    /* [var_order_n] 1: a var whose distribution reads RAND variables, set
     * by dvs_dist_refresh() when the search decides it; NULL: none. Such a
     * problem has var_order (the read variables are in earlier stages). */
    uint8_t           *dist_late;
    const dvs_problem_t *dist_sp;     /* the problem eval_dists last read */
    /* Per-variable hole list for randc exclusions (Sprint 8) */
    uint32_t          *var_holes_head; /* pool offset per var -> HoleEntry, 0=none */
    /* The size of the constant set an unconditional `x inside {...}` holds
     * x to (0 = none): a bound on its domain's size for variable selection,
     * which its bounds alone overstate by the holes between the values. */
    uint64_t          *var_n_values;
    /* Union-find alias table: var_alias[i] == representative of var i.
     * If var_alias[i] == i, the var is its own representative.
     * NULL if aliasing is not enabled. */
    uint32_t          *var_alias;
    /* The per-variable tables (vars, var_n_values, watcher_heads,
     * var_alias, dist_offsets, var_holes_head) share one block, and the
     * per-propagator ones (prop_refs, prop_guard_vars, prop_constraint_id)
     * another, so a resize is all-or-nothing. From ctx->alloc when the pool
     * can grow; carved from the pool in fixed mode. */
    void              *var_block;
    void              *prop_block;
    uint8_t            has_dists;     /* dist_offsets is in use        */
    /* LCG solver fields */
    uint32_t           current_prop_ref;  /* prop being fired (for trail) */
    uint32_t           conflict_prop_ref; /* prop that caused conflict    */
    uint32_t           conflict_clause_idx; /* learnt clause that went all-
                                             * false (EXPR_NULL if none); a
                                             * clause conflict empties no
                                             * domain, so LCG analysis must
                                             * seed from it, not from the
                                             * (stale) conflict_prop_ref. */
    uint32_t           current_trail_flags; /* TRAIL_FLAG_* bits to stamp
                                             * on the next trail entry;
                                             * caller sets, callee resets. */
    /* CDCL: heap-allocated LCG context, NULL when use_lcg=0. Lazily
     * created on first solve with use_lcg=1; freed in dvs_solver_destroy. */
    void              *lcg;               /* LCGCtx* (opaque to avoid header dep) */
    /* Bounds a checkpoint scope established that propagation cannot
     * re-derive, in order: pins (both bounds) and the compile-time bound
     * tightenings of constraints added in the scope. Each records the
     * variable, the bound (lower if is_lb), and the number of checkpoints open
     * when it was made. Inside a scope dvs_solver_reset rewinds the trail to
     * just after the innermost checkpoint and re-establishes the bounds made
     * since: their first propagation may have rested on a soft constraint the
     * solve has since relaxed. dvs_solver_restore(cp) drops those made after
     * checkpoint cp. malloc'd; freed by dvs_solver_destroy. */
    uint32_t          *scope_log_var;
    int64_t           *scope_log_bound;
    uint32_t          *scope_log_depth;
    uint8_t           *scope_log_is_lb;
    uint32_t           n_scope_log;
    uint32_t           scope_log_cap;
    void              *scope_log_block; /* the four arrays, one block    */
    /* Custom value selector hook (for cost-guided search) */
    int64_t          (*value_selector_fn)(struct dvs_ctx_s *, uint32_t, void *);
    void              *value_selector_data;
    /* dvs_solver_set_cost_guided's selector state (from ctx->alloc). */
    void              *costguided;
    /* The oracle check attached by dvs_solver_set_oracle(), or NULL
     * (dvs_oracle.c). */
    struct dvs_octx_s *oracle;
    /* The engine the context solves on (dvs_engine.c): the preference
     * (DVS_ENGINE_*; dvs_solver_set_engine) and, once compiled under AUTO
     * or BITBLAST, the bit-blast state. */
    int                engine_pref;
    struct dvs_engine_s *engine;
    /* Compile's recursive passes stop (decline the constraint) when the
     * stack runs low (dvs_stackinfo.h). A cache; any value is safe. */
    dvs_stack_guard_t  stack_guard;
    dvs_spool_t        pool;          /* offset-addressed, growable    */
    /* Deterministic budget for one solve, in work units (dvs_ctx_work). The
     * caller sets work_budget before a dvs_solver_solve; the solve consumes
     * and clears it. Nothing in a solve reads the clock: a limit given as time
     * (time_limit_ms) is converted at DVS_WORK_PER_MS, so where a solve stops,
     * and which engine then answers, is the same on every run and machine.
     * docs/deterministic_routing_plan.md. */
    uint64_t           work_budget;
    uint64_t           work_limit;    /* dvs_ctx_work past which this solve stops */
    uint32_t           validate_skipped; /* constraints dvs_solver_validate_model could
                                       * not evaluate, added up by each call      */
    uint8_t            work_hit;      /* this solve reached work_limit            */
    uint8_t            work_fixed;    /* work_limit came from work_budget: it covers
                                       * the whole solve, not each search of it    */
    void              *pick_ix;       /* the value picker's propagator index
                                       * (dvs_search.c DvsPickIx), made on use    */
    size_t             pick_ix_bytes;
    void              *linprobe;      /* the probe evaluator's linear components
                                       * (dvs_linprobe.c), made on use            */
    /* Bounds of wide (tier-2) literals (Literal.lflags & LIT_WIDE): each
     * literal's `bound` is a word offset here. Append-only for the life of
     * the context, so learnt clauses outlive backtracks (dvs_wide.c). */
    uint64_t          *wlit;
    uint32_t           wlit_n, wlit_cap;
    /* The relations between variables that hold unconditionally
     * (dvs_relate.h), oldest first. */
    struct dvs_rel_s  *rels;
    uint32_t          *rel_uf;        /* the connectivity filter             */
    uint32_t           n_rels, rels_cap, rel_uf_n;
    uint32_t           rel_conflict;  /* they have no solution: n_rels when
                                       * that was found; 0 = not known        */
    uint32_t           rel_checked;   /* n_rels at the last check             */
    uint8_t            rel_dirty;     /* one added since may close a conflict */
    uint8_t            rel_watch_dirty; /* the same since dvs_relate_watch,
                                       * guarded ones included               */
    uint8_t            rel_opened;    /* an arm was given a guard            */
    uint32_t           n_rels_guarded;
    uint32_t           rel_watched;   /* n_rels at the last dvs_relate_watch  */
    uint32_t           relprop_ref;   /* the propagator in force, EXPR_NULL
                                       * when there is none                   */
    /* While dvs_expr_truth_at() runs: the vars it gives values (ev_vids[i]
     * = ev_vals[i]); any other var makes the evaluation skip. NULL when no
     * override is active (dvs_validate.c _var_own). */
    const uint32_t    *ev_vids;
    const int64_t     *ev_vals;
    uint32_t           ev_n;
    /* Optional, with an override: ev_map[vid] = i + 1 when ev_vids[i] ==
     * vid, 0 when vid has no value (a compile pass with many vars sets it
     * so a lookup is not a scan; n_vars entries). */
    const uint32_t    *ev_map;
    /* Nodes the override evaluator visited (a deterministic cost; dvs_compile.c
     * `_fc_est` reads it). */
    uint64_t           ev_steps;
} dvs_ctx_t;

/* Search work so far, in units of one propagator firing: firings plus
 * DVS_WORK_PER_CONFLICT per conflict (a conflict's analysis and learning
 * cost about that many firings; tests/perf/route_calib.py). A deterministic
 * count, for budgets that must not depend on wall-clock time. */
#define DVS_WORK_PER_CONFLICT 1300u
/* Variables a pass over all of them covers for one unit: picking a decision and
 * clearing the conflict analysis' marks. Next to nothing on a small problem and
 * 9 parts in 10 of a search over 25,000 variables, which without it ran 5 times
 * as long as its limit said. */
#define DVS_SCAN_PER_WORK 8u
/* Clause propagation and conflict analysis, whose cost grows with the clauses
 * and the trail (measured on r_7d680ff935 and a 64-bit popcount, where they
 * were nearly all of a search that ran on for minutes past its limit). For
 * one unit: one watched clause visited, or this many of its literals read ... */
#define DVS_LITS_PER_WORK 8u
/* ... entries of a watch list moved to insert or remove others ... */
#define DVS_MOVES_PER_WORK 32u
/* ... trail entries indexed for an analysis. */
#define DVS_TRAIL_PER_WORK 4u
static inline uint64_t dvs_ctx_work(const dvs_ctx_t *ctx) {
    return ctx->prop_fires + ctx->extra_work + (uint64_t)DVS_WORK_PER_CONFLICT * ctx->conflict_count;
}
/* What a limit given as time is worth in work units: 1 ms at 19 ns a firing on
 * the reference machine. Only a conversion rate, never compared with a clock. */
#define DVS_WORK_PER_MS 52600ull
static inline uint64_t dvs_work_of_sec(double sec) {
    double w = sec * 1000.0 * (double)DVS_WORK_PER_MS;
    return w >= 9e18 ? (uint64_t)9e18 : w < 1.0 ? 1u : (uint64_t)w;
}
/* The part of the work a reset never zeroes: f0 of dvs_ctx_work_since. */
static inline uint64_t dvs_ctx_work_base(const dvs_ctx_t *ctx) {
    return ctx->prop_fires + ctx->extra_work;
}
/* Work done since dvs_ctx_work_base was f0 and conflict_count c0. A reset in
 * between zeroes conflict_count only. */
static inline uint64_t dvs_ctx_work_since(const dvs_ctx_t *ctx, uint64_t f0, uint64_t c0) {
    uint64_t c = ctx->conflict_count;
    return dvs_ctx_work_base(ctx) - f0 + (uint64_t)DVS_WORK_PER_CONFLICT * (c >= c0 ? c - c0 : c);
}

/* ------------------------------------------------------------------ */
/* Lifecycle                                                           */
/* ------------------------------------------------------------------ */

/* ------------------------------------------------------------------ */
/* Compilation                                                         */
/* ------------------------------------------------------------------ */

/**
 * dvs_solver_compile: a variable wider than 64 bits was declared.
 *
 * The bounds/propagator engine cannot search tier-2 variables -- their bounds
 * cannot be tightened (trail_record_lb/ub refuse them) and the int64 bound
 * accessors have no tier-2 arm. Rather than return a context that reports
 * UNSAT on an unconstrained problem, or one that silently fails to enforce
 * constraints, compile declines. The bit-blasting engine (dvs_bbsolver)
 * handles these widths; escalate there.
 */
/* DVS_COMPILE_UNSUPPORTED_WIDTH is defined in dv_solve.h. */

/**
 * Install a custom value-selection callback (e.g. the cost-guided selector).
 * Passing fn=NULL restores the default selection order. (Defined in dvs_ctx.c;
 * called from dvs_costguided.c.)
 */
void dvs_solver_set_value_selector(dvs_ctx_t *ctx,
                               int64_t (*fn)(dvs_ctx_t *, uint32_t, void *),
                               void *data);

/* The first hole (excluded value) of var_id, or NULL. */
static inline HoleEntry *dvs_hole_first(const dvs_ctx_t *ctx, uint32_t var_id) {
    uint32_t off = ctx->var_holes_head[var_id];
    return off ? (HoleEntry *)dvs_spool_ptr(&ctx->pool, off) : NULL;
}

/* The variable a compile-made, value-preserving extension stands for
 * (DvsExtMemo), or id itself. Both are the same value. */
static inline uint32_t dvs_value_src(const dvs_ctx_t *ctx, uint32_t id) {
    for (int hop = 0; hop < 8; hop++) {
        uint32_t i;
        for (i = 0; i < ctx->n_ext_memo; i++)
            if (ctx->ext_memo[i].r == id) break;
        if (i == ctx->n_ext_memo) return id;
        id = ctx->ext_memo[i].src;
    }
    return id;
}

/* ---- The active set of soft-constraint assumptions ---- */

/** Words of an active set of `n` assumptions. */
#define DVS_SOFT_WORDS(n) (((n) + 63u) / 64u)

/** Assumption i is active. */
static inline int dvs_soft_is_active(const dvs_ctx_t *ctx, uint32_t i) {
    return (int)((ctx->assumption_active[i / 64u] >> (i % 64u)) & 1u);
}
/** Make assumption i active. */
static inline void dvs_soft_activate(dvs_ctx_t *ctx, uint32_t i) {
    ctx->assumption_active[i / 64u] |= 1ULL << (i % 64u);
}
/** Relax assumption i. */
static inline void dvs_soft_relax(dvs_ctx_t *ctx, uint32_t i) {
    ctx->assumption_active[i / 64u] &= ~(1ULL << (i % 64u));
}
/** Relax every assumption. */
static inline void dvs_soft_relax_all(dvs_ctx_t *ctx) {
    for (uint32_t w = 0; w < DVS_SOFT_WORDS(ctx->n_assumptions); w++)
        ctx->assumption_active[w] = 0;
}
/** Make every assumption active (the bits above n_assumptions stay 0). */
static inline void dvs_soft_activate_all(dvs_ctx_t *ctx) {
    uint32_t n = ctx->n_assumptions, nw = DVS_SOFT_WORDS(n);
    for (uint32_t w = 0; w < nw; w++)
        ctx->assumption_active[w] = ~0ULL;
    if (n % 64u) ctx->assumption_active[nw - 1] = (1ULL << (n % 64u)) - 1;
}
/** Every assumption is active. */
static inline int dvs_soft_all_active(const dvs_ctx_t *ctx) {
    uint32_t n = ctx->n_assumptions;
    for (uint32_t w = 0; w < n / 64u; w++)
        if (ctx->assumption_active[w] != ~0ULL) return 0;
    return n % 64u == 0
        || ctx->assumption_active[n / 64u] == (1ULL << (n % 64u)) - 1;
}
/** Some assumption is active. */
static inline int dvs_soft_any_active(const dvs_ctx_t *ctx) {
    for (uint32_t w = 0; w < DVS_SOFT_WORDS(ctx->n_assumptions); w++)
        if (ctx->assumption_active[w]) return 1;
    return 0;
}

/* The context's heap memory comes from ctx->alloc (dvs_alloc.h). */
static inline void *dvs_ctx_resize(dvs_ctx_t *ctx, void *p, size_t old_sz,
                                   size_t new_sz) {
    return DVS_RESIZE(ctx->alloc, p, old_sz, new_sz);
}
static inline void dvs_ctx_free(dvs_ctx_t *ctx, void *p, size_t sz) {
    if (p) DVS_RELEASE(ctx->alloc, p, sz ? sz : 1);
}
/* Drop the compile-time pin facts (_pin_facts in dvs_compile.c). */
static inline void dvs_pin_facts_free(dvs_ctx_t *ctx) {
    dvs_ctx_free(ctx, ctx->pin_val, (size_t)ctx->pin_n * sizeof(int64_t));
    dvs_ctx_free(ctx, ctx->pin_has, (size_t)ctx->pin_n);
    ctx->pin_val = NULL; ctx->pin_has = NULL; ctx->pin_n = 0;
}

/** Variable *i*'s bounds narrowed: move it up the MRV heap (dvs_search.c). */
/* Free the context's templates (dvs_instance.c). */
void dvs_instance_free(dvs_ctx_t *ctx);
void dvs_mrv_touch(dvs_ctx_t *ctx, uint32_t i);

/** Make level_marks and decisions hold at least `n` levels. A fixed-pool
 *  context cannot grow them. 0, or -1 (unchanged). */
int dvs_ctx_reserve_levels(dvs_ctx_t *ctx, uint32_t n);
/** Forget group membership of ids at or past n_vars (after a restore). */
void dvs_grp_trim(dvs_ctx_t *ctx);
/** Free the guard index (guard_ix); it is rebuilt on next use. */
void dvs_guard_ix_free(dvs_ctx_t *ctx);

/** Allocate ctx->phase_save (uninitialised) from ctx->alloc; 0 or -1. */
int dvs_ctx_alloc_phase_save(dvs_ctx_t *ctx);

/**
 * Make every per-variable table hold at least `n` variables, growing them
 * together (and the phase-save array and the clause-learning state). New
 * entries read as "nothing": a zeroed Variable, no watcher, its own alias,
 * no dist, no holes. Pointers into the tables (`Variable *`, ...) are
 * invalid after a call that grows them.
 *
 * @return 0, or -1 when memory runs out; the pool's overflow flag is then
 *         set, so compile reports DVS_COMPILE_NOMEM. In fixed mode a table
 *         cannot grow inside a checkpoint scope (restore would free it).
 */
int dvs_ctx_reserve_vars(dvs_ctx_t *ctx, uint32_t n);

/** Start using dist_offsets (all 0: no dist on any variable). */
void dvs_ctx_enable_dists(dvs_ctx_t *ctx);

/** The most propagators a context holds: Propagator.prop_id is 20 bits. */
#define DVS_MAX_PROPS 0xFFFFFu

/** As dvs_ctx_reserve_vars, for the per-propagator tables. Fails past
 *  DVS_MAX_PROPS. */
int dvs_ctx_reserve_props(dvs_ctx_t *ctx, uint32_t n);

/** Room for `k` more variables: the per-variable tables can take ids up to
 *  n_vars + k - 1. */
static inline int dvs_ctx_room(dvs_ctx_t *ctx, uint32_t k) {
    return ctx->n_vars + k <= ctx->n_vars_capacity ||
           dvs_ctx_reserve_vars(ctx, ctx->n_vars + k) == 0;
}

/** Reserve the prop_refs slot of the next propagator; 0 or -1. */
static inline int dvs_ctx_room_prop(dvs_ctx_t *ctx) {
    return ctx->n_props < ctx->n_prop_refs_capacity ||
           dvs_ctx_reserve_props(ctx, ctx->n_props + 1) == 0 ? 0 : -1;
}

/* ------------------------------------------------------------------ */
/* Accessor wrappers (thin C functions for ctypes compatibility)       */
/*                                                                     */
/* Inline equivalents are also defined below for use in C code.       */
/* ------------------------------------------------------------------ */

/** Return the lower bound of a tier-0 variable as int32_t. */
int32_t  dvs_var_lo32(const dvs_ctx_t *ctx, uint32_t var_id);

/** Return the upper bound of a tier-0 variable as int32_t. */
int32_t  dvs_var_hi32(const dvs_ctx_t *ctx, uint32_t var_id);

/** Return the lower bound of a tier-0 or tier-1 variable as int64_t. */
int64_t  dvs_var_lo64(const dvs_ctx_t *ctx, uint32_t var_id);

/** Return the upper bound of a tier-0 or tier-1 variable as int64_t. */
int64_t  dvs_var_hi64(const dvs_ctx_t *ctx, uint32_t var_id);

/** Return a pointer to the Variable struct for var_id (for tests). */
Variable *dvs_solver_get_var(const dvs_ctx_t *ctx, uint32_t var_id);

/** Return bytes used in the static pool. */
uint32_t  dvs_ctx_pool_used(const dvs_ctx_t *ctx);

/** Return the current decision level. */
uint32_t  dvs_ctx_decision_level(const dvs_ctx_t *ctx);

/** Return the total trail entry count. */
uint64_t  dvs_ctx_trail_count(const dvs_ctx_t *ctx);

/** Return the work done so far (dvs_ctx_work): what a solve's limits count.
 * A reset zeroes the conflicts' part. For tests: a count, not a time. */
uint64_t  dvs_ctx_work_count(const dvs_ctx_t *ctx);

/** Return the conflicts of the searches since the last reset (for tests). */
uint64_t  dvs_ctx_conflict_count(const dvs_ctx_t *ctx);

/** Return how many guard entries wakes and guard index builds have looked at
 * since the context was made (for tests: a work count, not a time). */
uint64_t  dvs_ctx_guard_visits(const dvs_ctx_t *ctx);

/** Return the constraint_id for propagator prop_idx, or 0 if unknown/out-of-range. */
uint32_t  dvs_prop_constraint_id(const dvs_ctx_t *ctx, uint32_t prop_idx);

/* ------------------------------------------------------------------ */
/* Inline accessors for use in C propagator code                      */
/* ------------------------------------------------------------------ */

static inline Variable *_ctx_var(const dvs_ctx_t *ctx, uint32_t var_id) {
    return &ctx->vars[var_id];
}

static inline int32_t var_lo32(const Variable *v) {
    return v->lo;
}

static inline int32_t var_hi32(const Variable *v) {
    return v->hi;
}

/* These read a TIER-1 WideBounds64 for every non-tier-0 variable. That is
 * currently exhaustive: dvs_solver_compile returns DVS_COMPILE_UNSUPPORTED_WIDTH
 * rather than creating a tier-2 variable, so no WideBoundsN reaches here.
 *
 * The assert matters because the failure mode without it is silent and
 * confusing rather than loud: WideBoundsN begins with {uint32_t n_limbs;
 * uint32_t _pad;}, so reading it as a WideBounds64 returns the LIMB COUNT as
 * the lower bound. A 65-bit variable with no constraints at all came back with
 * the domain [2, 0] -- empty -- and the solve reported UNSAT. If tier-2 search
 * is ever implemented (see _init_tier2), these need a real tier-2 arm; the
 * assert is what makes that requirement impossible to miss. */
/* Forced inline: these have so many callers that GCC otherwise emits them out
 * of line, and the calls cost up to 10% of a small solve. */
static inline __attribute__((always_inline)) int64_t var_lo64(const dvs_ctx_t *ctx, const Variable *v) {
    if (VAR_IS_TIER0(v->flags)) {
        return (v->flags & VAR_SIGNED) ? (int64_t)v->lo
                                       : (int64_t)(uint32_t)v->lo;
    }
    assert(!VAR_IS_TIER2(v->flags) && "tier-2 bounds are WideBoundsN");
    const WideBounds64 *wb =
        (const WideBounds64 *)dvs_spool_ptr(&ctx->pool, v->holes_offset);
    return wb->lo;
}

static inline __attribute__((always_inline)) int64_t var_hi64(const dvs_ctx_t *ctx, const Variable *v) {
    if (VAR_IS_TIER0(v->flags)) {
        return (v->flags & VAR_SIGNED) ? (int64_t)v->hi
                                       : (int64_t)(uint32_t)v->hi;
    }
    assert(!VAR_IS_TIER2(v->flags) && "tier-2 bounds are WideBoundsN");
    const WideBounds64 *wb =
        (const WideBounds64 *)dvs_spool_ptr(&ctx->pool, v->holes_offset);
    return wb->hi;
}

/* ------------------------------------------------------------------ */
/* Sign-aware ordering on raw 64-bit bound patterns.                    */
/*                                                                      */
/* A bound (lo/hi/literal) is stored as int64_t but, for an *unsigned*  */
/* variable, that int64_t is the bit pattern of a uint64_t value: a     */
/* full-width unsigned-64 value > INT64_MAX appears negative. So every  */
/* ORDER-sensitive operation on bound values must interpret them per    */
/* the variable's signedness. Arithmetic on the patterns (+1/-1, the    */
/* span `hi-lo`) is already correct modulo 2^64; only the comparisons   */
/* below were signed-only, which capped unsigned vars at INT64_MAX      */
/* (the "2^63 cliff" — see dv_solve_phaseG_primary_completeness_plan).  */
/* ------------------------------------------------------------------ */
static inline int var_b_lt(const Variable *v, int64_t a, int64_t b) {
    /* Unsigned ordering is needed ONLY when the domain can exceed INT64_MAX,
     * i.e. an unsigned variable of width >= 64. For narrower unsigned vars the
     * domain is [0, 2^w-1] with 2^w-1 <= INT64_MAX, so a signed compare orders
     * them identically AND — crucially — correctly treats a *negative
     * intermediate* bound (e.g. a sum propagator's `r_lo - others_hi`, which is
     * computed in signed int64 and can go below 0) as "below the domain". An
     * unconditional unsigned compare would misread that -4 as 2^64-4 and
     * fabricate a conflict. (Wide unsigned *arithmetic* on width-64 vars, where
     * a genuine 2^64-4 and an intermediate -4 are indistinguishable bit
     * patterns, stays out of scope — see Phase G §3.1 G-1d.) */
    if (!(v->flags & VAR_SIGNED) && v->width >= 64)
        return (uint64_t)a < (uint64_t)b;
    return a < b;
}
static inline int var_b_gt(const Variable *v, int64_t a, int64_t b) {
    return var_b_lt(v, b, a);
}
static inline int64_t var_b_min(const Variable *v, int64_t a, int64_t b) {
    return var_b_lt(v, a, b) ? a : b;
}
static inline int64_t var_b_max(const Variable *v, int64_t a, int64_t b) {
    return var_b_lt(v, a, b) ? b : a;
}

/* A variable's bounds are read unsigned (uint64 patterns) only for an
 * unsigned 64-bit var, signed otherwise (see var_b_lt). */
static inline int var_u64_order(const Variable *v) {
    return !(v->flags & VAR_SIGNED) && v->width >= 64;
}
/* Bound `b` of `from` as a bound in `to`'s order, into *out: 0, or +1 / -1
 * when its value lies above / below every value of `to`'s order. Across
 * orders a negative pattern is a different number on each side: 2^64-1 of
 * a u64 var is -1 to a u40 var, which `x <= y` then read as `x <= -1`. */
static inline int var_bound_to_order(const Variable *from, const Variable *to, int64_t b,
                                     int64_t *out) {
    *out = b;
    if (b >= 0 || var_u64_order(from) == var_u64_order(to)) return 0;
    return var_u64_order(from) ? 1 : -1;
}
/* Bound `a` of `av` below bound `b` of `bv`, comparing the values. */
static inline int var_val_lt(const Variable *av, int64_t a, const Variable *bv, int64_t b) {
    int c = var_bound_to_order(bv, av, b, &b);
    return c ? c > 0 : var_b_lt(av, a, b);
}

/* ------------------------------------------------------------------ */
/* Representable range of a variable, from its width and signedness.    */
/* Used to guard bound tightening against edge-crossing constants       */
/* (e.g. `v < 0` on an unsigned var, or `v > INT64_MAX` on a signed     */
/* 64-bit var where `cv + 1` would overflow).                           */
/* ------------------------------------------------------------------ */

/** Smallest value representable by `v`.  Always fits in int64_t. */
static inline int64_t var_repr_min(const Variable *v) {
    if (v->flags & VAR_SIGNED) {
        uint32_t w = v->width;
        if (w >= 64) return INT64_MIN;
        return -((int64_t)1 << (w - 1));
    }
    return 0;  /* unsigned */
}

/** Largest value representable by `v`, returned as a 64-bit pattern (compare
 *  it with the sign-aware `var_b_*` helpers, never a bare signed `<`/`>`).
 *  For unsigned width 64 this is 2^64-1 (bit pattern -1); for unsigned
 *  width > 64 (tier-2) the true max exceeds 64 bits and is handled by the
 *  wide path, so INT64_MAX is kept as the int64-domain ceiling for guards. */
static inline int64_t var_repr_max(const Variable *v) {
    uint32_t w = v->width;
    if (v->flags & VAR_SIGNED) {
        if (w >= 64) return INT64_MAX;
        return ((int64_t)1 << (w - 1)) - 1;
    }
    if (w == 64) return (int64_t)UINT64_MAX;  /* 2^64-1 as a uint64 bit pattern */
    if (w > 64)  return INT64_MAX;            /* tier-2: wide path owns the bound */
    return (int64_t)(((uint64_t)1 << w) - 1); /* w == 63: 1 << 63 overflows int64 */
}

static inline const uint64_t *var_lo_wide(const dvs_ctx_t *ctx,
                                           const Variable *v) {
    const WideBoundsN *wn =
        (const WideBoundsN *)dvs_spool_ptr(&ctx->pool, v->holes_offset);
    return (const uint64_t *)(wn + 1);
}

static inline const uint64_t *var_hi_wide(const dvs_ctx_t *ctx,
                                           const Variable *v) {
    const WideBoundsN *wn =
        (const WideBoundsN *)dvs_spool_ptr(&ctx->pool, v->holes_offset);
    return (const uint64_t *)(wn + 1) + wn->n_limbs;
}

/**
 * Compute a backjump level using trail reasons.
 *
 * Returns the decision level the search should backjump to after the most
 * recent PROP_CONFLICT. The conflicting propagator is read from
 * ctx->conflict_prop_ref.  Falls back to (decision_level - 1) when no
 * useful lower-level dependency is found.  See dvs_conflict.c for the
 * algorithm.
 */
uint32_t analyze_conflict(dvs_ctx_t *ctx);

#ifdef __cplusplus
}
#endif

/* Record a bound established in the current checkpoint scope (see
 * dvs_ctx_t.scope_log_*). Returns -1 when out of memory. */
int dvs_scope_log_bound(dvs_ctx_t *ctx, uint32_t var_id, int is_lb, int64_t bound);

#endif /* DVS_CTX_H */
