#ifndef DVS_PROPAGATOR_H
#define DVS_PROPAGATOR_H

#include <stdint.h>
#include "dvs_pool.h"   /* EXPR_NULL */

#ifdef __cplusplus
extern "C" {
#endif

/* forward declarations */
typedef struct Propagator Propagator;
typedef struct dvs_ctx_s   dvs_ctx_t;

/* ------------------------------------------------------------------ */
/* PropResult                                                          */
/* ------------------------------------------------------------------ */
typedef enum {
    PROP_OK       = 0,   /* propagated; may have tightened some bounds  */
    PROP_CONFLICT = 1,   /* empty domain detected                       */
    PROP_ENTAILED = 2,   /* constraint permanently satisfied            */
} PropResult;

/* ------------------------------------------------------------------ */
/* Propagator flags                                                    */
/* ------------------------------------------------------------------ */
#define PROP_FLAG_ENTAILED  0x01u
#define PROP_FLAG_IN_QUEUE  0x02u
#define PROP_FLAG_WIDE_WATCH 0x04u  /* watcher layout differs from PropWatchSect */
#define PROP_FLAG_IDEMPOTENT 0x08u  /* a firing leaves it at its own fixpoint, so
                                     * its own tightenings do not wake it */

/* ------------------------------------------------------------------ */
/* Event types (for watcher registration — Phase 7+)                  */
/* ------------------------------------------------------------------ */
#define EVT_LB   0x01u
#define EVT_UB   0x02u
#define EVT_SING 0x04u
#define EVT_HOLE 0x08u
#define EVT_ANY  (EVT_LB | EVT_UB | EVT_SING | EVT_HOLE)

/* ------------------------------------------------------------------ */
/* PropWatchSect                                                       */
/*                                                                     */
/* Fixed-size block immediately after the 16-byte Propagator header.  */
/* Contains watched-variable IDs and per-variable linked-list chains. */
/*                                                                     */
/* MAX_PROP_WATCHES = 4 supports up to 4-variable propagators.        */
/* (BoundsAdd needs 3: r, a, b; BitSlice/Extend need 2.)             */
/* ------------------------------------------------------------------ */
#define MAX_PROP_WATCHES 4u

typedef struct {
    uint32_t n_watches;                     /* number of watched variables */
    uint32_t var_ids[MAX_PROP_WATCHES];     /* watched variable IDs        */
    uint32_t next_watchers[MAX_PROP_WATCHES]; /* per-var watcher chain      */
} PropWatchSect;  /* 4 + 16 + 16 = 36 bytes */

/* ------------------------------------------------------------------ */
/* Propagator header — 16 bytes                                        */
/*                                                                     */
/* Immediately after the header lies a PropWatchSect (36 bytes),      */
/* followed by template-specific data.                                 */
/* ------------------------------------------------------------------ */
/* Forward declaration for LCG explanation */
struct Explanation;

struct Propagator {
    PropResult (*fire)(Propagator *self, dvs_ctx_t *ctx);  /* 8 bytes */
    /* Explanation callback for LCG (NULL if propagator doesn't support LCG).
     * Called during conflict analysis to explain why a bound was tightened. */
    int (*explain)(Propagator *self, dvs_ctx_t *ctx,
                   uint32_t var_id, uint8_t is_lb,
                   int64_t new_bound, struct Explanation *out);  /* 8 bytes */
    uint32_t    queue_next;  /* pool offset to next in FIFO queue       */
    /* All three share one uint32_t unit. `flags` is a uint32_t bit-field
     * rather than a uint8_t: MSVC starts a new storage unit when the
     * declared type changes, which made the header 32 bytes there. */
    uint32_t    prop_id  : 20;  /* < DVS_MAX_PROPS                     */
    uint32_t    priority : 4;   /* 0=high (fires first), 15=low        */
    uint32_t    flags    : 8;   /* PROP_FLAG_* bits                    */
};  /* 24 bytes (16 without explain) */
_Static_assert(sizeof(Propagator) == 24, "Propagator header must stay 24 bytes");

/* The variables propagator `p` watches; `*n` receives the count.
 *
 * A propagator watching at most MAX_PROP_WATCHES variables keeps them in the
 * PropWatchSect after its header. A PROP_FLAG_WIDE_WATCH propagator
 * (AllDifferent, SumEq, DisjClause, the placement propagators) instead keeps
 * a count, a capacity, then var_ids[capacity] and watcher_nexts[capacity].
 * Reading a wide propagator through PropWatchSect is off by one slot: it
 * takes the capacity for a variable id and misses the last variable, so
 * anything that walks the watched variables must use this. */
static inline const uint32_t *prop_watched_vars(const Propagator *p, uint32_t *n) {
    const uint32_t *w = (const uint32_t *)((const char *)p + sizeof(Propagator));
    *n = w[0];
    return (p->flags & PROP_FLAG_WIDE_WATCH) ? w + 2 : w + 1;
}

/* ------------------------------------------------------------------ */
/* PropQueue — 16-level priority FIFO                                  */
/*                                                                     */
/* Priority 0 fires first (cheap bounds propagators).                 */
/* non_empty_mask bit i set ↔ level i has at least one entry.        */
/* ------------------------------------------------------------------ */
typedef struct {
    uint16_t  non_empty_mask;
    uint16_t  _pad[3];
    uint32_t  heads[16];    /* pool offsets to queue head per level */
    uint32_t  tails[16];    /* pool offsets to queue tail per level */
} PropQueue;  /* 2 + 6 + 64 + 64 = 136 bytes */

/* ------------------------------------------------------------------ */
/* Template structs                                                    */
/*                                                                     */
/* Layout (all templates):                                            */
/*   [Propagator hdr (16)] [PropWatchSect ws (36)] [template data]   */
/*                                                                     */
/* var_ids[0..n-1] are the primary variable references.  For binary   */
/* templates: var_ids[0]=lhs, var_ids[1]=rhs.  For ternary (Add etc.) */
/* var_ids[0]=result, var_ids[1]=operand_a, var_ids[2]=operand_b.    */
/* ------------------------------------------------------------------ */

typedef struct { Propagator hdr; PropWatchSect ws; } BoundsLE_32_t;
typedef struct { Propagator hdr; PropWatchSect ws; } BoundsLT_32_t;
typedef struct { Propagator hdr; PropWatchSect ws; } BoundsEQ_32_t;
typedef struct { Propagator hdr; PropWatchSect ws; } BoundsNE_32_t;
typedef struct { Propagator hdr; PropWatchSect ws; } BoundsAdd_32_t;
typedef struct { Propagator hdr; PropWatchSect ws; } BoundsMul_32_t;
typedef struct { Propagator hdr; PropWatchSect ws; } BoundsDiv_32_t;
typedef struct { Propagator hdr; PropWatchSect ws; } BoundsMod_32_t;
typedef struct { Propagator hdr; PropWatchSect ws; } UnaryNeg_32_t;

/* BoundsLE/LT/EQ/NE/Add/Mul/Div/Mod/UnaryNeg _64 variants */
typedef struct { Propagator hdr; PropWatchSect ws; } BoundsLE_64_t;
typedef struct { Propagator hdr; PropWatchSect ws; } BoundsLT_64_t;
typedef struct { Propagator hdr; PropWatchSect ws; } BoundsEQ_64_t;
typedef struct { Propagator hdr; PropWatchSect ws; } BoundsNE_64_t;
typedef struct { Propagator hdr; PropWatchSect ws; } BoundsAdd_64_t;
typedef struct { Propagator hdr; PropWatchSect ws; } BoundsMul_64_t;
typedef struct { Propagator hdr; PropWatchSect ws; } BoundsDiv_64_t;
typedef struct { Propagator hdr; PropWatchSect ws; } BoundsMod_64_t;
typedef struct { Propagator hdr; PropWatchSect ws; } UnaryNeg_64_t;

/* ITE value: r = cond ? a : b */
typedef struct { Propagator hdr; PropWatchSect ws; } ITEValue_64_t;

/* Bitwise propagators: r = a OP b */
typedef struct { Propagator hdr; PropWatchSect ws; } BoundsBAND_64_t;
typedef struct { Propagator hdr; PropWatchSect ws; } BoundsBOR_64_t;
typedef struct { Propagator hdr; PropWatchSect ws; } BoundsBXOR_64_t;
typedef struct { Propagator hdr; PropWatchSect ws; } BoundsBNOT_64_t;

/* Shift propagators */
typedef struct { Propagator hdr; PropWatchSect ws; } BoundsSHL_64_t;
typedef struct { Propagator hdr; PropWatchSect ws; } BoundsLSHR_64_t;


/* Concat propagator: r = {hi, lo} where lo is lo_width bits wide.
   var_ids[0]=r, [1]=hi, [2]=lo */
typedef struct {
    Propagator    hdr;
    PropWatchSect ws;
    uint8_t       lo_width;
    uint8_t       _cpad[3];
} BoundsConcat_64_t;

/* InSet_32: x ∈ {elems[0], …, elems[n_elems-1]}
   Template data: n_elems (4), _pad (4), then int32_t elems[] */
typedef struct {
    Propagator  hdr;
    PropWatchSect ws;
    uint32_t    n_elems;
    uint32_t    _pad;
    /* int32_t elems[n_elems] follow immediately */
} InSet_32_t;

/* InSet_64 */
typedef struct {
    Propagator  hdr;
    PropWatchSect ws;
    uint32_t    n_elems;
    uint32_t    _pad;
    /* int64_t elems[n_elems] follow immediately */
} InSet_64_t;

/* InRanges_64: x in [lo0,hi0] U ... U [lo{n-1},hi{n-1}] */
typedef struct {
    Propagator  hdr;
    PropWatchSect ws;
    uint32_t    n_ranges;
    uint32_t    _pad;
    /* int64_t los[n_ranges] then int64_t his[n_ranges] follow immediately */
} InRanges_64_t;

/* Implication_32: guard → (var ≤/≥ bound)
   var_ids[0]=guard, var_ids[1]=var
   is_ub=1 → enforce UB (var ≤ bound); is_ub=0 → enforce LB (var ≥ bound) */
typedef struct {
    Propagator  hdr;
    PropWatchSect ws;
    int32_t     bound;
    uint8_t     is_ub;
    uint8_t     _pad[3];
} Implication_32_t;

/* Implication over a tier-1 (int64) var: guard → (var ≤/≥ bound). */
typedef struct {
    Propagator  hdr;
    PropWatchSect ws;
    int64_t     bound;
    uint8_t     is_ub;
    uint8_t     _pad[7];
} Implication_64_t;

/* Reification_32: guard ↔ (x ≤ y) */
typedef struct { Propagator hdr; PropWatchSect ws; } Reification_32_t;
typedef struct { Propagator hdr; PropWatchSect ws; } Reification_64_t;

/* ReificationEq: guard ↔ (x == y), var_ids[0]=guard, [1]=x, [2]=y */
typedef struct { Propagator hdr; PropWatchSect ws; } ReificationEq_32_t;
typedef struct { Propagator hdr; PropWatchSect ws; } ReificationEq_64_t;


/* BvAddConst_64: r = (x + c) mod 2^width  (BV modular add with constant).
   var_ids[0]=r, var_ids[1]=x.  Width is 1..64. */
typedef struct {
    Propagator    hdr;
    PropWatchSect ws;
    uint64_t      c;        /* reduced mod 2^width */
    uint8_t       width;    /* 1..64 */
    uint8_t       _cpad[7];
} BvAddConst_64_t;

/* BvBin_64: modular fixed-width 2's-complement var-var arithmetic.
   r = (a op b) mod 2^width  for op in {ADD, SUB, MUL, SHL}.
   var_ids[0]=r, var_ids[1]=a, var_ids[2]=b.  Width is 1..63.
   Operand and result signedness is read from the Variable flags. */
typedef struct {
    Propagator    hdr;
    PropWatchSect ws;
    uint8_t       width;    /* 1..63 */
    uint8_t       _bpad[7];
} BvBin_64_t;

/* BitSlice_32: r = a[hi_bit:lo_bit]  var_ids[0]=r, var_ids[1]=a */
typedef struct {
    Propagator  hdr;
    PropWatchSect ws;
    uint8_t     hi_bit;
    uint8_t     lo_bit;
    uint8_t     _pad[2];
} BitSlice_32_t;
typedef struct {
    Propagator  hdr;
    PropWatchSect ws;
    uint8_t     hi_bit;
    uint8_t     lo_bit;
    uint8_t     _pad[2];
} BitSlice_64_t;

/* ------------------------------------------------------------------ */
/* Queue management                                                    */
/* ------------------------------------------------------------------ */

/** Enqueue a propagator (no-op if already queued or entailed). */
void prop_enqueue(dvs_ctx_t *ctx, uint32_t prop_ref);

/** Set a guard variable on a propagator. When guard is 0, propagator is
 *  entailed; when guard is undecided (lo!=hi), propagator is skipped;
 *  when guard is 1, propagator fires normally. */
void prop_set_guard(dvs_ctx_t *ctx, uint32_t prop_ref, uint32_t guard_var_id);

/* ------------------------------------------------------------------ */
/* Domain-tightening functions                                        */
/*                                                                     */
/* These are the canonical way for propagators to modify variable     */
/* domains.  Each function:                                           */
/*   1. No-ops if the new bound is not tighter.                       */
/*   2. Records the old bound in the trail and applies the change.    */
/*   3. Returns PROP_CONFLICT if the domain becomes empty.            */
/*   4. Wakes all watchers on the variable.                           */
/* ------------------------------------------------------------------ */

PropResult ctx_tighten_lb32(dvs_ctx_t *ctx, uint32_t var_id, int32_t new_lb);
PropResult ctx_tighten_ub32(dvs_ctx_t *ctx, uint32_t var_id, int32_t new_ub);
PropResult ctx_tighten_lb64(dvs_ctx_t *ctx, uint32_t var_id, int64_t new_lb);
/* Past the trail cap, the thrash or work limit, or the deadline: what the
 * propagation loop checks every 1024 firings (sets thrash_hit / work_hit). */
int dvs_prop_over_budget(dvs_ctx_t *ctx);
PropResult ctx_tighten_ub64(dvs_ctx_t *ctx, uint32_t var_id, int64_t new_ub);

/* ------------------------------------------------------------------ */
/* Propagation loop                                                    */
/* ------------------------------------------------------------------ */

/**
 * Run the propagation loop until fixedpoint or conflict.
 *
 * @return PROP_OK on fixedpoint, PROP_CONFLICT if any domain empties.
 */
PropResult dvs_solver_propagate(dvs_ctx_t *ctx);

/* dvs_reach.c: the reach propagator's fire (for prop_fire_name). */
PropResult dvs_reach_fire(Propagator *self, dvs_ctx_t *ctx);
/* dvs_reach.c: post a reach propagator; `compiling` from the problem compile
 * (no engine switch, discard or propagation). 0, -1 bad/no memory, -2 conflict. */
int dvs_reach_post(dvs_ctx_t *ctx, uint32_t n_layers, uint32_t n_fields,
                   const uint32_t *layer_vars, const uint32_t *label_vars,
                   uint32_t n_states, const int64_t *states,
                   uint32_t n_edges, const uint32_t *edge_from,
                   const int64_t *edge_label, const uint32_t *edge_to, int compiling);

/**
 * Run propagation only (no search).  Returns PROP_OK or PROP_CONFLICT.
 * Useful for fast feasibility checks.
 */
PropResult dvs_solver_propagate_only(dvs_ctx_t *ctx);

/* ------------------------------------------------------------------ */
/* Propagator constructors                                             */
/*                                                                     */
/* Each constructor:                                                   */
/*   - Allocates the propagator in ctx's static pool.                 */
/*   - Registers watchers for all variable IDs.                       */
/*   - Enqueues the propagator for an initial firing.                 */
/*   - Returns the pool offset (PropRef), or EXPR_NULL on failure.    */
/* ------------------------------------------------------------------ */

uint32_t prop_add_bounds_le_32(dvs_ctx_t *ctx, uint32_t x_id, uint32_t y_id, uint8_t priority);
uint32_t prop_add_bounds_lt_32(dvs_ctx_t *ctx, uint32_t x_id, uint32_t y_id, uint8_t priority);
uint32_t prop_add_bounds_eq_32(dvs_ctx_t *ctx, uint32_t x_id, uint32_t y_id, uint8_t priority);
uint32_t prop_add_bounds_ne_32(dvs_ctx_t *ctx, uint32_t x_id, uint32_t y_id, uint8_t priority);
uint32_t prop_add_bounds_add_32(dvs_ctx_t *ctx, uint32_t r_id, uint32_t a_id, uint32_t b_id, uint8_t priority);
uint32_t prop_add_bounds_mul_32(dvs_ctx_t *ctx, uint32_t r_id, uint32_t a_id, uint32_t b_id, uint8_t priority);
uint32_t prop_add_bounds_div_32(dvs_ctx_t *ctx, uint32_t r_id, uint32_t a_id, uint32_t b_id, uint8_t priority);
uint32_t prop_add_bounds_mod_32(dvs_ctx_t *ctx, uint32_t r_id, uint32_t a_id, uint32_t b_id, uint8_t priority);
uint32_t prop_add_unary_neg_32(dvs_ctx_t *ctx, uint32_t r_id, uint32_t a_id, uint8_t priority);

uint32_t prop_add_bounds_le_64(dvs_ctx_t *ctx, uint32_t x_id, uint32_t y_id, uint8_t priority);
uint32_t prop_add_bounds_lt_64(dvs_ctx_t *ctx, uint32_t x_id, uint32_t y_id, uint8_t priority);
uint32_t prop_add_bounds_eq_64(dvs_ctx_t *ctx, uint32_t x_id, uint32_t y_id, uint8_t priority);
/* Whether p is a bounds_eq propagator, `x == y`: two names for one value. */
int prop_is_bounds_eq(const Propagator *p);
uint32_t prop_add_bounds_ne_64(dvs_ctx_t *ctx, uint32_t x_id, uint32_t y_id, uint8_t priority);
/* x != K for a tier-2 (65..128-bit) x; k is K's width-bit pattern in two
 * little-endian words. Steps x's bound past K when it reaches it. */
uint32_t prop_add_wide_ne_const(dvs_ctx_t *ctx, uint32_t x_id, const uint64_t *k,
                                uint8_t priority);
/* x <= y (x < y when strict), x == y, x != y for tier-2 x and y of one
 * width (65..128) and signedness, on their wide bounds. */
uint32_t prop_add_wide_le(dvs_ctx_t *ctx, uint32_t x_id, uint32_t y_id, int strict,
                          uint8_t priority);
uint32_t prop_add_wide_eq(dvs_ctx_t *ctx, uint32_t x_id, uint32_t y_id, uint8_t priority);
uint32_t prop_add_wide_ne(dvs_ctx_t *ctx, uint32_t x_id, uint32_t y_id, uint8_t priority);
/* r == a + b (a - b when sub) modulo 2^width, width 65..128. sid[0] is r
 * (a tier-2 var); sid[1], sid[2] are a and b: tier-2 vars of r's width and
 * sign, or UINT32_MAX for a constant whose width-bit pattern is k[i]. */
uint32_t prop_add_wide_arith(dvs_ctx_t *ctx, const uint32_t *sid,
                             const uint64_t (*k)[2], uint32_t width, int sub,
                             uint8_t priority);
/* w == zero_extend(n): w tier-2 unsigned (65..128), n an unsigned narrow
 * var of at most 63 bits; bounds copied both ways. */
uint32_t prop_add_wide_zext(dvs_ctx_t *ctx, uint32_t w_id, uint32_t n_id, uint8_t priority);
uint32_t prop_add_bounds_add_64(dvs_ctx_t *ctx, uint32_t r_id, uint32_t a_id, uint32_t b_id, uint8_t priority);
/** Modular BV add with constant: r = (x + c) mod 2^width. width is 1..64. */
uint32_t prop_add_bvadd_const_64(dvs_ctx_t *ctx, uint32_t r_id, uint32_t x_id,
                                  uint64_t c, uint8_t width, uint8_t priority);
/** Modular fixed-width 2's-complement var-var arithmetic (width 1..63):
 *  r = (a + b) mod 2^width / (a - b) / (a * b) / (a << b). */
uint32_t prop_add_bvadd_64(dvs_ctx_t *ctx, uint32_t r_id, uint32_t a_id, uint32_t b_id, uint8_t width, uint8_t priority);
uint32_t prop_add_bvsub_64(dvs_ctx_t *ctx, uint32_t r_id, uint32_t a_id, uint32_t b_id, uint8_t width, uint8_t priority);
uint32_t prop_add_bvmul_64(dvs_ctx_t *ctx, uint32_t r_id, uint32_t a_id, uint32_t b_id, uint8_t width, uint8_t priority);
uint32_t prop_add_bvshl_64(dvs_ctx_t *ctx, uint32_t r_id, uint32_t a_id, uint32_t b_id, uint8_t width, uint8_t priority);
uint32_t prop_add_bounds_mul_64(dvs_ctx_t *ctx, uint32_t r_id, uint32_t a_id, uint32_t b_id, uint8_t priority);
uint32_t prop_add_bounds_div_64(dvs_ctx_t *ctx, uint32_t r_id, uint32_t a_id, uint32_t b_id, uint8_t priority);
uint32_t prop_add_bounds_mod_64(dvs_ctx_t *ctx, uint32_t r_id, uint32_t a_id, uint32_t b_id, uint8_t priority);
uint32_t prop_add_unary_neg_64(dvs_ctx_t *ctx, uint32_t r_id, uint32_t a_id, uint8_t priority);

/** ITE value propagator: r = cond ? a : b.
 *  var_ids[0]=r, var_ids[1]=cond, var_ids[2]=a, var_ids[3]=b */
uint32_t prop_add_ite_value_64(dvs_ctx_t *ctx, uint32_t r_id,
                                uint32_t cond_id, uint32_t a_id,
                                uint32_t b_id, uint8_t priority);

/** Bitwise AND: r = a & b.  var_ids[0]=r, [1]=a, [2]=b */
uint32_t prop_add_bounds_band_64(dvs_ctx_t *ctx, uint32_t r_id,
                                  uint32_t a_id, uint32_t b_id,
                                  uint8_t priority);
/** Bitwise OR: r = a | b */
uint32_t prop_add_bounds_bor_64(dvs_ctx_t *ctx, uint32_t r_id,
                                 uint32_t a_id, uint32_t b_id,
                                 uint8_t priority);
/** Bitwise XOR: r = a ^ b */
uint32_t prop_add_bounds_bxor_64(dvs_ctx_t *ctx, uint32_t r_id,
                                  uint32_t a_id, uint32_t b_id,
                                  uint8_t priority);
/** Bitwise NOT: r = ~a.  var_ids[0]=r, [1]=a */
uint32_t prop_add_bounds_bnot_64(dvs_ctx_t *ctx, uint32_t r_id,
                                  uint32_t a_id, uint8_t priority);

/** Left shift: r = a << b.  var_ids[0]=r, [1]=a, [2]=b */
uint32_t prop_add_bounds_shl_64(dvs_ctx_t *ctx, uint32_t r_id,
                                 uint32_t a_id, uint32_t b_id,
                                 uint8_t priority);
/** Logical right shift: r = a >> b */
uint32_t prop_add_bounds_lshr_64(dvs_ctx_t *ctx, uint32_t r_id,
                                  uint32_t a_id, uint32_t b_id,
                                  uint8_t priority);


/** Concat: r = {hi, lo}. lo_width is the bit width of lo.
 *  var_ids[0]=r, [1]=hi, [2]=lo */
uint32_t prop_add_bounds_concat_64(dvs_ctx_t *ctx, uint32_t r_id,
                                    uint32_t hi_id, uint32_t lo_id,
                                    uint8_t lo_width, uint8_t priority);

/**
 * InSet: x ∈ {elems[0], …, elems[n_elems-1]}.
 * @param elems  Array of int32_t allowed values.
 */
uint32_t prop_add_in_set_32(dvs_ctx_t *ctx, uint32_t x_id,
                             uint32_t n_elems, const int32_t *elems,
                             uint8_t priority);
uint32_t prop_add_in_set_64(dvs_ctx_t *ctx, uint32_t x_id,
                             uint32_t n_elems, const int64_t *elems,
                             uint8_t priority);
/**
 * Multi-range membership: x in [los[0],his[0]] U ... U [los[n-1],his[n-1]].
 * Sound interval propagator: narrows x's [lo,hi] to the hull of the feasible
 * ranges and conflicts when no range overlaps x's domain (which also rejects a
 * singleton that lands in a gap). Distribution over the ranges is supplied
 * separately by add_dist; this propagator only enforces membership.
 */
uint32_t prop_add_in_ranges_64(dvs_ctx_t *ctx, uint32_t x_id,
                                uint32_t n_ranges, const int64_t *los,
                                const int64_t *his, uint8_t priority);

/**
 * Implication: guard=true → (var ≤ bound) if is_ub, or (var ≥ bound) otherwise.
 * var_ids[0]=guard, var_ids[1]=var.
 */
uint32_t prop_add_implication_32(dvs_ctx_t *ctx,
                                  uint32_t guard_id, uint32_t var_id,
                                  int32_t bound, uint8_t is_ub,
                                  uint8_t priority);
uint32_t prop_add_implication_64(dvs_ctx_t *ctx,
                                  uint32_t guard_id, uint32_t var_id,
                                  int64_t bound, uint8_t is_ub,
                                  uint8_t priority);

uint32_t prop_add_reification_32(dvs_ctx_t *ctx, uint32_t guard_id,
                                   uint32_t x_id, uint32_t y_id,
                                   uint8_t priority);
uint32_t prop_add_reification_64(dvs_ctx_t *ctx, uint32_t guard_id,
                                   uint32_t x_id, uint32_t y_id,
                                   uint8_t priority);

uint32_t prop_add_reification_eq_32(dvs_ctx_t *ctx, uint32_t guard_id,
                                     uint32_t x_id, uint32_t y_id,
                                     uint8_t priority);
uint32_t prop_add_reification_eq_64(dvs_ctx_t *ctx, uint32_t guard_id,
                                     uint32_t x_id, uint32_t y_id,
                                     uint8_t priority);

uint32_t prop_add_bit_slice_32(dvs_ctx_t *ctx, uint32_t r_id, uint32_t a_id,
                                uint8_t hi_bit, uint8_t lo_bit, uint8_t priority);
uint32_t prop_add_bit_slice_64(dvs_ctx_t *ctx, uint32_t r_id, uint32_t a_id,
                                uint8_t hi_bit, uint8_t lo_bit, uint8_t priority);
void prop_add_lowslice_mod_links(dvs_ctx_t *ctx);


/* ------------------------------------------------------------------ */
/* AllDifferent: x0, x1, ..., xN are all distinct                    */
/*                                                                     */
/* Uses PROP_FLAG_WIDE_WATCH because it watches more variables than   */
/* PropWatchSect supports (>4).  _wake_var checks this flag to use    */
/* the custom watcher_nexts array instead of PropWatchSect.           */
/* Sized to its variable count: var_ids[_capacity], then              */
/* watcher_nexts[_capacity], then the fire scratch (int64_t lo[n],    */
/* hi[n], then uint32_t order[n]), so there is no variable limit.     */
/* ------------------------------------------------------------------ */
typedef struct {
    Propagator    hdr;
    uint32_t      n_vars;
    uint32_t      _capacity;   /* var_ids/watcher_nexts entries (= n_vars) */
    uint32_t      var_ids[];   /* var_ids[_capacity], watcher_nexts[_capacity] */
} AllDifferent_t;

/**
 * AllDifferent constraint: all watched variables must have distinct values.
 *
 * @param n_vars   Number of variables (>= 2).
 * @param var_ids  Array of variable IDs.
 * @param priority Queue priority level.
 * @return Pool offset of the propagator, or EXPR_NULL on failure.
 */
uint32_t prop_add_all_different(dvs_ctx_t *ctx, uint32_t n_vars,
                                 const uint32_t *var_ids, uint8_t priority);


/* ------------------------------------------------------------------ */
/* DisjClause: (v0 op0 c0) OR (v1 op1 c1) OR ... (up to 16 disjuncts) */
/*                                                                     */
/* Each disjunct is `var op constant` or `var op var`. When all but   */
/* one are falsified by the current bounds, the survivor is enforced. */
/* Uses uint32_t for op to avoid including dvs_problem.h.             */
/*                                                                     */
/* Uses PROP_FLAG_WIDE_WATCH: up to 2 variables per disjunct is more  */
/* than PropWatchSect holds. The watch list holds each variable once. */
/* ------------------------------------------------------------------ */
#define MAX_DISJ_CLAUSES 16u
#define MAX_DISJ_WATCHES (2u * MAX_DISJ_CLAUSES)

typedef struct {
    Propagator    hdr;
    uint32_t      n_vars;      /* distinct watched variables */
    uint32_t      _capacity;   /* MAX_DISJ_WATCHES */
    uint32_t      var_ids[MAX_DISJ_WATCHES];
    uint32_t      watcher_nexts[MAX_DISJ_WATCHES];
    uint32_t      n_clauses;
    struct {
        uint32_t var_id;
        uint32_t op;       /* DVS_BIN_EQ / DVS_BIN_NEQ / DVS_BIN_LT / DVS_BIN_LTE / DVS_BIN_GT / DVS_BIN_GTE */
        int64_t  constant;
        uint32_t rhs_var_id;  /* UINT32_MAX = use constant; else = var-var */
    } clauses[MAX_DISJ_CLAUSES];
} DisjClause_t;

uint32_t prop_add_disj_clause(dvs_ctx_t *ctx,
                               uint32_t n_clauses,
                               const uint32_t *var_ids,
                               const uint32_t *ops,
                               const int64_t *constants,
                               uint8_t priority,
                               const uint32_t *rhs_var_ids);

/**
 * If `p` is a DisjClause whose disjuncts are ALL `v == <const>` over the SAME
 * variable -- i.e. the `x inside {a, b, c}` shape -- report `v` and the
 * constant set.
 *
 * Lets the compiler recognise a disjunction whose solution set is an explicit
 * finite set, which it can then install as an exact domain rather than the
 * interval hull _disj_hull derives at propagation time.
 *
 * @return number of constants written to out_vals, or 0 if `p` is not a
 *         DisjClause or does not have that shape.
 */
uint32_t prop_disj_eq_set(const Propagator *p, uint32_t *out_var,
                          int64_t *out_vals, uint32_t max_vals);

/* What the value picker (dvs_search.c, the pick domain) reads from a
 * propagator. The watched variables are, in order:
 *   PPK_EQ       x, y                 x == y
 *   PPK_BAND     r, a, b              r == a & b
 *   PPK_SHL      r, a, k              r == a << k (bounded or modular)
 *   PPK_MOD      r, a, b              r == a % b
 *   PPK_SLICE    r, a                 r == a[*hi_bit:*lo_bit]
 *   PPK_REIF_LE  g, x, y              g <-> (x <= y)
 *   PPK_REIF_EQ  g, x, y              g <-> (x == y)
 *   PPK_ITE      r, c, a, b           r == (c ? a : b)
 *   PPK_ADD      r, a, b              r == a + b
 *   PPK_CONCAT   r, hi, lo            r == {hi, lo}, lo *lo_bit bits wide
 *   PPK_DISJ     a DisjClause_t
 *   PPK_POPCNT   r, x                 r == $countones(x)
 * Anything else is PPK_OTHER. */
typedef enum {
    PPK_OTHER = 0, PPK_EQ, PPK_BAND, PPK_SHL, PPK_MOD, PPK_SLICE,
    PPK_REIF_LE, PPK_REIF_EQ, PPK_ITE, PPK_ADD, PPK_CONCAT, PPK_DISJ, PPK_POPCNT
} dvs_pick_kind_t;
dvs_pick_kind_t prop_pick_kind(const Propagator *p, uint32_t *hi_bit, uint32_t *lo_bit);

/* ------------------------------------------------------------------ */
/* SumEq: result == var_ids[1] + ... + var_ids[n_vars-1]              */
/*                                                                     */
/* Uses PROP_FLAG_WIDE_WATCH for variable-length watch list.           */
/* var_ids[0] = result, var_ids[1..] = summands. Sized to its summand  */
/* count: var_ids[_capacity] is followed by watcher_nexts[_capacity]   */
/* (the generic wide-watch layout), so there is no summand limit.      */
/* ------------------------------------------------------------------ */
typedef struct {
    Propagator    hdr;
    uint32_t      n_vars;      /* total watched vars (1 result + N summands) */
    uint32_t      _capacity;   /* var_ids/watcher_nexts entries (= n_vars) */
    uint32_t      var_ids[];   /* var_ids[_capacity], watcher_nexts[_capacity] */
} SumEq_32_t;

/**
 * Sum-equality constraint: result == sum of summand variables.
 *
 * @param result_id   Variable ID for the result.
 * @param n_summands  Number of summand variables (>= 1).
 * @param summand_ids Array of summand variable IDs.
 * @param priority    Queue priority level.
 * @return Pool offset of the propagator, or EXPR_NULL on failure.
 */
uint32_t prop_add_sum_eq_32(dvs_ctx_t *ctx, uint32_t result_id,
                             uint32_t n_summands, const uint32_t *summand_ids,
                             uint8_t priority);

/* ------------------------------------------------------------------ */
/* Countones_32: result == popcount(operand)                           */
/* ------------------------------------------------------------------ */
typedef struct { Propagator hdr; PropWatchSect ws; } Countones_32_t;

uint32_t prop_add_countones_32(dvs_ctx_t *ctx, uint32_t result_id,
                                uint32_t operand_id, uint8_t priority);

/* ------------------------------------------------------------------ */
/* Clog2_32: result == ceil(log2(operand))                             */
/* ------------------------------------------------------------------ */
typedef struct { Propagator hdr; PropWatchSect ws; } Clog2_32_t;

uint32_t prop_add_clog2_32(dvs_ctx_t *ctx, uint32_t result_id,
                            uint32_t operand_id, uint8_t priority);

#ifdef __cplusplus
}
#endif

#endif /* DVS_PROPAGATOR_H */
