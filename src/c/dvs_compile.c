#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include "dvs_ctx.h"
#include "dvs_search.h"
#include "dvs_oracle_hooks.h"
#include "dvs_relate.h"
#include "dvs_diffcycle.h"
#include "dvs_propagator.h"
#include "dvs_problem.h"
#include "dvs_sv.h"
#include "dvs_i128.h"
#include "dvs_engine.h"
#include "dvs_wide.h"
#include "dvs_lcg.h"

/* Helpers kept out of recursive frames (_compile_constraint and friends),
 * so a level of nesting does not pay for their locals. */
#if defined(_MSC_VER)
#define DVS_NOINLINE __declspec(noinline)
#elif defined(__GNUC__)
#define DVS_NOINLINE __attribute__((noinline))
#else
#define DVS_NOINLINE
#endif

/* ------------------------------------------------------------------ */
/* Internal helpers                                                    */
/* ------------------------------------------------------------------ */

/** Initialise a tier-0 Variable (width ≤ 32). */
static void _init_tier0(Variable *v, uint32_t width, uint8_t flags,
                         int64_t lo, int64_t hi) {
    v->lo           = (int32_t)lo;
    v->hi           = (int32_t)hi;
    v->holes_offset = 0;
    v->width        = width;
    v->flags        = (flags & ~(VAR_TIER1 | VAR_TIER2));
    v->_pad         = 0;
}

/** Initialise a tier-1 Variable (33–64 bits); allocates WideBounds64. */
static int _init_tier1(dvs_ctx_t *ctx, Variable *v, uint32_t width,
                        uint8_t flags, int64_t lo, int64_t hi) {
    uint32_t ref = dvs_spool_alloc(&ctx->pool,
                                  (uint32_t)sizeof(WideBounds64),
                                  (uint32_t)_Alignof(WideBounds64));
    if (ref == EXPR_NULL) return -1;

    WideBounds64 *wb = (WideBounds64 *)dvs_spool_ptr(&ctx->pool, ref);
    wb->lo = lo;
    wb->hi = hi;

    v->lo           = 0;
    v->hi           = 0;
    v->holes_offset = ref;
    v->width        = width;
    v->flags        = (uint8_t)((flags & ~VAR_TIER2) | VAR_TIER1);
    v->_pad         = 0;
    return 0;
}

/** Initialise a compile-time singleton var holding the integer constant `cv`.
 *
 * Used where a constant operand, or the constant side of `binop == const`, is
 * turned into a pinned variable so a var-var propagator can be reused. The
 * value is an INTEGER, so the variable must be able to represent it:
 *   - a negative value is SIGNED. Leaving it unsigned told every propagator
 *     that reads the flags to use unsigned semantics on a negative number;
 *     for `(x % 3) == -2` that selected the floored remainder.
 *   - a value outside int32 cannot live in tier-0 storage (it was silently
 *     truncated by _init_tier0); it gets a 64-bit tier-1 var instead.
 *   - `width` is the width of the value the var stands for. Above 32 the var
 *     is tier-1 at that width (the modular bv* propagators wrap at the result
 *     var's width, so a narrower pin wraps a wider expression early).
 * An in-range constant standing for a <= 32-bit value keeps the historical
 * tier-0 width-32 shape, so propagator selection for it is unchanged.
 *
 * @return 0 on success, -1 on pool exhaustion (caller declines the compile).
 */
static int _init_const_singleton(dvs_ctx_t *ctx, Variable *v, int64_t cv,
                                 uint8_t flags, uint32_t width) {
    if (cv < 0) flags |= VAR_SIGNED;
    if (width <= 32 && cv >= INT32_MIN && cv <= INT32_MAX) {
        _init_tier0(v, 32, flags, cv, cv);
        return 0;
    }
    if (width <= 32 || width > 64) width = 64;
    return _init_tier1(ctx, v, width, flags, cv, cv);
}

/* Tier-2 (> 64-bit) variables are set up by dvs_var_init_wide (dvs_wide.c).
 * dvs_solver_compile uses it only when dvs_wide_accept is on and the width
 * is at most DVS_WIDE_SEARCH_MAX, and then only if _wide_gate finds every
 * constraint on the variable supported; otherwise, and on every add path,
 * the answer is DVS_COMPILE_UNSUPPORTED_WIDTH. */
static int _wide_gate(const dvs_ctx_t *ctx, dvs_problem_t *sp, int strict);
static int _wide_split_scan(const dvs_ctx_t *ctx, dvs_problem_t *sp, uint8_t *cand, uint32_t n);

/* ------------------------------------------------------------------ */
/* Helper: should a variable use 64-bit propagators?                   */
/*                                                                     */
/* Returns true when the variable's actual storage is tier-1 or above, */
/* regardless of its declared width.  This covers unsigned 32-bit vars */
/* that have been promoted to tier-1 to avoid int32 overflow.          */
/* ------------------------------------------------------------------ */
static int _var_needs_wide(const dvs_ctx_t *ctx, uint32_t var_id) {
    return !VAR_IS_TIER0(ctx->vars[var_id].flags);
}

/* ------------------------------------------------------------------ */
/* _compile_constraint — DAG → propagator translation                  */
/* ------------------------------------------------------------------ */

/* Helper: is this dvs_expr_t an ExprVar?  Returns var_id via out_id. */
static void _rel_collect_all(dvs_ctx_t *ctx, dvs_problem_t *sp);
static void _rel_note(dvs_ctx_t *ctx, dvs_problem_t *sp, dvs_expr_t ref, uint32_t g);
static void _rel_note_eq(dvs_ctx_t *ctx, uint32_t g, int neg, uint32_t x, uint32_t y);
static void _rel_note_arm(dvs_ctx_t *ctx, uint32_t disj, uint32_t arm, uint32_t op,
                          uint32_t x, uint32_t y);

/* ---- Shared operands ----
 * An expression is a graph: a front end may use one node many times, and the
 * lowering of a typed division names its operands several times
 * (_typed_node, dvs_sv.c). Compiled once per use, nested sharing took time
 * and variables exponential in the depth. So a node compiles once per
 * compile: its value per requested width, its truth, and its width and
 * signedness per depth (those walks are capped by depth).
 * Reuse is sound anywhere in the same compile, under a condition or a soft
 * constraint too: a node's variable is defined by propagators that always
 * hold (r == a op b, g <-> cond), and only the implication or select that
 * reads it is conditional. A gate put on a whole constraint reifies it first
 * (_compile_gated_constraint). Nothing is kept from one compile to the next,
 * where a restore may have removed the variables. Best effort: without
 * memory a node just compiles again. Failures are not kept. */
typedef struct DvsNodeMemo { uint64_t key; uint32_t val; } DvsNodeMemo;
enum { NODE_VALUE = 1, NODE_BOOL, NODE_WIDTH, NODE_SIGNED, NODE_FIRST };
#define NODE_ARG_MAX 0x0fffffffu

static uint64_t _node_key(dvs_expr_t ref, int what, uint32_t arg) {
    return ((uint64_t)ref << 32) | ((uint32_t)what << 28) | arg;
}

static uint32_t _node_slot(const DvsNodeMemo *t, uint32_t cap, uint64_t key) {
    uint32_t i = (uint32_t)((key * 0x9E3779B97F4A7C15ULL) >> 32) & (cap - 1);
    while (t[i].key && t[i].key != key) i = (i + 1) & (cap - 1);
    return i;
}

static int _node_get(const dvs_ctx_t *ctx, uint64_t key, uint32_t *val) {
    if (!ctx->node_memo) return 0;
    const DvsNodeMemo *m = &ctx->node_memo[_node_slot(ctx->node_memo, ctx->node_memo_cap, key)];
    if (m->key != key) return 0;
    *val = m->val;
    return 1;
}

static void _node_put(dvs_ctx_t *ctx, uint64_t key, uint32_t val) {
    if (2 * (ctx->n_node_memo + 1) > ctx->node_memo_cap) {
        uint32_t cap = ctx->node_memo_cap ? 2 * ctx->node_memo_cap : 64;
        if (!cap) return;
        DvsNodeMemo *t = (DvsNodeMemo *)calloc(cap, sizeof *t);
        if (!t) return;
        for (uint32_t i = 0; i < ctx->node_memo_cap; i++)
            if (ctx->node_memo[i].key)
                t[_node_slot(t, cap, ctx->node_memo[i].key)] = ctx->node_memo[i];
        free(ctx->node_memo);
        ctx->node_memo = t;
        ctx->node_memo_cap = cap;
    }
    DvsNodeMemo *m = &ctx->node_memo[_node_slot(ctx->node_memo, ctx->node_memo_cap, key)];
    if (!m->key) ctx->n_node_memo++;
    m->key = key;
    m->val = val;
}

static void _node_forget(dvs_ctx_t *ctx) {
    if (!ctx) return;
    free(ctx->node_memo);
    ctx->node_memo = NULL;
    ctx->node_memo_cap = ctx->n_node_memo = 0;
    free(ctx->node_seen);
    ctx->node_seen = NULL;
    ctx->node_seen_cap = ctx->n_node_seen = 0;
}

static inline uint32_t _resolve(const dvs_ctx_t *ctx, uint32_t vid);

/* ---- Equal operands ----
 * Constraints have no way to name a subexpression, so `x * y >= lo; x * y <=
 * hi` holds two nodes for one value. Compiled apart, neither product sees the
 * bound on the other, and the search ran out of its budget. The nodes seen in
 * a compile are kept by content, operands by their own first equal, and equal
 * ones share a memo entry. */
typedef struct DvsNodeSeen { uint32_t w[6]; dvs_expr_t ref; } DvsNodeSeen;   /* w[0] 0: free */

static uint32_t _seen_slot(const DvsNodeSeen *t, uint32_t cap, const uint32_t *w) {
    uint64_t h = 0;
    for (int i = 0; i < 6; i++) h = (h ^ w[i]) * 0x9E3779B97F4A7C15ULL, h ^= h >> 32;
    uint32_t i = (uint32_t)h & (cap - 1);
    while (t[i].w[0] && memcmp(t[i].w, w, sizeof t[i].w) != 0) i = (i + 1) & (cap - 1);
    return i;
}

/* The first node of this compile equal to `ref`, or `ref` itself: also for a
 * kind not compared here, and without memory or stack. */
static dvs_expr_t _node_first(dvs_ctx_t *ctx, dvs_problem_t *sp, dvs_expr_t ref) {
    uint32_t first;
    if (ref == EXPR_NULL || dvs_stack_low(&ctx->stack_guard)) return ref;
    if (_node_get(ctx, _node_key(ref, NODE_FIRST, 0), &first)) return first;
    const void *n = dvs_pool_ptr(&sp->pool, ref);
    const ExprKind k = *(const ExprKind *)n;
    uint32_t w[6] = { (uint32_t)k + 1 };
    switch (k) {
    case EXPR_VAR: w[1] = _resolve(ctx, ((const ExprVar *)n)->var_id); break;
    case EXPR_CONST: {
        const ExprConst *e = (const ExprConst *)n;
        w[1] = e->width; w[2] = e->is_signed;
        w[3] = (uint32_t)e->value; w[4] = (uint32_t)((uint64_t)e->value >> 32);
        break;
    }
    case EXPR_BINARY: {
        const ExprBinary *e = (const ExprBinary *)n;
        w[1] = e->op; w[2] = _node_first(ctx, sp, e->lhs); w[3] = _node_first(ctx, sp, e->rhs);
        break;
    }
    case EXPR_UNARY: {
        const ExprUnary *e = (const ExprUnary *)n;
        w[1] = e->op; w[2] = _node_first(ctx, sp, e->operand);
        break;
    }
    case EXPR_ITE: {
        const ExprITE *e = (const ExprITE *)n;
        w[1] = _node_first(ctx, sp, e->cond);
        w[2] = _node_first(ctx, sp, e->then_e); w[3] = _node_first(ctx, sp, e->else_e);
        break;
    }
    case EXPR_IN_RANGE: {
        const ExprInRange *e = (const ExprInRange *)n;
        w[1] = _node_first(ctx, sp, e->value);
        w[2] = _node_first(ctx, sp, e->lo); w[3] = _node_first(ctx, sp, e->hi);
        break;
    }
    case EXPR_EXTEND:
    case EXPR_SV_CAST: {   /* one layout */
        const ExprSvCast *e = (const ExprSvCast *)n;
        w[1] = e->sign_extend; w[2] = k == EXPR_SV_CAST ? e->dst_signed : 0;
        w[3] = e->from_bits; w[4] = e->to_bits; w[5] = _node_first(ctx, sp, e->operand);
        break;
    }
    case EXPR_CAST: {
        const ExprCast *e = (const ExprCast *)n;
        w[1] = e->to_bits; w[2] = e->to_signed; w[3] = _node_first(ctx, sp, e->operand);
        break;
    }
    case EXPR_EXTRACT: {
        const ExprExtract *e = (const ExprExtract *)n;
        w[1] = e->hi_bit; w[2] = e->lo_bit; w[3] = _node_first(ctx, sp, e->operand);
        break;
    }
    case EXPR_CONCAT: {
        const ExprConcat *e = (const ExprConcat *)n;
        w[1] = e->lo_width; w[2] = _node_first(ctx, sp, e->hi); w[3] = _node_first(ctx, sp, e->lo);
        break;
    }
    default: return ref;
    }
    if (2 * (ctx->n_node_seen + 1) > ctx->node_seen_cap) {
        const uint32_t cap = ctx->node_seen_cap ? 2 * ctx->node_seen_cap : 64;
        DvsNodeSeen *t = cap ? (DvsNodeSeen *)calloc(cap, sizeof *t) : NULL;
        if (!t) return ref;
        for (uint32_t i = 0; i < ctx->node_seen_cap; i++)
            if (ctx->node_seen[i].w[0])
                t[_seen_slot(t, cap, ctx->node_seen[i].w)] = ctx->node_seen[i];
        free(ctx->node_seen);
        ctx->node_seen = t;
        ctx->node_seen_cap = cap;
    }
    DvsNodeSeen *m = &ctx->node_seen[_seen_slot(ctx->node_seen, ctx->node_seen_cap, w)];
    if (!m->w[0]) {
        memcpy(m->w, w, sizeof m->w);
        m->ref = ref;
        ctx->n_node_seen++;
    }
    _node_put(ctx, _node_key(ref, NODE_FIRST, 0), m->ref);
    return m->ref;
}

/* The memo entry (what, arg) of ref, or of a node equal to it. */
static int _node_get_equal(dvs_ctx_t *ctx, dvs_problem_t *sp, dvs_expr_t ref, int what,
                           uint32_t arg, uint32_t *val) {
    return _node_get(ctx, _node_key(ref, what, arg), val)
           || _node_get(ctx, _node_key(_node_first(ctx, sp, ref), what, arg), val);
}

/* A variable or constant: cheaper to compile than to look up. */
static int _node_is_leaf(dvs_problem_t *sp, dvs_expr_t ref) {
    ExprKind k = *(ExprKind *)dvs_pool_ptr(&sp->pool, ref);
    return k == EXPR_VAR || k == EXPR_CONST || k == EXPR_CONST_WIDE;
}

static int _is_var(dvs_problem_t *sp, dvs_expr_t r, uint32_t *out_id) {
    if (r == EXPR_NULL) return 0;
    ExprKind k = *(ExprKind *)dvs_pool_ptr(&sp->pool, r);
    if (k != EXPR_VAR) return 0;
    ExprVar *ev = (ExprVar *)dvs_pool_ptr(&sp->pool, r);
    *out_id = ev->var_id;
    return 1;
}

/* Helper: is this dvs_expr_t an ExprConst?  Returns value via out_val. */
static int _is_const(dvs_problem_t *sp, dvs_expr_t r, int64_t *out_val) {
    if (r == EXPR_NULL) return 0;
    ExprKind k = *(ExprKind *)dvs_pool_ptr(&sp->pool, r);
    if (k != EXPR_CONST) return 0;
    ExprConst *ec = (ExprConst *)dvs_pool_ptr(&sp->pool, r);
    *out_val = ec->value;
    return 1;
}

static int _init_aux_tiered(dvs_ctx_t *ctx, Variable *v, uint32_t width,
                            uint8_t flags, int64_t lo, int64_t hi);

/*
 * Handle a var-const or const-var comparison by tightening bounds
 * directly at compile time (no propagator needed; constant bounds).
 * `flipped` is 1 when the constant is on the left side of the operator.
 * Returns 1 if handled, 0 otherwise.
 */
static int _compile_var_const_cmp(dvs_ctx_t *ctx, dvs_binop_t op,
                                   uint32_t vid, int64_t cv, int flipped) {
    dvs_binop_t eff = op;
    if (flipped) {
        switch (op) {
        case DVS_BIN_LTE: eff = DVS_BIN_GTE; break;
        case DVS_BIN_LT:  eff = DVS_BIN_GT;  break;
        case DVS_BIN_GTE: eff = DVS_BIN_LTE; break;
        case DVS_BIN_GT:  eff = DVS_BIN_LT;  break;
        default:      eff = op;      break;
        }
    }

    /* Use 64-bit tighten functions to avoid truncating large constants. */
    switch (eff) {
    case DVS_BIN_EQ:
        if (ctx_tighten_lb64(ctx, vid, cv) == PROP_CONFLICT) return -1;
        if (ctx_tighten_ub64(ctx, vid, cv) == PROP_CONFLICT) return -1;
        return 1;
    case DVS_BIN_NEQ:
        /* Cheap tightenings first: if the constant equals a current
         * bound, we can shrink it without allocating a propagator. */
        {
            int64_t lo = (int64_t)var_lo64(ctx, &ctx->vars[vid]);
            int64_t hi = (int64_t)var_hi64(ctx, &ctx->vars[vid]);
            /* In the var's own order: an unsigned 64-bit domain [0, 2^64-1]
             * is lo 0, hi -1 as int64, and a signed test read every
             * constant as above it, dropping the constraint. */
            const Variable *v = &ctx->vars[vid];
            if (var_b_lt(v, cv, lo) || var_b_gt(v, cv, hi)) return 1;  /* already excluded */
            if (cv == lo) {
                if (ctx_tighten_lb64(ctx, vid, cv + 1) == PROP_CONFLICT) return -1;
                return 1;
            }
            if (cv == hi) {
                if (ctx_tighten_ub64(ctx, vid, cv - 1) == PROP_CONFLICT) return -1;
                return 1;
            }
        }
        /* General case: create a const-var and add an NE propagator. The
         * constant lies in the var's domain, so it takes the var's own type:
         * as a signed value, an unsigned 64-bit one >= 2^63 was a number the
         * var never has, and was not excluded. */
        if (dvs_ctx_room(ctx, 1)) {
            uint32_t cv_id = ctx->n_vars;
            if (_init_aux_tiered(ctx, &ctx->vars[cv_id], ctx->vars[vid].width,
                                 (uint8_t)(VAR_AUX | (ctx->vars[vid].flags & VAR_SIGNED)),
                                 cv, cv) != 0)
                return 0;
            ctx->n_vars = cv_id + 1;
            if (ctx->watcher_heads) ctx->watcher_heads[cv_id] = EXPR_NULL;
            prop_add_bounds_ne_32(ctx, vid, cv_id, 0);
            return 1;
        }
        return 0;
    case DVS_BIN_LTE:
        if (ctx_tighten_ub64(ctx, vid, cv) == PROP_CONFLICT) return -1;
        return 1;
    case DVS_BIN_LT:
        /* `v < cv`: empty when cv <= var_min.  Guard here (and not just via
         * cv-1) so the edge is caught even when cv-1 would underflow.
         * Sign-aware so an unsigned upper-half constant is not misread. */
        if (!var_b_gt(&ctx->vars[vid], cv, var_repr_min(&ctx->vars[vid])))
            return -1;  /* cv <= var_min: UNSAT */
        if (ctx_tighten_ub64(ctx, vid, cv - 1) == PROP_CONFLICT) return -1;
        return 1;
    case DVS_BIN_GTE:
        if (ctx_tighten_lb64(ctx, vid, cv) == PROP_CONFLICT) return -1;
        return 1;
    case DVS_BIN_GT:
        /* `v > cv`: empty when cv >= var_max.  Guard here (and not just via
         * cv+1) so the edge is caught even when cv+1 would overflow.
         * Sign-aware so an unsigned upper-half constant is not misread. */
        if (!var_b_lt(&ctx->vars[vid], cv, var_repr_max(&ctx->vars[vid])))
            return -1;  /* cv >= var_max: UNSAT */
        if (ctx_tighten_lb64(ctx, vid, cv + 1) == PROP_CONFLICT) return -1;
        return 1;
    default:
        return 0;
    }
}

/* ------------------------------------------------------------------ */
/* _flatten_or — collect var-const comparison clauses from an OR tree */
/* ------------------------------------------------------------------ */

#define MAX_OR_CLAUSES 16

typedef struct {
    uint32_t var_id;
    uint32_t op;
    int64_t  constant;
    uint32_t rhs_var_id;  /* UINT32_MAX = use constant; else = var-var comparison */
} OrClause;

/* Strip zero/sign extend of an EXPR_VAR; return underlying var id and the
 * inner bit width via out-params. Returns 1 if `ref` is either an
 * EXPR_VAR or an EXPR_EXTEND whose operand is an EXPR_VAR; 0 otherwise. */
static int _is_var_maybe_extend(dvs_problem_t *sp, dvs_expr_t ref,
                                 uint32_t *out_vid, uint32_t *out_inner_width,
                                 int *out_sign_extend) {
    if (ref == EXPR_NULL) return 0;
    ExprKind k = *(ExprKind *)dvs_pool_ptr(&sp->pool, ref);
    if (k == EXPR_VAR) {
        *out_vid = ((ExprVar *)dvs_pool_ptr(&sp->pool, ref))->var_id;
        *out_inner_width = 0;   /* "no extend wrapper" */
        *out_sign_extend = 0;
        return 1;
    }
    if (k == EXPR_EXTEND) {
        ExprExtend *ee = (ExprExtend *)dvs_pool_ptr(&sp->pool, ref);
        if (_is_var(sp, ee->operand, out_vid)) {
            *out_inner_width = ee->from_bits;
            *out_sign_extend = ee->sign_extend;
            return 1;
        }
    }
    return 0;
}

/* The variables of a linear expression (constants, variables, extends and
 * casts, `+`, `-`, and `*` by a constant) into ids[0..*n), each once.
 * 0: not linear, or more than `cap` variables or DVS_LIN_NODES nodes. No
 * recursion: an explicit stack, so a deep sum cannot overflow the C stack. */
#define DVS_LIN_NODES 256u
static int _lin_collect(dvs_problem_t *sp, dvs_expr_t root,
                        uint32_t *ids, uint32_t *n, uint32_t cap) {
    dvs_expr_t st[DVS_LIN_NODES];
    uint32_t top = 0, seen = 0;
    int64_t cv;
    st[top++] = root;
    while (top) {
        dvs_expr_t r = st[--top];
        if (r == EXPR_NULL || ++seen > DVS_LIN_NODES) return 0;
        ExprKind k = *(ExprKind *)dvs_pool_ptr(&sp->pool, r);
        if (k == EXPR_CONST || k == EXPR_CONST_WIDE) continue;
        if (k == EXPR_VAR) {
            uint32_t id = ((ExprVar *)dvs_pool_ptr(&sp->pool, r))->var_id, j;
            for (j = 0; j < *n && ids[j] != id; j++) ;
            if (j == *n) { if (*n >= cap) return 0; ids[(*n)++] = id; }
            continue;
        }
        dvs_expr_t a = EXPR_NULL, b = EXPR_NULL;
        if (k == EXPR_EXTEND) a = ((ExprExtend *)dvs_pool_ptr(&sp->pool, r))->operand;
        else if (k == EXPR_CAST) a = ((ExprCast *)dvs_pool_ptr(&sp->pool, r))->operand;
        else if (k == EXPR_SV_CAST) a = ((ExprSvCast *)dvs_pool_ptr(&sp->pool, r))->operand;
        else if (k == EXPR_BINARY) {
            ExprBinary *eb = (ExprBinary *)dvs_pool_ptr(&sp->pool, r);
            if (eb->op == DVS_BIN_ADD || eb->op == DVS_BIN_SUB) { a = eb->lhs; b = eb->rhs; }
            else if (eb->op == DVS_BIN_MUL && _is_const(sp, eb->lhs, &cv)) a = eb->rhs;
            else if (eb->op == DVS_BIN_MUL && _is_const(sp, eb->rhs, &cv)) a = eb->lhs;
            else return 0;
        } else return 0;
        if (top + 2 > DVS_LIN_NODES) return 0;
        st[top++] = a;
        if (b != EXPR_NULL) st[top++] = b;
    }
    return 1;
}

/* Look up a variable's declaration in the problem. Returns 0 if `vid` has no
 * VarSpec (an aux the compiler minted, which has no declared signedness here). */
static int _var_decl(dvs_problem_t *sp, uint32_t vid,
                     uint32_t *out_width, uint8_t *out_signed) {
    for (dvs_expr_t cur = sp->vars_head; cur != EXPR_NULL; ) {
        VarSpec *v = (VarSpec *)dvs_pool_ptr(&sp->pool, cur);
        if (v->var_id == vid) {
            *out_width = v->width;
            *out_signed = v->is_signed;
            return 1;
        }
        cur = v->next;
    }
    return 0;
}

/* An OR-leaf operand that is a variable, possibly under a *value-preserving*
 * zero-extend wrapper.
 *
 * A comparison between two operands of different declared widths arrives here
 * with the narrower side wrapped: `c == zero_extend(d)`. `_is_var` does not see
 * through that wrapper, so the var-var leaf below used to be rejected -- which
 * fails the whole `_flatten_or` and drops the enclosing disjunction onto the
 * `_bool_to_var` Boolean-guard fallback, whose primary propagation is unsound.
 * That is how `if (a<b) c<d; else c==d` (2-bit c, 1-bit d) returned models
 * violating the else branch 63% of the time: only the *else* comparison was
 * width-mismatched, so only its clause was lost.
 *
 * Stripping the wrapper is sound only when it cannot change the operand's
 * value, hence the two guards: a zero-extend of a *signed* var reinterprets a
 * negative value as a large positive one, and a `from_bits` below the var's own
 * width would truncate. Under those conditions the extended value IS the var's
 * value, so comparing at the wider width is exactly comparing the values --
 * which is what the DisjClause var-var propagator computes. */
static int _or_leaf_var(dvs_problem_t *sp, dvs_expr_t ref, uint32_t *out_vid) {
    uint32_t vid;
    uint32_t inner_w;
    int sign_ext;
    if (!_is_var_maybe_extend(sp, ref, &vid, &inner_w, &sign_ext)) return 0;
    if (inner_w > 0) {
        uint32_t w; uint8_t sgn;
        if (sign_ext) return 0;
        if (!_var_decl(sp, vid, &w, &sgn)) return 0;
        if (sgn) return 0;
        if (inner_w < w) return 0;
    }
    *out_vid = vid;
    return 1;
}

/* Flip a comparison operator (for the `not` case). */
static uint32_t _flip_cmp(uint32_t op) {
    switch (op) {
    case DVS_BIN_EQ:  return DVS_BIN_NEQ;
    case DVS_BIN_NEQ: return DVS_BIN_EQ;
    case DVS_BIN_LT:  return DVS_BIN_GTE;
    case DVS_BIN_LTE: return DVS_BIN_GT;
    case DVS_BIN_GT:  return DVS_BIN_LTE;
    case DVS_BIN_GTE: return DVS_BIN_LT;
    default:      return op;
    }
}

/* Swap-side flip: `c op v` -> `v swapped_op c` keeping semantics. */
static uint32_t _swap_cmp(uint32_t op) {
    switch (op) {
    case DVS_BIN_LT:  return DVS_BIN_GT;
    case DVS_BIN_LTE: return DVS_BIN_GTE;
    case DVS_BIN_GT:  return DVS_BIN_LT;
    case DVS_BIN_GTE: return DVS_BIN_LTE;
    default:      return op;   /* EQ/NEQ symmetric */
    }
}

/* Try to resolve a comparison leaf cv-vs-var (or vice versa) at compile
 * time when the var is zero-extended to a wider type than the constant
 * can occupy. Sets *out_truth to 1 (always true) or 0 (always false)
 * and returns 1 if resolved; returns 0 otherwise. Only used for the
 * zero-extend case — sign-extend has more shape cases we don't fold. */
static int _try_fold_extend_cmp(uint32_t op, int64_t cv,
                                 uint32_t inner_w, int *out_truth) {
    if (inner_w == 0 || inner_w >= 64) return 0;
    uint64_t inner_max = ((uint64_t)1 << inner_w) - 1;  /* value range upper bound */
    uint64_t ucv = (uint64_t)cv;
    /* Value range of zero_extend(v) is [0, inner_max], compared against ucv. */
    switch (op) {
    case DVS_BIN_LT:  /* v < ucv: true iff inner_max < ucv */
        if (ucv > inner_max) { *out_truth = 1; return 1; }
        if (ucv == 0)        { *out_truth = 0; return 1; }
        return 0;
    case DVS_BIN_LTE: /* v <= ucv: true iff inner_max <= ucv */
        if (ucv >= inner_max) { *out_truth = 1; return 1; }
        return 0;
    case DVS_BIN_GT:  /* v > ucv: false iff inner_max <= ucv */
        if (ucv >= inner_max) { *out_truth = 0; return 1; }
        return 0;
    case DVS_BIN_GTE: /* v >= ucv: false iff inner_max < ucv */
        if (ucv > inner_max) { *out_truth = 0; return 1; }
        if (ucv == 0)        { *out_truth = 1; return 1; }
        return 0;
    case DVS_BIN_EQ:  /* v == ucv: false iff ucv > inner_max */
        if (ucv > inner_max) { *out_truth = 0; return 1; }
        return 0;
    case DVS_BIN_NEQ: /* v != ucv: true iff ucv > inner_max */
        if (ucv > inner_max) { *out_truth = 1; return 1; }
        return 0;
    default:
        return 0;
    }
}

/* Classify a single (non-OR) leaf of the OR tree. Possible outcomes:
 *   *truth_known = 1, *truth = 0/1  -- leaf is a compile-time constant
 *   *truth_known = 0, returns 1     -- produced one OrClause in *out
 *   *truth_known = 0, returns 0     -- unsupported shape
 *
 * Handles:
 *   - direct (cmp var const) / (cmp const var) / (cmp var var)
 *   - (not (cmp ...)) by flipping the operator and recursing
 *   - (cmp (zero_extend v) const) by folding to truth or rewriting
 *     to (cmp v masked_const) when the constant fits in v's width
 *   - (cmp const (zero_extend v))  symmetrically */
static int _classify_or_leaf(dvs_problem_t *sp, dvs_expr_t ref,
                              OrClause *out, int *truth_known, int *truth,
                              int depth) {
    *truth_known = 0;
    *truth = 0;
    if (ref == EXPR_NULL || depth > 64) return 0;   /* 64 wrappers: unsupported */
    ExprKind k = *(ExprKind *)dvs_pool_ptr(&sp->pool, ref);

    /* A constant leaf: SV elaboration folds a comparison its variable's range
     * already decides (`u8 x < 300`) to a constant. */
    if (k == EXPR_CONST) {
        *truth_known = 1;
        *truth = ((ExprConst *)dvs_pool_ptr(&sp->pool, ref))->value != 0;
        return 0;
    }

    /* (not X): flip and recurse. */
    if (k == EXPR_UNARY) {
        ExprUnary *eu = (ExprUnary *)dvs_pool_ptr(&sp->pool, ref);
        if (eu->op != DVS_UN_NOT) return 0;
        OrClause inner;
        int it_known = 0, it_truth = 0;
        int rc = _classify_or_leaf(sp, eu->operand, &inner,
                                    &it_known, &it_truth, depth + 1);
        if (it_known) {
            *truth_known = 1;
            *truth = !it_truth;
            return 0;
        }
        if (rc == 1) {
            *out = inner;
            out->op = _flip_cmp(inner.op);
            return 1;
        }
        return 0;
    }

    /* Reification wrapper: ite(P, 1, 0) *is* P. Verilator's __Vbv lifts a
     * Bool to (_ BitVec 1) exactly this way, so every disjunct of an `inside`
     * set arrives wrapped in one. Strip it (and the inverted form) so the
     * underlying comparison can be classified. */
    if (k == EXPR_ITE) {
        ExprITE *ei = (ExprITE *)dvs_pool_ptr(&sp->pool, ref);
        int64_t tc, fc;
        if (_is_const(sp, ei->then_e, &tc) && _is_const(sp, ei->else_e, &fc)) {
            if (tc == 1 && fc == 0)
                return _classify_or_leaf(sp, ei->cond, out, truth_known, truth, depth + 1);
            if (tc == 0 && fc == 1) {
                OrClause inner;
                int it_known = 0, it_truth = 0;
                int rc = _classify_or_leaf(sp, ei->cond, &inner,
                                            &it_known, &it_truth, depth + 1);
                if (it_known) {
                    *truth_known = 1;
                    *truth = !it_truth;
                    return 0;
                }
                if (rc == 1) {
                    *out = inner;
                    out->op = _flip_cmp(inner.op);
                    return 1;
                }
            }
        }
        return 0;
    }

    if (k != EXPR_BINARY) return 0;
    ExprBinary *e = (ExprBinary *)dvs_pool_ptr(&sp->pool, ref);

    /* Only comparison ops are valid leaves. */
    switch (e->op) {
    case DVS_BIN_EQ: case DVS_BIN_NEQ:
    case DVS_BIN_LT: case DVS_BIN_LTE: case DVS_BIN_GT: case DVS_BIN_GTE:
        break;
    default:
        return 0;
    }

    /* const-const: a foreach guard on a known index (`i > 0`, `i % 2 == 0`),
     * lowered per element. Non-negative values compare alike signed or
     * unsigned, at any width. */
    uint32_t vid, vid2; int64_t cv, cv2;
    if (_is_const(sp, e->lhs, &cv) && _is_const(sp, e->rhs, &cv2) && cv >= 0 && cv2 >= 0) {
        *truth_known = 1;
        *truth = e->op == DVS_BIN_EQ ? cv == cv2 : e->op == DVS_BIN_NEQ ? cv != cv2
               : e->op == DVS_BIN_LT ? cv < cv2  : e->op == DVS_BIN_LTE ? cv <= cv2
               : e->op == DVS_BIN_GT ? cv > cv2  : cv >= cv2;
        return 0;
    }

    /* var-const / extend(var)-const */
    uint32_t inner_w; int sign_ext;
    if (_is_var_maybe_extend(sp, e->lhs, &vid, &inner_w, &sign_ext)
        && _is_const(sp, e->rhs, &cv)) {
        if (inner_w > 0 && !sign_ext) {
            if (_try_fold_extend_cmp(e->op, cv, inner_w, truth)) {
                *truth_known = 1;
                return 0;
            }
            /* Constant fits in inner width: rewrite without extend. */
            uint64_t inner_mask = ((uint64_t)1 << inner_w) - 1;
            cv = (int64_t)((uint64_t)cv & inner_mask);
        }
        if (inner_w > 0 && sign_ext) return 0;   /* don't fold sign-extend yet */
        out->var_id = vid;
        out->op = e->op;
        out->constant = cv;
        out->rhs_var_id = UINT32_MAX;
        return 1;
    }
    if (_is_const(sp, e->lhs, &cv)
        && _is_var_maybe_extend(sp, e->rhs, &vid, &inner_w, &sign_ext)) {
        uint32_t swapped = _swap_cmp(e->op);
        if (inner_w > 0 && !sign_ext) {
            if (_try_fold_extend_cmp(swapped, cv, inner_w, truth)) {
                *truth_known = 1;
                return 0;
            }
            uint64_t inner_mask = ((uint64_t)1 << inner_w) - 1;
            cv = (int64_t)((uint64_t)cv & inner_mask);
        }
        if (inner_w > 0 && sign_ext) return 0;
        out->var_id = vid;
        out->op = swapped;
        out->constant = cv;
        out->rhs_var_id = UINT32_MAX;
        return 1;
    }

    /* var-var (either side may carry a value-preserving zero-extend) */
    if (_or_leaf_var(sp, e->lhs, &vid) && _or_leaf_var(sp, e->rhs, &vid2)) {
        out->var_id = vid;
        out->op = e->op;
        out->constant = 0;
        out->rhs_var_id = vid2;
        return 1;
    }

    return 0;
}

/* Strip `bvand #b1` identity wrappers. Verilator brackets a reified guard
 * tree as (bvand #b1 T). When every leaf of T is provably 0/1 -- which the
 * caller establishes by requiring _flatten_or to accept T -- the mask is the
 * identity, so this rewrite is value-preserving regardless of declared width. */
static dvs_expr_t _strip_bool1(dvs_problem_t *sp, dvs_expr_t ref) {
    for (;;) {
        if (ref == EXPR_NULL) return ref;
        ExprKind k = *(ExprKind *)dvs_pool_ptr(&sp->pool, ref);
        if (k != EXPR_BINARY) return ref;
        ExprBinary *e = (ExprBinary *)dvs_pool_ptr(&sp->pool, ref);
        if (e->op != DVS_BIN_AND) return ref;
        int64_t cv;
        if (_is_const(sp, e->lhs, &cv) && cv == 1) { ref = e->rhs; continue; }
        if (_is_const(sp, e->rhs, &cv) && cv == 1) { ref = e->lhs; continue; }
        return ref;
    }
}

/**
 * Recursively flatten a DVS_BIN_OR tree.  Each leaf must classify to a single
 * comparison clause (after stripping outer `not` and inner zero-extend).
 * Always-false leaves are dropped; always-true leaves set *any_true and
 * short-circuit (the caller can then skip adding a propagator at all).
 *
 * Returns number of clauses written to `out`, or -1 if any leaf has a
 * shape we cannot handle.
 */
static int _flatten_or(dvs_problem_t *sp, dvs_expr_t ref,
                        OrClause *out, int max_clauses, int *any_true,
                        int depth) {
    /* An OR nested deeper than max_clauses has more leaves than fit. */
    if (ref == EXPR_NULL || depth > max_clauses) return -1;
    ExprKind k = *(ExprKind *)dvs_pool_ptr(&sp->pool, ref);

    if (k == EXPR_BINARY) {
        ExprBinary *e = (ExprBinary *)dvs_pool_ptr(&sp->pool, ref);
        if (e->op == DVS_BIN_OR) {
            int n_left = _flatten_or(sp, e->lhs, out, max_clauses, any_true,
                                     depth + 1);
            if (n_left < 0) return -1;
            if (*any_true) return n_left;
            int n_right = _flatten_or(sp, e->rhs, out + n_left,
                                       max_clauses - n_left, any_true,
                                       depth + 1);
            if (n_right < 0) return -1;
            return n_left + n_right;
        }
    }

    /* Non-OR leaf */
    OrClause leaf;
    int truth_known = 0, truth = 0;
    int rc = _classify_or_leaf(sp, ref, &leaf, &truth_known, &truth, 0);
    if (truth_known) {
        if (truth) *any_true = 1;
        return 0;   /* either short-circuit, or drop the false leaf */
    }
    if (rc != 1) return -1;
    if (max_clauses < 1) return -1;
    out[0] = leaf;
    return 1;
}

/* Forward declaration */
static int _compile_constraint(dvs_ctx_t *ctx, dvs_problem_t *sp, dvs_expr_t root);
static int _compile_neg_constraint(dvs_ctx_t *ctx, dvs_problem_t *sp, dvs_expr_t root);
static uint32_t _bool_to_var_x(dvs_ctx_t *ctx, dvs_problem_t *sp, dvs_expr_t ref);
static int _split_cmp_bool(dvs_ctx_t *ctx, dvs_problem_t *sp, dvs_expr_t ref, uint32_t *g);
static int _is_split_var(const dvs_ctx_t *ctx, dvs_problem_t *sp, dvs_expr_t r);
static uint32_t _bool_to_var(dvs_ctx_t *ctx, dvs_problem_t *sp, dvs_expr_t ref);
static uint32_t _invert_guard(dvs_ctx_t *ctx, uint32_t g);
static uint32_t _nonzero_guard(dvs_ctx_t *ctx, uint32_t vid);
static int _split_cmp_bool(dvs_ctx_t *ctx, dvs_problem_t *sp, dvs_expr_t ref,
                           uint32_t *g);

/* ------------------------------------------------------------------ */
/* Union-Find for variable aliasing                                    */
/* ------------------------------------------------------------------ */

/** Find the root representative of var_id in the alias table. */
static uint32_t _alias_find(uint32_t *alias, uint32_t id) {
    while (alias[id] != id) {
        alias[id] = alias[alias[id]];  /* path compression */
        id = alias[id];
    }
    return id;
}

/** Merge two variables: the one with the smaller ID becomes root. */
static void _alias_union(uint32_t *alias, uint32_t a, uint32_t b) {
    uint32_t ra = _alias_find(alias, a);
    uint32_t rb = _alias_find(alias, b);
    if (ra == rb) return;
    /* Smaller ID is the root (deterministic, preserves user var ordering) */
    if (ra < rb) alias[rb] = ra;
    else         alias[ra] = rb;
}

/** Resolve a var_id through the alias table. No-op if alias is NULL. */
static inline uint32_t _resolve(const dvs_ctx_t *ctx, uint32_t vid) {
    if (ctx->var_alias == NULL) return vid;
    return _alias_find(ctx->var_alias, vid);
}

/* ---- A tier-2 variable compared with a constant (item 4.4) ----
 * `x OP K` or `K OP x`, x a tier-2 variable (65..128 bits), OP one of
 * == < <= > >=, K a constant (plain or wide, under SV casts). Matched in
 * SV terms: the compare is signed only when both sides are; K is extended
 * to x's width by that signedness. Refused (0) when the compare's order is
 * not x's own (x signed, compare unsigned), K is wider than x, or a cast
 * changes x. On a match: *vid, the op normalised to `x OP K`, and K as a
 * width-bit pattern of x in kw[0..1]. */

/* `w`-bit pattern in p[0..1]: mask the bits at and above w. */
static void _w2_mask(uint64_t *p, uint32_t w) {
    if (w >= 128u) return;
    if (w <= 64u) { p[1] = 0; if (w < 64u) p[0] &= ((uint64_t)1 << w) - 1u; return; }
    p[1] &= ((uint64_t)1 << (w - 64u)) - 1u;
}
/* Extend a `from`-bit pattern to `to` bits (to >= from), signed or not. */
static void _w2_ext(uint64_t *p, uint32_t from, uint32_t to, int sx) {
    int neg = sx && from && ((p[(from - 1u) / 64u] >> ((from - 1u) % 64u)) & 1u);
    if (neg) {
        if (from < 64u) { p[0] |= ~(uint64_t)0 << from; p[1] = ~(uint64_t)0; }
        else if (from == 64u) p[1] = ~(uint64_t)0;
        else if (from < 128u) p[1] |= ~(uint64_t)0 << (from - 64u);
    }
    _w2_mask(p, to);
}

/* The constant at `r` as (width, signed, pattern); 0 when not a constant
 * this path reads. */
#define WIDE_CONST_MAX_DEPTH 64
static int _wide_const_val_d(dvs_problem_t *sp, dvs_expr_t r, uint32_t *w,
                             int *sg, uint64_t *p, int depth) {
    if (depth > WIDE_CONST_MAX_DEPTH) return 0;
    const void *n = dvs_pool_ptr(&sp->pool, r);
    switch (*(const ExprKind *)n) {
    case EXPR_CONST: {
        const ExprConst *c = (const ExprConst *)n;
        *w = c->width ? c->width : 64u;
        if (*w > 128u) return 0;
        *sg = c->is_signed != 0;
        /* A sized constant wider than 64 bits holds 64 bits of value,
         * sign-extended when signed, as bb_value_i64 reads it (the smt2 front
         * end writes `(_ bv5 100)` this way). */
        p[0] = (uint64_t)c->value;
        p[1] = (*w > 64u && c->is_signed && c->value < 0) ? ~(uint64_t)0 : 0;
        _w2_mask(p, *w);
        return 1;
    }
    case EXPR_CONST_WIDE: {
        const ExprConstWide *c = (const ExprConstWide *)n;
        if (c->width == 0 || c->width > 128u || c->n_limbs == 0) return 0;
        *w = c->width; *sg = c->is_signed != 0;
        p[0] = c->limbs[0]; p[1] = c->n_limbs > 1 ? c->limbs[1] : 0;
        _w2_mask(p, *w);
        return 1;
    }
    case EXPR_SV_CAST: {
        const ExprSvCast *c = (const ExprSvCast *)n;
        if (c->to_bits == 0 || c->to_bits > 128u) return 0;
        if (!_wide_const_val_d(sp, c->operand, w, sg, p, depth + 1)) return 0;
        if (c->from_bits != *w) return 0;
        if (c->to_bits > *w) _w2_ext(p, *w, c->to_bits, c->sign_extend);
        else _w2_mask(p, c->to_bits);
        *w = c->to_bits; *sg = c->dst_signed != 0;
        return 1;
    }
    case EXPR_EXTEND: {   /* the smt2 front end widens `(_ bv5 100)` so */
        const ExprExtend *e = (const ExprExtend *)n;
        if (e->to_bits == 0 || e->to_bits > 128u || e->from_bits > e->to_bits) return 0;
        if (!_wide_const_val_d(sp, e->operand, w, sg, p, depth + 1)) return 0;
        if (e->from_bits != *w) return 0;
        _w2_ext(p, *w, e->to_bits, e->sign_extend);
        *w = e->to_bits;
        *sg = 0;          /* a bit pattern: an unsigned value of to_bits */
        return 1;
    }
    case EXPR_CONCAT: {   /* {hi, lo}: the smt2 front end's wide constants */
        const ExprConcat *c = (const ExprConcat *)n;
        uint32_t hw, lw; int hs, ls; uint64_t hp[2], lp[2];
        if (!_wide_const_val_d(sp, c->lo, &lw, &ls, lp, depth + 1) || lw != c->lo_width) return 0;
        if (!_wide_const_val_d(sp, c->hi, &hw, &hs, hp, depth + 1)) return 0;
        if (lw == 0 || hw == 0 || hw + lw > 128u) return 0;
        p[0] = lp[0]; p[1] = lp[1];
        if (lw >= 64u) p[1] |= hp[0] << (lw - 64u);
        else { p[0] |= hp[0] << lw; p[1] |= hp[0] >> (64u - lw) | hp[1] << lw; }
        *w = hw + lw; *sg = 0;
        _w2_mask(p, *w);
        return 1;
    }
    default: return 0;
    }
}

static int _wide_const_val(dvs_problem_t *sp, dvs_expr_t r, uint32_t *w,
                           int *sg, uint64_t *p) {
    return _wide_const_val_d(sp, r, w, sg, p, 0);
}

/* The tier-2 variable at `r` (through casts that keep its width and
 * signedness), or UINT32_MAX. */
static uint32_t _wide_var_at(const dvs_ctx_t *ctx, dvs_problem_t *sp, dvs_expr_t r) {
    /* Iterative (no recursion on the input's nesting): find the variable
     * under the cast chain, then check every cast keeps its width and
     * signedness. */
    dvs_expr_t at = r;
    uint32_t id;
    for (;;) {
        const void *n = dvs_pool_ptr(&sp->pool, at);
        ExprKind k = *(const ExprKind *)n;
        if (k == EXPR_VAR) {
            id = ((const ExprVar *)n)->var_id;
            if (id >= ctx->n_vars || !VAR_IS_TIER2(ctx->vars[id].flags)) return UINT32_MAX;
            break;
        }
        if (k != EXPR_SV_CAST) return UINT32_MAX;
        at = ((const ExprSvCast *)n)->operand;
    }
    const Variable *v = &ctx->vars[id];
    for (at = r;;) {
        const void *n = dvs_pool_ptr(&sp->pool, at);
        if (*(const ExprKind *)n == EXPR_VAR) return id;
        const ExprSvCast *c = (const ExprSvCast *)n;
        if (c->from_bits != v->width || c->to_bits != v->width
                || (c->dst_signed != 0) != ((v->flags & VAR_SIGNED) != 0))
            return UINT32_MAX;
        at = c->operand;
    }
}

static int _wide_cmp_match(const dvs_ctx_t *ctx, dvs_problem_t *sp, dvs_expr_t root,
                           uint32_t *vid, dvs_binop_t *op, uint64_t *kw) {
    const void *n = dvs_pool_ptr(&sp->pool, root);
    if (*(const ExprKind *)n != EXPR_BINARY) return 0;
    const ExprBinary *b = (const ExprBinary *)n;
    dvs_binop_t o = (dvs_binop_t)b->op;
    if (o != DVS_BIN_EQ && o != DVS_BIN_NEQ && o != DVS_BIN_LT && o != DVS_BIN_LTE
            && o != DVS_BIN_GT && o != DVS_BIN_GTE) return 0;
    int flipped = 0;
    uint32_t id = _wide_var_at(ctx, sp, b->lhs);
    dvs_expr_t kr = b->rhs;
    if (id == UINT32_MAX) {
        id = _wide_var_at(ctx, sp, b->rhs);
        kr = b->lhs;
        flipped = 1;
    }
    if (id == UINT32_MAX) return 0;
    const Variable *v = &ctx->vars[id];
    uint32_t kwid; int ksg;
    uint64_t p[2];
    if (!_wide_const_val(sp, kr, &kwid, &ksg, p)) return 0;
    if (kwid > v->width) return 0;
    int vsg = (v->flags & VAR_SIGNED) != 0;
    int csg = vsg && ksg;
    if (vsg != csg) return 0;                 /* compare not in x's order */
    _w2_ext(p, kwid, v->width, csg);
    if (flipped) {
        switch (o) {
        case DVS_BIN_LT:  o = DVS_BIN_GT;  break;
        case DVS_BIN_LTE: o = DVS_BIN_GTE; break;
        case DVS_BIN_GT:  o = DVS_BIN_LT;  break;
        case DVS_BIN_GTE: o = DVS_BIN_LTE; break;
        default: break;
        }
    }
    *vid = id; *op = o; kw[0] = p[0]; kw[1] = p[1];
    return 1;
}

/* Enforce `x OP K` (from _wide_cmp_match) on x's bounds: 1 done, -1 the
 * domain is empty (unsat), 0 out of memory (left uncompiled). */
static int _compile_wide_var_const(dvs_ctx_t *ctx, uint32_t vid, dvs_binop_t op,
                                   const uint64_t *kw) {
    if (op == DVS_BIN_NEQ)   /* a propagator: K may be inside the range */
        return prop_add_wide_ne_const(ctx, vid, kw, 0) == EXPR_NULL ? 0 : 1;
    Literal L;
    int strict = (op == DVS_BIN_LT || op == DVS_BIN_GT);
    int lb = (op == DVS_BIN_GT || op == DVS_BIN_GTE || op == DVS_BIN_EQ);
    if (dvs_wide_lit(ctx, vid, lb, strict, kw, &L)) return 0;
    if (clause_tighten_wide(ctx, L) == PROP_CONFLICT) return -1;
    if (op == DVS_BIN_EQ) {
        L.is_lb = 0;
        if (clause_tighten_wide(ctx, L) == PROP_CONFLICT) return -1;
    }
    return 1;
}

/* `x OP y` with x and y tier-2 variables of one width and signedness (the
 * compare is then in their order). OP is turned into EQ, NEQ, LT or LTE by
 * swapping the sides of > and >=. */
static int _wide_vv_match(const dvs_ctx_t *ctx, dvs_problem_t *sp, dvs_expr_t root,
                          uint32_t *xid, uint32_t *yid, dvs_binop_t *op) {
    const void *n = dvs_pool_ptr(&sp->pool, root);
    if (*(const ExprKind *)n != EXPR_BINARY) return 0;
    const ExprBinary *b = (const ExprBinary *)n;
    dvs_binop_t o = (dvs_binop_t)b->op;
    if (o != DVS_BIN_EQ && o != DVS_BIN_NEQ && o != DVS_BIN_LT && o != DVS_BIN_LTE
            && o != DVS_BIN_GT && o != DVS_BIN_GTE) return 0;
    uint32_t x = _wide_var_at(ctx, sp, b->lhs);
    if (x == UINT32_MAX) return 0;
    uint32_t y = _wide_var_at(ctx, sp, b->rhs);
    if (y == UINT32_MAX) return 0;
    const Variable *vx = &ctx->vars[x], *vy = &ctx->vars[y];
    if (vx->width != vy->width
            || (vx->flags & VAR_SIGNED) != (vy->flags & VAR_SIGNED)) return 0;
    if (o == DVS_BIN_GT || o == DVS_BIN_GTE) {
        uint32_t t = x; x = y; y = t;
        o = (o == DVS_BIN_GT) ? DVS_BIN_LT : DVS_BIN_LTE;
    }
    *xid = x; *yid = y; *op = o;
    return 1;
}

/* Enforce `x OP y` (from _wide_vv_match): 1 done, -1 unsat, 0 out of memory. */
static int _compile_wide_var_var(dvs_ctx_t *ctx, uint32_t x, uint32_t y, dvs_binop_t op) {
    if (x == y)   /* x == x, x <= x hold; x < x, x != x never do */
        return (op == DVS_BIN_EQ || op == DVS_BIN_LTE) ? 1 : -1;
    uint32_t ref;
    switch (op) {
    case DVS_BIN_EQ:  ref = prop_add_wide_eq(ctx, x, y, 0); break;
    case DVS_BIN_NEQ: ref = prop_add_wide_ne(ctx, x, y, 0); break;
    default:          ref = prop_add_wide_le(ctx, x, y, op == DVS_BIN_LT, 0); break;
    }
    return ref == EXPR_NULL ? 0 : 1;
}

/* Operand of a wide add/sub: a tier-2 var of r's width and sign (*id), or
 * a constant no wider than r extended to r's width (*id = UINT32_MAX). */
static int _wide_arith_operand(const dvs_ctx_t *ctx, dvs_problem_t *sp, dvs_expr_t e,
                               const Variable *rv, uint32_t *id, uint64_t *k) {
    uint32_t x = _wide_var_at(ctx, sp, e);
    k[0] = k[1] = 0;
    if (x != UINT32_MAX) {
        const Variable *v = &ctx->vars[x];
        if (v->width != rv->width
                || (v->flags & VAR_SIGNED) != (rv->flags & VAR_SIGNED)) return 0;
        *id = x;
        return 1;
    }
    uint32_t kwid; int ksg;
    if (!_wide_const_val(sp, e, &kwid, &ksg, k)) return 0;
    if (kwid > rv->width) return 0;
    _w2_ext(k, kwid, rv->width, (rv->flags & VAR_SIGNED) && ksg);
    *id = UINT32_MAX;
    return 1;
}

/* `r == a + b` or `r == a - b` (r on either side of ==), r a tier-2 var,
 * a and b each a tier-2 var of r's width and sign or a constant. The sum
 * is taken modulo 2^width (all operands are r's width). */
static int _wide_arith_match(const dvs_ctx_t *ctx, dvs_problem_t *sp, dvs_expr_t root,
                             uint32_t *sid, uint64_t (*k)[2], int *sub) {
    const void *n = dvs_pool_ptr(&sp->pool, root);
    if (*(const ExprKind *)n != EXPR_BINARY) return 0;
    const ExprBinary *b = (const ExprBinary *)n;
    if ((dvs_binop_t)b->op != DVS_BIN_EQ) return 0;
    for (int side = 0; side < 2; side++) {
        dvs_expr_t re = side ? b->rhs : b->lhs, ae = side ? b->lhs : b->rhs;
        uint32_t r = _wide_var_at(ctx, sp, re);
        if (r == UINT32_MAX) continue;
        const void *an = dvs_pool_ptr(&sp->pool, ae);
        if (*(const ExprKind *)an != EXPR_BINARY) continue;
        const ExprBinary *ab = (const ExprBinary *)an;
        if (ab->op != DVS_BIN_ADD && ab->op != DVS_BIN_SUB) continue;
        const Variable *rv = &ctx->vars[r];
        sid[0] = r; k[0][0] = k[0][1] = 0;
        if (!_wide_arith_operand(ctx, sp, ab->lhs, rv, &sid[1], k[1])) continue;
        if (!_wide_arith_operand(ctx, sp, ab->rhs, rv, &sid[2], k[2])) continue;
        *sub = ab->op == DVS_BIN_SUB;
        return 1;
    }
    return 0;
}

/* Item D3.3: a leaf of a wide term -- a tier-2 unsigned var (kind 0), a
 * constant (1), or zero_extend(n) of an unsigned narrow var n of at most 63
 * bits (2) -- at one width, m->width (0: not yet known). */
typedef struct {
    dvs_binop_t op; int sub; uint32_t width;
    uint8_t  kind[2];        /* 0 tier-2 var, 1 constant, 2 zext(narrow) */
    uint32_t id[2];          /* kind 0, 2: the var */
    uint64_t k[2][2];        /* kind 1: the constant (width-bit) */
    uint64_t kw[2];          /* K */
} WideSumCmp;

static int _wide_sum_leaf(const dvs_ctx_t *ctx, dvs_problem_t *sp, dvs_expr_t e,
                          WideSumCmp *m, int i) {
    uint32_t x = _wide_var_at(ctx, sp, e);
    m->k[i][0] = m->k[i][1] = 0;
    if (x != UINT32_MAX) {
        const Variable *v = &ctx->vars[x];
        if (v->flags & VAR_SIGNED) return 0;
        if (m->width && m->width != v->width) return 0;
        m->width = v->width; m->kind[i] = 0; m->id[i] = x;
        return 1;
    }
    const void *n = dvs_pool_ptr(&sp->pool, e);
    if (*(const ExprKind *)n == EXPR_EXTEND) {
        const ExprExtend *x2 = (const ExprExtend *)n;
        if (x2->sign_extend || x2->to_bits <= 64 || x2->to_bits > 128
                || x2->from_bits == 0 || x2->from_bits > 63) return 0;
        if (m->width && m->width != x2->to_bits) return 0;
        const void *on = dvs_pool_ptr(&sp->pool, x2->operand);
        if (*(const ExprKind *)on != EXPR_VAR) return 0;
        uint32_t id = ((const ExprVar *)on)->var_id;
        if (id >= ctx->n_vars) return 0;
        const Variable *v = &ctx->vars[id];
        if (VAR_IS_TIER2(v->flags) || (v->flags & VAR_SIGNED)
                || v->width == 0 || v->width > 63 || v->width > x2->from_bits) return 0;
        m->width = x2->to_bits; m->kind[i] = 2; m->id[i] = id;
        return 1;
    }
    uint32_t kwid; int ksg;
    if (!_wide_const_val(sp, e, &kwid, &ksg, m->k[i])) return 0;
    m->kind[i] = 1; m->id[i] = kwid;   /* width checked once m->width is known */
    return 1;
}

/* `x == zero_extend(n)` (either side), x a tier-2 unsigned var, n an
 * unsigned narrow var of at most 63 bits (the frontend names each extended
 * term so): *xid, *nid. Enforced by prop_add_wide_zext. */
static int _wide_zext_match(const dvs_ctx_t *ctx, dvs_problem_t *sp, dvs_expr_t root,
                            uint32_t *xid, uint32_t *nid) {
    const void *n = dvs_pool_ptr(&sp->pool, root);
    if (*(const ExprKind *)n != EXPR_BINARY) return 0;
    const ExprBinary *b = (const ExprBinary *)n;
    if ((dvs_binop_t)b->op != DVS_BIN_EQ) return 0;
    for (int side = 0; side < 2; side++) {
        uint32_t x = _wide_var_at(ctx, sp, side ? b->rhs : b->lhs);
        if (x == UINT32_MAX || (ctx->vars[x].flags & VAR_SIGNED)) continue;
        WideSumCmp m;
        memset(&m, 0, sizeof m);
        m.width = ctx->vars[x].width;
        if (!_wide_sum_leaf(ctx, sp, side ? b->lhs : b->rhs, &m, 0) || m.kind[0] != 2)
            continue;
        *xid = x; *nid = m.id[0];
        return 1;
    }
    return 0;
}

/* ---- Item C1: offsets between wide variables ----
 * Top-level roots `r == a + K`, `r == K + a`, `r == a - K`, `r == a`,
 * `r == a - a`, `v == K` put tier-2 variables in classes, each member
 * rep + off (mod 2^width); constants sit in one class of their own (node
 * n_vars). Two different offsets between the same pair prove unsat. Then
 * each class's compares (member OP K, member OP member) are arcs of the
 * rep's circle; an empty intersection proves unsat. Only unsat is drawn:
 * roots this does not read are left to the solver. */
#define DVS_WO_PIECES 16
typedef struct { uint64_t lo[2], hi[2]; } DvsWoIv;
typedef struct {
    uint32_t  n;          /* nodes: vars 0..n-1, const node n */
    uint32_t *par;
    uint64_t (*off)[2];   /* node = par + off */
} DvsWo;

static uint32_t _wo_find(DvsWo *u, const dvs_ctx_t *ctx, uint32_t x, uint64_t *o) {
    uint64_t acc[2] = {0, 0};
    uint32_t r = x;
    while (u->par[r] != r) { dvs_bv_add(acc, acc, u->off[r], 128); r = u->par[r]; }
    /* compress: x .. r */
    uint64_t rest[2] = {acc[0], acc[1]};
    for (uint32_t y = x; y != r; ) {
        uint32_t p = u->par[y];
        uint64_t oy[2] = {u->off[y][0], u->off[y][1]};
        u->off[y][0] = rest[0]; u->off[y][1] = rest[1];
        u->par[y] = r;
        dvs_bv_sub(rest, rest, oy, 128);
        y = p;
    }
    (void)ctx;
    o[0] = acc[0]; o[1] = acc[1];
    return r;
}

/* x + kx == y + ky (width w). 1 consistent, 0 proven unsat. */
static int _wo_union(DvsWo *u, const dvs_ctx_t *ctx, uint32_t x, const uint64_t *kx,
                     uint32_t y, const uint64_t *ky, uint32_t w) {
    uint64_t ox[2], oy[2];
    uint32_t rx = _wo_find(u, ctx, x, ox), ry = _wo_find(u, ctx, y, oy);
    dvs_bv_add(ox, ox, kx, 128); dvs_bv_add(oy, oy, ky, 128);
    dvs_bv_mask(ox, w); dvs_bv_mask(oy, w);
    if (rx == ry) return dvs_bv_eq(ox, oy, w);
    if (rx == u->n) { uint32_t t = rx; rx = ry; ry = t;
                      uint64_t s[2] = {ox[0], ox[1]}; ox[0] = oy[0]; ox[1] = oy[1];
                      oy[0] = s[0]; oy[1] = s[1]; }
    /* rx + ox == ry + oy  =>  rx = ry + (oy - ox) */
    u->par[rx] = ry;
    dvs_bv_sub(u->off[rx], oy, ox, w);
    return 1;
}

/* Intersect set s (n pieces, sorted, disjoint) with arc [lo..hi] (wraps when
 * lo > hi). -1 too many pieces. */
static int _wo_cut(DvsWoIv *s, uint32_t *n, const uint64_t *lo, const uint64_t *hi, uint32_t w) {
    DvsWoIv arc[2]; uint32_t na = 0;
    uint64_t z[2] = {0, 0}, top[2];
    dvs_bv_ones(top, w); top[1] = w > 64 ? top[1] : 0;
    if (dvs_bv_ucmp(lo, hi, w) <= 0) {
        memcpy(arc[0].lo, lo, 16); memcpy(arc[0].hi, hi, 16); na = 1;
    } else {
        memcpy(arc[0].lo, z, 16); memcpy(arc[0].hi, hi, 16);
        memcpy(arc[1].lo, lo, 16); memcpy(arc[1].hi, top, 16); na = 2;
    }
    DvsWoIv out[DVS_WO_PIECES]; uint32_t no = 0;
    for (uint32_t i = 0; i < *n; i++)
        for (uint32_t j = 0; j < na; j++) {
            const uint64_t *l = dvs_bv_ucmp(s[i].lo, arc[j].lo, w) >= 0 ? s[i].lo : arc[j].lo;
            const uint64_t *h = dvs_bv_ucmp(s[i].hi, arc[j].hi, w) <= 0 ? s[i].hi : arc[j].hi;
            if (dvs_bv_ucmp(l, h, w) > 0) continue;
            if (no == DVS_WO_PIECES) return -1;
            memcpy(out[no].lo, l, 16); memcpy(out[no].hi, h, 16); no++;
        }
    memcpy(s, out, no * sizeof *out);
    *n = no;
    return 0;
}

/* The top-level conjuncts of every hard constraint into *out (grown with
 * ctx->alloc); their count, or UINT32_MAX when memory runs out. */
static uint32_t _wo_roots(const dvs_ctx_t *ctx, dvs_problem_t *sp, dvs_expr_t **out,
                          uint32_t *cap) {
    uint32_t nr = 0;
    for (dvs_expr_t c = sp->constraints_head; c != EXPR_NULL; ) {
        const ConstraintSpec *cs = (const ConstraintSpec *)dvs_pool_ptr(&sp->pool, c);
        dvs_expr_t st[64]; uint32_t ns = 0; st[ns++] = cs->root;
        while (ns > 0) {
            dvs_expr_t r = st[--ns];
            const ExprBinary *b = (r != EXPR_NULL
                && *(ExprKind *)dvs_pool_ptr(&sp->pool, r) == EXPR_BINARY)
                ? (const ExprBinary *)dvs_pool_ptr(&sp->pool, r) : NULL;
            if (b && b->op == DVS_BIN_AND && ns + 2 <= 64) {
                st[ns++] = b->rhs; st[ns++] = b->lhs; continue;
            }
            if (b && b->op == DVS_BIN_AND) continue;   /* deep: not read */
            if (nr == *cap) {
                uint32_t nc = *cap ? *cap * 2 : 64;
                dvs_expr_t *na = (dvs_expr_t *)DVS_ALLOC(ctx->alloc, (size_t)nc * sizeof *na);
                if (!na) return UINT32_MAX;
                if (*out) {
                    memcpy(na, *out, (size_t)nr * sizeof *na);
                    DVS_RELEASE(ctx->alloc, *out, (size_t)*cap * sizeof *na);
                }
                *out = na; *cap = nc;
            }
            (*out)[nr++] = r;
        }
        c = cs->next;
    }
    return nr;
}

/* A tier-2 or split (item B2) variable at `e`: its id, true width and
 * sign; UINT32_MAX otherwise. */
static const DvsWideSplit *_wide_split_of(const dvs_ctx_t *ctx, uint32_t id);
static uint32_t _wo_var(const dvs_ctx_t *ctx, dvs_problem_t *sp, dvs_expr_t e,
                        uint32_t *w, int *sg) {
    uint32_t id = _wide_var_at(ctx, sp, e);
    if (id != UINT32_MAX) { *w = ctx->vars[id].width; }
    else {
        const void *nd = dvs_pool_ptr(&sp->pool, e);
        if (*(const ExprKind *)nd != EXPR_VAR) return UINT32_MAX;
        id = ((const ExprVar *)nd)->var_id;
        const DvsWideSplit *ws = id < ctx->n_vars ? _wide_split_of(ctx, id) : NULL;
        /* Offsets and constants here are 128-bit (uint64_t[2]): a wider
         * split var would overrun them (wrong unsat on > 192 bits). */
        if (!ws || ws->width > 128u) return UINT32_MAX;
        *w = ws->width;
    }
    *sg = (ctx->vars[id].flags & VAR_SIGNED) != 0;
    return id;
}

/* `x OP y` (vars of one width and sign; OP then EQ NEQ LT LTE) or `x OP K`
 * (*y = UINT32_MAX, K in kw at x's width). */
static int _wo_cmp(const dvs_ctx_t *ctx, dvs_problem_t *sp, dvs_expr_t root, uint32_t *x,
                   uint32_t *y, dvs_binop_t *op, uint64_t *kw, uint32_t *w) {
    const void *nd = dvs_pool_ptr(&sp->pool, root);
    if (*(const ExprKind *)nd != EXPR_BINARY) return 0;
    const ExprBinary *b = (const ExprBinary *)nd;
    dvs_binop_t o = (dvs_binop_t)b->op;
    if (o != DVS_BIN_EQ && o != DVS_BIN_NEQ && o != DVS_BIN_LT && o != DVS_BIN_LTE
            && o != DVS_BIN_GT && o != DVS_BIN_GTE) return 0;
    uint32_t wl = 0, wr = 0, kwid; int sl = 0, sr = 0, ksg;
    uint32_t l = _wo_var(ctx, sp, b->lhs, &wl, &sl), r = _wo_var(ctx, sp, b->rhs, &wr, &sr);
    if (l != UINT32_MAX && r != UINT32_MAX) {
        if (wl != wr || sl != sr) return 0;
        if (o == DVS_BIN_GT || o == DVS_BIN_GTE) {
            uint32_t t = l; l = r; r = t;
            o = (o == DVS_BIN_GT) ? DVS_BIN_LT : DVS_BIN_LTE;
        }
        *x = l; *y = r; *op = o; *w = wl;
        return 1;
    }
    dvs_expr_t ke = b->rhs;
    if (l == UINT32_MAX) {
        if (r == UINT32_MAX) return 0;
        l = r; wl = wr; sl = sr; ke = b->lhs;
        o = o == DVS_BIN_LT ? DVS_BIN_GT : o == DVS_BIN_LTE ? DVS_BIN_GTE
          : o == DVS_BIN_GT ? DVS_BIN_LT : o == DVS_BIN_GTE ? DVS_BIN_LTE : o;
    }
    if (!_wide_const_val(sp, ke, &kwid, &ksg, kw) || kwid > wl) return 0;
    if (sl && !ksg) return 0;
    _w2_ext(kw, kwid, wl, sl && ksg);
    *x = l; *y = UINT32_MAX; *op = o; *w = wl;
    return 1;
}

/* Order cycles across classes: each value (rep, off) is a node, `x < y` and
 * `x <= y` between vars are edges (one sign at a time). A strict edge, or an
 * `x != y`, inside a cycle proves unsat. 1 unsat, 0 not shown (or too big). */
static int _wo_order_unsat(DvsWo *u, const dvs_ctx_t *ctx, dvs_problem_t *sp,
                           const dvs_expr_t *roots, uint32_t nr) {
    uint32_t nrep[64]; uint64_t noff[64][2]; uint64_t reach[64];
    uint8_t se[128][2];
    for (int sg = 0; sg < 2; sg++) {
        uint32_t nn = 0, nse = 0;
        memset(reach, 0, sizeof reach);
        for (uint32_t ri = 0; ri < nr; ri++) {
            uint32_t x, y, cw; dvs_binop_t op; uint64_t kw[2];
            if (!_wo_cmp(ctx, sp, roots[ri], &x, &y, &op, kw, &cw) || y == UINT32_MAX) continue;
            if (op != DVS_BIN_LT && op != DVS_BIN_LTE && op != DVS_BIN_NEQ) continue;
            if (op != DVS_BIN_NEQ && ((ctx->vars[x].flags & VAR_SIGNED) != 0) != sg) continue;
            uint32_t id[2], v[2] = {x, y};
            for (int s = 0; s < 2; s++) {
                uint64_t o[2]; uint32_t r = _wo_find(u, ctx, v[s], o), i;
                dvs_bv_mask(o, cw);
                for (i = 0; i < nn; i++)
                    if (nrep[i] == r && noff[i][0] == o[0] && noff[i][1] == o[1]) break;
                if (i == nn) {
                    if (nn == 64) return 0;
                    nrep[nn] = r; noff[nn][0] = o[0]; noff[nn][1] = o[1]; nn++;
                }
                id[s] = i;
            }
            if (id[0] == id[1]) continue;              /* one class: arcs */
            if (op != DVS_BIN_LTE) {
                if (nse == 128) return 0;
                se[nse][0] = (uint8_t)id[0]; se[nse][1] = (uint8_t)id[1];
                nse++;
            }
            if (op != DVS_BIN_NEQ) reach[id[0]] |= 1ull << id[1];
            if (op == DVS_BIN_LT) se[nse - 1][0] |= 0x80;  /* order edge */
        }
        for (uint32_t k = 0; k < nn; k++)
            for (uint32_t i = 0; i < nn; i++)
                if ((reach[i] >> k) & 1) reach[i] |= reach[k];
        for (uint32_t e = 0; e < nse; e++) {
            uint32_t i = se[e][0] & 0x7f, j = se[e][1];
            /* x < y: y reaches x. x != y: each reaches the other. */
            if ((se[e][0] & 0x80) ? ((reach[j] >> i) & 1)
                                  : (((reach[j] >> i) & 1) && ((reach[i] >> j) & 1)))
                return 1;
        }
    }
    return 0;
}

/* 1 when the wide offsets prove `sp` unsat, 0 otherwise (or no memory). */
static int _wide_offset_unsat(const dvs_ctx_t *ctx, dvs_problem_t *sp) {
    uint32_t n = ctx->n_vars;
    DvsWo u; u.n = n;
    u.par = (uint32_t *)DVS_ALLOC(ctx->alloc, (size_t)(n + 1) * sizeof *u.par);
    u.off = (uint64_t (*)[2])DVS_ALLOC(ctx->alloc, (size_t)(n + 1) * sizeof *u.off);
    uint8_t *cmp = (uint8_t *)DVS_ALLOC(ctx->alloc, (size_t)(n + 1));
    int unsat = 0, any = 0;
    dvs_expr_t *roots = NULL; uint32_t rcap = 0, nr = 0;
    if (!u.par || !u.off || !cmp) goto out;
    nr = _wo_roots(ctx, sp, &roots, &rcap);
    if (nr == UINT32_MAX) goto out;
    for (uint32_t i = 0; i <= n; i++) { u.par[i] = i; u.off[i][0] = u.off[i][1] = 0; cmp[i] = 0; }
    static const uint64_t z[2] = {0, 0};
    /* Twice: a constant's aux var may be fixed by a later root. */
    for (uint32_t pass = 0; pass < 2 * nr && !unsat; pass++) {
        dvs_expr_t r = roots[pass % nr];
        uint32_t sid[3], x, y, cw; uint64_t ak[3][2], kw[2]; int sub; dvs_binop_t op;
        if (_wide_arith_match(ctx, sp, r, sid, ak, &sub)) {
            uint32_t w = ctx->vars[sid[0]].width, a = sid[1], bb = sid[2];
            uint64_t k[2], t[2];
            uint32_t r0 = sid[0];
            /* An operand in r's own class is r + d: r == (r + da) +- b etc. */
            uint64_t orr[2], da[2], db[2];
            uint32_t ro = _wo_find(&u, ctx, r0, orr);
            int ina = 0, inb = 0;
            if (ro != n) {
                if (a != UINT32_MAX && _wo_find(&u, ctx, a, da) == ro) {
                    ina = 1; dvs_bv_sub(da, da, orr, w);
                }
                if (bb != UINT32_MAX && _wo_find(&u, ctx, bb, db) == ro) {
                    inb = 1; dvs_bv_sub(db, db, orr, w);
                }
            }
            if (ina && inb) {        /* r == (r+da) +- (r+db): r == -(da+db) | da-db */
                if (sub) dvs_bv_sub(k, da, db, w);
                else { dvs_bv_add(k, da, db, w); dvs_bv_neg(k, k, w); }
                if (!_wo_union(&u, ctx, r0, z, n, k, w)) unsat = 1;
                any = 1; continue;
            }
            if ((ina && bb != UINT32_MAX) || (inb && a != UINT32_MAX && !sub)) {
                /* r == (r+da) + b: b == -da; r == (r+da) - b: b == da;
                 * r == a + (r+db): a == -db */
                const uint64_t *d = ina ? da : db;
                if (sub) memcpy(k, d, 16); else dvs_bv_neg(k, d, w);
                if (!_wo_union(&u, ctx, ina ? bb : a, z, n, k, w)) unsat = 1;
                any = 1; continue;
            }
            /* a var already in the constant class is that constant */
            if (a != UINT32_MAX && _wo_find(&u, ctx, a, t) == n) {
                dvs_bv_mask(t, w); memcpy(ak[1], t, 16); a = UINT32_MAX;
            }
            if (bb != UINT32_MAX && a != bb && _wo_find(&u, ctx, bb, t) == n) {
                dvs_bv_mask(t, w); memcpy(ak[2], t, 16); bb = UINT32_MAX;
            }
            if (a == UINT32_MAX && bb == UINT32_MAX) {          /* r == K1 op K2 */
                if (sub) dvs_bv_sub(k, ak[1], ak[2], w); else dvs_bv_add(k, ak[1], ak[2], w);
                if (!_wo_union(&u, ctx, sid[0], z, n, k, w)) unsat = 1;
            } else if (bb == UINT32_MAX) {                       /* r == a +- K */
                if (sub) dvs_bv_neg(k, ak[2], w); else memcpy(k, ak[2], 16);
                if (!_wo_union(&u, ctx, sid[0], z, a, k, w)) unsat = 1;
            } else if (a == UINT32_MAX && sub && inb) {   /* r == K - (r+db) */
                dvs_bv_sub(k, ak[1], db, w);
                if (k[0] & 1) unsat = 1;                         /* 2r even, K-db odd */
            } else if (a == UINT32_MAX && !sub) {                /* r == K + b */
                if (!_wo_union(&u, ctx, sid[0], z, bb, ak[1], w)) unsat = 1;
            } else if (sub && a == bb) {                         /* r == a - a */
                if (!_wo_union(&u, ctx, sid[0], z, n, z, w)) unsat = 1;
            }
            any = 1;
        } else if (_wo_cmp(ctx, sp, r, &x, &y, &op, kw, &cw)) {
            if (op == DVS_BIN_EQ) {
                if (!_wo_union(&u, ctx, x, z, y == UINT32_MAX ? n : y,
                               y == UINT32_MAX ? kw : z, cw)) unsat = 1;
            } else { cmp[x] |= 1; if (y != UINT32_MAX) cmp[y] |= 1; }
            if (y != UINT32_MAX) any = 1;
        }
    }
    if (unsat || !any) goto out;
    if (_wo_order_unsat(&u, ctx, sp, roots, nr)) { unsat = 1; goto out; }
    /* Arcs: per class rep that has a compare (at most 64 classes). */
    uint32_t nrep = 0;
    for (uint32_t i = 0; i < n; i++) {
        uint64_t o[2];
        if (cmp[i] & 1) {
            uint32_t rr = _wo_find(&u, ctx, i, o);
            if (rr <= n && !(cmp[rr] & 2)) { cmp[rr] |= 2; nrep++; }
        }
    }
    if (nrep > 64) goto out;
    /* rep == n: the constant class, value 0; each compare alone. */
    for (uint32_t rep = 0; rep <= n && !unsat; rep++) {
        if (!(cmp[rep] & 2)) continue;
        uint32_t w = 128u;
        if (rep < n) {
            const DvsWideSplit *ws = VAR_IS_TIER2(ctx->vars[rep].flags) ? NULL
                                   : _wide_split_of(ctx, rep);
            w = ws ? ws->width : ctx->vars[rep].width;
        }
        DvsWoIv set[DVS_WO_PIECES]; uint32_t ns = 1;
        memset(set, 0, sizeof set);
        dvs_bv_ones(set[0].hi, w);
        int gave_up = 0;
        for (uint32_t ri = 0; ri < nr && !unsat && !gave_up; ri++) {
            dvs_expr_t r = roots[ri];
            uint32_t x, y; dvs_binop_t op; uint64_t kw[2], ox[2], oy[2], lo[2], hi[2];
            uint64_t one[2] = {1, 0}, top[2];
            dvs_bv_ones(top, w);
            int full = 0, empty = 0, vv;
            uint32_t cw;
            if (!_wo_cmp(ctx, sp, r, &x, &y, &op, kw, &cw)) continue;
            if ((vv = (y != UINT32_MAX)) != 0) {
                if (op == DVS_BIN_EQ) continue;
                uint32_t rx = _wo_find(&u, ctx, x, ox), ry = _wo_find(&u, ctx, y, oy);
                if (rx == rep && ry == n) {          /* y is a constant */
                    vv = 0; dvs_bv_copy(kw, oy, w);
                } else if (rx == n && ry == rep) {   /* x is: y OP' K */
                    vv = 0; dvs_bv_copy(kw, ox, w);
                    x = y; ox[0] = oy[0]; ox[1] = oy[1];
                    op = op == DVS_BIN_LT ? DVS_BIN_GT
                       : op == DVS_BIN_LTE ? DVS_BIN_GTE : op;
                } else if (rx != rep || ry != rep) continue;
            } else {
                if (op == DVS_BIN_EQ || _wo_find(&u, ctx, x, ox) != rep) continue;
            }
            if (rep == n) {
                w = cw; dvs_bv_ones(top, w);
                memset(set, 0, sizeof set); ns = 1;
            }
            if (cw != w) continue;
            /* Signed order on s is unsigned order on s + 2^(w-1). */
            uint64_t h[2] = {0, 0};
            if (ctx->vars[x].flags & VAR_SIGNED) dvs_bv_set_bit(h, w - 1, 1);
            dvs_bv_add(ox, ox, h, w);                 /* s' = rep + ox */
            if (!vv) {
                uint64_t K[2]; dvs_bv_add(K, kw, h, w);
                switch (op) {   /* arc of s' */
                case DVS_BIN_LT:  if (dvs_bv_is_zero(K, w)) empty = 1;
                                  memcpy(lo, z, 16); dvs_bv_sub(hi, K, one, w); break;
                case DVS_BIN_LTE: memcpy(lo, z, 16); memcpy(hi, K, 16); break;
                case DVS_BIN_GT:  if (dvs_bv_eq(K, top, w)) empty = 1;
                                  dvs_bv_add(lo, K, one, w); memcpy(hi, top, 16); break;
                case DVS_BIN_GTE: memcpy(lo, K, 16); memcpy(hi, top, 16); break;
                default:          dvs_bv_add(lo, K, one, w); dvs_bv_sub(hi, K, one, w);
                                  break;   /* != : the arc past K, round to K */
                }
            } else {
                /* x OP y, y = x + d; op is NEQ, LT or LTE */
                uint64_t d[2];
                dvs_bv_add(oy, oy, h, w);
                dvs_bv_sub(d, oy, ox, w);
                if (dvs_bv_is_zero(d, w)) { if (op != DVS_BIN_LTE) empty = 1; else full = 1; }
                else if (op == DVS_BIN_NEQ) full = 1;
                else {   /* s' < s' + d  <=>  s' <= 2^w - 1 - d */
                    memcpy(lo, z, 16); dvs_bv_sub(hi, top, d, w);
                }
            }
            if (empty) { unsat = 1; break; }
            if (full) continue;
            dvs_bv_sub(lo, lo, ox, w); dvs_bv_sub(hi, hi, ox, w);   /* arc of rep */
            if (_wo_cut(set, &ns, lo, hi, w) < 0) gave_up = 1;
            else if (ns == 0) unsat = 1;
        }
    }
out:
    if (u.par) DVS_RELEASE(ctx->alloc, u.par, (size_t)(n + 1) * sizeof *u.par);
    if (u.off) DVS_RELEASE(ctx->alloc, u.off, (size_t)(n + 1) * sizeof *u.off);
    if (cmp)   DVS_RELEASE(ctx->alloc, cmp, (size_t)(n + 1));
    if (roots) DVS_RELEASE(ctx->alloc, roots, (size_t)rcap * sizeof *roots);
    return unsat;
}

/* EXPR_REACH -> the reach propagator (dvs_reach.c). `guard_id` != EXPR_NULL
 * gates it (soft or implied reach): the propagator fires only while the guard
 * is 1, and a conflict then refutes the guard, so relaxing the soft (guard 0)
 * entails it. Posting at compile time tightens nothing, so nothing escapes
 * the gate. Returns 1 (posted), 0 (declined) or -1 (conflict). */
static int _compile_reach(dvs_ctx_t *ctx, dvs_problem_t *sp, dvs_expr_t root,
                          uint32_t guard_id) {
    const ExprReach *er = (const ExprReach *)dvs_pool_ptr(&sp->pool, root);
    uint64_t nr = dvs_reach_n_refs(er);
    if (nr == 0 || nr > (1u << 21)) return 0;
    if (guard_id != EXPR_NULL && !ctx->prop_guard_vars) return 0;
    const dvs_expr_t *refs = dvs_reach_refs(er);
    uint32_t *ids = (uint32_t *)DVS_ALLOC(ctx->alloc, (size_t)nr * sizeof *ids);
    if (!ids) return 0;
    uint64_t i = 0;
    for (; i < nr; i++) {
        if (!_is_var(sp, refs[i], &ids[i])) break;
        ids[i] = _resolve(ctx, ids[i]);
    }
    int rc = 0;
    if (i == nr) {
        uint32_t LF = er->n_layers * er->n_fields;
        uint32_t before = ctx->n_props;
        rc = dvs_reach_post(ctx, er->n_layers, er->n_fields, ids, ids + LF,
                            er->n_states, dvs_reach_states(er), er->n_edges,
                            dvs_reach_from(er), dvs_reach_labels(er),
                            dvs_reach_to(er), 1);
        rc = rc == 0 ? 1 : rc == -2 ? -1 : 0;
        if (rc == 1 && guard_id != EXPR_NULL) {
            /* room_prop in the post made the side tables cover the new id */
            for (uint32_t pi = before; pi < ctx->n_props; pi++) {
                ctx->prop_guard_vars[pi] = guard_id;
                if (pi < ctx->guard_ix_nprops) ctx->guard_ix_dirty = 1;
            }
        }
    }
    DVS_RELEASE(ctx->alloc, ids, (size_t)nr * sizeof *ids);
    return rc;
}

/* Helper: compile a constraint body in a guard-gated context.
 * Unlike _compile_constraint, this avoids compile-time bound tightening for
 * var-const patterns (which is irreversible and can't be gated). Instead,
 * it uses Implication propagators for var-const EQ/LTE/GTE. */
static int _compile_gated_constraint(dvs_ctx_t *ctx, dvs_problem_t *sp,
                                      dvs_expr_t root, uint32_t guard_id) {
    if (root == EXPR_NULL) return 1;

    ExprKind k = *(ExprKind *)dvs_pool_ptr(&sp->pool, root);
    if (k == EXPR_REACH)
        return _compile_reach(ctx, sp, root, guard_id);
    if (k == EXPR_BINARY) {
        ExprBinary *e = (ExprBinary *)dvs_pool_ptr(&sp->pool, root);
        uint32_t vid; int64_t cv;
        if (_is_split_var(ctx, sp, e->lhs) || _is_split_var(ctx, sp, e->rhs)) goto reify;
        int is_vc = _is_var(sp, e->lhs, &vid) && _is_const(sp, e->rhs, &cv);
        int is_cv = !is_vc && _is_const(sp, e->lhs, &cv) && _is_var(sp, e->rhs, &vid);

        if (is_vc || is_cv) {
            vid = _resolve(ctx, vid);   /* x == y merges: act on the kept var */
            dvs_binop_t wop = e->op;
            if (is_cv) wop = (dvs_binop_t)_swap_cmp(wop);
            /* A tier-1 var takes the 64-bit Implication. Only the forms that
             * need no cv±1 (which could wrap at the ends of the range); the
             * strict ones go to the reifying fallback below. */
            if (_var_needs_wide(ctx, vid) &&
                (wop == DVS_BIN_EQ || wop == DVS_BIN_LTE || wop == DVS_BIN_GTE)) {
                if (wop != DVS_BIN_GTE)
                    prop_add_implication_64(ctx, guard_id, vid, cv, 1, 0);
                if (wop != DVS_BIN_LTE)
                    prop_add_implication_64(ctx, guard_id, vid, cv, 0, 0);
                return 1;
            }
            if (_var_needs_wide(ctx, vid)) goto reify;
            if (cv <= (int64_t)INT32_MIN || cv >= (int64_t)INT32_MAX) {
                /* A tier-0 var's whole range lies strictly inside int32, so
                 * the comparison is decided: true needs nothing, false means
                 * the guard can never hold. */
                dvs_binop_t fop = e->op;
                if (is_cv) fop = (dvs_binop_t)_swap_cmp(fop);
                int below = cv <= (int64_t)INT32_MIN;   /* cv < every value */
                int truth;
                switch (fop) {
                case DVS_BIN_EQ:  truth = 0; break;
                case DVS_BIN_NEQ: truth = 1; break;
                case DVS_BIN_LT: case DVS_BIN_LTE: truth = !below; break;
                default:      truth = below; break;   /* GT / GTE */
                }
                if (truth) return 1;
                return (ctx_tighten_ub64(ctx, guard_id, 0) == PROP_CONFLICT) ? -1 : 1;
            }
            dvs_binop_t op = e->op;
            if (is_cv) {
                switch (op) {
                case DVS_BIN_LT:  op = DVS_BIN_GT;  break;
                case DVS_BIN_LTE: op = DVS_BIN_GTE; break;
                case DVS_BIN_GT:  op = DVS_BIN_LT;  break;
                case DVS_BIN_GTE: op = DVS_BIN_LTE; break;
                default: break;
                }
            }
            /* Use Implication propagators gated by guard_id */
            switch (op) {
            case DVS_BIN_EQ:
                prop_add_implication_32(ctx, guard_id, vid, (int32_t)cv, 1, 0);
                prop_add_implication_32(ctx, guard_id, vid, (int32_t)cv, 0, 0);
                return 1;
            case DVS_BIN_LTE:
                prop_add_implication_32(ctx, guard_id, vid, (int32_t)cv, 1, 0);
                return 1;
            case DVS_BIN_LT:
                prop_add_implication_32(ctx, guard_id, vid, (int32_t)(cv - 1), 1, 0);
                return 1;
            case DVS_BIN_GTE:
                prop_add_implication_32(ctx, guard_id, vid, (int32_t)cv, 0, 0);
                return 1;
            case DVS_BIN_GT:
                prop_add_implication_32(ctx, guard_id, vid, (int32_t)(cv + 1), 0, 0);
                return 1;
            default: break;
            }
        }
    }

reify: ;
    /* Anything else: reify the constraint as a 0/1 var g (g <-> root) and add
     * guard -> g. Compiling it normally and gating the propagators that
     * appeared was unsound (B53): _compile_constraint also tightens root
     * domains, merges `x == y` variables and answers -1 for a false
     * constant, and none of that can be gated -- so a branch that was never
     * taken still applied, and `ite(c, false, true)` came back unsat. A shape
     * _bool_to_var cannot reify stays uncompiled (0), which model validation
     * and escalation handle. */
    uint32_t g = _bool_to_var(ctx, sp, root);
    if (g == EXPR_NULL) return 0;
    prop_add_implication_32(ctx, guard_id, g, 1, /*is_ub=*/0, 0);
    return 1;
}

static int _init_aux_tiered(dvs_ctx_t *ctx, Variable *v, uint32_t width,
                            uint8_t flags, int64_t lo, int64_t hi);

/** Materialise the constant `ref` as a one-value variable.
 *
 * A SIZED constant -- the only kind SV elaboration leaves in a value position
 * -- already carries the width and signedness of the context it is used in,
 * so the variable gets exactly that type. An unsized one keeps the historical
 * shape (_init_const_singleton at `width`).
 *
 * @return the var id, or EXPR_NULL if it cannot be represented / no room. */
static uint32_t _const_singleton_var(dvs_ctx_t *ctx, dvs_problem_t *sp,
                                     dvs_expr_t ref, uint32_t width) {
    if (!dvs_ctx_room(ctx, 1)) return EXPR_NULL;
    ExprConst *ec = (ExprConst *)dvs_pool_ptr(&sp->pool, ref);
    uint32_t id = ctx->n_vars;
    Variable *v = &ctx->vars[id];
    if (ec->width) {
        if (_init_aux_tiered(ctx, v, ec->width,
                             (uint8_t)(VAR_AUX | (ec->is_signed ? VAR_SIGNED : 0)),
                             ec->value, ec->value) != 0)
            return EXPR_NULL;
    } else if (_init_const_singleton(ctx, v, ec->value, 0, width) != 0) {
        return EXPR_NULL;
    }
    ctx->n_vars = id + 1;
    if (ctx->watcher_heads) ctx->watcher_heads[id] = EXPR_NULL;
    return id;
}


static int _is_bool_op(dvs_binop_t op);
static int _init_aux_tiered(dvs_ctx_t *ctx, Variable *v, uint32_t width,
                            uint8_t flags, int64_t lo, int64_t hi);

/* A one-value variable holding c + delta, the constant a strict comparison
 * with `peer` becomes non-strict on. It takes the peer's width and signedness
 * under the declared-variable tier policy, so values at and above 2^31 stay
 * exact (an int32 singleton read them back negative, B24). Out of the peer's
 * range -- `x < 0` on an unsigned x is `x <= -1` -- it falls back to a signed
 * int32 singleton, which the reification compares correctly against any peer.
 * EXPR_NULL when neither fits: the caller leaves the constraint uncompiled. */
static uint32_t _adjacent_const_var(dvs_ctx_t *ctx, uint32_t peer, int64_t c, int delta) {
    if (!dvs_ctx_room(ctx, 1)) return EXPR_NULL;
    if ((delta < 0 && c == INT64_MIN) || (delta > 0 && c == INT64_MAX)) return EXPR_NULL;
    int64_t val = c + delta;
    const Variable *p = &ctx->vars[peer];
    uint32_t id = ctx->n_vars;
    Variable *v = &ctx->vars[id];
    if (_init_aux_tiered(ctx, v, p->width, (uint8_t)(VAR_AUX | (p->flags & VAR_SIGNED)),
                         val, val) != 0) {
        if (val < INT32_MIN || val > INT32_MAX) return EXPR_NULL;
        _init_tier0(v, 32, val < 0 ? VAR_SIGNED : 0, val, val);
    }
    ctx->n_vars = id + 1;
    if (ctx->watcher_heads) ctx->watcher_heads[id] = EXPR_NULL;
    return id;
}


/* ------------------------------------------------------------------ */
/* Is `r = a op b` exactly representable by the propagator we emit?    */
/* ------------------------------------------------------------------ */

/* The current domain of a variable as an int64 interval. Returns 0 when it
 * has no honest int64 spelling: an unsigned 64-bit variable whose bounds are
 * patterns >= 2^63 (stored as negative int64s). */
static int _rng64(const dvs_ctx_t *ctx, uint32_t id, int64_t *lo, int64_t *hi) {
    const Variable *v = &ctx->vars[id];
    *lo = var_lo64(ctx, v);
    *hi = var_hi64(ctx, v);
    if (!(v->flags & VAR_SIGNED) && v->width >= 64 && (*lo < 0 || *hi < 0))
        return 0;
    return 1;
}

/* A one-value variable holding c, the constant result of a sum: signed, 64
 * bits when c needs them, whatever the summands' widths are. EXPR_NULL (the
 * caller leaves the sum uncompiled) unless _fire_sum_eq_32 is exact in int64
 * for these summands: with the magnitudes adding up to less than 2^62, no
 * bound it forms can overflow. */
static uint32_t _sum_const_var(dvs_ctx_t *ctx, uint32_t n, const uint32_t *ids, int64_t c) {
    const uint64_t limit = (uint64_t)1 << 62;
    uint64_t total = 0;
    for (uint32_t i = 0; i < n; i++) {
        int64_t lo, hi;
        if (!_rng64(ctx, ids[i], &lo, &hi)) return EXPR_NULL;
        uint64_t mlo = lo < 0 ? 0 - (uint64_t)lo : (uint64_t)lo;
        uint64_t mhi = hi < 0 ? 0 - (uint64_t)hi : (uint64_t)hi;
        uint64_t m = mlo > mhi ? mlo : mhi;
        if (m >= limit - total) return EXPR_NULL;
        total += m;
    }
    if (!dvs_ctx_room(ctx, 1)) return EXPR_NULL;
    uint32_t id = ctx->n_vars;
    uint32_t width = (c < INT32_MIN || c > INT32_MAX) ? 64 : 32;
    if (_init_aux_tiered(ctx, &ctx->vars[id], width, VAR_AUX | VAR_SIGNED, c, c) != 0)
        return EXPR_NULL;
    ctx->n_vars = id + 1;
    if (ctx->watcher_heads) ctx->watcher_heads[id] = EXPR_NULL;
    return id;
}

/** Can the propagator for `r = a op b` be trusted to produce the SV result?
 *
 * The bv* templates (ADD/SUB/MUL/SHL, result width 1..64) wrap modulo 2^w and
 * are exact. Every other operator is propagated as INTEGER arithmetic on the
 * stored values, which equals the SV (wrapping) result only while the true
 * result stays inside r's range and no value involved is an unsigned 64-bit
 * pattern >= 2^63 (int64 storage reads those as negative).
 *
 * When exact and the result range is known, *has_range is set and the range
 * is returned in out_lo / out_hi, which the caller may use as r's initial
 * domain. Domains only shrink, so deciding this at compile time is sound.
 * When not exact the caller must decline: leaving the constraint uncompiled
 * is honest, a non-wrapping propagator is wrong.
 *
 * r's range lies inside int64, so any corner value that overflows int64 is
 * outside it too: an overflow-checked int64 corner computation decides
 * exactness exactly, with no wider arithmetic (dvs_i128.h).
 */
static int _binop_exact(dvs_ctx_t *ctx, dvs_binop_t op, uint32_t r_id,
                        uint32_t a_id, uint32_t b_id,
                        int64_t *out_lo, int64_t *out_hi, int *has_range) {
    const Variable *rv = &ctx->vars[r_id];
    uint32_t w = rv->width;
    int rs = (rv->flags & VAR_SIGNED) != 0;
    int modular = (op == DVS_BIN_ADD || op == DVS_BIN_SUB || op == DVS_BIN_MUL ||
                   op == DVS_BIN_LSHIFT);
    *has_range = 0;
    *out_lo = 0; *out_hi = 0;
    if (w >= 1 && w <= 64 && modular) return 1;
    if (w == 0 || w > 64) return 0;

    /* Unsigned division, remainder and logical shift never exceed the left
     * operand, so they fit r whenever r is as wide; their 64-bit propagators
     * read unsigned 64-bit values as uint64 (dvs_prop_templates.c, _u64_op). */
    if ((op == DVS_BIN_DIV || op == DVS_BIN_MOD || op == DVS_BIN_RSHIFT) && !rs
            && !(ctx->vars[a_id].flags & VAR_SIGNED)
            && !(ctx->vars[b_id].flags & VAR_SIGNED)
            && ctx->vars[a_id].width <= w)
        return 1;
    /* Unsigned bitwise ops stay below the wider operand's power of two, so
     * they fit r whenever both operands do; their 64-bit propagators read
     * unsigned 64-bit values as uint64 too (_bitwise_u64). */
    if ((op == DVS_BIN_BAND || op == DVS_BIN_BOR || op == DVS_BIN_BXOR) && !rs
            && !(ctx->vars[a_id].flags & VAR_SIGNED)
            && !(ctx->vars[b_id].flags & VAR_SIGNED)
            && ctx->vars[a_id].width <= w && ctx->vars[b_id].width <= w)
        return 1;

    /* A floor shift of a signed operand stays inside the operand's own
     * range for every amount, so it fits r whenever r is signed and as wide.
     * The amount need not have an int64 spelling: the lshr propagator reads
     * an unsigned 64-bit amount >= 2^63 as a huge shift (bvashr at 64). */
    if ((op == DVS_BIN_ASHR || op == DVS_BIN_RSHIFT) && rs
            && (ctx->vars[a_id].flags & VAR_SIGNED)
            && ctx->vars[a_id].width <= w)
        return 1;

    int64_t alo, ahi, blo, bhi;
    /* Every value must have an honest int64 spelling. */
    if (!_rng64(ctx, a_id, &alo, &ahi) || !_rng64(ctx, b_id, &blo, &bhi))
        return 0;

    int64_t rmin, rmax;
    if (rs) {
        rmin = (w >= 64) ? INT64_MIN : -((int64_t)1 << (w - 1));
        rmax = (w >= 64) ? INT64_MAX : ((int64_t)1 << (w - 1)) - 1;
    } else {
        rmin = 0;
        rmax = (w >= 63) ? INT64_MAX : (int64_t)(((uint64_t)1 << w) - 1);
    }

    int64_t lo, hi;
    switch (op) {
    case DVS_BIN_ADD:
        if (dvs_add_i64_ovf(alo, blo, &lo) || dvs_add_i64_ovf(ahi, bhi, &hi))
            return 0;
        break;
    case DVS_BIN_SUB:
        if (dvs_sub_i64_ovf(alo, bhi, &lo) || dvs_sub_i64_ovf(ahi, blo, &hi))
            return 0;
        break;
    case DVS_BIN_MUL: {
        int64_t p[4];
        if (dvs_mul_i64_ovf(alo, blo, &p[0]) || dvs_mul_i64_ovf(alo, bhi, &p[1]) ||
            dvs_mul_i64_ovf(ahi, blo, &p[2]) || dvs_mul_i64_ovf(ahi, bhi, &p[3]))
            return 0;
        lo = hi = p[0];
        for (int i = 1; i < 4; i++) {
            if (p[i] < lo) lo = p[i];
            if (p[i] > hi) hi = p[i];
        }
        break;
    }
    case DVS_BIN_LSHIFT: {
        if (blo < 0) return 0;
        if (bhi >= 63) {
            if (alo == 0 && ahi == 0) { lo = hi = 0; break; }
            return 0;
        }
        int64_t c[4];
        if (dvs_shl_i64_ovf(alo, blo, &c[0]) || dvs_shl_i64_ovf(alo, bhi, &c[1]) ||
            dvs_shl_i64_ovf(ahi, blo, &c[2]) || dvs_shl_i64_ovf(ahi, bhi, &c[3]))
            return 0;
        lo = hi = c[0];
        for (int i = 1; i < 4; i++) {
            if (c[i] < lo) lo = c[i];
            if (c[i] > hi) hi = c[i];
        }
        break;
    }
    case DVS_BIN_DIV:
    case DVS_BIN_MOD: {
        int sgn = (ctx->vars[a_id].flags & VAR_SIGNED) ||
                  (ctx->vars[b_id].flags & VAR_SIGNED);
        /* Signed: the div/mod propagators wrap MIN / -1 to the result width
         * themselves (sv_wrap_signed); |a/b| <= |a|, |a%b| <= |a| otherwise.
         * Unsigned: exact while every value has an honest int64 spelling. */
        if (!sgn && (alo < 0 || blo < 0)) return 0;
        return 1;
    }
    case DVS_BIN_BAND: case DVS_BIN_BOR: case DVS_BIN_BXOR:
        if (!rs && (alo < 0 || blo < 0)) return 0;
        return 1;    /* bitwise ops stay inside the operands' common range */
    case DVS_BIN_RSHIFT:
    case DVS_BIN_ASHR:
        /* The bounds_lshr propagator floor-shifts a SIGNED left operand
         * (= SV `>>>` of its pattern, the only way elaboration leaves a
         * DVS_BIN_ASHR) and logically shifts an unsigned one (`>>`; elaboration
         * never leaves a signed `>>`). Either way the result stays inside the
         * left operand's own range. */
        if (!rs && alo < 0) return 0;
        return 1;
    default:
        return 1;
    }
    if (lo < rmin || hi > rmax) return 0;
    *out_lo = lo; *out_hi = hi; *has_range = 1;
    return 1;
}

/* ---- Power-of-two links (docs/structural_reasoning_design.md, step 3
 * part 4) ----
 *
 * A factor that is 1 << k makes a product a shift: x * (1 << k) == x << k at
 * width w for every k (both are 0 once k >= w). The shift propagator rounds
 * the result to the stride 2^k and solves k from the result's trailing zeros
 * (part 1-2), where the multiplier only bounds the product. A link is
 * recorded only while it holds in every solution: an aux var materialised as
 * `1 << k`, or a top-level fact of the initial compile (_pow2_facts).
 * DV_NO_POW2_REWRITE=1 turns it off. */
static int _pow2_rewrite_on(void) {
    static int on = -1;
    if (on < 0) on = getenv("DV_NO_POW2_REWRITE") == NULL;
    return on;
}

static uint32_t _p2_index(dvs_ctx_t *ctx, uint32_t v) {
    v = _resolve(ctx, v);
    for (uint32_t i = 0; i < ctx->n_p2; i++)
        if (ctx->p2_link[2 * i] == v) return ctx->p2_link[2 * i + 1];
    return UINT32_MAX;
}

/* Record v == 1 << k. v is unsigned and at most 64 bits wide. */
static void _p2_note(dvs_ctx_t *ctx, uint32_t v, uint32_t k) {
    if (!ctx->p2_on || !_pow2_rewrite_on()) return;
    v = _resolve(ctx, v);
    const Variable *vv = &ctx->vars[v];
    if ((vv->flags & VAR_SIGNED) || vv->width == 0 || vv->width > 64) return;
    if (_p2_index(ctx, v) != UINT32_MAX) return;
    if (ctx->n_p2 == ctx->p2_cap) {
        uint32_t nc = ctx->p2_cap ? 2 * ctx->p2_cap : 8;
        uint32_t *nl = (uint32_t *)DVS_ALLOC(ctx->alloc, (size_t)nc * 2 * sizeof(uint32_t));
        if (!nl) return;
        if (ctx->n_p2) memcpy(nl, ctx->p2_link, (size_t)ctx->n_p2 * 2 * sizeof(uint32_t));
        dvs_ctx_free(ctx, ctx->p2_link, (size_t)ctx->p2_cap * 2 * sizeof(uint32_t));
        ctx->p2_link = nl;
        ctx->p2_cap = nc;
    }
    ctx->p2_link[2 * ctx->n_p2] = v;
    ctx->p2_link[2 * ctx->n_p2 + 1] = _resolve(ctx, k);
    ctx->n_p2++;
}

/* Emit r = a * b as r = x << k when a or b is 1 << k. All three unsigned,
 * the factors as wide as r: a narrower 1 << k wraps to 0 at its own width
 * while x << k need not. */
static int _mul_as_shift(dvs_ctx_t *ctx, uint32_t r_id, uint32_t a_id, uint32_t b_id) {
    if (ctx->n_p2 == 0) return 0;
    const Variable *rv = &ctx->vars[r_id];
    uint32_t w = rv->width;
    if (w == 0 || w > 64 || (rv->flags & VAR_SIGNED)) return 0;
    if ((ctx->vars[a_id].flags & VAR_SIGNED) || (ctx->vars[b_id].flags & VAR_SIGNED))
        return 0;
    uint32_t x = a_id, k = _p2_index(ctx, b_id);
    if (k == UINT32_MAX || ctx->vars[_resolve(ctx, b_id)].width != w) {
        x = b_id;
        k = _p2_index(ctx, a_id);
        if (k == UINT32_MAX || ctx->vars[_resolve(ctx, a_id)].width != w) return 0;
    }
    prop_add_bvshl_64(ctx, r_id, x, k, (uint8_t)w, 0);
    return 1;
}

/* Helper: compile r_id == BinaryExpr(expr_ref) without allocating in sp pool.
 * Used when the sp pool may be full (e.g. after builder finalization). */
static int _compile_binexpr_eq_var(dvs_ctx_t *ctx, dvs_problem_t *sp,
                                    dvs_expr_t binexpr_ref, uint32_t r_id) {
    ExprKind bk = *(ExprKind *)dvs_pool_ptr(&sp->pool, binexpr_ref);
    if (bk != EXPR_BINARY) return 0;

    ExprBinary *binop = (ExprBinary *)dvs_pool_ptr(&sp->pool, binexpr_ref);
    uint32_t a_id, b_id;
    int64_t cv;
    /* `r == (v OP y)`, v split: over all its limbs. Below, its id would stand
     * for the low one: `p == (x == u)` compared 64 of 200 bits, and with those
     * equal and p false the answer was a wrong unsat. */
    uint32_t sg;
    if (ctx->n_wide_split) {
        if (_split_cmp_bool(ctx, sp, binexpr_ref, &sg)) {
            if (sg == EXPR_NULL) return 0;
            prop_add_bounds_eq_32(ctx, r_id, sg, 0);
            _rel_note(ctx, sp, binexpr_ref, sg);
            return 1;
        }
        if (_is_split_var(ctx, sp, binop->lhs) || _is_split_var(ctx, sp, binop->rhs)) return 0;
    }
    int has_var_var = _is_var(sp, binop->lhs, &a_id) && _is_var(sp, binop->rhs, &b_id);
    int has_const_var = _is_const(sp, binop->lhs, &cv) && _is_var(sp, binop->rhs, &b_id);
    int has_var_const = _is_var(sp, binop->lhs, &a_id) && _is_const(sp, binop->rhs, &cv);
    if (has_var_var) { a_id = _resolve(ctx, a_id); b_id = _resolve(ctx, b_id); }
    if (has_const_var) { b_id = _resolve(ctx, b_id); }
    if (has_var_const) { a_id = _resolve(ctx, a_id); }

    /* A reified const operand is materialised as a tier-0 (int32) singleton; a
     * value outside int32 range cannot be stored there, so defer such a reified
     * comparison to the complete BV-SAT engine rather than compile it unsoundly.
     * A SIZED constant (SV elaboration emits nothing else) is materialised at
     * its own width and signedness instead, which holds any value. */
    dvs_expr_t const_ref = has_var_const ? binop->rhs
                      : (has_const_var ? binop->lhs : EXPR_NULL);
    int const_sized = const_ref != EXPR_NULL &&
        ((ExprConst *)dvs_pool_ptr(&sp->pool, const_ref))->width != 0;
    if ((has_var_const || has_const_var) && !const_sized &&
        (cv < INT32_MIN || cv > INT32_MAX))
        return 0;

    /* Promote constants to const-variables */
    if (has_var_const && !has_var_var) {
        b_id = _const_singleton_var(ctx, sp, binop->rhs, 32);
        if (b_id == EXPR_NULL) return 0;
        has_var_var = 1;
    }
    if (has_const_var && !has_var_var) {
        a_id = _const_singleton_var(ctx, sp, binop->lhs, 32);
        if (a_id == EXPR_NULL) return 0;
        has_var_var = 1;
    }

    if (!has_var_var) return 0;

    /* Reified comparison: r ↔ (a op b) — wire to reification propagators before
     * falling through to arithmetic patterns. The prop_add_reification_* helpers
     * auto-promote to their 64-bit variant when either operand is tier-1, so
     * wide fields are handled here without a per-op width switch. */
    switch (binop->op) {
    case DVS_BIN_EQ:
        prop_add_reification_eq_32(ctx, r_id, a_id, b_id, 0);
        return 1;
    case DVS_BIN_LTE:
        prop_add_reification_32(ctx, r_id, a_id, b_id, 0);
        return 1;
    case DVS_BIN_GTE:
        prop_add_reification_32(ctx, r_id, b_id, a_id, 0);
        return 1;
    case DVS_BIN_LT:
    case DVS_BIN_GT: {
        /* Strict comparisons with a constant side, as non-strict ones on the
         * adjacent constant: x < c is x <= c-1, and c < y is c+1 <= y (GT is
         * the mirror). Only `x < c` and `c > x` were handled, so `x > c` and
         * `c < x` -- e.g. `step > 0` after the signed-compare MSB flip,
         * `v > 2^31` -- were left uncompiled and the model broke them. */
        int lt = binop->op == DVS_BIN_LT;
        dvs_expr_t lo_ref = lt ? binop->lhs : binop->rhs;   /* lo < hi */
        dvs_expr_t hi_ref = lt ? binop->rhs : binop->lhs;
        uint32_t lo_id = lt ? a_id : b_id, hi_id = lt ? b_id : a_id;
        int64_t k;
        if (_is_const(sp, hi_ref, &k)) {
            uint32_t kv = _adjacent_const_var(ctx, lo_id, k, -1);
            if (kv == EXPR_NULL) break;
            prop_add_reification_32(ctx, r_id, lo_id, kv, 0);
            return 1;
        }
        if (_is_const(sp, lo_ref, &k)) {
            uint32_t kv = _adjacent_const_var(ctx, hi_id, k, +1);
            if (kv == EXPR_NULL) break;
            prop_add_reification_32(ctx, r_id, kv, hi_id, 0);
            return 1;
        }
        break;
    }
    default: break;
    }

    /* Arithmetic: only when the propagator computes the SV result exactly. */
    if (!_is_bool_op(binop->op)) {
        int64_t elo, ehi; int erng;
        if (!_binop_exact(ctx, binop->op, r_id, a_id, b_id, &elo, &ehi, &erng))
            return 0;
    }

    /* Modular BV add/sub with a constant operand: route to the wrap-aware
     * propagator so that x.hi + c >= 2^width wraps mod 2^width, instead
     * of the non-modular bounds_add path which silently produces unsound
     * (over-tight or out-of-domain) results on overflow. Width comes from
     * the result variable. Only widths 1..63 are handled (the propagator
     * falls back to a no-op at width 64). */
    uint32_t r_w = ctx->vars[r_id].width;
    if (r_w >= 1 && r_w <= 63 &&
        (has_var_const || has_const_var) &&
        binop->op == DVS_BIN_ADD) {
        /* r = (x + c) mod M; commutative so const-var is the same */
        uint32_t x_id = has_var_const ? a_id : b_id;
        /* bvadd_const's modular arithmetic assumes UNSIGNED storage (the stored
         * bound equals the residue). For a SIGNED var the stored bound is the
         * signed value, so the residue math produces out-of-range bounds; at
         * width 32 those overflow the int32 tier-0 storage and the propagator
         * oscillates forever (a search/propagation runaway). Use it only when
         * both the result and the variable operand are unsigned; otherwise fall
         * through to the general path, where the constant is promoted to a
         * singleton var and the signed-correct var-var modular add applies. */
        if (!(ctx->vars[r_id].flags & VAR_SIGNED) &&
            !(ctx->vars[x_id].flags & VAR_SIGNED)) {
            uint64_t M = (uint64_t)1 << r_w;
            uint64_t c_red = (uint64_t)cv & (M - 1);
            prop_add_bvadd_const_64(ctx, r_id, x_id, c_red, (uint8_t)r_w, 0);
            return 1;
        }
    }

    /* Modular fixed-width var-var ADD/SUB/MUL/LSHIFT (widths 1..64):
     * route through the wrap-aware bit-vector propagators so that results
     * that exceed the result width wrap mod 2^width (sound 2's-complement
     * semantics) for both signed and unsigned result variables. The
     * bitwise/div/mod cases keep the legacy bounds propagators. */
    if (r_w >= 1 && r_w <= 64) {
        switch (binop->op) {
        case DVS_BIN_ADD:    prop_add_bvadd_64(ctx, r_id, a_id, b_id, (uint8_t)r_w, 0); return 1;
        case DVS_BIN_SUB:    prop_add_bvsub_64(ctx, r_id, a_id, b_id, (uint8_t)r_w, 0); return 1;
        case DVS_BIN_MUL:
            if (!_mul_as_shift(ctx, r_id, a_id, b_id))
                prop_add_bvmul_64(ctx, r_id, a_id, b_id, (uint8_t)r_w, 0);
            return 1;
        case DVS_BIN_LSHIFT:
            prop_add_bvshl_64(ctx, r_id, a_id, b_id, (uint8_t)r_w, 0);
            if (has_const_var && cv == 1) _p2_note(ctx, r_id, b_id);
            return 1;
        default: break;
        }
    }

    int wide = _var_needs_wide(ctx, r_id) ||
               _var_needs_wide(ctx, a_id) ||
               _var_needs_wide(ctx, b_id);
    if (!wide) {
        switch (binop->op) {
        case DVS_BIN_ADD: prop_add_bounds_add_32(ctx, r_id, a_id, b_id, 0); return 1;
        case DVS_BIN_SUB: prop_add_bounds_add_32(ctx, a_id, r_id, b_id, 0); return 1;
        case DVS_BIN_MUL: prop_add_bounds_mul_32(ctx, r_id, a_id, b_id, 0); return 1;
        case DVS_BIN_DIV: prop_add_bounds_div_32(ctx, r_id, a_id, b_id, 0); return 1;
        case DVS_BIN_MOD: prop_add_bounds_mod_32(ctx, r_id, a_id, b_id, 0); return 1;
        case DVS_BIN_BAND: prop_add_bounds_band_64(ctx, r_id, a_id, b_id, 0); return 1;
        case DVS_BIN_BOR:  prop_add_bounds_bor_64(ctx, r_id, a_id, b_id, 0); return 1;
        case DVS_BIN_BXOR: prop_add_bounds_bxor_64(ctx, r_id, a_id, b_id, 0); return 1;
        case DVS_BIN_LSHIFT: prop_add_bounds_shl_64(ctx, r_id, a_id, b_id, 0); return 1;
        case DVS_BIN_RSHIFT: prop_add_bounds_lshr_64(ctx, r_id, a_id, b_id, 0); return 1;
        case DVS_BIN_ASHR:   prop_add_bounds_lshr_64(ctx, r_id, a_id, b_id, 0); return 1;
        default: break;
        }
    } else {
        switch (binop->op) {
        case DVS_BIN_ADD: prop_add_bounds_add_64(ctx, r_id, a_id, b_id, 0); return 1;
        case DVS_BIN_SUB: prop_add_bounds_add_64(ctx, a_id, r_id, b_id, 0); return 1;
        case DVS_BIN_MUL: prop_add_bounds_mul_64(ctx, r_id, a_id, b_id, 0); return 1;
        case DVS_BIN_DIV: prop_add_bounds_div_64(ctx, r_id, a_id, b_id, 0); return 1;
        case DVS_BIN_MOD: prop_add_bounds_mod_64(ctx, r_id, a_id, b_id, 0); return 1;
        case DVS_BIN_BAND: prop_add_bounds_band_64(ctx, r_id, a_id, b_id, 0); return 1;
        case DVS_BIN_BOR:  prop_add_bounds_bor_64(ctx, r_id, a_id, b_id, 0); return 1;
        case DVS_BIN_BXOR: prop_add_bounds_bxor_64(ctx, r_id, a_id, b_id, 0); return 1;
        case DVS_BIN_LSHIFT: prop_add_bounds_shl_64(ctx, r_id, a_id, b_id, 0); return 1;
        case DVS_BIN_RSHIFT: prop_add_bounds_lshr_64(ctx, r_id, a_id, b_id, 0); return 1;
        case DVS_BIN_ASHR:   prop_add_bounds_lshr_64(ctx, r_id, a_id, b_id, 0); return 1;
        default: break;
        }
    }
    return 0;
}

/* Materialise a Boolean expression as a 0/1 var ID.  Handles:
 *   - EXPR_VAR (already a Bool var)
 *   - EXPR_CONST (creates a singleton)
 *   - EXPR_BINARY(EQ, var|extend(var), const|var) via reification_eq
 *   - EXPR_BINARY(AND/OR, X, Y) via recursive g_and = ite(gX, gY, 0) /
 *     g_or  = ite(gX, 1, gY)
 *   - EXPR_UNARY(NOT, X) by inverting (creates `1 - gX` via add)
 * Returns the guard var ID, or EXPR_NULL when the shape is too complex
 * for the current materialiser to handle. */
static uint32_t _value_to_var(dvs_ctx_t *ctx, dvs_problem_t *sp,
                               dvs_expr_t ref, uint32_t width);
static uint32_t _const_to_var_like(dvs_ctx_t *ctx, dvs_problem_t *sp,
                                   dvs_expr_t ref, uint32_t width, uint32_t peer,
                                   int is_cmp);

/** Create an AUX variable under the SAME tier policy as a declared variable.
 *
 * The reification helpers below materialise a comparison's constant as a
 * one-value AUX variable. They used _init_tier0 unconditionally, which pins the
 * variable to int32 bounds no matter how wide the comparison is -- and, worse,
 * marks it tier-0, which is the signal prop_add_reification_32 uses to decide
 * it may run its int32 fire function. _fire_reification_32 then compares the
 * raw `v->lo`/`v->hi` int32 fields, so an unsigned value at or above 2^31 is
 * read back NEGATIVE: `(= #b1 (__Vbv (bvuge (_ bv2147483648 64) (_ bv1 64))))`
 * reified to `-2147483648 >= 1`, i.e. false, and the solve returned a wrong
 * `unsat` on a trivially satisfiable input.
 *
 * That is the same shape as B22 one tier down -- a 2^31 cliff instead of a
 * 2^63 one. B24, found by the fuzzer once the generator started emitting
 * Verilator's reified `(= #b1 (__Vbv ...))` form.
 *
 * Following the declared-variable policy (unsigned 32-bit promotes to tier-1)
 * makes prop_add_reification_32's existing auto-promote fire, so the 64-bit
 * template handles these. Tier-2 is declined rather than mis-encoded: the
 * reification templates cannot represent a >64-bit operand, and leaving the
 * constraint uncompiled is correct-or-unknown.
 *
 * @return 0 on success, -1 if the caller must decline the compile.
 */
static int _init_aux_tiered(dvs_ctx_t *ctx, Variable *v, uint32_t width,
                            uint8_t flags, int64_t lo, int64_t hi) {
    if (width == 0 || width > 64) return -1;

    /* The value must FIT the declared width, or the variable is a lie and every
     * propagator that reads it reasons about a different number. This bites via
     * _value_to_var, which materialises an operand of unknown width at a
     * default of 32 bits: a 96-bit constant landed in a width-32 variable, the
     * bounds engine saw an impossible domain, and the solve reported `unsat`
     * instead of declining. Decline instead -- correct-or-unknown. */
    if (width < 64) {
        if (flags & VAR_SIGNED) {
            int64_t smax = ((int64_t)1 << (width - 1)) - 1;
            if (lo < -smax - 1 || hi > smax) return -1;
        } else {
            int64_t umax = (int64_t)(((uint64_t)1 << width) - 1u);
            if (lo < 0 || hi > umax) return -1;
        }
    }
    if (width < 32 || (width == 32 && (flags & VAR_SIGNED))) {
        _init_tier0(v, width, flags, lo, hi);
        return 0;
    }
    return _init_tier1(ctx, v, width, flags, lo, hi);
}

/* Is this a comparison / Boolean-connective operator, i.e. does the node
 * produce a 0/1 truth value rather than a bit-vector value? */
static int _is_bool_op(dvs_binop_t op) {
    switch (op) {
    case DVS_BIN_EQ: case DVS_BIN_NEQ: case DVS_BIN_LT: case DVS_BIN_LTE:
    case DVS_BIN_GT: case DVS_BIN_GTE: case DVS_BIN_AND: case DVS_BIN_OR:
        return 1;
    default:
        return 0;
    }
}

/** Static bit-width of a value expression, or 0 when it adapts to context.
 *
 * Needed by the recursive materialiser (R1): an arithmetic subtree must be
 * evaluated at the width its operands actually have, or the wrap-around is
 * wrong. `a + 1` where `a` is `bit[8]` is 8-bit modular arithmetic; computing
 * it in a default-32-bit aux var makes `a == 255` yield 256 instead of 0, so
 * `x < a + 1` would be satisfied by assignments the problem forbids.
 *
 * A bare constant returns 0 ("no width of its own") so it takes the width of
 * whatever it is combined with rather than forcing everything to 32.
 */
static uint32_t _expr_width(dvs_ctx_t *ctx, dvs_problem_t *sp, dvs_expr_t ref,
                            int depth);
static uint32_t _expr_width_x(dvs_ctx_t *ctx, dvs_problem_t *sp, dvs_expr_t ref,
                            int depth) {
    /* The width is the widest of the operands: walk a chain's left operands
     * in the loop, so only nesting on the right counts against the depth
     * cap. `0 + b1 + ... + bN` is left-nested, and its width is its deepest
     * node's (`0 + b1`, 32 bits); a recursion capped at 32 levels lost it at
     * N > 32 and summed 1-bit, so three 1s made `== 1` (arrange's "exactly
     * one binding" with 97 bindings). */
    uint32_t w = 0, x;
    for (;;) {
        if (ref == EXPR_NULL || depth > 32) return w;
        ExprKind k = *(ExprKind *)dvs_pool_ptr(&sp->pool, ref);
        switch (k) {
        case EXPR_VAR: {
            ExprVar *ev = (ExprVar *)dvs_pool_ptr(&sp->pool, ref);
            uint32_t vid = _resolve(ctx, ev->var_id);
            x = vid < ctx->n_vars_capacity ? ctx->vars[vid].width : 0;
            break;
        }
        case EXPR_CONST:
            /* A sized constant has its own width; an unsized one adapts. */
            x = ((ExprConst *)dvs_pool_ptr(&sp->pool, ref))->width;
            break;
        case EXPR_CONST_WIDE:
            x = (uint32_t)((ExprConstWide *)dvs_pool_ptr(&sp->pool, ref))->width;
            break;
        case EXPR_EXTEND:
            x = ((ExprExtend *)dvs_pool_ptr(&sp->pool, ref))->to_bits;
            break;
        case EXPR_SV_CAST:
            x = ((ExprSvCast *)dvs_pool_ptr(&sp->pool, ref))->to_bits;
            break;
        case EXPR_EXTRACT: {
            ExprExtract *ex = (ExprExtract *)dvs_pool_ptr(&sp->pool, ref);
            x = (uint32_t)(ex->hi_bit - ex->lo_bit + 1);
            break;
        }
        case EXPR_CONCAT: {
            ExprConcat *ec = (ExprConcat *)dvs_pool_ptr(&sp->pool, ref);
            uint32_t hw = _expr_width(ctx, sp, ec->hi, depth + 1);
            x = hw ? (uint32_t)(hw + ec->lo_width) : 0;
            break;
        }
        case EXPR_UNARY:
            ref = ((ExprUnary *)dvs_pool_ptr(&sp->pool, ref))->operand;
            continue;
        case EXPR_ITE: {
            ExprITE *ei = (ExprITE *)dvs_pool_ptr(&sp->pool, ref);
            x = _expr_width(ctx, sp, ei->then_e, depth + 1);
            if (x > w) w = x;
            ref = ei->else_e;
            continue;
        }
        case EXPR_BINARY: {
            ExprBinary *eb = (ExprBinary *)dvs_pool_ptr(&sp->pool, ref);
            if (_is_bool_op(eb->op)) { x = 1; break; }
            /* A shift's result width is the width of the value being shifted;
             * the shift amount is unrelated and must not widen it. */
            if (eb->op != DVS_BIN_LSHIFT && eb->op != DVS_BIN_RSHIFT
                    && eb->op != DVS_BIN_ASHR) {
                x = _expr_width(ctx, sp, eb->rhs, depth + 1);
                if (x > w) w = x;
            }
            ref = eb->lhs;
            continue;
        }
        default:
            x = 0;
            break;
        }
        return x > w ? x : w;
    }
}

static uint32_t _expr_width(dvs_ctx_t *ctx, dvs_problem_t *sp, dvs_expr_t ref,
                            int depth) {
    uint32_t r;
    if (ref == EXPR_NULL || depth > 32) return 0;
    if (_node_is_leaf(sp, ref)) return _expr_width_x(ctx, sp, ref, depth);
    if (_node_get(ctx, _node_key(ref, NODE_WIDTH, (uint32_t)depth), &r)) return r;
    r = (uint32_t)_expr_width_x(ctx, sp, ref, depth);
    _node_put(ctx, _node_key(ref, NODE_WIDTH, (uint32_t)depth), r);
    return r;
}

/* The width at which `r == e` evaluates e: the wider of the two (SystemVerilog's
 * context width). Computing e at r's own width is right only when this is r's
 * width: with 2-bit r, `r == (b + 1) % b` over 3 bits is not 0 at b = 3. */
static DVS_NOINLINE uint32_t _def_width(dvs_ctx_t *ctx, dvs_problem_t *sp,
                                        uint32_t r, dvs_expr_t e) {
    uint32_t w = _expr_width(ctx, sp, e, 0), rw = ctx->vars[r].width;
    return w > rw ? w : rw;
}

/** The bits an unsigned value can use: its width without zero extension. */
static uint32_t _zext_width(dvs_ctx_t *ctx, dvs_problem_t *sp, dvs_expr_t ref) {
    while (*(ExprKind *)dvs_pool_ptr(&sp->pool, ref) == EXPR_EXTEND) {
        ExprExtend *ex = (ExprExtend *)dvs_pool_ptr(&sp->pool, ref);
        if (ex->sign_extend || ex->operand == EXPR_NULL) break;
        if (ex->from_bits <= _expr_width(ctx, sp, ex->operand, 0)) return ex->from_bits;
        ref = ex->operand;
    }
    return _expr_width(ctx, sp, ref, 0);
}

/** Does a value expression reference a SIGNED variable (or sign-extend)?
 *
 * Used to give a compile-time pin var for `binop == const` the same order as
 * the value it stands for. Unsigned pins beside a signed operand read a
 * negative intermediate bound (the signed remainder's `r >= -2`) as a huge
 * unsigned value at width 64, and `(x % -3) == 0` over a signed 64-bit x
 * came back unsat. */
static int _expr_has_signed(dvs_ctx_t *ctx, dvs_problem_t *sp, dvs_expr_t ref,
                            int depth);
static int _expr_has_signed_x(dvs_ctx_t *ctx, dvs_problem_t *sp, dvs_expr_t ref,
                            int depth) {
    /* Left operands in the loop, as in _expr_width. */
    for (;;) {
        if (ref == EXPR_NULL || depth > 32) return 0;
        ExprKind k = *(ExprKind *)dvs_pool_ptr(&sp->pool, ref);
        switch (k) {
        case EXPR_VAR: {
            ExprVar *ev = (ExprVar *)dvs_pool_ptr(&sp->pool, ref);
            uint32_t vid = _resolve(ctx, ev->var_id);
            if (vid >= ctx->n_vars_capacity) return 0;
            return (ctx->vars[vid].flags & VAR_SIGNED) != 0;
        }
        case EXPR_CONST: {
            ExprConst *ec = (ExprConst *)dvs_pool_ptr(&sp->pool, ref);
            return ec->width != 0 && ec->is_signed != 0;
        }
        case EXPR_CONST_WIDE:
            return ((ExprConstWide *)dvs_pool_ptr(&sp->pool, ref))->is_signed != 0;
        case EXPR_EXTEND:
            /* An extend keeps its operand's signedness (dvs_sv.h). */
            ref = ((ExprExtend *)dvs_pool_ptr(&sp->pool, ref))->operand;
            continue;
        case EXPR_SV_CAST:
            return ((ExprSvCast *)dvs_pool_ptr(&sp->pool, ref))->dst_signed != 0;
        case EXPR_UNARY:
            ref = ((ExprUnary *)dvs_pool_ptr(&sp->pool, ref))->operand;
            continue;
        case EXPR_ITE: {
            ExprITE *ei = (ExprITE *)dvs_pool_ptr(&sp->pool, ref);
            if (_expr_has_signed(ctx, sp, ei->then_e, depth + 1)) return 1;
            ref = ei->else_e;
            continue;
        }
        case EXPR_BINARY: {
            ExprBinary *eb = (ExprBinary *)dvs_pool_ptr(&sp->pool, ref);
            if (_is_bool_op(eb->op)) return 0;
            if (eb->op != DVS_BIN_LSHIFT && eb->op != DVS_BIN_RSHIFT
                    && eb->op != DVS_BIN_ASHR
                    && _expr_has_signed(ctx, sp, eb->rhs, depth + 1))
                return 1;
            ref = eb->lhs;
            continue;
        }
        default:
            return 0;
        }
    }
}

static int _expr_has_signed(dvs_ctx_t *ctx, dvs_problem_t *sp, dvs_expr_t ref,
                            int depth) {
    uint32_t r;
    if (ref == EXPR_NULL || depth > 32) return 0;
    if (_node_is_leaf(sp, ref)) return _expr_has_signed_x(ctx, sp, ref, depth);
    if (_node_get(ctx, _node_key(ref, NODE_SIGNED, (uint32_t)depth), &r)) return (int)r;
    r = (uint32_t)_expr_has_signed_x(ctx, sp, ref, depth);
    _node_put(ctx, _node_key(ref, NODE_SIGNED, (uint32_t)depth), r);
    return (int)r;
}

/** Emit the propagator for `r = a op b` over three already-materialised vars.
 *
 * This is the operator switch that `_compile_binexpr_eq_var` and the
 * comparison-operand path in `_compile_constraint` each had inline; the
 * recursive materialiser needs the same mapping and must not acquire a third
 * copy that drifts from the other two. Modular fixed-width ADD/SUB/MUL/SHL
 * come first (widths 1..64) so results that exceed the result width wrap
 * mod 2^width rather than being treated as unbounded integer arithmetic.
 *
 * @return 1 if a propagator was added, 0 if the operator has no propagator.
 */
static int _emit_binop_prop(dvs_ctx_t *ctx, dvs_binop_t op,
                             uint32_t r_id, uint32_t a_id, uint32_t b_id) {
    uint32_t r_w = ctx->vars[r_id].width;
    if (r_w >= 1 && r_w <= 64) {
        switch (op) {
        case DVS_BIN_ADD:    prop_add_bvadd_64(ctx, r_id, a_id, b_id, (uint8_t)r_w, 0); return 1;
        case DVS_BIN_SUB:    prop_add_bvsub_64(ctx, r_id, a_id, b_id, (uint8_t)r_w, 0); return 1;
        case DVS_BIN_MUL:
            if (!_mul_as_shift(ctx, r_id, a_id, b_id))
                prop_add_bvmul_64(ctx, r_id, a_id, b_id, (uint8_t)r_w, 0);
            return 1;
        case DVS_BIN_LSHIFT: prop_add_bvshl_64(ctx, r_id, a_id, b_id, (uint8_t)r_w, 0); return 1;
        default: break;
        }
    }

    int wide = _var_needs_wide(ctx, r_id) ||
               _var_needs_wide(ctx, a_id) ||
               _var_needs_wide(ctx, b_id);
    if (!wide) {
        switch (op) {
        case DVS_BIN_ADD: prop_add_bounds_add_32(ctx, r_id, a_id, b_id, 0); return 1;
        case DVS_BIN_SUB: prop_add_bounds_add_32(ctx, a_id, r_id, b_id, 0); return 1;
        case DVS_BIN_MUL: prop_add_bounds_mul_32(ctx, r_id, a_id, b_id, 0); return 1;
        case DVS_BIN_DIV: prop_add_bounds_div_32(ctx, r_id, a_id, b_id, 0); return 1;
        case DVS_BIN_MOD: prop_add_bounds_mod_32(ctx, r_id, a_id, b_id, 0); return 1;
        case DVS_BIN_BAND: prop_add_bounds_band_64(ctx, r_id, a_id, b_id, 0); return 1;
        case DVS_BIN_BOR:  prop_add_bounds_bor_64(ctx, r_id, a_id, b_id, 0); return 1;
        case DVS_BIN_BXOR: prop_add_bounds_bxor_64(ctx, r_id, a_id, b_id, 0); return 1;
        case DVS_BIN_LSHIFT: prop_add_bounds_shl_64(ctx, r_id, a_id, b_id, 0); return 1;
        case DVS_BIN_RSHIFT: prop_add_bounds_lshr_64(ctx, r_id, a_id, b_id, 0); return 1;
        case DVS_BIN_ASHR:   prop_add_bounds_lshr_64(ctx, r_id, a_id, b_id, 0); return 1;
        default: break;
        }
    } else {
        switch (op) {
        case DVS_BIN_ADD: prop_add_bounds_add_64(ctx, r_id, a_id, b_id, 0); return 1;
        case DVS_BIN_SUB: prop_add_bounds_add_64(ctx, a_id, r_id, b_id, 0); return 1;
        case DVS_BIN_MUL: prop_add_bounds_mul_64(ctx, r_id, a_id, b_id, 0); return 1;
        case DVS_BIN_DIV: prop_add_bounds_div_64(ctx, r_id, a_id, b_id, 0); return 1;
        case DVS_BIN_MOD: prop_add_bounds_mod_64(ctx, r_id, a_id, b_id, 0); return 1;
        case DVS_BIN_BAND: prop_add_bounds_band_64(ctx, r_id, a_id, b_id, 0); return 1;
        case DVS_BIN_BOR:  prop_add_bounds_bor_64(ctx, r_id, a_id, b_id, 0); return 1;
        case DVS_BIN_BXOR: prop_add_bounds_bxor_64(ctx, r_id, a_id, b_id, 0); return 1;
        case DVS_BIN_LSHIFT: prop_add_bounds_shl_64(ctx, r_id, a_id, b_id, 0); return 1;
        case DVS_BIN_RSHIFT: prop_add_bounds_lshr_64(ctx, r_id, a_id, b_id, 0); return 1;
        case DVS_BIN_ASHR:   prop_add_bounds_lshr_64(ctx, r_id, a_id, b_id, 0); return 1;
        default: break;
        }
    }
    return 0;
}

/** Allocate a fresh 0/1 guard var. Returns EXPR_NULL if capacity is exhausted. */
static uint32_t _new_guard(dvs_ctx_t *ctx) {
    if (!dvs_ctx_room(ctx, 1)) return EXPR_NULL;
    uint32_t g = ctx->n_vars;
    _init_tier0(&ctx->vars[g], 1, VAR_AUX, 0, 1);
    ctx->n_vars = g + 1;
    if (ctx->watcher_heads) ctx->watcher_heads[g] = EXPR_NULL;
    return g;
}

/** Return a guard holding the logical negation of `g`, as `1 - g`.
 *
 * Encoded as `one == ng + g` over a pinned const-1 var, which is the trick the
 * NOT / invert paths in _bool_to_var each spelled out inline. */
static uint32_t _invert_guard(dvs_ctx_t *ctx, uint32_t g) {
    if (g == EXPR_NULL) return EXPR_NULL;
    uint32_t ng = _new_guard(ctx);
    if (ng == EXPR_NULL) return EXPR_NULL;
    if (!dvs_ctx_room(ctx, 1)) return EXPR_NULL;
    uint32_t one_id = ctx->n_vars;
    _init_tier0(&ctx->vars[one_id], 32, VAR_AUX, 1, 1);
    ctx->n_vars = one_id + 1;
    if (ctx->watcher_heads) ctx->watcher_heads[one_id] = EXPR_NULL;
    prop_add_bounds_add_32(ctx, one_id, ng, g, 0);
    return ng;
}

/** Allocate a 0/1 var pinned to a constant truth value. */
static uint32_t _const_guard(dvs_ctx_t *ctx, int val) {
    if (!dvs_ctx_room(ctx, 1)) return EXPR_NULL;
    uint32_t g = ctx->n_vars;
    _init_tier0(&ctx->vars[g], 1, VAR_AUX, val, val);
    ctx->n_vars = g + 1;
    if (ctx->watcher_heads) ctx->watcher_heads[g] = EXPR_NULL;
    return g;
}

/** g ↔ (gl ∧ gr), encoded as `ite(gl, gr, 0)`. */
static uint32_t _and_guards(dvs_ctx_t *ctx, uint32_t gl, uint32_t gr) {
    if (gl == EXPR_NULL || gr == EXPR_NULL) return EXPR_NULL;
    uint32_t zero_id = _const_guard(ctx, 0);
    if (zero_id == EXPR_NULL) return EXPR_NULL;
    uint32_t g = _new_guard(ctx);
    if (g == EXPR_NULL) return EXPR_NULL;
    prop_add_ite_value_64(ctx, g, gl, gr, zero_id, 0);
    return g;
}

/** g ↔ (gl ∨ gr), encoded as `ite(gl, 1, gr)`. */
static uint32_t _or_guards(dvs_ctx_t *ctx, uint32_t gl, uint32_t gr) {
    if (gl == EXPR_NULL || gr == EXPR_NULL) return EXPR_NULL;
    uint32_t one_id = _const_guard(ctx, 1);
    if (one_id == EXPR_NULL) return EXPR_NULL;
    uint32_t g = _new_guard(ctx);
    if (g == EXPR_NULL) return EXPR_NULL;
    prop_add_ite_value_64(ctx, g, gl, one_id, gr, 0);
    return g;
}

/** Reify `a op b` over two materialised variables, for all six comparisons.
 *
 * R2. The two reification templates speak exactly two relations -- `g ↔ (a==b)`
 * and `g ↔ (a≤b)` -- so the other four are obtained by swapping the operands
 * and/or negating the guard, never by offsetting a constant. That matters: the
 * var-const path reifies `a > c` as `¬(a ≤ c)` and `a ≥ c` as `¬(a ≤ c-1)`, and
 * the `c-1` is what forces that path to demand a constant in the first place
 * (and what needs the unsigned-boundary fold above it to stay sound at c==0).
 * Over two variables there is no constant to offset, so the swap does the work.
 *
 * @return the guard var id, or EXPR_NULL if the shape cannot be reified.
 */
static uint32_t _reify_cmp_var_var(dvs_ctx_t *ctx, dvs_binop_t op,
                                    uint32_t a_id, uint32_t b_id) {
    uint32_t g;
    switch (op) {
    case DVS_BIN_EQ:
        g = _new_guard(ctx);
        if (g == EXPR_NULL) return EXPR_NULL;
        prop_add_reification_eq_32(ctx, g, a_id, b_id, 0);
        return g;
    case DVS_BIN_NEQ:
        g = _new_guard(ctx);
        if (g == EXPR_NULL) return EXPR_NULL;
        prop_add_reification_eq_32(ctx, g, a_id, b_id, 0);
        return _invert_guard(ctx, g);
    case DVS_BIN_LTE:
        g = _new_guard(ctx);
        if (g == EXPR_NULL) return EXPR_NULL;
        prop_add_reification_32(ctx, g, a_id, b_id, 0);
        return g;
    case DVS_BIN_GTE:
        g = _new_guard(ctx);
        if (g == EXPR_NULL) return EXPR_NULL;
        prop_add_reification_32(ctx, g, b_id, a_id, 0);
        return g;
    case DVS_BIN_LT:
        /* a < b  ≡  ¬(b ≤ a) */
        g = _new_guard(ctx);
        if (g == EXPR_NULL) return EXPR_NULL;
        prop_add_reification_32(ctx, g, b_id, a_id, 0);
        return _invert_guard(ctx, g);
    case DVS_BIN_GT:
        /* a > b  ≡  ¬(a ≤ b) */
        g = _new_guard(ctx);
        if (g == EXPR_NULL) return EXPR_NULL;
        prop_add_reification_32(ctx, g, a_id, b_id, 0);
        return _invert_guard(ctx, g);
    default:
        return EXPR_NULL;
    }
}

/* Record g <-> x in {e[0..n-1]} for the value picker (DvsInSet). The OR of
 * reified equalities that defines g gives x no domain: until all but one
 * equality is false nothing narrows x, so the search drew x blind over its
 * whole range (2^32 values for an enum `inside` a queue, docs H1). p0 is the
 * propagator count before g's definition. Best effort: without the entry
 * the picker draws as before. */
static void _note_in_set(dvs_ctx_t *ctx, uint32_t p0, uint32_t x, uint32_t g, uint32_t n,
                         const uint32_t *e) {
    if (ctx->n_in_sets == ctx->in_sets_cap) {
        uint32_t cap = ctx->in_sets_cap ? 2 * ctx->in_sets_cap : 8;
        DvsInSet *m = (DvsInSet *)dvs_ctx_resize(ctx, ctx->in_sets,
                                                 ctx->in_sets_cap * sizeof(DvsInSet),
                                                 cap * sizeof(DvsInSet));
        if (!m) return;
        ctx->in_sets = m;
        ctx->in_sets_cap = cap;
    }
    uint32_t ref = dvs_spool_alloc(&ctx->pool, n * (uint32_t)sizeof(uint32_t),
                                   (uint32_t)_Alignof(uint32_t));
    if (ref == EXPR_NULL) return;
    memcpy(dvs_spool_ptr(&ctx->pool, ref), e, n * sizeof(uint32_t));
    ctx->in_sets[ctx->n_in_sets++] = (DvsInSet){
        .x = x, .g = g, .elems = ref, .n = n, .prop = p0 };
}

/* t of a leaf `x == t` or `t == x`, t a constant or a variable; else
 * EXPR_NULL. */
static dvs_expr_t _eq_other(dvs_ctx_t *ctx, dvs_problem_t *sp, dvs_expr_t r, uint32_t x) {
    if (*(ExprKind *)dvs_pool_ptr(&sp->pool, r) != EXPR_BINARY) return EXPR_NULL;
    ExprBinary *e = (ExprBinary *)dvs_pool_ptr(&sp->pool, r);
    uint32_t id;
    int64_t c;
    if (e->op != DVS_BIN_EQ) return EXPR_NULL;
    dvs_expr_t t = _is_var(sp, e->lhs, &id) && _resolve(ctx, id) == x   ? e->rhs
                   : _is_var(sp, e->rhs, &id) && _resolve(ctx, id) == x ? e->lhs
                                                                        : EXPR_NULL;
    return t != EXPR_NULL && (_is_var(sp, t, &id) || _is_const(sp, t, &c)) ? t : EXPR_NULL;
}

/* The `x == t` leaves of OR tree r, into out[n...] (out NULL: counted
 * only): the count so far, or -1 when a leaf is neither one nor the
 * constant 0 (Verilator starts an `inside` chain from false). *x unset
 * (EXPR_NULL): the first leaf's lhs variable is x, or its rhs one if rhs. */
static int _eq_set_leaves(dvs_ctx_t *ctx, dvs_problem_t *sp, dvs_expr_t r, uint32_t *x,
                          int rhs, dvs_expr_t *out, int n) {
    if (r == EXPR_NULL || dvs_stack_low(&ctx->stack_guard)) return -1;
    ExprBinary *e = (ExprBinary *)dvs_pool_ptr(&sp->pool, r);
    int64_t c;
    if (e->kind == EXPR_BINARY && e->op == DVS_BIN_OR) {
        n = _eq_set_leaves(ctx, sp, e->lhs, x, rhs, out, n);
        return n < 0 ? n : _eq_set_leaves(ctx, sp, e->rhs, x, rhs, out, n);
    }
    if (_is_const(sp, r, &c)) return c ? -1 : n;
    if (*x == EXPR_NULL && e->kind == EXPR_BINARY && _is_var(sp, rhs ? e->rhs : e->lhs, x))
        *x = _resolve(ctx, *x);
    if (*x == EXPR_NULL || _eq_other(ctx, sp, r, *x) == EXPR_NULL) return -1;
    if (out) out[n] = r;
    return n + 1;
}

/* The number of `x == t` leaves of OR tree r, and x (the first leaf's lhs
 * variable, else its rhs one); -1 when r is not such a tree. */
static int _eq_set_count(dvs_ctx_t *ctx, dvs_problem_t *sp, dvs_expr_t r, uint32_t *x) {
    int n = -1;
    for (int rhs = 0; rhs < 2 && n < 2; rhs++) {
        *x = EXPR_NULL;
        n = _eq_set_leaves(ctx, sp, r, x, rhs, NULL, 0);
    }
    return n;
}

/* An OR of `x == t` leaves, as Verilator writes `x inside {a, b, ...}`
 * (past MAX_OR_CLAUSES constants there is no DisjClause, and no holes):
 * reified leaf by leaf as any OR, and recorded as x's set. EXPR_NULL when r
 * is not one, or does not compile. */
static uint32_t _bool_to_var(dvs_ctx_t *ctx, dvs_problem_t *sp, dvs_expr_t ref);
static uint32_t _eq_set_to_var(dvs_ctx_t *ctx, dvs_problem_t *sp, dvs_expr_t r) {
    uint32_t x;
    int n = _eq_set_count(ctx, sp, r, &x);
    if (n < 2) return EXPR_NULL;
    dvs_expr_t *leaf = (dvs_expr_t *)DVS_ALLOC(ctx->alloc, (size_t)n * sizeof *leaf);
    uint32_t *e = (uint32_t *)DVS_ALLOC(ctx->alloc, (size_t)n * sizeof *e);
    uint32_t p0 = ctx->n_props, g = EXPR_NULL;
    if (leaf && e && _eq_set_leaves(ctx, sp, r, &x, 0, leaf, 0) == n) {
        for (int i = 0; i < n; i++) {
            uint32_t gi = _bool_to_var(ctx, sp, leaf[i]);
            g = i ? _or_guards(ctx, g, gi) : gi;
            e[i] = _value_to_var(ctx, sp, _eq_other(ctx, sp, leaf[i], x), ctx->vars[x].width);
            if (g == EXPR_NULL || e[i] == EXPR_NULL) { g = EXPR_NULL; break; }
        }
        if (g != EXPR_NULL) _note_in_set(ctx, p0, x, g, (uint32_t)n, e);
    }
    if (leaf) DVS_RELEASE(ctx->alloc, leaf, (size_t)n * sizeof *leaf);
    if (e) DVS_RELEASE(ctx->alloc, e, (size_t)n * sizeof *e);
    return g;
}

/* A constraint that is an OR of `x == c` leaves, c constants, whose values
 * cover one range [lo, hi] (an enum's validity, which Verilator writes as
 * `x == v0 || x == v1 || ...`): it is x's bounds. Past MAX_OR_CLAUSES
 * leaves it was reified leaf by leaf, and every call propagated and
 * validated the whole chain: 509 leaves for riscv-dv's instruction names
 * (S12.1). Constants read as the DisjClause path reads them, x at most 32
 * bits as for its holes. 1: compiled, -1: UNSAT, 0: not one. */
static int _eq_set_root(dvs_ctx_t *ctx, dvs_problem_t *sp, dvs_expr_t r) {
    uint32_t x;
    int n = _eq_set_count(ctx, sp, r, &x);
    if (n < 2 || ctx->vars[x].width > 32) return 0;
    dvs_expr_t *leaf = (dvs_expr_t *)DVS_ALLOC(ctx->alloc, (size_t)n * sizeof *leaf);
    uint8_t *seen = (uint8_t *)DVS_ALLOC(ctx->alloc, (size_t)n);
    int rc = 0;
    if (leaf && seen && _eq_set_leaves(ctx, sp, r, &x, 0, leaf, 0) == n) {
        int64_t c, lo = INT64_MAX, hi = INT64_MIN;
        int i = 0;
        for (; i < n && _is_const(sp, _eq_other(ctx, sp, leaf[i], x), &c); i++) {
            if (c < lo) lo = c;
            if (c > hi) hi = c;
        }
        /* n leaves cover [lo, hi] only if it spans at most n values, and
         * then each one is seen. */
        if (i == n && (uint64_t)hi - (uint64_t)lo < (uint64_t)n) {
            uint64_t left = (uint64_t)hi - (uint64_t)lo + 1;
            memset(seen, 0, (size_t)n);
            for (i = 0; i < n; i++) {
                _is_const(sp, _eq_other(ctx, sp, leaf[i], x), &c);
                if (!seen[c - lo]++) left--;
            }
            if (!left)
                rc = ctx_tighten_lb64(ctx, x, lo) == PROP_CONFLICT
                     || ctx_tighten_ub64(ctx, x, hi) == PROP_CONFLICT ? -1 : 1;
        }
    }
    if (leaf) DVS_RELEASE(ctx->alloc, leaf, (size_t)n * sizeof *leaf);
    if (seen) DVS_RELEASE(ctx->alloc, seen, (size_t)n);
    return rc;
}

/* A constraint `x inside {a, b, ...}` of 2 to MAX_OR_CLAUSES leaves, some of
 * them variables, is a DisjClause, which gives x no values to draw from
 * (constant ones get holes): x was drawn blind and refuted one value at a
 * time. Record the leaves as x's set (DvsInSet), which always holds (S12.3).
 * p0 is the propagator count before the DisjClause. */
static void _note_root_eq_set(dvs_ctx_t *ctx, dvs_problem_t *sp, dvs_expr_t r, uint32_t p0) {
    uint32_t x, id, e[MAX_OR_CLAUSES], g;
    dvs_expr_t leaf[MAX_OR_CLAUSES];
    int n = _eq_set_count(ctx, sp, r, &x), vars = 0;
    if (n < 2 || n > MAX_OR_CLAUSES || _eq_set_leaves(ctx, sp, r, &x, 0, leaf, 0) != n) return;
    for (int i = 0; i < n; i++) vars += _is_var(sp, _eq_other(ctx, sp, leaf[i], x), &id);
    for (int i = 0; vars && i < n; i++)
        if ((e[i] = _value_to_var(ctx, sp, _eq_other(ctx, sp, leaf[i], x),
                                  ctx->vars[x].width)) == EXPR_NULL)
            return;
    if (vars && (g = _const_guard(ctx, 1)) != EXPR_NULL) _note_in_set(ctx, p0, x, g, (uint32_t)n, e);
}

static uint32_t _bool_to_var(dvs_ctx_t *ctx, dvs_problem_t *sp, dvs_expr_t ref) {
    if (ref == EXPR_NULL) return EXPR_NULL;
    int leaf = _node_is_leaf(sp, ref);
    uint32_t g;
    if (!leaf && _node_get_equal(ctx, sp, ref, NODE_BOOL, 0, &g)) return g;
    g = _bool_to_var_x(ctx, sp, ref);
    if (g != EXPR_NULL) {
        _rel_note(ctx, sp, ref, g);
        if (!leaf) _node_put(ctx, _node_key(_node_first(ctx, sp, ref), NODE_BOOL, 0), g);
    }
    return g;
}

/* `vid` as a truth value: itself when its domain is inside [0,1] (domains only
 * narrow, so it stays there), else a guard g <-> vid != 0. An unsigned 64-bit
 * upper bound of 2^63 or more is stored negative: not inside. */
static uint32_t _nonzero_guard(dvs_ctx_t *ctx, uint32_t vid) {
    const Variable *v = &ctx->vars[vid];
    const int64_t hi = var_hi64(ctx, v);
    if (var_lo64(ctx, v) >= 0 && hi >= 0 && hi <= 1) return vid;
    uint32_t v_w = v->width;
    uint8_t  v_sf = v->flags & VAR_SIGNED;
    if (!dvs_ctx_room(ctx, 1)) return EXPR_NULL;      /* may move vars */
    uint32_t z = ctx->n_vars;
    if (_init_aux_tiered(ctx, &ctx->vars[z], v_w, (uint8_t)(VAR_AUX | v_sf), 0, 0) != 0)
        return EXPR_NULL;
    ctx->n_vars = z + 1;
    if (ctx->watcher_heads) ctx->watcher_heads[z] = EXPR_NULL;
    uint32_t g = _new_guard(ctx);
    if (g == EXPR_NULL) return EXPR_NULL;
    if (_var_needs_wide(ctx, vid) || _var_needs_wide(ctx, z))
        prop_add_reification_eq_64(ctx, g, vid, z, 0);
    else
        prop_add_reification_eq_32(ctx, g, vid, z, 0);
    return _invert_guard(ctx, g);
}

/* A constraint `result == f(operands)` (sum, countones, clog2) or an array
 * select, reified as g <-> it. f is total, so it gets a variable t of its own,
 * t == f(operands) always, and g <-> result == t: what g is says nothing about
 * the operands but through t. A select has no value for an index out of range,
 * where it is false: g <-> OR over i of (index == i && result == base[i]).
 * The operands are variables, as in _compile_constraint. */
static uint32_t _result_to_var(dvs_ctx_t *ctx, dvs_problem_t *sp, dvs_expr_t ref) {
    const void *n = dvs_pool_ptr(&sp->pool, ref);
    const ExprKind k = *(const ExprKind *)n;
    uint32_t x;
    if (k == EXPR_ARRAY_SELECT) {
        ExprArraySelect as = *(const ExprArraySelect *)n;
        uint32_t r = _value_to_var(ctx, sp, as.result, 0);
        if (r == EXPR_NULL || !_is_var(sp, as.index, &x) || as.n_elems > 64) return EXPR_NULL;
        x = _resolve(ctx, x);
        uint32_t acc = _const_guard(ctx, 0);
        for (uint32_t i = 0; i < as.n_elems && acc != EXPR_NULL; i++) {
            if (as.base_var_id + i >= ctx->n_vars_capacity) return EXPR_NULL;
            uint32_t el = _resolve(ctx, as.base_var_id + i);
            /* Of different signedness, the engines differ on what is equal */
            if ((ctx->vars[el].flags ^ ctx->vars[r].flags) & VAR_SIGNED) return EXPR_NULL;
            uint32_t c = _adjacent_const_var(ctx, x, i, 0);
            if (c == EXPR_NULL) return EXPR_NULL;
            acc = _or_guards(ctx, acc, _and_guards(ctx, _reify_cmp_var_var(ctx, DVS_BIN_EQ, x, c),
                                                   _reify_cmp_var_var(ctx, DVS_BIN_EQ, r, el)));
        }
        return acc;
    }
    const dvs_expr_t result = k == EXPR_SUM         ? ((const ExprSum *)n)->result
                              : k == EXPR_COUNTONES ? ((const ExprCountones *)n)->result
                                                    : ((const ExprClog2 *)n)->result;
    const uint32_t ns = k == EXPR_SUM ? ((const ExprSum *)n)->n_vars : 1;
    uint32_t r = _value_to_var(ctx, sp, result, 0);
    if (r == EXPR_NULL || ns == 0) return EXPR_NULL;
    uint32_t *ids = (uint32_t *)DVS_ALLOC(ctx->alloc, (size_t)ns * sizeof *ids);
    if (!ids) return EXPR_NULL;
    const dvs_expr_t *xs = k == EXPR_SUM
                               ? (const dvs_expr_t *)((const ExprSum *)n + 1)
                               : k == EXPR_COUNTONES ? &((const ExprCountones *)n)->operand
                                                     : &((const ExprClog2 *)n)->operand;
    int64_t lo = 0, hi = k == EXPR_SUM ? 0 : 64;
    int ok = 1;
    for (uint32_t i = 0; i < ns && ok; i++) {
        int64_t l, h;
        ok = _is_var(sp, xs[i], &ids[i]);
        if (!ok) break;
        ids[i] = _resolve(ctx, ids[i]);
        if (k == EXPR_SUM)
            ok = _rng64(ctx, ids[i], &l, &h) && !dvs_add_i64_ovf(lo, l, &lo)
                 && !dvs_add_i64_ovf(hi, h, &hi);
        else
            ok = ctx->vars[ids[i]].width <= 64;
    }
    /* t is read in r's order beside it: r's signedness, or signed beside a
     * narrower unsigned r, whose values int64 also holds. */
    const int r_u64 = !(ctx->vars[r].flags & VAR_SIGNED) && ctx->vars[r].width >= 64;
    const int t_sgn = lo < 0 || (ctx->vars[r].flags & VAR_SIGNED);
    if (t_sgn && r_u64) ok = 0;
    uint32_t t = EXPR_NULL, g = EXPR_NULL;
    if (ok && dvs_ctx_room(ctx, 1)) {
        t = ctx->n_vars;
        if (_init_aux_tiered(ctx, &ctx->vars[t], 64, (uint8_t)(VAR_AUX | (t_sgn ? VAR_SIGNED : 0)),
                             lo, hi) != 0) {
            t = EXPR_NULL;
        } else {
            ctx->n_vars = t + 1;
            if (ctx->watcher_heads) ctx->watcher_heads[t] = EXPR_NULL;
        }
    }
    if (t != EXPR_NULL) {
        uint32_t p = k == EXPR_SUM         ? prop_add_sum_eq_32(ctx, t, ns, ids, 0)
                     : k == EXPR_COUNTONES ? prop_add_countones_32(ctx, t, ids[0], 0)
                                           : prop_add_clog2_32(ctx, t, ids[0], 0);
        if (p != EXPR_NULL) g = _reify_cmp_var_var(ctx, DVS_BIN_EQ, r, t);
    }
    DVS_RELEASE(ctx->alloc, ids, (size_t)ns * sizeof *ids);
    return g;
}

static uint32_t _bool_to_var_x(dvs_ctx_t *ctx, dvs_problem_t *sp, dvs_expr_t ref) {
    if (ref == EXPR_NULL || dvs_stack_low(&ctx->stack_guard)) return EXPR_NULL;
    ExprKind k = *(ExprKind *)dvs_pool_ptr(&sp->pool, ref);
    uint32_t sg;
    if (k == EXPR_BINARY && ctx->n_wide_split && _split_cmp_bool(ctx, sp, ref, &sg))
        return sg;

    if (k == EXPR_VAR) {
        ExprVar *ev = (ExprVar *)dvs_pool_ptr(&sp->pool, ref);
        uint32_t vid = _resolve(ctx, ev->var_id);
        /* A guard is 0/1. A variable whose domain is wider is true when
         * nonzero, so it gets a guard `g <-> v != 0`. Returned as is, a 2-bit
         * v = 2 made `!v` (1 - g) come out -1 and `!v || a` wrong-unsat
         * (B98). */
        return _nonzero_guard(ctx, vid);
    }
    if (k == EXPR_CONST) {
        if (!dvs_ctx_room(ctx, 1)) return EXPR_NULL;
        ExprConst *ec = (ExprConst *)dvs_pool_ptr(&sp->pool, ref);
        uint32_t gid = ctx->n_vars;
        int64_t v = ec->value ? 1 : 0;
        _init_tier0(&ctx->vars[gid], 1, VAR_AUX, v, v);
        ctx->n_vars = gid + 1;
        if (ctx->watcher_heads) ctx->watcher_heads[gid] = EXPR_NULL;
        return gid;
    }
    if (k == EXPR_UNARY) {
        ExprUnary *eu = (ExprUnary *)dvs_pool_ptr(&sp->pool, ref);
        if (eu->op == DVS_UN_NOT) {
            uint32_t inner = _bool_to_var(ctx, sp, eu->operand);
            if (inner == EXPR_NULL) return EXPR_NULL;
            if (!dvs_ctx_room(ctx, 2)) return EXPR_NULL;
            /* not_gid = 1 - inner.  Use add: 1_const + (not_gid + inner) ?
             * Simpler: not_gid + inner == 1. Allocate a const-1 var and use
             * bounds_add_32 (a + b == c form: prop_add_bounds_add_32(c=one,
             * a=not_gid, b=inner)) to encode not_gid + inner == 1. */
            uint32_t not_gid = ctx->n_vars;
            _init_tier0(&ctx->vars[not_gid], 1, VAR_AUX, 0, 1);
            ctx->n_vars = not_gid + 1;
            if (ctx->watcher_heads) ctx->watcher_heads[not_gid] = EXPR_NULL;
            uint32_t one_id = ctx->n_vars;
            _init_tier0(&ctx->vars[one_id], 32, VAR_AUX, 1, 1);
            ctx->n_vars = one_id + 1;
            if (ctx->watcher_heads) ctx->watcher_heads[one_id] = EXPR_NULL;
            prop_add_bounds_add_32(ctx, one_id, not_gid, inner, 0);
            return not_gid;
        }
        goto value;
    }

    if (k == EXPR_REACH) return EXPR_NULL;
    if (k == EXPR_SUM || k == EXPR_COUNTONES || k == EXPR_CLOG2 || k == EXPR_ARRAY_SELECT)
        return _result_to_var(ctx, sp, ref);

    /* G8: membership as a REIFIABLE LEAF, not just a constraint root.
     *
     * `in_range` / `in_set` compiled fine as a whole constraint -- the root
     * handlers tighten bounds or add an in_set propagator directly -- but under
     * an OR, or negated, the expression is routed here instead, and there was
     * no membership arm, so `x in [a..b] -> …` (a common PSS idiom) was
     * reported uncompiled. Lower to the comparisons the reification templates
     * already speak: a range is a conjunction, a set or a union of ranges is a
     * disjunction over them. */
    if (k == EXPR_IN_RANGE || k == EXPR_IN_SET || k == EXPR_IN_RANGES) {
        dvs_expr_t val_ref;
        if (k == EXPR_IN_RANGE)
            val_ref = ((ExprInRange *)dvs_pool_ptr(&sp->pool, ref))->value;
        else if (k == EXPR_IN_SET)
            val_ref = ((ExprInSet *)dvs_pool_ptr(&sp->pool, ref))->value;
        else
            val_ref = ((ExprInRanges *)dvs_pool_ptr(&sp->pool, ref))->value;

        uint32_t w = _expr_width(ctx, sp, val_ref, 0);
        if (w == 0) w = 32;
        if (w > 64) return EXPR_NULL;
        uint32_t v_id = _value_to_var(ctx, sp, val_ref, w);
        if (v_id == EXPR_NULL) return EXPR_NULL;

        if (k == EXPR_IN_RANGE) {
            ExprInRange *eir = (ExprInRange *)dvs_pool_ptr(&sp->pool, ref);
            uint32_t lo_id = _value_to_var(ctx, sp, eir->lo, w);
            if (lo_id == EXPR_NULL) return EXPR_NULL;
            uint32_t hi_id = _value_to_var(ctx, sp, eir->hi, w);
            if (hi_id == EXPR_NULL) return EXPR_NULL;
            uint32_t g_lo = _reify_cmp_var_var(ctx, DVS_BIN_GTE, v_id, lo_id);
            uint32_t g_hi = _reify_cmp_var_var(ctx, DVS_BIN_LTE, v_id, hi_id);
            return _and_guards(ctx, g_lo, g_hi);
        }
        if (k == EXPR_IN_SET) {
            ExprInSet *eis = (ExprInSet *)dvs_pool_ptr(&sp->pool, ref);
            uint32_t ne = eis->n_elems;
            if (ne == 0) return _const_guard(ctx, 0);   /* empty set: never */
            dvs_expr_t *elems = (dvs_expr_t *)(eis + 1);
            uint32_t *e_ids = (uint32_t *)DVS_ALLOC(ctx->alloc, (size_t)ne * sizeof *e_ids);
            if (!e_ids) return EXPR_NULL;
            uint32_t p0 = ctx->n_props, acc = EXPR_NULL;
            for (uint32_t i = 0; i < ne; i++) {
                uint32_t e_id = e_ids[i] = _value_to_var(ctx, sp, elems[i], w);
                uint32_t g = e_id == EXPR_NULL ? EXPR_NULL
                                               : _reify_cmp_var_var(ctx, DVS_BIN_EQ, v_id, e_id);
                acc = (i == 0 || g == EXPR_NULL) ? g : _or_guards(ctx, acc, g);
                if (acc == EXPR_NULL) break;
            }
            if (acc != EXPR_NULL) _note_in_set(ctx, p0, v_id, acc, ne, e_ids);
            DVS_RELEASE(ctx->alloc, e_ids, (size_t)ne * sizeof *e_ids);
            return acc;
        }
        {
            ExprInRanges *eir = (ExprInRanges *)dvs_pool_ptr(&sp->pool, ref);
            uint32_t nr = eir->n_ranges;
            if (nr == 0) return _const_guard(ctx, 0);   /* empty union: never */
            dvs_expr_t *los = (dvs_expr_t *)(eir + 1);
            dvs_expr_t *his = los + nr;
            uint32_t acc = EXPR_NULL;
            for (uint32_t i = 0; i < nr; i++) {
                uint32_t lo_id = _value_to_var(ctx, sp, los[i], w);
                if (lo_id == EXPR_NULL) return EXPR_NULL;
                uint32_t hi_id = _value_to_var(ctx, sp, his[i], w);
                if (hi_id == EXPR_NULL) return EXPR_NULL;
                uint32_t g = _and_guards(
                    ctx,
                    _reify_cmp_var_var(ctx, DVS_BIN_GTE, v_id, lo_id),
                    _reify_cmp_var_var(ctx, DVS_BIN_LTE, v_id, hi_id));
                if (g == EXPR_NULL) return EXPR_NULL;
                acc = (i == 0) ? g : _or_guards(ctx, acc, g);
                if (acc == EXPR_NULL) return EXPR_NULL;
            }
            return acc;
        }
    }

    /* A Boolean if-then-else: g ↔ (c ? a : b), with the same ite propagator
     * the AND/OR guards use. Verilator lifts every constraint to a bit with
     * __Vbv, so `ite(ite(thold == 0, cnt == 0, ...), 1, 0)` arrived here as
     * the condition of the outer reification; without this arm the whole
     * constraint went uncompiled, every seeded solve was downgraded to
     * `unknown` by validation, and --mode=verilator fell back to bit-blast
     * re-diversification, which nearly never moved off one model. Only 1-bit
     * branches: a wider ite is true when its value is not 0. */
    if (k == EXPR_ITE) {
        ExprITE *ei = (ExprITE *)dvs_pool_ptr(&sp->pool, ref);
        if (_expr_width(ctx, sp, ei->then_e, 0) > 1 ||
            _expr_width(ctx, sp, ei->else_e, 0) > 1)
            goto value;
        uint32_t gc = _bool_to_var(ctx, sp, ei->cond);
        if (gc == EXPR_NULL) return EXPR_NULL;
        uint32_t ga = _bool_to_var(ctx, sp, ei->then_e);
        if (ga == EXPR_NULL) return EXPR_NULL;
        uint32_t gb = _bool_to_var(ctx, sp, ei->else_e);
        if (gb == EXPR_NULL) return EXPR_NULL;
        uint32_t g = _new_guard(ctx);
        if (g == EXPR_NULL) return EXPR_NULL;
        prop_add_ite_value_64(ctx, g, gc, ga, gb, 0);
        return g;
    }

    if (k != EXPR_BINARY) goto value;

    ExprBinary *eb = (ExprBinary *)dvs_pool_ptr(&sp->pool, ref);

    if (eb->op == DVS_BIN_AND)
        return _and_guards(ctx, _bool_to_var(ctx, sp, eb->lhs),
                                _bool_to_var(ctx, sp, eb->rhs));
    if (eb->op == DVS_BIN_OR) {
        uint32_t g = _eq_set_to_var(ctx, sp, ref);
        if (g != EXPR_NULL) return g;
        return _or_guards(ctx, _bool_to_var(ctx, sp, eb->lhs),
                               _bool_to_var(ctx, sp, eb->rhs));
    }

    /* A bitwise operator over two 1-bit values is the Boolean connective of
     * their truths (one bit: nonzero is the bit). svcorpus OR leaves arrive as
     * `or(b1 & b2, ite(...))` over __Vbv-lifted guards; without this arm the
     * whole disjunction was left uncompiled. */
    if ((eb->op == DVS_BIN_BAND || eb->op == DVS_BIN_BOR || eb->op == DVS_BIN_BXOR)
            && _expr_width(ctx, sp, eb->lhs, 0) == 1
            && _expr_width(ctx, sp, eb->rhs, 0) == 1) {
        uint32_t gl = _bool_to_var(ctx, sp, eb->lhs);
        if (gl == EXPR_NULL) return EXPR_NULL;
        uint32_t gr = _bool_to_var(ctx, sp, eb->rhs);
        if (gr == EXPR_NULL) return EXPR_NULL;
        if (eb->op == DVS_BIN_BAND) return _and_guards(ctx, gl, gr);
        if (eb->op == DVS_BIN_BOR)  return _or_guards(ctx, gl, gr);
        return _reify_cmp_var_var(ctx, DVS_BIN_NEQ, gl, gr);
    }

    /* Comparison: turn into a reified guard. Supported shapes are
     * (cmp var const), (cmp const var), and (cmp var var). For non-EQ
     * comparisons we canonicalise to `x ≤ y` (the form reification_32
     * speaks) and invert when needed via an extra add-to-1 var.
     *
     * Also accept EXTRACT (and other value-producing) shapes on
     * either side by materialising them to an aux var via
     * _value_to_var. Without this, an incrementally-added
     * (or (= ((_ extract H L) v) k) ...) silently drops to
     * _compile_constraint's "uncompiled" path and search returns
     * spurious unsat (see regression_or_extract_xfail.smt2). */
    uint32_t cmp_vid; int64_t cmp_cv;
    int is_vc = _is_var(sp, eb->lhs, &cmp_vid) && _is_const(sp, eb->rhs, &cmp_cv);
    int is_cv = !is_vc && _is_const(sp, eb->lhs, &cmp_cv) && _is_var(sp, eb->rhs, &cmp_vid);
    if (!is_vc && !is_cv) {
        if (_is_const(sp, eb->rhs, &cmp_cv)) {
            uint32_t v = _value_to_var(ctx, sp, eb->lhs, 0);
            if (v != EXPR_NULL) { cmp_vid = v; is_vc = 1; }
        } else if (_is_const(sp, eb->lhs, &cmp_cv)) {
            uint32_t v = _value_to_var(ctx, sp, eb->rhs, 0);
            if (v != EXPR_NULL) { cmp_vid = v; is_cv = 1; }
        }
    }

    if (is_vc || is_cv) {
        /* Effective op as if var is on the left. */
        dvs_binop_t eff = eb->op;
        if (is_cv) {
            switch (eff) {
            case DVS_BIN_LT:  eff = DVS_BIN_GT;  break;
            case DVS_BIN_LTE: eff = DVS_BIN_GTE; break;
            case DVS_BIN_GT:  eff = DVS_BIN_LT;  break;
            case DVS_BIN_GTE: eff = DVS_BIN_LTE; break;
            default: break;
            }
        }
        cmp_vid = _resolve(ctx, cmp_vid);
        uint32_t cv_w = ctx->vars[cmp_vid].width;

        /* Compile-time fold of an inequality that is trivially true/false at an
         * end of the var's range: [0, 2^w-1] unsigned, [-2^(w-1), 2^(w-1)-1]
         * signed. Critical for `var >= 0` (always true for an unsigned var): the
         * inequality path below reifies `var >= c` as NOT(var <= c-1); for c==0
         * that threshold is -1, which as an unsigned bound wraps to 2^w-1, making
         * `var <= -1` always true and wrongly inverting the guard to false. For a
         * signed var, `var >= min` (a dist range from its lowest value) needs
         * min-1, which no w-bit constant holds, so the guard did not compile. */
        if (eff != DVS_BIN_EQ && eff != DVS_BIN_NEQ) {
            const int sgn = (ctx->vars[cmp_vid].flags & VAR_SIGNED) != 0;
            int fold = -1;  /* -1 none, 0 false, 1 true */
            if (cv_w >= 64 && !sgn) {
                /* A 64-bit unsigned var: the constant is a 64-bit PATTERN, and
                 * one >= 2^63 is negative as int64. Read as signed, `0 <= K`
                 * folded to false (B64). Compare as unsigned; the only
                 * decided cases are the ends of [0, 2^64-1]. */
                uint64_t u = (uint64_t)cmp_cv;
                switch (eff) {
                case DVS_BIN_LT:  fold = (u == 0) ? 0 : -1; break;
                case DVS_BIN_LTE: fold = (u == UINT64_MAX) ? 1 : -1; break;
                case DVS_BIN_GT:  fold = (u == UINT64_MAX) ? 0 : -1; break;
                case DVS_BIN_GTE: fold = (u == 0) ? 1 : -1; break;
                default: break;
                }
            } else {
                const int64_t vmax
                    = cv_w >= 64 ? INT64_MAX
                                 : (int64_t)(((uint64_t)1 << (sgn ? cv_w - 1 : cv_w)) - 1);
                const int64_t vmin = sgn ? -vmax - 1 : 0;
                switch (eff) {
                case DVS_BIN_LT:  fold = (cmp_cv <= vmin) ? 0 : (cmp_cv >  vmax ? 1 : -1); break;
                case DVS_BIN_LTE: fold = (cmp_cv <  vmin) ? 0 : (cmp_cv >= vmax ? 1 : -1); break;
                case DVS_BIN_GT:  fold = (cmp_cv <  vmin) ? 1 : (cmp_cv >= vmax ? 0 : -1); break;
                case DVS_BIN_GTE: fold = (cmp_cv <= vmin) ? 1 : (cmp_cv >  vmax ? 0 : -1); break;
                default: break;
                }
            }
            if (fold >= 0) {
                if (!dvs_ctx_room(ctx, 2)) return EXPR_NULL;
                uint32_t gid = ctx->n_vars;
                _init_tier0(&ctx->vars[gid], 1, VAR_AUX, fold, fold);
                ctx->n_vars = gid + 1;
                if (ctx->watcher_heads) ctx->watcher_heads[gid] = EXPR_NULL;
                return gid;
            }
        }

        /* The constant sits beside the var in a reification propagator, so
         * it is read in the var's order: give it the var's signedness. */
        uint8_t cv_f = (uint8_t)(VAR_AUX | (ctx->vars[cmp_vid].flags & VAR_SIGNED));
        if (eff == DVS_BIN_EQ) {
            if (!dvs_ctx_room(ctx, 2)) return EXPR_NULL;
            uint32_t gid = ctx->n_vars;
            _init_tier0(&ctx->vars[gid], 1, VAR_AUX, 0, 1);
            ctx->n_vars = gid + 1;
            if (ctx->watcher_heads) ctx->watcher_heads[gid] = EXPR_NULL;
            uint32_t cvc_id = ctx->n_vars;
            if (_init_aux_tiered(ctx, &ctx->vars[cvc_id], cv_w, cv_f,
                                 cmp_cv, cmp_cv) != 0)
                return EXPR_NULL;   /* B24 */
            ctx->n_vars = cvc_id + 1;
            if (ctx->watcher_heads) ctx->watcher_heads[cvc_id] = EXPR_NULL;
            prop_add_reification_eq_32(ctx, gid, cmp_vid, cvc_id, 0);
            return gid;
        }

        /* Inequalities / negated equality: reify the canonical (var ≤ k)
         * form, then invert with a not-aux when necessary. */
        int64_t k = cmp_cv;
        int invert = 0;
        switch (eff) {
        case DVS_BIN_LT:   k = cmp_cv - 1; invert = 0; break;  /* var < c  -> var ≤ c-1 */
        case DVS_BIN_LTE:  k = cmp_cv;     invert = 0; break;  /* var ≤ c            */
        case DVS_BIN_GT:   k = cmp_cv;     invert = 1; break;  /* var > c  -> ¬(var ≤ c) */
        case DVS_BIN_GTE:  k = cmp_cv - 1; invert = 1; break;  /* var ≥ c  -> ¬(var ≤ c-1) */
        case DVS_BIN_NEQ: {
            if (!dvs_ctx_room(ctx, 4)) return EXPR_NULL;
            uint32_t geq = ctx->n_vars;
            _init_tier0(&ctx->vars[geq], 1, VAR_AUX, 0, 1);
            ctx->n_vars = geq + 1;
            if (ctx->watcher_heads) ctx->watcher_heads[geq] = EXPR_NULL;
            uint32_t cvc_id = ctx->n_vars;
            if (_init_aux_tiered(ctx, &ctx->vars[cvc_id], cv_w, cv_f,
                                 cmp_cv, cmp_cv) != 0)
                return EXPR_NULL;   /* B24 */
            ctx->n_vars = cvc_id + 1;
            if (ctx->watcher_heads) ctx->watcher_heads[cvc_id] = EXPR_NULL;
            prop_add_reification_eq_32(ctx, geq, cmp_vid, cvc_id, 0);
            /* gid = 1 - geq */
            uint32_t gid = ctx->n_vars;
            _init_tier0(&ctx->vars[gid], 1, VAR_AUX, 0, 1);
            ctx->n_vars = gid + 1;
            if (ctx->watcher_heads) ctx->watcher_heads[gid] = EXPR_NULL;
            uint32_t one_id = ctx->n_vars;
            _init_tier0(&ctx->vars[one_id], 32, VAR_AUX, 1, 1);
            ctx->n_vars = one_id + 1;
            if (ctx->watcher_heads) ctx->watcher_heads[one_id] = EXPR_NULL;
            prop_add_bounds_add_32(ctx, one_id, gid, geq, 0);
            return gid;
        }
        default: return EXPR_NULL;
        }

        if (!dvs_ctx_room(ctx, 2)) return EXPR_NULL;
        uint32_t cmp_const = ctx->n_vars;
        if (_init_aux_tiered(ctx, &ctx->vars[cmp_const], cv_w, cv_f, k, k) != 0)
            return EXPR_NULL;   /* B24 */
        ctx->n_vars = cmp_const + 1;
        if (ctx->watcher_heads) ctx->watcher_heads[cmp_const] = EXPR_NULL;
        uint32_t gle = ctx->n_vars;
        _init_tier0(&ctx->vars[gle], 1, VAR_AUX, 0, 1);
        ctx->n_vars = gle + 1;
        if (ctx->watcher_heads) ctx->watcher_heads[gle] = EXPR_NULL;
        prop_add_reification_32(ctx, gle, cmp_vid, cmp_const, 0);

        if (!invert) return gle;
        if (!dvs_ctx_room(ctx, 2)) return EXPR_NULL;
        uint32_t gid = ctx->n_vars;
        _init_tier0(&ctx->vars[gid], 1, VAR_AUX, 0, 1);
        ctx->n_vars = gid + 1;
        if (ctx->watcher_heads) ctx->watcher_heads[gid] = EXPR_NULL;
        uint32_t one_id = ctx->n_vars;
        _init_tier0(&ctx->vars[one_id], 32, VAR_AUX, 1, 1);
        ctx->n_vars = one_id + 1;
        if (ctx->watcher_heads) ctx->watcher_heads[one_id] = EXPR_NULL;
        prop_add_bounds_add_32(ctx, one_id, gid, gle, 0);
        return gid;
    }

    /* R2: neither side is a constant. Materialise BOTH sides and reify the
     * comparison var-var, for all six operators.
     *
     * Previously only var-var DVS_BIN_EQ landed here, so a var-var INEQUALITY could
     * not become a guard at all -- which made `(a < b) ? b : a`, the LRM's own
     * value-yielding `max`, uncompilable while `(a == b) ? …` and `(a < 10) ? …`
     * both compiled. Routing through _value_to_var also means either side may
     * now be an arbitrary value subtree, so an arithmetic leaf under an OR or
     * an implication reifies too. */
    switch (eb->op) {
    case DVS_BIN_EQ: case DVS_BIN_NEQ: case DVS_BIN_LT:
    case DVS_BIN_LTE: case DVS_BIN_GT: case DVS_BIN_GTE: {
        uint32_t lw = _expr_width(ctx, sp, eb->lhs, 0);
        uint32_t rw = _expr_width(ctx, sp, eb->rhs, 0);
        uint32_t w = lw > rw ? lw : rw;
        if (w == 0) w = 32;
        if (w > 64) return EXPR_NULL;   /* tier-2 operands: decline */
        uint32_t a_id = _value_to_var(ctx, sp, eb->lhs, w);
        if (a_id == EXPR_NULL) return EXPR_NULL;
        uint32_t b_id = _value_to_var(ctx, sp, eb->rhs, w);
        if (b_id == EXPR_NULL) return EXPR_NULL;
        return _reify_cmp_var_var(ctx, eb->op, a_id, b_id);
    }
    default:
        /* _value_to_var sends these back here */
        if (_is_bool_op(eb->op)) return EXPR_NULL;
        break;
    }

value: ;
    /* A value, not a truth: true when it is not 0. */
    uint32_t v = _value_to_var(ctx, sp, ref, 0);
    return v == EXPR_NULL ? EXPR_NULL : _nonzero_guard(ctx, v);
}

/* Recursively materialise an expression as a solver variable.
 * Handles EXPR_VAR, EXPR_CONST, and EXPR_ITE whose condition is
 * a DVS_BIN_EQ(var, const) comparison (including deeply nested ITE chains).
 * Returns the var_id on success, EXPR_NULL on failure.
 * `width` hints the bit-width for new const/result vars (0 → 32). */
/* Fold a tree of `~` and `-` over one SIZED constant. On success sets the
 * value (in the constant's type: masked when unsigned, sign-extended when
 * signed; the raw bits at 64), its width and signedness, and returns 1. Both
 * operators wrap in that type, as model validation evaluates them. */
static int _fold_const_unary(const dvs_problem_t *sp, dvs_expr_t ref,
                             int64_t *v, uint32_t *w, uint8_t *s) {
    if (ref == EXPR_NULL) return 0;
    ExprKind k = *(ExprKind *)dvs_pool_ptr(&sp->pool, ref);
    uint64_t u;
    if (k == EXPR_CONST) {
        const ExprConst *ec = (const ExprConst *)dvs_pool_ptr(&sp->pool, ref);
        if (ec->width == 0 || ec->width > 64) return 0;
        *w = ec->width;
        *s = ec->is_signed ? 1 : 0;
        u = (uint64_t)ec->value;
    } else if (k == EXPR_UNARY) {
        const ExprUnary *eu = (const ExprUnary *)dvs_pool_ptr(&sp->pool, ref);
        if (eu->op != DVS_UN_INVERT && eu->op != DVS_UN_NEG) return 0;
        int64_t a;
        if (!_fold_const_unary(sp, eu->operand, &a, w, s)) return 0;
        u = eu->op == DVS_UN_INVERT ? ~(uint64_t)a : (uint64_t)0 - (uint64_t)a;
    } else {
        return 0;
    }
    if (*w < 64) {
        uint64_t m = (1ULL << *w) - 1;
        u &= m;
        if (*s && ((u >> (*w - 1)) & 1u)) u |= ~m;
    }
    *v = (int64_t)u;
    return 1;
}

/* Record r as the value-preserving extension of src (DvsExtMemo). Best
 * effort: without memory the next extension just makes its own var. */
static void _note_ext_memo(dvs_ctx_t *ctx, uint32_t src, uint32_t r,
                           uint32_t to, uint8_t sgn) {
    if (ctx->n_ext_memo == ctx->ext_memo_cap) {
        uint32_t cap = ctx->ext_memo_cap ? 2 * ctx->ext_memo_cap : 8;
        DvsExtMemo *m = (DvsExtMemo *)dvs_ctx_resize(ctx, ctx->ext_memo,
                                                     ctx->ext_memo_cap * sizeof(DvsExtMemo),
                                                     cap * sizeof(DvsExtMemo));
        if (!m) return;
        ctx->ext_memo = m;
        ctx->ext_memo_cap = cap;
    }
    ctx->ext_memo[ctx->n_ext_memo++] = (DvsExtMemo){ .src = src, .r = r, .to = to, .sgn = sgn };
}

/* The DvsWideSplit entry of var `id`, or NULL (item B2). */
static const DvsWideSplit *_wide_split_of(const dvs_ctx_t *ctx, uint32_t id) {
    for (uint32_t i = 0; i < ctx->n_wide_split; i++)
        if (ctx->wide_split[i].var == id) return &ctx->wide_split[i];
    return NULL;
}

/* `operand[hi:lo]` with operand a split wide variable, as a select of one
 * of its limbs: the limb's id, with *hi / *lo made limb-relative. EXPR_NULL
 * when operand is not a split variable or the select crosses a limb (the
 * wide gate refuses those). */
static uint32_t _split_limb(const dvs_ctx_t *ctx, dvs_problem_t *sp,
                            dvs_expr_t operand, uint32_t *hi, uint32_t *lo) {
    uint32_t id;
    if (!ctx->n_wide_split || !_is_var(sp, operand, &id)) return EXPR_NULL;
    const DvsWideSplit *s = _wide_split_of(ctx, id);
    if (!s || *hi < *lo || *hi >= s->width || *hi / 64 != *lo / 64) return EXPR_NULL;
    uint32_t i = *lo / 64;
    *hi -= 64 * i;
    *lo -= 64 * i;
    return i ? s->first + i - 1 : s->var;
}

/* Item B2: `v == concat(...)` root support. DvsCatScan carries the widths:
 * wid[id] (bit 31: signed) and cand[] during the split scan, which runs
 * before the variables are initialised; wid NULL afterwards (ctx's widths,
 * v split). */
#define DVS_SPLIT_CAT_MAX 128u
typedef struct {
    const dvs_ctx_t *ctx;
    const uint32_t  *wid;
    const uint8_t   *cand;
    uint32_t         n, n_leaf;
    uint32_t        *leaf, *off;   /* optional outputs */
    uint64_t        *kv;           /* with leaf: a constant leaf's bits
                                    * (leaf[i] UINT32_MAX, width kw[i]) */
    uint32_t        *kw;
    uint32_t         depth;        /* _cat_leaves recursion depth */
} DvsCatScan;

/* Leaves of concat tree e placed from bit o: the tree's width, 0 when a
 * leaf is not an unsigned variable that is at most 64 bits or a split
 * (scanning: splittable) wide variable. The smt2 frontend writes an n-ary
 * concat as a chain through wide aux variables, so leaves may be wide and
 * may straddle limbs; _compile_constraint cuts them at limb edges. */
static uint32_t _cat_leaves(DvsCatScan *cs, dvs_problem_t *sp, dvs_expr_t e, uint32_t o) {
    if (e == EXPR_NULL) return 0;
    ExprKind k = *(ExprKind *)dvs_pool_ptr(&sp->pool, e);
    if (k == EXPR_CONCAT) {
        /* A tree of at most DVS_SPLIT_CAT_MAX leaves is at most that deep;
         * the cap stops a deep chain before it is walked to its leaves. */
        if (cs->depth >= DVS_SPLIT_CAT_MAX) return 0;
        const ExprConcat *c = (const ExprConcat *)dvs_pool_ptr(&sp->pool, e);
        cs->depth++;
        uint32_t wl = _cat_leaves(cs, sp, c->lo, o);
        uint32_t wh = (wl && wl == c->lo_width) ? _cat_leaves(cs, sp, c->hi, o + wl) : 0;
        cs->depth--;
        return wh ? wl + wh : 0;
    }
    uint32_t id, w;
    if (k == EXPR_EXTEND && cs->n_leaf < DVS_SPLIT_CAT_MAX) {
        /* zext of a sized <=64-bit constant (the frontend's `#x00..0K` as
         * zext[64->W] K): one constant leaf of the extended width. */
        const ExprExtend *x = (const ExprExtend *)dvs_pool_ptr(&sp->pool, e);
        if (x->sign_extend || x->operand == EXPR_NULL || x->to_bits <= x->from_bits
                || x->from_bits == 0 || x->from_bits > 64
                || *(ExprKind *)dvs_pool_ptr(&sp->pool, x->operand) != EXPR_CONST)
            return 0;
        const ExprConst *c = (const ExprConst *)dvs_pool_ptr(&sp->pool, x->operand);
        if (c->width && c->width != x->from_bits) return 0;
        if (cs->leaf) {
            cs->leaf[cs->n_leaf] = UINT32_MAX; cs->off[cs->n_leaf] = o;
            cs->kw[cs->n_leaf] = x->to_bits;
            cs->kv[cs->n_leaf] = (uint64_t)c->value
                & (x->from_bits == 64 ? ~(uint64_t)0 : (((uint64_t)1 << x->from_bits) - 1));
        }
        cs->n_leaf++;
        return x->to_bits;
    }
    if (k == EXPR_CONST && cs->n_leaf < DVS_SPLIT_CAT_MAX) {
        /* A sized constant of at most 64 bits (item B3): the frontend
         * builds a wide literal as a concat of 64-bit constants. */
        const ExprConst *c = (const ExprConst *)dvs_pool_ptr(&sp->pool, e);
        if (c->width == 0 || c->width > 64) return 0;
        if (cs->leaf) {
            cs->leaf[cs->n_leaf] = UINT32_MAX; cs->off[cs->n_leaf] = o;
            cs->kw[cs->n_leaf] = c->width;
            cs->kv[cs->n_leaf] = (uint64_t)c->value
                & (c->width == 64 ? ~(uint64_t)0 : (((uint64_t)1 << c->width) - 1));
        }
        cs->n_leaf++;
        return c->width;
    }
    if (k != EXPR_VAR || cs->n_leaf >= DVS_SPLIT_CAT_MAX) return 0;
    id = ((const ExprVar *)dvs_pool_ptr(&sp->pool, e))->var_id;
    if (cs->wid) {
        if (id >= cs->n || (cs->wid[id] >> 31)) return 0;
        w = cs->wid[id];
        if (w > 64 && !cs->cand[id]) return 0;
    } else {
        if (id >= cs->ctx->n_vars || (cs->ctx->vars[id].flags & VAR_SIGNED)) return 0;
        const DvsWideSplit *ls = _wide_split_of(cs->ctx, id);
        w = ls ? ls->width : cs->ctx->vars[id].width;
        if (!ls && (w > 64 || VAR_IS_TIER2(cs->ctx->vars[id].flags))) return 0;
    }
    if (w == 0) return 0;
    if (cs->leaf) { cs->leaf[cs->n_leaf] = id; cs->off[cs->n_leaf] = o; }
    cs->n_leaf++;
    return w;
}

/* `v == concat(...)` (either order) with v a wide variable (split, or
 * when scanning a candidate) the concat fills exactly, its leaves as in
 * _cat_leaves. The leaf count (sets *v), or 0. */
static uint32_t _split_cat_match(DvsCatScan *cs, dvs_problem_t *sp, dvs_expr_t root,
                                 uint32_t *v) {
    if (root == EXPR_NULL || *(ExprKind *)dvs_pool_ptr(&sp->pool, root) != EXPR_BINARY)
        return 0;
    const ExprBinary *b = (const ExprBinary *)dvs_pool_ptr(&sp->pool, root);
    if (b->op != DVS_BIN_EQ || b->lhs == EXPR_NULL || b->rhs == EXPR_NULL) return 0;
    /* A plain `v == u` (the frontend's `reg == aux`, aux the concat) is a
     * concat of one leaf. */
    dvs_expr_t vs = b->lhs, cat = b->rhs;
    ExprKind ck = *(ExprKind *)dvs_pool_ptr(&sp->pool, cat);
    if (ck != EXPR_CONCAT && ck != EXPR_VAR && ck != EXPR_EXTEND) { vs = b->rhs; cat = b->lhs; }
    ck = *(ExprKind *)dvs_pool_ptr(&sp->pool, cat);
    uint32_t id, w;
    if ((ck != EXPR_CONCAT && ck != EXPR_VAR && ck != EXPR_EXTEND) || !_is_var(sp, vs, &id))
        return 0;
    if (cs->wid) {
        if (id >= cs->n || !cs->cand[id] || (cs->wid[id] >> 31)) return 0;
        w = cs->wid[id];
    } else {
        const DvsWideSplit *s = _wide_split_of(cs->ctx, id);
        if (!s) return 0;
        w = s->width;
    }
    cs->n_leaf = 0;
    if (_cat_leaves(cs, sp, cat, 0) != w) return 0;
    *v = id;
    return cs->n_leaf;
}

/* Item B3: `v OP K` (either order), v a split (scanning: splittable)
 * unsigned wide variable, K a non-negative constant below 2^width(v), OP
 * one of == != < <= > >=. Sets *v, *op (as `v OP K`) and k[i] = bits
 * 64i+63:64i of K. _compile_constraint lowers it over the limbs. */
#define DVS_SPLIT_K_MAX 64u
static int _split_cmp_match(const DvsCatScan *cs, dvs_problem_t *sp, dvs_expr_t root,
                            uint32_t *v, uint32_t *y, dvs_binop_t *op, uint64_t *k) {
    if (root == EXPR_NULL || *(ExprKind *)dvs_pool_ptr(&sp->pool, root) != EXPR_BINARY)
        return 0;
    const ExprBinary *b = (const ExprBinary *)dvs_pool_ptr(&sp->pool, root);
    dvs_binop_t o = (dvs_binop_t)b->op;
    if (o != DVS_BIN_EQ && o != DVS_BIN_NEQ && o != DVS_BIN_LT && o != DVS_BIN_LTE
            && o != DVS_BIN_GT && o != DVS_BIN_GTE) return 0;
    if (b->lhs == EXPR_NULL || b->rhs == EXPR_NULL) return 0;
    uint32_t id = 0, w = 0;
    dvs_expr_t kr = EXPR_NULL;
    int flipped = 0;
    for (int side = 0; side < 2 && kr == EXPR_NULL; side++) {
        if (!_is_var(sp, side ? b->rhs : b->lhs, &id)) continue;
        if (cs->wid) {
            if (id >= cs->n || !cs->cand[id] || (cs->wid[id] >> 31)) continue;
            w = cs->wid[id];
        } else {
            const DvsWideSplit *s = _wide_split_of(cs->ctx, id);
            if (!s) continue;
            w = s->width;
        }
        kr = side ? b->lhs : b->rhs;
        flipped = side;
    }
    if (kr == EXPR_NULL) return 0;
    uint32_t nl = (w + 63) / 64;
    if (nl > DVS_SPLIT_K_MAX) return 0;
    memset(k, 0, (size_t)nl * sizeof *k);
    const void *kn = dvs_pool_ptr(&sp->pool, kr);
    uint32_t yid = UINT32_MAX;
    if (_is_var(sp, kr, &yid)) {
        /* Another split (splittable) unsigned variable of v's width. */
        if (cs->wid) {
            if (yid >= cs->n || !cs->cand[yid] || cs->wid[yid] != w) return 0;
        } else {
            const DvsWideSplit *s = _wide_split_of(cs->ctx, yid);
            if (!s || s->width != w) return 0;
        }
    } else if (*(const ExprKind *)kn == EXPR_CONST) {
        const ExprConst *c = (const ExprConst *)kn;
        if (c->is_signed && c->value < 0) return 0;
        k[0] = (uint64_t)c->value;
    } else if (*(const ExprKind *)kn == EXPR_CONST_WIDE) {
        const ExprConstWide *c = (const ExprConstWide *)kn;
        if (c->is_signed || c->n_limbs == 0 || (c->width && c->width != w)) return 0;
        for (uint32_t i = 0; i < c->n_limbs; i++) {
            if (i < nl) k[i] = c->limbs[i];
            else if (c->limbs[i]) return 0;
        }
    } else {
        return 0;
    }
    if (w % 64 && (k[nl - 1] >> (w % 64))) return 0;   /* K >= 2^w */
    if (flipped) {
        switch (o) {
        case DVS_BIN_LT:  o = DVS_BIN_GT;  break;
        case DVS_BIN_LTE: o = DVS_BIN_GTE; break;
        case DVS_BIN_GT:  o = DVS_BIN_LT;  break;
        case DVS_BIN_GTE: o = DVS_BIN_LTE; break;
        default: break;
        }
    }
    *v = id; *y = yid; *op = o;
    return 1;
}

/* Width of v if it is split (scanning: splittable) unsigned, else 0. */
static uint32_t _split_width(const DvsCatScan *cs, uint32_t id) {
    if (cs->wid) {
        if (id >= cs->n || !cs->cand[id] || (cs->wid[id] >> 31)) return 0;
        return cs->wid[id];
    }
    const DvsWideSplit *s = _wide_split_of(cs->ctx, id);
    return s ? s->width : 0;
}

/* Item B3: `t == (a & m)` or `t == ~a` (either order), t, a, m split (scanning:
 * splittable) variables of one width. The frontend writes a wide
 * `x & K == K2` this way, K and K2 as aux vars fixed by concat leaves.
 * _compile_constraint lowers it as one 64-bit AND (NOT) per limb; for
 * ~a, ids[2] is UINT32_MAX. */
static int _split_and_match(const DvsCatScan *cs, dvs_problem_t *sp, dvs_expr_t root,
                            uint32_t ids[3]) {
    if (root == EXPR_NULL || *(ExprKind *)dvs_pool_ptr(&sp->pool, root) != EXPR_BINARY)
        return 0;
    const ExprBinary *b = (const ExprBinary *)dvs_pool_ptr(&sp->pool, root);
    if (b->op != DVS_BIN_EQ || b->lhs == EXPR_NULL || b->rhs == EXPR_NULL) return 0;
    for (int side = 0; side < 2; side++) {
        dvs_expr_t t = side ? b->rhs : b->lhs, e = side ? b->lhs : b->rhs;
        ExprKind ek = *(ExprKind *)dvs_pool_ptr(&sp->pool, e);
        if (ek == EXPR_UNARY) {
            /* t == ~a: ids[2] = UINT32_MAX. */
            const ExprUnary *u = (const ExprUnary *)dvs_pool_ptr(&sp->pool, e);
            if (u->op != DVS_UN_INVERT || u->operand == EXPR_NULL
                    || !_is_var(sp, t, &ids[0]) || !_is_var(sp, u->operand, &ids[1]))
                continue;
            ids[2] = UINT32_MAX;
            uint32_t w = _split_width(cs, ids[0]);
            if (w && _split_width(cs, ids[1]) == w) return 1;
            continue;
        }
        if (ek != EXPR_BINARY) continue;
        const ExprBinary *a = (const ExprBinary *)dvs_pool_ptr(&sp->pool, e);
        if (a->op != DVS_BIN_BAND || a->lhs == EXPR_NULL || a->rhs == EXPR_NULL) continue;
        if (!_is_var(sp, t, &ids[0]) || !_is_var(sp, a->lhs, &ids[1])
                || !_is_var(sp, a->rhs, &ids[2]))
            continue;
        uint32_t w = _split_width(cs, ids[0]);
        if (w && _split_width(cs, ids[1]) == w && _split_width(cs, ids[2]) == w) return 1;
    }
    return 0;
}

/* Item E5.2: `r == a + b` or `r == a - b` (either order), r, a, b split
 * (scanning: splittable) variables of one width > 128 bits. The frontend
 * writes a wide `(= x1 (bvadd x0 K))` this way, K an aux fixed by a concat
 * root. _compile_constraint lowers it as a ripple-carry chain of 32-bit
 * chunks; 65..128-bit sums stay on _wide_arith_match. */
static int _split_add_match(const DvsCatScan *cs, dvs_problem_t *sp, dvs_expr_t root,
                            uint32_t ids[3], int *sub) {
    if (root == EXPR_NULL || *(ExprKind *)dvs_pool_ptr(&sp->pool, root) != EXPR_BINARY)
        return 0;
    const ExprBinary *b = (const ExprBinary *)dvs_pool_ptr(&sp->pool, root);
    if (b->op != DVS_BIN_EQ || b->lhs == EXPR_NULL || b->rhs == EXPR_NULL) return 0;
    for (int side = 0; side < 2; side++) {
        dvs_expr_t t = side ? b->rhs : b->lhs, e = side ? b->lhs : b->rhs;
        if (*(ExprKind *)dvs_pool_ptr(&sp->pool, e) != EXPR_BINARY) continue;
        const ExprBinary *a = (const ExprBinary *)dvs_pool_ptr(&sp->pool, e);
        if ((a->op != DVS_BIN_ADD && a->op != DVS_BIN_SUB)
                || a->lhs == EXPR_NULL || a->rhs == EXPR_NULL)
            continue;
        if (!_is_var(sp, t, &ids[0]) || !_is_var(sp, a->lhs, &ids[1])
                || !_is_var(sp, a->rhs, &ids[2]))
            continue;
        uint32_t w = _split_width(cs, ids[0]);
        if (w > 128 && _split_width(cs, ids[1]) == w && _split_width(cs, ids[2]) == w) {
            *sub = a->op == DVS_BIN_SUB;
            return 1;
        }
    }
    return 0;
}

/* A one-value aux var holding limb value kv at the width of `limb`. */
static uint32_t _split_kvar(dvs_ctx_t *ctx, uint32_t limb, uint64_t kv) {
    if (!dvs_ctx_room(ctx, 1)) return EXPR_NULL;
    uint32_t id = ctx->n_vars;
    if (_init_aux_tiered(ctx, &ctx->vars[id], ctx->vars[limb].width, VAR_AUX,
                         (int64_t)kv, (int64_t)kv) != 0)
        return EXPR_NULL;
    ctx->n_vars = id + 1;
    if (ctx->watcher_heads) ctx->watcher_heads[id] = EXPR_NULL;
    return id;
}

/* Item E2: 1 when limb l is fixed at compile time to the same value as
 * limb y (or, y == UINT32_MAX, as the constant kv). Such a limb is equal on
 * both sides: it adds true to an ==, false to a !=, and leaves an order
 * compare to the limbs below, so _split_cmp_guard builds no guard for it.
 * The bounds come from top-level compares (_split_bound_fixpoint, run before
 * the constraint walk too), so they hold for the whole solve. */
static int _split_limb_same(const dvs_ctx_t *ctx, uint32_t l, uint32_t y, uint64_t kv) {
    const Variable *lv = &ctx->vars[l];
    uint64_t lo = (uint64_t)var_lo64(ctx, lv);
    if (lo != (uint64_t)var_hi64(ctx, lv)) return 0;
    if (y == UINT32_MAX) return lo == kv;
    const Variable *yv = &ctx->vars[y];
    return (uint64_t)var_lo64(ctx, yv) == lo && (uint64_t)var_hi64(ctx, yv) == lo;
}

/* Guard g <-> (v OP K) over the limbs of split v: == is all limbs equal,
 * != any limb differs, an order compare is lexicographic from the top
 * limb. EXPR_NULL when out of room. */
static uint32_t _split_cmp_guard(dvs_ctx_t *ctx, const DvsWideSplit *s,
                                 const DvsWideSplit *ys, dvs_binop_t op, const uint64_t *k) {
    dvs_binop_t strict = op == DVS_BIN_LTE ? DVS_BIN_LT
                       : op == DVS_BIN_GTE ? DVS_BIN_GT : op;
    uint32_t acc = EXPR_NULL;
    for (uint32_t i = 0; i < s->n_limbs; i++) {
        uint32_t l = i ? s->first + i - 1 : s->var;
        if (i && _split_limb_same(ctx, l, ys ? ys->first + i - 1 : UINT32_MAX, k ? k[i] : 0))
            continue;   /* item E2: equal fixed limbs leave acc as it is */
        uint32_t kv = ys ? (i ? ys->first + i - 1 : ys->var) : _split_kvar(ctx, l, k[i]);
        if (kv == EXPR_NULL) return EXPR_NULL;
        uint32_t g;
        if (op == DVS_BIN_EQ || op == DVS_BIN_NEQ || i == 0) {
            g = _reify_cmp_var_var(ctx, op, l, kv);
            if (i) g = op == DVS_BIN_NEQ ? _or_guards(ctx, acc, g) : _and_guards(ctx, acc, g);
        } else {
            uint32_t gs = _reify_cmp_var_var(ctx, strict, l, kv);
            uint32_t ge = _reify_cmp_var_var(ctx, DVS_BIN_EQ, l, kv);
            /* Two variable limbs: gs (l < kv) and ge (l == kv) can't both
             * hold, but bounds propagation can't see that. With both set,
             * the two reifications shaved one value per round off the limbs
             * (~2^64 rounds) until the trail cap aborted the solve as a
             * timeout (a 128-bit `a > K && a < b` failed on 12 of 40 seeds).
             * A constant limb is fixed, so there one round finds it. */
            if (ys) {
                uint32_t both = _and_guards(ctx, gs, ge);
                if (both == EXPR_NULL || ctx_tighten_ub64(ctx, both, 0) == PROP_CONFLICT)
                    return EXPR_NULL;
            }
            g = _or_guards(ctx, gs, _and_guards(ctx, ge, acc));
        }
        if (g == EXPR_NULL) return EXPR_NULL;
        acc = g;
    }
    return acc;
}

/* Bounds of the limbs of split v from `v OP K` (K constant), top limb
 * down while the limbs above are fixed to K's: the guard alone gives the
 * limbs no bounds, and a window B <= v <= T was a search over free 64-bit
 * limbs (timeouts in test_wide_gate). A window's two sides each stop at the
 * first limb that is not fixed yet, so _split_bound_fixpoint applies them
 * again once the other side has fixed it (item E1). -1 on a conflict, else
 * 1 when a limb bound changed, 0 when none did. */
static int _split_bound_limbs(dvs_ctx_t *ctx, const DvsWideSplit *s,
                              dvs_binop_t sop, const uint64_t *kv) {
    int lo_side = sop == DVS_BIN_GT || sop == DVS_BIN_GTE;
    int eq = sop == DVS_BIN_EQ, changed = 0;
    for (uint32_t i = s->n_limbs; i-- > 0 && sop != DVS_BIN_NEQ; ) {
        uint32_t l = i ? s->first + i - 1 : s->var;
        const Variable *lv = &ctx->vars[l];
        uint64_t ki = kv[i];
        if (i == 0 && sop == DVS_BIN_GT) {
            if (ki == (lv->width >= 64 ? ~(uint64_t)0 : (((uint64_t)1 << lv->width) - 1)))
                return -1;
            ki++;
        } else if (i == 0 && sop == DVS_BIN_LT) {
            if (ki == 0) return -1;
            ki--;
        }
        uint64_t lo0 = (uint64_t)var_lo64(ctx, lv), hi0 = (uint64_t)var_hi64(ctx, lv);
        if ((eq || lo_side) && ctx_tighten_lb64(ctx, l, (int64_t)ki) == PROP_CONFLICT)
            return -1;
        if ((eq || !lo_side) && ctx_tighten_ub64(ctx, l, (int64_t)ki) == PROP_CONFLICT)
            return -1;
        if ((uint64_t)var_lo64(ctx, lv) != lo0 || (uint64_t)var_hi64(ctx, lv) != hi0)
            changed = 1;
        if (!eq && !((uint64_t)var_lo64(ctx, lv) == kv[i]
                     && (uint64_t)var_hi64(ctx, lv) == kv[i]))
            break;
    }
    return changed;
}

/* 1 with kv[] set when every limb of split ys is fixed (the frontend
 * declares a wide constant as a variable), else 0. */
static int _split_fixed_value(const dvs_ctx_t *ctx, const DvsWideSplit *ys, uint64_t *kv) {
    for (uint32_t i = 0; i < ys->n_limbs; i++) {
        const Variable *lv = &ctx->vars[i ? ys->first + i - 1 : ys->var];
        if (var_lo64(ctx, lv) != var_hi64(ctx, lv)) return 0;
        kv[i] = (uint64_t)var_lo64(ctx, lv);
    }
    return 1;
}

/* Item E1: re-apply the limb bounds of every top-level `v OP K` on a split
 * v, K constant or a split var with every limb fixed (conjuncts of a top-level `and` included, as _compile_constraint splits
 * them) until none changes (see _split_bound_limbs). -1 on a conflict or
 * out of memory (then the compile fails: the caller's -2 means unsat, so
 * memory failure must not reach it). */
static int _split_bound_fixpoint(dvs_ctx_t *ctx, dvs_problem_t *sp) {
    uint32_t cap = 64, n;
    dvs_expr_t *stk = (dvs_expr_t *)malloc(cap * sizeof *stk);
    if (!stk) return 0;   /* best effort: the guards still hold */
    int rc = 0;
    for (int pass = 0, changed = 1; changed && pass < 64 && !rc; pass++) {
        changed = 0;
        for (dvs_expr_t cref = sp->constraints_head; cref != EXPR_NULL && !rc; ) {
            const ConstraintSpec *cs = (const ConstraintSpec *)dvs_pool_ptr(&sp->pool, cref);
            cref = cs->next;
            stk[0] = cs->root;
            n = 1;
            while (n && !rc) {
                dvs_expr_t r = stk[--n];
                const ExprKind *ck = (const ExprKind *)dvs_pool_ptr(&sp->pool, r);
                if (ck && *ck == EXPR_BINARY && ((const ExprBinary *)ck)->op == DVS_BIN_AND) {
                    if (n + 2 > cap) {
                        dvs_expr_t *ns = (dvs_expr_t *)realloc(stk, 2 * cap * sizeof *stk);
                        if (!ns) { n = 0; break; }   /* best effort */
                        stk = ns;
                        cap *= 2;
                    }
                    stk[n++] = ((const ExprBinary *)ck)->rhs;
                    stk[n++] = ((const ExprBinary *)ck)->lhs;
                    continue;
                }
                uint64_t kv[DVS_SPLIT_K_MAX];
                dvs_binop_t sop;
                DvsCatScan ks = { .ctx = ctx };
                uint32_t v, y;
                if (!_split_cmp_match(&ks, sp, r, &v, &y, &sop, kv)) continue;
                const DvsWideSplit *ys = y == UINT32_MAX ? NULL : _wide_split_of(ctx, y);
                if (y == UINT32_MAX || (ys && _split_fixed_value(ctx, ys, kv))) {
                    int b = _split_bound_limbs(ctx, _wide_split_of(ctx, v), sop, kv);
                    if (b < 0) rc = -1;
                    else changed |= b;
                }
            }
        }
    }
    free(stk);
    return rc;
}

/* Item E2: 1 when the top-level constraint `root` (through `and`) holds a
 * compare of two split vars, the right one with limbs not all fixed. The
 * compile walk defers such constraints until after _split_bound_fixpoint.
 * The answer must not change between the walk's two passes for constraints
 * compiled in pass 0, so only declared split vars count (their limbs are
 * fixed by bounds, never by compiling the deferred constraint itself). */
static DVS_NOINLINE int _split_defer_leaf(dvs_ctx_t *ctx, dvs_problem_t *sp,
                                          dvs_expr_t r) {
    uint64_t kv[DVS_SPLIT_K_MAX];
    dvs_binop_t sop;
    DvsCatScan ks = { .ctx = ctx };
    uint32_t v, y;
    if (!_split_cmp_match(&ks, sp, r, &v, &y, &sop, kv) || y == UINT32_MAX
            || y >= ctx->n_decl_vars || ctx->vars[y].flags & VAR_AUX)
        return 0;
    const DvsWideSplit *ys = _wide_split_of(ctx, y);
    return ys && !_split_fixed_value(ctx, ys, kv);
}

static int _split_defer(dvs_ctx_t *ctx, dvs_problem_t *sp, dvs_expr_t r, int depth) {
    const ExprKind *ck = (const ExprKind *)dvs_pool_ptr(&sp->pool, r);
    if (!ck) return 0;
    if (*ck == EXPR_BINARY && ((const ExprBinary *)ck)->op == DVS_BIN_AND) {
        if (depth > 4096 || dvs_stack_low(&ctx->stack_guard)) return 0;
        return _split_defer(ctx, sp, ((const ExprBinary *)ck)->lhs, depth + 1)
            || _split_defer(ctx, sp, ((const ExprBinary *)ck)->rhs, depth + 1);
    }
    return _split_defer_leaf(ctx, sp, r);
}

/* `r` is a split variable. Its id is also its low limb's, so only the _split_*
 * paths may read it. */
static int _is_split_var(const dvs_ctx_t *ctx, dvs_problem_t *sp, dvs_expr_t r) {
    uint32_t id;
    return ctx->n_wide_split && _is_var(sp, r, &id) && _wide_split_of(ctx, id) != NULL;
}

/* Item D3: `v OP K` / `v OP y` (_split_cmp_match, v split) inside a
 * boolean expression (`c => v == K`): its guard over the limbs. 1 with
 * *g set (EXPR_NULL: out of room), 0 when `ref` is not such a compare. */
static int _split_cmp_bool(dvs_ctx_t *ctx, dvs_problem_t *sp, dvs_expr_t ref,
                           uint32_t *g) {
    uint64_t kv[DVS_SPLIT_K_MAX];
    dvs_binop_t sop;
    DvsCatScan ks = { .ctx = ctx };
    uint32_t v, y;
    if (!_split_cmp_match(&ks, sp, ref, &v, &y, &sop, kv)) return 0;
    const DvsWideSplit *ys = y == UINT32_MAX ? NULL : _wide_split_of(ctx, y);
    *g = (y != UINT32_MAX && !ys) ? EXPR_NULL
       : _split_cmp_guard(ctx, _wide_split_of(ctx, v), ys, sop, kv);
    return 1;
}

/* r == a[hi:lo], at 64 bits when either needs it. Returns the
 * propagator's id, or EXPR_NULL. */
static uint32_t _add_slice(dvs_ctx_t *ctx, uint32_t r, uint32_t a,
                           uint32_t hi, uint32_t lo) {
    uint32_t id = ctx->n_props;
    uint32_t ref = (_var_needs_wide(ctx, r) || _var_needs_wide(ctx, a))
        ? prop_add_bit_slice_64(ctx, r, a, (uint8_t)hi, (uint8_t)lo, 0)
        : prop_add_bit_slice_32(ctx, r, a, (uint8_t)hi, (uint8_t)lo, 0);
    return ref == EXPR_NULL ? EXPR_NULL : id;
}

/* A new unsigned aux var of w bits (1..64), or EXPR_NULL. */
static uint32_t _new_bits_var(dvs_ctx_t *ctx, uint32_t w) {
    if (!dvs_ctx_room(ctx, 1)) return EXPR_NULL;
    uint32_t id = ctx->n_vars;
    int64_t max_val = (w >= 64) ? (int64_t)UINT64_MAX : (int64_t)((1ULL << w) - 1);
    if (_init_aux_tiered(ctx, &ctx->vars[id], w, VAR_AUX, 0, max_val) != 0)
        return EXPR_NULL;   /* B24 */
    ctx->n_vars = id + 1;
    if (ctx->watcher_heads) ctx->watcher_heads[id] = EXPR_NULL;
    return id;
}

/* Link the select just recorded to each earlier select of the same word that
 * shares bits with it, through a variable t for the shared bits: t is
 * either select's bits there. t is one of the two when the shared bits are
 * all of it. Each select's own propagator meets the word only at its
 * interval, so without the link a select that a wider one fixes is not
 * fixed itself: a wrong `w[15:13]` while `w[15:5] == 0` was refuted only
 * by walking w's bounds over its free bits, 2^16 steps for a 32-bit w
 * (riscv-dv's illegal_instr). The links follow from the selects'
 * definitions, so the solutions are the same. Pairwise, as a word has few
 * distinct selects. Best effort: out of room, the links made so far stand. */
/* slice_memo indexed by var (item E4). Many wide vars split into limbs
 * give thousands of memo entries, and scanning all of them on every select
 * made compile quadratic (many_n256_w256: 62% of the time). Chains keep
 * index order, so lookups find what the scans found, in the same order. */
#define SLICE_IX_W 5u
#define SLICE_IX_MIN 16u     /* below this many entries, scan */

static uint32_t *_slice_ix_slot(dvs_ctx_t *ctx, uint32_t var, int add) {
    uint32_t mask = ctx->slice_ix_cap - 1u;
    for (uint32_t h = (var * 2654435761u) & mask;; h = (h + 1u) & mask) {
        uint32_t *e = &ctx->slice_ix[h * SLICE_IX_W];
        if (e[0] == var) return e;
        if (e[0] == EXPR_NULL) {
            if (!add) return NULL;
            e[0] = var; e[1] = e[2] = e[3] = e[4] = EXPR_NULL;
            ctx->slice_ix_keys++;
            return e;
        }
    }
}

/* Index the memo's new entries. 0 when the index covers the whole memo;
 * -1 (no memory, or too few entries to bother) leaves callers to scan. */
static int _slice_ix_sync(dvs_ctx_t *ctx) {
    uint32_t n = ctx->n_slice_memo;
    if (n < SLICE_IX_MIN && !ctx->slice_ix) return -1;
    if (ctx->slice_ix_n > n) ctx->slice_ix_n = 0;          /* restored */
    if (ctx->slice_ix_n == n && ctx->slice_ix) return 0;
    uint32_t need = 2u * n + 8u;                            /* keys <= 2n */
    if (!ctx->slice_ix || ctx->slice_ix_n == 0
            || 2u * (ctx->slice_ix_keys + 2u * (n - ctx->slice_ix_n)) > ctx->slice_ix_cap) {
        uint32_t cap = ctx->slice_ix_cap ? ctx->slice_ix_cap : 64u;
        while (cap < 2u * need) cap *= 2u;
        if (cap != ctx->slice_ix_cap) {
            uint32_t *t = (uint32_t *)dvs_ctx_resize(ctx, ctx->slice_ix,
                    (size_t)ctx->slice_ix_cap * SLICE_IX_W * sizeof(uint32_t),
                    (size_t)cap * SLICE_IX_W * sizeof(uint32_t));
            if (!t) return -1;
            ctx->slice_ix = t; ctx->slice_ix_cap = cap;
        }
        memset(ctx->slice_ix, 0xff, (size_t)cap * SLICE_IX_W * sizeof(uint32_t));
        ctx->slice_ix_keys = 0; ctx->slice_ix_n = 0;
    }
    for (uint32_t i = ctx->slice_ix_n; i < n; i++) {
        DvsSliceMemo *m = &ctx->slice_memo[i];
        m->snext = m->rnext = EXPR_NULL;
        uint32_t *e = _slice_ix_slot(ctx, m->src, 1);
        if (e[1] == EXPR_NULL) e[1] = i; else ctx->slice_memo[e[2]].snext = i;
        e[2] = i;
        e = _slice_ix_slot(ctx, m->r, 1);
        if (e[3] == EXPR_NULL) e[3] = i; else ctx->slice_memo[e[4]].rnext = i;
        e[4] = i;
    }
    ctx->slice_ix_n = n;
    return 0;
}

/* First memo entry with this src (s) or r (!s), EXPR_NULL if none; or
 * SLICE_IX_SCAN when there is no index. */
#define SLICE_IX_SCAN (EXPR_NULL - 1u)
static uint32_t _slice_ix_first(dvs_ctx_t *ctx, uint32_t var, int s) {
    if (_slice_ix_sync(ctx) != 0) return SLICE_IX_SCAN;
    const uint32_t *e = _slice_ix_slot(ctx, var, 0);
    return e ? e[s ? 1 : 3] : EXPR_NULL;
}

static void _link_slices(dvs_ctx_t *ctx) {
    const DvsSliceMemo m = ctx->slice_memo[ctx->n_slice_memo - 1];
    uint32_t i0 = _slice_ix_first(ctx, m.src, 1);
    int ix = i0 != SLICE_IX_SCAN;
    for (uint32_t i = ix ? i0 : 0;
         ix ? i != EXPR_NULL && i + 1 < ctx->n_slice_memo : i + 1 < ctx->n_slice_memo;
         i = ix ? ctx->slice_memo[i].snext : i + 1) {
        const DvsSliceMemo o = ctx->slice_memo[i];
        uint32_t oh = o.hi < m.hi ? o.hi : m.hi, ol = o.lo > m.lo ? o.lo : m.lo;
        if (o.src != m.src || o.r == m.r || oh < ol) continue;
        uint32_t t = (oh == m.hi && ol == m.lo) ? m.r
                   : (oh == o.hi && ol == o.lo) ? o.r
                   : _new_bits_var(ctx, oh - ol + 1);
        if (t == EXPR_NULL) return;
        if (t != m.r) _add_slice(ctx, t, m.r, oh - m.lo, ol - m.lo);
        if (t != o.r) _add_slice(ctx, t, o.r, oh - o.lo, ol - o.lo);
    }
}

/* The variable for bits [hi:lo] (hi < 64) of src's value: the one an earlier
 * select of the same bits has, else a new one, recorded and linked to the
 * word's other selects (DvsSliceMemo). Given r, r becomes the select (a
 * top-level `r == src[hi:lo]`; r unsigned and as wide as the select). A
 * select of a select is a select of the word, x[15:5][10:8] is x[15:13],
 * within the inner select's bits (above them it reads zeros). */
static uint32_t _slice_var(dvs_ctx_t *ctx, uint32_t src, uint32_t hi,
                           uint32_t lo, uint32_t r) {
    uint32_t i0 = _slice_ix_first(ctx, src, 0);
    int ix = i0 != SLICE_IX_SCAN;
    for (uint32_t i = ix ? i0 : 0; ix ? i != EXPR_NULL : i < ctx->n_slice_memo;
         i = ix ? ctx->slice_memo[i].rnext : i + 1) {
        const DvsSliceMemo *m = &ctx->slice_memo[i];
        if (m->r == src && hi <= (uint32_t)(m->hi - m->lo)) {
            src = m->src; hi += m->lo; lo += m->lo;
            break;
        }
    }
    if (r == EXPR_NULL) {
        i0 = _slice_ix_first(ctx, src, 1);
        ix = i0 != SLICE_IX_SCAN;
        for (uint32_t i = ix ? i0 : 0; ix ? i != EXPR_NULL : i < ctx->n_slice_memo;
             i = ix ? ctx->slice_memo[i].snext : i + 1) {
            const DvsSliceMemo *m = &ctx->slice_memo[i];
            if (m->src == src && m->hi == hi && m->lo == lo) return m->r;
        }
        if ((r = _new_bits_var(ctx, hi - lo + 1)) == EXPR_NULL) return EXPR_NULL;
    }
    uint32_t prop = _add_slice(ctx, r, src, hi, lo);
    if (prop == EXPR_NULL) return r;
    if (ctx->n_slice_memo == ctx->slice_memo_cap) {
        uint32_t cap = ctx->slice_memo_cap ? 2 * ctx->slice_memo_cap : 8;
        DvsSliceMemo *m = (DvsSliceMemo *)dvs_ctx_resize(ctx, ctx->slice_memo,
                                                         ctx->slice_memo_cap * sizeof(DvsSliceMemo),
                                                         cap * sizeof(DvsSliceMemo));
        if (!m) return r;   /* best effort, as _note_ext_memo */
        ctx->slice_memo = m;
        ctx->slice_memo_cap = cap;
    }
    ctx->slice_memo[ctx->n_slice_memo++] = (DvsSliceMemo){
        .src = src, .r = r, .prop = prop, .hi = (uint8_t)hi, .lo = (uint8_t)lo };
    _link_slices(ctx);
    return r;
}

/* A part of a concat as an unsigned variable. A signed part is its bits: read
 * it as the unsigned value congruent to it mod 2^w (the zero-addend bv add, as
 * a value-changing cast). */
static uint32_t _part_bits(dvs_ctx_t *ctx, uint32_t id) {
    if (!(ctx->vars[id].flags & VAR_SIGNED)) return id;
    uint32_t w = ctx->vars[id].width;
    uint32_t u = _new_bits_var(ctx, w);
    uint32_t z = _const_guard(ctx, 0);
    if (u == EXPR_NULL || z == EXPR_NULL) return EXPR_NULL;
    prop_add_bvadd_64(ctx, u, id, z, w, 0);
    return u;
}

/* ---- Constant-table lookups as a 1-step reach (bench/mesh_route item 3a) ----
 * `r = T[h]` with every T[i] known (a pinned var or a constant) is a GAC
 * element over a constant table: posted as reach with layers [z, r] (z an
 * aux fixed 0), label h and edges (0, key_i, T[i]). Any table size, one
 * propagator. DVS_TABLE_REACH=0 turns it off. */
static int _table_reach_on(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("DVS_TABLE_REACH");
        on = !(e && e[0] == '0');
    }
    return on;
}

/* `v` has one value in every solution: a pin fact or a fixed domain. */
static int _pinned_value(const dvs_ctx_t *ctx, uint32_t v, int64_t *out) {
    if (v < ctx->pin_n && ctx->pin_has[v]) { *out = ctx->pin_val[v]; return 1; }
    uint32_t r = _resolve(ctx, v);
    if (r < ctx->pin_n && ctx->pin_has[r]) { *out = ctx->pin_val[r]; return 1; }
    /* A fixed domain only in the initial compile (root, hard facts): an
     * incremental add may see bounds a checkpoint or soft later undoes. */
    if (!ctx->p2_on || r >= ctx->n_vars) return 0;
    const Variable *x = &ctx->vars[r];
    if (x->width == 0 || x->width > 63 || VAR_IS_TIER2(x->flags)) return 0;
    int64_t lo = var_lo64(ctx, x), hi = var_hi64(ctx, x);
    if (lo != hi) return 0;
    *out = lo;
    return 1;
}

/* A constant or a pinned var. */
static int _leaf_value(const dvs_ctx_t *ctx, dvs_problem_t *sp, dvs_expr_t e,
                       int64_t *out) {
    uint32_t v;
    if (_is_const(sp, e, out)) return 1;
    if (_is_var(sp, e, &v)) return _pinned_value(ctx, v, out);
    return 0;
}

static int _cmp_i64(const void *a, const void *b) {
    int64_t x = *(const int64_t *)a, y = *(const int64_t *)b;
    return (x > y) - (x < y);
}

/* r = vals[i] when h == keys[i] (keys distinct; h outside them: false).
 * 1 posted, 0 declined. */
static int _table_lookup(dvs_ctx_t *ctx, uint32_t r_id, uint32_t h_id,
                         uint32_t m, const int64_t *keys, const int64_t *vals) {
    if (m == 0 || m > (1u << 22)) return 0;
    if (r_id >= ctx->n_vars || h_id >= ctx->n_vars) return 0;
    if (ctx->vars[r_id].width == 0 || ctx->vars[r_id].width > 63) return 0;
    if (ctx->vars[h_id].width == 0 || ctx->vars[h_id].width > 63) return 0;
    size_t sz = (size_t)(m + 1) * sizeof(int64_t) + 2u * (size_t)m * sizeof(uint32_t);
    int64_t *st = (int64_t *)DVS_ALLOC(ctx->alloc, sz);
    if (!st) return 0;
    uint32_t *from = (uint32_t *)(st + m + 1), *to = from + m;
    st[0] = 0;
    memcpy(st + 1, vals, (size_t)m * sizeof(int64_t));
    qsort(st, (size_t)m + 1, sizeof(int64_t), _cmp_i64);
    uint32_t N = 0;
    for (uint32_t i = 0; i <= m; i++)
        if (N == 0 || st[N - 1] != st[i]) st[N++] = st[i];
    const int64_t *z0 = (const int64_t *)bsearch(&(int64_t){0}, st, N,
                                                 sizeof(int64_t), _cmp_i64);
    for (uint32_t i = 0; i < m; i++) {
        const int64_t *p = (const int64_t *)bsearch(&vals[i], st, N,
                                                    sizeof(int64_t), _cmp_i64);
        from[i] = (uint32_t)(z0 - st);
        to[i] = (uint32_t)(p - st);
    }
    int rc = 0;
    if (dvs_ctx_room(ctx, 1)) {
        uint32_t z = ctx->n_vars;
        _init_tier0(&ctx->vars[z], 1, VAR_AUX, 0, 0);
        ctx->n_vars = z + 1;
        if (ctx->watcher_heads) ctx->watcher_heads[z] = EXPR_NULL;
        uint32_t layers[2] = { z, r_id };
        rc = dvs_reach_post(ctx, 2, 1, layers, &h_id, N, st, m, from, keys, to, 1)
             == 0 ? 1 : 0;
    }
    DVS_RELEASE(ctx->alloc, st, sz);
    return rc;
}

/* `result = base[index]` with every element pinned. 1 posted, 0 declined. */
static int _select_table(dvs_ctx_t *ctx, uint32_t r_id, uint32_t idx_id,
                         uint32_t base, uint32_t n) {
    if (!_table_reach_on() || n > (1u << 22)) return 0;
    size_t sz = 2u * (size_t)n * sizeof(int64_t);
    int64_t *keys = (int64_t *)DVS_ALLOC(ctx->alloc, sz);
    if (!keys) return 0;
    int64_t *vals = keys + n;
    int rc = 0;
    uint32_t i = 0;
    for (; i < n; i++) {
        if (base + i >= ctx->n_vars || !_pinned_value(ctx, base + i, &vals[i])) break;
        keys[i] = i;
    }
    if (i == n) rc = _table_lookup(ctx, r_id, idx_id, n, keys, vals);
    DVS_RELEASE(ctx->alloc, keys, sz);
    return rc;
}

/* A table with more rows than this must have at least one row in
 * _ITE_SPARSE set by an arm. Each row costs compile time, and more on every
 * propagation; a sparse table says little that the plain ITE does not. */
#define _ITE_ROWS_FREE 1024u
#define _ITE_SPARSE    16u

/* Apply every hard top-level `v op c` (an order against a constant) now. The
 * walk goes newest constraint first, so a bound written before the lookups it
 * limits is not in the domains yet when _ite_table sizes a table. The walk
 * applies each again, which changes nothing, and reports any conflict.
 * Unsigned vars and non-negative constants only: their order needs no
 * context. Once per compile, and only when a table looks large. */
static void _early_bounds(dvs_ctx_t *ctx, dvs_problem_t *sp) {
    if (ctx->early_bounds || !ctx->p2_on) return;
    ctx->early_bounds = 1;
    for (dvs_expr_t c = sp->constraints_head; c != EXPR_NULL; ) {
        const ConstraintSpec *cs = (const ConstraintSpec *)dvs_pool_ptr(&sp->pool, c);
        c = cs->next;
        const ExprBinary *b = (const ExprBinary *)dvs_pool_ptr(&sp->pool, cs->root);
        if (b->kind != EXPR_BINARY) continue;
        if (b->op != DVS_BIN_LT && b->op != DVS_BIN_LTE &&
            b->op != DVS_BIN_GT && b->op != DVS_BIN_GTE) continue;
        uint32_t v; int64_t k; int flip = 0;
        if (!(_is_var(sp, b->lhs, &v) && _is_const(sp, b->rhs, &k))) {
            if (!(_is_const(sp, b->lhs, &k) && _is_var(sp, b->rhs, &v))) continue;
            flip = 1;
        }
        v = _resolve(ctx, v);
        if (k < 0 || v >= ctx->n_vars) continue;
        const Variable *x = &ctx->vars[v];
        if (x->width == 0 || x->width > 63 || VAR_IS_TIER2(x->flags) ||
            (x->flags & VAR_SIGNED)) continue;
        if (_compile_var_const_cmp(ctx, b->op, v, k, flip) < 0) return;
    }
}

/* `ite(h == k0, x0, ite(h == k1, x1, ... xd))` over one var h, each x a
 * constant or pinned var: a fresh var r = the table over h's whole domain
 * (keys absent from the chain take xd). EXPR_NULL when it does not fit, or
 * the domain is large and few of its values have an arm. */
static uint32_t _ite_table(dvs_ctx_t *ctx, dvs_problem_t *sp, dvs_expr_t ref,
                           uint32_t width) {
    if (!_table_reach_on()) return EXPR_NULL;
    uint32_t h = UINT32_MAX, depth = 0;
    dvs_expr_t cur = ref;
    /* Pass 1: shape, h and its domain. */
    while (*(ExprKind *)dvs_pool_ptr(&sp->pool, cur) == EXPR_ITE) {
        const ExprITE *ite = (const ExprITE *)dvs_pool_ptr(&sp->pool, cur);
        if (*(ExprKind *)dvs_pool_ptr(&sp->pool, ite->cond) != EXPR_BINARY) return EXPR_NULL;
        const ExprBinary *c = (const ExprBinary *)dvs_pool_ptr(&sp->pool, ite->cond);
        uint32_t hv; int64_t kv, xv;
        if (c->op != DVS_BIN_EQ) return EXPR_NULL;
        if (!((_is_var(sp, c->lhs, &hv) && _is_const(sp, c->rhs, &kv)) ||
              (_is_const(sp, c->lhs, &kv) && _is_var(sp, c->rhs, &hv))))
            return EXPR_NULL;
        hv = _resolve(ctx, hv);
        if (h == UINT32_MAX) h = hv;
        else if (hv != h) return EXPR_NULL;
        if (!_leaf_value(ctx, sp, ite->then_e, &xv)) return EXPR_NULL;
        depth++;
        cur = ite->else_e;
    }
    int64_t dv;
    if (depth < 4 || !_leaf_value(ctx, sp, cur, &dv)) return EXPR_NULL;
    const Variable *hx = &ctx->vars[h];
    if (hx->width == 0 || hx->width > 63 || VAR_IS_TIER2(hx->flags)) return EXPR_NULL;
    int64_t lo = var_lo64(ctx, hx), hi = var_hi64(ctx, hx);
    if (hi >= lo && (uint64_t)(hi - lo) >= _ITE_ROWS_FREE) {
        _early_bounds(ctx, sp);
        lo = var_lo64(ctx, hx); hi = var_hi64(ctx, hx);
    }
    if (hi < lo || (uint64_t)(hi - lo) >= (1u << 16)) return EXPR_NULL;
    uint32_t m = (uint32_t)(hi - lo) + 1;
    if (m > _ITE_ROWS_FREE && m / _ITE_SPARSE > depth) return EXPR_NULL;
    size_t sz = 2u * (size_t)m * sizeof(int64_t);
    int64_t *keys = (int64_t *)DVS_ALLOC(ctx->alloc, sz);
    if (!keys) return EXPR_NULL;
    int64_t *vals = keys + m;
    uint8_t *seen = (uint8_t *)DVS_ALLOC(ctx->alloc, m);
    if (!seen) { DVS_RELEASE(ctx->alloc, keys, sz); return EXPR_NULL; }
    memset(seen, 0, m);
    for (uint32_t i = 0; i < m; i++) { keys[i] = lo + (int64_t)i; vals[i] = dv; }
    /* Pass 2: the first matching arm wins. */
    for (cur = ref; *(ExprKind *)dvs_pool_ptr(&sp->pool, cur) == EXPR_ITE; ) {
        const ExprITE *ite = (const ExprITE *)dvs_pool_ptr(&sp->pool, cur);
        const ExprBinary *c = (const ExprBinary *)dvs_pool_ptr(&sp->pool, ite->cond);
        uint32_t hv; int64_t kv, xv;
        if (!(_is_var(sp, c->lhs, &hv) && _is_const(sp, c->rhs, &kv)))
            _is_const(sp, c->lhs, &kv);
        _leaf_value(ctx, sp, ite->then_e, &xv);
        if (kv >= lo && kv <= hi && !seen[kv - lo]) {
            seen[kv - lo] = 1;
            vals[kv - lo] = xv;
        }
        cur = ite->else_e;
    }
    DVS_RELEASE(ctx->alloc, seen, m);
    uint32_t w = width ? width : 32;
    int64_t vmin = INT64_MAX, vmax = 0;
    int ok = w <= 63;
    for (uint32_t i = 0; ok && i < m; i++) {
        if (vals[i] < 0 || (w < 63 && vals[i] >= ((int64_t)1 << w))) ok = 0;
        if (vals[i] < vmin) vmin = vals[i];
        if (vals[i] > vmax) vmax = vals[i];
    }
    uint32_t r = EXPR_NULL;
    if (ok && dvs_ctx_room(ctx, 1)) {
        r = ctx->n_vars;
        if (_init_aux_tiered(ctx, &ctx->vars[r], w, VAR_AUX, vmin, vmax) != 0) {
            r = EXPR_NULL;
        } else {
            ctx->n_vars = r + 1;
            if (ctx->watcher_heads) ctx->watcher_heads[r] = EXPR_NULL;
            if (_table_lookup(ctx, r, h, m, keys, vals) != 1) r = EXPR_NULL;
        }
    }
    DVS_RELEASE(ctx->alloc, keys, sz);
    return r;
}

/* `e` is a var or a constant, maybe extended or sliced. */
static int _is_plain_leaf(dvs_problem_t *sp, dvs_expr_t e) {
    while (e != EXPR_NULL) {
        const void *p = dvs_pool_ptr(&sp->pool, e);
        switch (*(const ExprKind *)p) {
        case EXPR_VAR: case EXPR_CONST: return 1;
        case EXPR_EXTEND: case EXPR_SV_CAST: e = ((const ExprExtend *)p)->operand; break;
        case EXPR_EXTRACT: e = ((const ExprExtract *)p)->operand; break;
        default: return 0;
        }
    }
    return 0;
}

/* Cheap exits for the two chain passes, before they allocate anything (a
 * whole compile and solve of a tiny problem takes ~5 us). Both only say no
 * when the pass could not post.
 * or_only: at least `k` hard top-level constraints are an OR. Else: at least
 * `k` are something other than a plain comparison of two leaves, or there is
 * an array select (which makes a comparison of its result a factor too). */
static int _has_clauses(dvs_problem_t *sp, uint32_t k, int or_only) {
    for (dvs_expr_t c = sp->constraints_head; k && c != EXPR_NULL; ) {
        const ConstraintSpec *cs = (const ConstraintSpec *)dvs_pool_ptr(&sp->pool, c);
        c = cs->next;
        const ExprBinary *b = (const ExprBinary *)dvs_pool_ptr(&sp->pool, cs->root);
        int is_or = b->kind == EXPR_BINARY && b->op == DVS_BIN_OR;
        if (or_only) { k -= (uint32_t)is_or; continue; }
        if (b->kind == EXPR_ARRAY_SELECT) return 1;
        if (is_or || b->kind != EXPR_BINARY || !_is_plain_leaf(sp, b->lhs) ||
            !_is_plain_leaf(sp, b->rhs)) k--;
    }
    return k == 0;
}

/* Pin facts for the walk: pin_has[v] for each hard top-level `v == c`. */
static void _pin_facts(dvs_ctx_t *ctx, dvs_problem_t *sp) {
    ctx->early_bounds = 0;
    dvs_pin_facts_free(ctx);
    uint32_t n = ctx->n_vars;
    if (!_table_reach_on() || n == 0) return;
    ctx->pin_val = (int64_t *)DVS_ALLOC(ctx->alloc, (size_t)n * sizeof(int64_t));
    ctx->pin_has = (uint8_t *)DVS_ALLOC(ctx->alloc, n);
    ctx->pin_n = n;
    if (!ctx->pin_val || !ctx->pin_has) { dvs_pin_facts_free(ctx); return; }
    memset(ctx->pin_has, 0, n);
    for (dvs_expr_t c = sp->constraints_head; c != EXPR_NULL; ) {
        const ConstraintSpec *cs = (const ConstraintSpec *)dvs_pool_ptr(&sp->pool, c);
        c = cs->next;
        if (*(ExprKind *)dvs_pool_ptr(&sp->pool, cs->root) != EXPR_BINARY) continue;
        const ExprBinary *b = (const ExprBinary *)dvs_pool_ptr(&sp->pool, cs->root);
        uint32_t id; int64_t cv;
        if (b->op != DVS_BIN_EQ) continue;
        if (!((_is_var(sp, b->lhs, &id) && _is_const(sp, b->rhs, &cv)) ||
              (_is_const(sp, b->lhs, &cv) && _is_var(sp, b->rhs, &id))))
            continue;
        id = _resolve(ctx, id);
        if (id < n && !ctx->pin_has[id]) {
            ctx->pin_has[id] = 1;
            ctx->pin_val[id] = cv;
        }
    }
}

/* ---- Chains of table lookups as a redundant reach (bench/mesh_route 3b) ----
 * A path written over pinned tables src[], dst[] (and optionally prt[]), hop
 * vars h_0..h_{L-1} and a padding key K, as hard top-level constraints:
 *   S  src[h0] == s
 *   P  h != K -> prt[h] == part                       (every hop, optional)
 *   N  h == K -> h1 == K
 *   X  dst[h] == e -> h1 == K
 *   C  (h != K && dst[h] != e) -> src[h1] == dst[h]
 * (`a -> b` written `!a || b`; s, e, part constants or pinned vars; a lookup
 * is an array select's result var or an ITE chain ite(h==i, T[i], ..T[n-1]).)
 * Every solution of these walks an automaton over node values: from START
 * take any a with src[a]==s, from a node v != e any a with src[a]==v, the
 * state after a being dst[a] (BOT for a == K); from e and BOT only K. A
 * redundant reach over it (originals stay compiled) gives the search the
 * whole path at once. DVS_TABLE_REACH=0 turns it off. */
typedef struct { uint32_t base, n, h; } _TLook;

typedef struct {
    uint8_t has_c, has_n, has_x, has_p, is_next;
    uint32_t nxt, srcb, dstb, prtb, n;     /* from C (nxt: h1) */
    int64_t K, e, part, kn, kx, kp, e_x;
    uint32_t dstb_x, n_x, nxt_n, nxt_x;
} _THop;

typedef struct {
    dvs_ctx_t *ctx; dvs_problem_t *sp;
    uint32_t nv;
    _TLook *sel;     /* by result var: a top-level array select (n == 0: none) */
} _TChain;

static const void *_tc_node(_TChain *t, dvs_expr_t e, ExprKind k) {
    if (e == EXPR_NULL) return NULL;
    if (*(ExprKind *)dvs_pool_ptr(&t->sp->pool, e) != k) return NULL;
    return dvs_pool_ptr(&t->sp->pool, e);
}

/* `e` is a var compared with a constant: op EQ or NEQ (NOT folded in). */
static int _tc_cmp(_TChain *t, dvs_expr_t e, int want_eq, uint32_t *h, int64_t *k) {
    const ExprUnary *u;
    while ((u = (const ExprUnary *)_tc_node(t, e, EXPR_UNARY))) {   /* NOTs: a loop */
        if (u->op != DVS_UN_NOT) return 0;
        e = u->operand; want_eq = !want_eq;
    }
    const ExprBinary *b = (const ExprBinary *)_tc_node(t, e, EXPR_BINARY);
    if (!b || b->op != (want_eq ? DVS_BIN_EQ : DVS_BIN_NEQ)) return 0;
    if (!((_is_var(t->sp, b->lhs, h) && _is_const(t->sp, b->rhs, k)) ||
          (_is_const(t->sp, b->lhs, k) && _is_var(t->sp, b->rhs, h))))
        return 0;
    *h = _resolve(t->ctx, *h);
    return 1;
}

/* `e` is a table lookup T[h]: a select result var or an ITE chain. */
static int _tc_look(_TChain *t, dvs_expr_t e, _TLook *out) {
    uint32_t r;
    if (_is_var(t->sp, e, &r)) {
        r = _resolve(t->ctx, r);
        if (r >= t->nv || t->sel[r].n == 0) return 0;
        *out = t->sel[r];
        return 1;
    }
    uint32_t h = UINT32_MAX, base = 0, d = 0;
    dvs_expr_t cur = e;
    const ExprITE *ite;
    while ((ite = (const ExprITE *)_tc_node(t, cur, EXPR_ITE)) != NULL) {
        uint32_t hv, xv; int64_t k;
        if (!_tc_cmp(t, ite->cond, 1, &hv, &k) || !_is_var(t->sp, ite->then_e, &xv))
            return 0;
        if (k != (int64_t)d) return 0;           /* keys 0, 1, 2, ... in order */
        if (d == 0) { h = hv; base = xv; }
        else if (hv != h || xv != base + d) return 0;
        d++;
        cur = ite->else_e;
    }
    uint32_t xd;
    if (d < 4 || !_is_var(t->sp, cur, &xd) || xd != base + d) return 0;
    out->base = base; out->n = d + 1; out->h = h;
    return 1;
}

/* `x == y` with x a lookup and y a known value (either order). */
static int _tc_look_eq_val(_TChain *t, dvs_expr_t e, int want_eq, _TLook *lk, int64_t *v) {
    const ExprUnary *u;
    while ((u = (const ExprUnary *)_tc_node(t, e, EXPR_UNARY))) {   /* NOTs: a loop */
        if (u->op != DVS_UN_NOT) return 0;
        e = u->operand; want_eq = !want_eq;
    }
    const ExprBinary *b = (const ExprBinary *)_tc_node(t, e, EXPR_BINARY);
    if (!b || b->op != (want_eq ? DVS_BIN_EQ : DVS_BIN_NEQ)) return 0;
    return (_tc_look(t, b->lhs, lk) && _leaf_value(t->ctx, t->sp, b->rhs, v)) ||
           (_tc_look(t, b->rhs, lk) && _leaf_value(t->ctx, t->sp, b->lhs, v));
}

/* Match one hard top-level constraint against S/P/N/X/C. */
static void _tc_match(_TChain *t, dvs_expr_t root, _THop *hp, uint8_t *has_s,
                      int64_t *sv, uint32_t *s_srcb, uint32_t *s_n) {
    _TLook lk; int64_t v;
    if (_tc_look_eq_val(t, root, 1, &lk, &v)) {              /* S */
        if (lk.h < t->nv && !has_s[lk.h]) {
            has_s[lk.h] = 1; sv[lk.h] = v; s_srcb[lk.h] = lk.base; s_n[lk.h] = lk.n;
        }
        return;
    }
    /* A clause: the builder pushes NOT inward, so `!(a && b) || c` comes as
     * a flat OR of literals. */
    dvs_expr_t lit[4];
    uint32_t nl = 0;
    dvs_expr_t stk[8]; uint32_t ns = 0;
    stk[ns++] = root;
    while (ns) {
        dvs_expr_t e = stk[--ns];
        const ExprBinary *o = (const ExprBinary *)_tc_node(t, e, EXPR_BINARY);
        if (o && o->op == DVS_BIN_OR) {
            if (ns + 2 > 8) return;
            stk[ns++] = o->rhs; stk[ns++] = o->lhs;
        } else {
            if (nl == 4) return;
            lit[nl++] = e;
        }
    }
    uint32_t h, h1; int64_t k, k1;
    if (nl == 2) {
        for (int sw = 0; sw < 2; sw++) {
            dvs_expr_t a = lit[sw], b = lit[!sw];
            /* N: h != K || h1 == K */
            if (_tc_cmp(t, a, 0, &h, &k) && _tc_cmp(t, b, 1, &h1, &k1) && k == k1 &&
                h < t->nv && h1 < t->nv && h != h1 && t->sel[h].n == 0 &&
                t->sel[h1].n == 0) {
                if (!hp[h].has_n) { hp[h].has_n = 1; hp[h].nxt_n = h1; hp[h].kn = k; }
                return;
            }
            /* P: h == K || prt[h] == part */
            if (_tc_cmp(t, a, 1, &h, &k) && _tc_look_eq_val(t, b, 1, &lk, &v) &&
                lk.h == h && h < t->nv) {
                if (!hp[h].has_p) {
                    hp[h].has_p = 1; hp[h].prtb = lk.base; hp[h].part = v; hp[h].kp = k;
                }
                return;
            }
            /* X: dst[h] != e || h1 == K */
            if (_tc_look_eq_val(t, a, 0, &lk, &v) && _tc_cmp(t, b, 1, &h1, &k1) &&
                lk.h < t->nv && h1 < t->nv && t->sel[h1].n == 0) {
                h = lk.h;
                if (!hp[h].has_x) {
                    hp[h].has_x = 1; hp[h].dstb_x = lk.base; hp[h].n_x = lk.n;
                    hp[h].e_x = v; hp[h].kx = k1; hp[h].nxt_x = h1;
                }
                return;
            }
        }
        return;
    }
    if (nl != 3) return;
    /* C: h == K || dst[h] == e || src[h1] == dst[h] */
    static const uint8_t perm[6][3] = {{0,1,2},{0,2,1},{1,0,2},{1,2,0},{2,0,1},{2,1,0}};
    for (int pi = 0; pi < 6; pi++) {
        _TLook ld, l1, l2;
        if (!_tc_cmp(t, lit[perm[pi][0]], 1, &h, &k) || h >= t->nv) continue;
        if (!_tc_look_eq_val(t, lit[perm[pi][1]], 1, &ld, &v) || ld.h != h) continue;
        const ExprBinary *eq = (const ExprBinary *)_tc_node(t, lit[perm[pi][2]], EXPR_BINARY);
        if (!eq || eq->op != DVS_BIN_EQ) continue;
        if (!_tc_look(t, eq->lhs, &l1) || !_tc_look(t, eq->rhs, &l2)) continue;
        _TLook *ls = l1.h == h ? &l2 : &l1, *lt = l1.h == h ? &l1 : &l2;
        if (lt->h != h || lt->base != ld.base || ls->h == h || ls->h >= t->nv) continue;
        if (!hp[h].has_c) {
            _THop *x = &hp[h];
            x->has_c = ls->n == ld.n; x->K = k; x->e = v;
            x->dstb = ld.base; x->srcb = ls->base; x->n = ld.n; x->nxt = ls->h;
        }
        return;
    }
}

/* Post the automaton reach for hops hs[0..L-1]. 1 posted, 0 not. */
static int _tc_post(_TChain *t, const uint32_t *hs, uint32_t L, int64_t s,
                    const _THop *h0, int use_p) {
    dvs_ctx_t *ctx = t->ctx;
    uint32_t n = h0->n;
    int64_t K = h0->K, e = h0->e;
    if (n == 0 || n > (1u << 16) || K < 0 || K >= (int64_t)n) return 0;
    for (uint32_t i = 0; i < L; i++) {
        const Variable *x = &ctx->vars[hs[i]];
        if (x->width == 0 || x->width > 63 || VAR_IS_TIER2(x->flags)) return 0;
        if (var_lo64(ctx, x) < 0 || var_hi64(ctx, x) >= (int64_t)n) return 0;
    }
    int rc = 0;
    int64_t *Ts = (int64_t *)calloc(3u * n + n + 3, sizeof(int64_t));
    uint32_t *ef = (uint32_t *)calloc(2u * ((size_t)n * (n + 2) + 4), sizeof(uint32_t));
    int64_t *el = (int64_t *)calloc((size_t)n * (n + 2) + 4, sizeof(int64_t));
    if (!Ts || !ef || !el) goto out;
    int64_t *Td = Ts + n, *Tp = Td + n, *st = Tp + n;
    for (uint32_t a = 0; a < n; a++) {
        if (!_pinned_value(ctx, h0->srcb + a, &Ts[a]) ||
            !_pinned_value(ctx, h0->dstb + a, &Td[a])) goto out;
        if (use_p && !_pinned_value(ctx, h0->prtb + a, &Tp[a])) goto out;
        if (Ts[a] < 0 || Td[a] < 0 || Ts[a] > ((int64_t)1 << 40) || Td[a] > ((int64_t)1 << 40))
            goto out;
    }
    if (s < 0 || e < 0 || s > ((int64_t)1 << 40) || e > ((int64_t)1 << 40)) goto out;
    /* States: dst values, e, BOT, START. */
    uint32_t N = 0;
    int64_t mx = e > s ? e : s;
    for (uint32_t a = 0; a < n; a++) {
        if ((int64_t)a == K) continue;
        st[N++] = Td[a];
        if (Td[a] > mx) mx = Td[a];
    }
    for (uint32_t a = 0; a < n; a++) if (Ts[a] > mx) mx = Ts[a];
    int64_t BOT = mx + 1, START = mx + 2;
    st[N++] = e; st[N++] = BOT; st[N++] = START;
    qsort(st, N, sizeof(int64_t), _cmp_i64);
    uint32_t M = 0;
    for (uint32_t i = 0; i < N; i++) if (M == 0 || st[M - 1] != st[i]) st[M++] = st[i];
    N = M;
    uint32_t *et = ef + ((size_t)n * (n + 2) + 4), E = 0;
#define _TC_IX(val) ((uint32_t)((const int64_t *)bsearch(&(int64_t){(val)}, st, N, \
                     sizeof(int64_t), _cmp_i64) - st))
    for (uint32_t si = 0; si < N; si++) {
        int64_t v = st[si];
        if (v == BOT || v == e) {
            ef[E] = si; el[E] = K; et[E] = _TC_IX(BOT); E++;
            continue;
        }
        int64_t want = v == START ? s : v;
        for (uint32_t a = 0; a < n; a++) {
            if (Ts[a] != want) continue;
            if (use_p && (int64_t)a != K && Tp[a] != h0->part) continue;
            ef[E] = si; el[E] = a;
            et[E] = (int64_t)a == K ? _TC_IX(BOT) : _TC_IX(Td[a]);
            E++;
        }
    }
#undef _TC_IX
    int64_t last;
    int end_bot = _pinned_value(ctx, hs[L - 1], &last) && last == K;
    uint32_t w = 1;
    while (w < 62 && ((int64_t)1 << w) <= START) w++;
    if (!dvs_ctx_room(ctx, L + 1)) goto out;
    uint32_t *lay = (uint32_t *)calloc(L + 1, sizeof(uint32_t));
    if (!lay) goto out;
    for (uint32_t i = 0; i <= L; i++) {
        uint32_t z = ctx->n_vars;
        int64_t lo = st[0], hi = st[N - 1];
        if (i == 0) lo = hi = START;
        else if (i == L && end_bot) lo = hi = BOT;
        if (_init_aux_tiered(ctx, &ctx->vars[z], w, VAR_AUX, lo, hi) != 0) { free(lay); goto out; }
        ctx->n_vars = z + 1;
        if (ctx->watcher_heads) ctx->watcher_heads[z] = EXPR_NULL;
        lay[i] = z;
    }
    rc = dvs_reach_post(ctx, L + 1, 1, lay, hs, N, st, E, ef, el, et, 1) == 0;
    free(lay);
out:
    free(Ts); free(ef); free(el);
    return rc;
}

/* ---- Small table-like factors (bench/seqgen/PLAN.md, item 2c.1) ----
 * A "weak" hard top-level constraint (one with ||, !, ITE, IN_SET or a
 * lookup through a constant-table select, and more than comparisons in
 * boolean wrappers: `_fc_plain`) whose free vars are 2 or 3 is a
 * factor over them: pinned vars read as constants, the result of a select
 * over pinned elements as table[index] (its index var is in the scope).
 * Constraints over the same scope are one factor; a pair inside a triple's
 * scope joins the triple. Each factor is tabulated with the model evaluator
 * (dvs_expr_truth3_at prunes on the first var; `y == f(...)` is functional),
 * one relation per class (structural hash with vars by scope position, and
 * the domains). Not posted yet: DV_LOG prints one line per factor. */
#define _FC_NODE_CAP (1u << 18)
#define _FC_DOM_CAP  (1 << 16)
#define _FC_EVAL_CAP (1ull << 25)
#define _FC_POST_CAP (1u << 18)  /* tuples a posted chain relation may have */
/* stop enumerating just past the post cap: such a factor is declined */
#define _FC_TUP_CAP  (_FC_POST_CAP + 1)
#define _FC_EST_CAP  1e8      /* estimated evaluator nodes (`_fc_est`) */
/* evaluator steps one tabulation may take (~3 ns each: ~0.25 s); a step
 * count, not a clock, so what is posted does not depend on the host load */
#define _FC_STEP_CAP 80000000ull
/* A table is worth building when the problem already carries one: some
 * _FC_SIZE_MUL-th of an entry (formula node or select element) per value of
 * the widest scope var. A formula far smaller than its domains is a few
 * comparisons (`a <= 50 || b < 30`) that propagate well as they are, while
 * its table costs milliseconds; it is tabulated only when that is cheap. */
#define _FC_SIZE_MUL  4
/* A box larger than _FC_SAMP_BOX is sampled before it is enumerated: a
 * relation that would pass the post cap is declined anyway, and one that
 * allows over half the box prunes too little to repay its tabulation. */
#define _FC_SAMP_BOX (1u << 16)
#define _FC_SAMP_N   512
#define _FC_CHEAP_CAP 4096

typedef struct { uint32_t raw; uint8_t kind, pos; uint32_t base, n; } _FEnt;
/* kind 0: pinned (value fixed), 1: scope var at pos, 2: select result
 * base[0..n)[scope var at pos] */

typedef struct {
    dvs_ctx_t *ctx; dvs_problem_t *sp;
    uint32_t nv;
    _TLook *sel;                 /* by resolved result var */
    uint8_t *sel_ok;             /* 0 unknown, 1 all elems pinned, 2 not */
    uint32_t *mark, stamp;       /* collection dedupe */
    uint32_t *map;               /* raw -> entry + 1 (ctx->ev_map) */
    uint32_t sc[4]; uint8_t ns;  /* free scope (resolved), walk order */
    uint32_t nodes; int bad, weak;
    uint64_t sig;                /* order-free hash of the constants met (_fc_scope) */
    /* factor state */
    _FEnt *ent; uint32_t *vids; int64_t *vals; uint32_t ne, ecap;
    uint32_t fsc[3]; uint8_t fns;
    uint64_t size;               /* formula nodes + select elements */
} _FWalk;

static inline uint64_t _fc_mix(uint64_t h, uint64_t x) {
    h ^= x + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2);
    h *= 0xBF58476D1CE4E5B9ull;
    return h ^ (h >> 31);
}

/* Classify raw var `v`: 0 pinned (*val), 1 free (*r resolved), 2 select
 * result (*r = its index var, resolved; *s = the select), -1 decline. */
static int _fc_class(_FWalk *w, uint32_t v, int64_t *val, uint32_t *r,
                     const _TLook **s) {
    if (v >= w->nv) return -1;
    if (_pinned_value(w->ctx, v, val)) return 0;
    uint32_t x = _resolve(w->ctx, v);
    if (x >= w->nv) return -1;
    const Variable *xv = &w->ctx->vars[x];
    if (w->sel[x].n) {
        if (!w->sel_ok[x]) {
            int ok = 1; int64_t t;
            for (uint32_t i = 0; i < w->sel[x].n && ok; i++)
                ok = _pinned_value(w->ctx, w->sel[x].base + i, &t);
            w->sel_ok[x] = ok ? 1 : 2;
        }
        if (w->sel_ok[x] == 1) {
            uint32_t h = w->sel[x].h;
            if (h >= w->nv || _pinned_value(w->ctx, h, val)) return -1;
            *r = h; *s = &w->sel[x];
            return 2;
        }
    }
    if (xv->width == 0 || xv->width > 63 || VAR_IS_TIER2(xv->flags)) return -1;
    *r = x;
    return 1;
}

static int _fc_scope_add(_FWalk *w, uint32_t r) {
    for (uint8_t i = 0; i < w->ns; i++) if (w->sc[i] == r) return i;
    if (w->ns >= 3) { w->bad = 1; return -1; }
    w->sc[w->ns] = r;
    return w->ns++;
}

/* Position of resolved var r in the factor scope, or -1. */
static int _fc_fpos(_FWalk *w, uint32_t r) {
    for (uint8_t i = 0; i < w->fns; i++) if (w->fsc[i] == r) return i;
    return -1;
}

/* Factor mode: the entry for raw var v (added on first sight). -1: decline. */
static int _fc_entry(_FWalk *w, uint32_t v) {
    if (v >= w->nv) return -1;
    if (w->map[v]) return (int)w->map[v] - 1;
    int64_t val = 0; uint32_t r = 0; const _TLook *s = NULL;
    int k = _fc_class(w, v, &val, &r, &s);
    if (k < 0) return -1;
    int pos = 0;
    if (k > 0 && (pos = _fc_fpos(w, r)) < 0) return -1;
    if (w->ne == w->ecap) {
        uint32_t nc = w->ecap ? 2 * w->ecap : 64;
        _FEnt *e = (_FEnt *)realloc(w->ent, nc * sizeof(_FEnt));
        if (e) w->ent = e;
        uint32_t *vi = (uint32_t *)realloc(w->vids, nc * sizeof(uint32_t));
        if (vi) w->vids = vi;
        int64_t *va = (int64_t *)realloc(w->vals, nc * sizeof(int64_t));
        if (va) w->vals = va;
        if (!e || !vi || !va) return -1;
        w->ecap = nc;
    }
    _FEnt *e = &w->ent[w->ne];
    e->raw = v; e->kind = (uint8_t)k; e->pos = (uint8_t)pos;
    e->base = s ? s->base : 0; e->n = s ? s->n : 0;
    w->vids[w->ne] = v; w->vals[w->ne] = val;
    w->map[v] = ++w->ne;
    return (int)w->ne - 1;
}

/* Collect the free scope of `e` (w->sc), its weakness, size and constants.
 * It runs over every constraint of the problem, so constants are read in
 * place; the nodes it accepts and counts are those of `_fc_walk`. */
static void _fc_scope(_FWalk *w, dvs_expr_t e) {
    dvs_problem_t *sp = w->sp;
    for (;;) {                                   /* the last operand: a loop */
        if (w->bad) return;
        if (e == EXPR_NULL || ++w->nodes > _FC_NODE_CAP) { w->bad = 1; return; }
        const void *p = dvs_pool_ptr(&sp->pool, e);
        switch (*(const ExprKind *)p) {
        case EXPR_CONST:
            /* the width too: links that alternate between two var widths differ */
            w->sig += (((uint64_t)((const ExprConst *)p)->value + 1) * 0x9E3779B97F4A7C15ull) ^
                      ((const ExprConst *)p)->width;
            return;
        case EXPR_VAR: {
            uint32_t v = ((const ExprVar *)p)->var_id, r;
            int64_t val; const _TLook *s = NULL;
            if (v >= w->nv) { w->bad = 1; return; }
            if (w->mark[v] == w->stamp) return;
            w->mark[v] = w->stamp;
            int c = _fc_class(w, v, &val, &r, &s);
            if (c < 0) { w->bad = 1; return; }
            if (c == 2) w->weak = 1;
            if (c > 0) _fc_scope_add(w, r);
            return;
        }
        default: break;
        }
        if (dvs_stack_low(&w->ctx->stack_guard)) { w->bad = 1; return; }
        switch (*(const ExprKind *)p) {
        case EXPR_BINARY: {
            const ExprBinary *b = (const ExprBinary *)p;
            if (b->op == DVS_BIN_OR) w->weak = 1;
            _fc_scope(w, b->lhs);
            e = b->rhs;
            break;
        }
        case EXPR_UNARY:
            if (((const ExprUnary *)p)->op == DVS_UN_NOT) w->weak = 1;
            e = ((const ExprUnary *)p)->operand;
            break;
        case EXPR_ITE: {
            const ExprITE *t = (const ExprITE *)p;
            w->weak = 1;
            _fc_scope(w, t->cond); _fc_scope(w, t->then_e);
            e = t->else_e;
            break;
        }
        case EXPR_IN_SET: {
            const ExprInSet *s = (const ExprInSet *)p;
            w->weak = 1;
            _fc_scope(w, s->value);
            const dvs_expr_t *el = expr_in_set_elems(sp, e);
            for (uint32_t i = 0; i < s->n_elems && !w->bad; i++) _fc_scope(w, el[i]);
            return;
        }
        case EXPR_IN_RANGE: {
            const ExprInRange *r = (const ExprInRange *)p;
            _fc_scope(w, r->value); _fc_scope(w, r->lo);
            e = r->hi;
            break;
        }
        case EXPR_EXTEND: case EXPR_SV_CAST:
            e = ((const ExprExtend *)p)->operand;          /* same layout */
            break;
        case EXPR_EXTRACT:
            e = ((const ExprExtract *)p)->operand;
            break;
        case EXPR_CONCAT:
            _fc_scope(w, ((const ExprConcat *)p)->hi);
            e = ((const ExprConcat *)p)->lo;
            break;
        default:
            w->bad = 1;
            return;
        }
    }
}

/* Walk `e`. mode 1: build the factor entries and return a structural hash;
 * mode 2: return 1 when `e` reads scope position `y`. */
static uint64_t _fc_walk(_FWalk *w, dvs_expr_t e, int mode, int y) {
    if (w->bad) return 0;
    if (e == EXPR_NULL || ++w->nodes > _FC_NODE_CAP ||
        dvs_stack_low(&w->ctx->stack_guard)) { w->bad = 1; return 0; }
    const void *p = dvs_pool_ptr(&w->sp->pool, e);
    ExprKind k = *(const ExprKind *)p;
    uint64_t h = _fc_mix(0x51ED270B27FE8B5Dull, (uint64_t)k);
#define _FCW(x) do { uint64_t _r = _fc_walk(w, (x), mode, y); \
                     if (mode == 2) { if (_r) return 1; } else h = _fc_mix(h, _r); } while (0)
    switch (k) {
    case EXPR_CONST: {
        const ExprConst *c = (const ExprConst *)p;
        h = _fc_mix(h, (uint64_t)c->value);
        h = _fc_mix(h, ((uint64_t)c->width << 8) | c->is_signed);
        return mode == 2 ? 0 : h;
    }
    case EXPR_VAR: {
        uint32_t v = ((const ExprVar *)p)->var_id;
        int i = _fc_entry(w, v);
        if (i < 0) { w->bad = 1; return 0; }
        const _FEnt *en = &w->ent[i];
        if (mode == 2) return en->kind != 0 && en->pos == y;
        const Variable *xv = &w->ctx->vars[v];
        h = _fc_mix(h, ((uint64_t)xv->width << 8) | ((xv->flags & VAR_SIGNED) ? 1 : 0));
        h = _fc_mix(h, en->kind);
        if (en->kind == 0) h = _fc_mix(h, (uint64_t)w->vals[i]);
        else h = _fc_mix(h, en->pos);
        if (en->kind == 2) h = _fc_mix(_fc_mix(h, en->base), en->n);
        return h;
    }
    case EXPR_BINARY: {
        const ExprBinary *b = (const ExprBinary *)p;
        h = _fc_mix(h, b->op);
        _FCW(b->lhs); _FCW(b->rhs);
        break;
    }
    case EXPR_UNARY: {
        const ExprUnary *u = (const ExprUnary *)p;
        h = _fc_mix(h, u->op);
        _FCW(u->operand);
        break;
    }
    case EXPR_ITE: {
        const ExprITE *t = (const ExprITE *)p;
        _FCW(t->cond); _FCW(t->then_e); _FCW(t->else_e);
        break;
    }
    case EXPR_IN_SET: {
        const ExprInSet *s = (const ExprInSet *)p;
        uint32_t n = s->n_elems;
        h = _fc_mix(h, n);
        _FCW(s->value);
        const dvs_expr_t *el = expr_in_set_elems(w->sp, e);
        for (uint32_t i = 0; i < n; i++) _FCW(el[i]);
        break;
    }
    case EXPR_IN_RANGE: {
        const ExprInRange *r = (const ExprInRange *)p;
        _FCW(r->value); _FCW(r->lo); _FCW(r->hi);
        break;
    }
    case EXPR_EXTEND: case EXPR_SV_CAST: {
        const ExprExtend *x = (const ExprExtend *)p;   /* same layout */
        const ExprSvCast *c = (const ExprSvCast *)p;
        h = _fc_mix(h, ((uint64_t)x->from_bits << 32) | x->to_bits);
        h = _fc_mix(h, ((uint64_t)x->sign_extend << 8) | c->dst_signed);
        _FCW(x->operand);
        break;
    }
    case EXPR_EXTRACT: {
        const ExprExtract *x = (const ExprExtract *)p;
        h = _fc_mix(h, ((uint64_t)x->hi_bit << 32) | x->lo_bit);
        _FCW(x->operand);
        break;
    }
    case EXPR_CONCAT: {
        const ExprConcat *x = (const ExprConcat *)p;
        h = _fc_mix(h, x->lo_width);
        _FCW(x->hi); _FCW(x->lo);
        break;
    }
    default:
        w->bad = 1;
        return 0;
    }
#undef _FCW
    return mode == 2 ? 0 : h;
}

typedef struct { uint32_t sc[3]; uint8_t ns; dvs_expr_t root; uint32_t grp, nodes; uint64_t sig; } _FCon;

/* `e` is ITE(c, 1, 0) or ITE(c, 0, 1): its value when c is true, else -1. */
static int _fc_bool_ite(dvs_problem_t *sp, dvs_expr_t e) {
    if (e == EXPR_NULL) return -1;
    const ExprITE *t = (const ExprITE *)dvs_pool_ptr(&sp->pool, e);
    int64_t a, b;
    if (t->kind != EXPR_ITE || !_is_const(sp, t->then_e, &a) || !_is_const(sp, t->else_e, &b)) return -1;
    return a == 1 && b == 0 ? 1 : a == 0 && b == 1 ? 0 : -1;
}

/* `e` is a constant, or a pinned var (as a shared literal becomes one). */
static int _fc_known(_FWalk *w, dvs_expr_t e, int64_t *c) {
    uint32_t v, r; const _TLook *s = NULL;
    if (e == EXPR_NULL) return 0;
    if (_is_const(w->sp, e, c)) return 1;
    return _is_var(w->sp, e, &v) && v < w->nv && _fc_class(w, v, c, &r, &s) == 0;
}

/* The truth of `e`, a constant or `c == d` / `c != d` over known values
 * (what `ite(c, 1, 0) == 1` leaves of its else arm), else -1. */
static int _fc_truth(_FWalk *w, dvs_expr_t e) {
    int64_t a, c;
    if (e == EXPR_NULL) return -1;
    if (_is_const(w->sp, e, &a)) return a != 0;
    const ExprBinary *b = (const ExprBinary *)dvs_pool_ptr(&w->sp->pool, e);
    if (b->kind != EXPR_BINARY || (b->op != DVS_BIN_EQ && b->op != DVS_BIN_NEQ)) return -1;
    if (!_fc_known(w, b->lhs, &a) || !_fc_known(w, b->rhs, &c)) return -1;
    return (a == c) == (b->op == DVS_BIN_EQ);
}

/* 1 when `root` only looks weak: boolean wrappers (`!`, `ite(c,1,0) == 1`,
 * as Verilator writes every constraint) around a conjunction of plain
 * comparisons. Their own propagators are as strong as a table, so `a < b`
 * is no factor, whichever way it is spelled. Clobbers the walk state. */
static int _fc_plain(_FWalk *w, dvs_expr_t root) {
    dvs_problem_t *sp = w->sp;
    dvs_expr_t stk[16]; uint8_t neg[16];
    int n = 1;
    stk[0] = root; neg[0] = 0;
    while (n) {
        dvs_expr_t e = stk[--n];
        int ng = neg[n], v;
        if (e == EXPR_NULL) return 0;
        const void *p = dvs_pool_ptr(&sp->pool, e);
        ExprKind k = *(const ExprKind *)p;
        if (k == EXPR_UNARY && ((const ExprUnary *)p)->op == DVS_UN_NOT) {
            stk[n] = ((const ExprUnary *)p)->operand; neg[n++] = (uint8_t)!ng;
            continue;
        }
        if ((v = _fc_bool_ite(sp, e)) >= 0) {
            stk[n] = ((const ExprITE *)p)->cond; neg[n++] = (uint8_t)(ng ^ !v);
            continue;
        }
        if (k != EXPR_BINARY) return 0;
        const ExprBinary *b = (const ExprBinary *)p;
        if (b->op == (ng ? DVS_BIN_OR : DVS_BIN_AND)) {
            if (n + 2 > 16) return 0;
            stk[n] = b->lhs; neg[n++] = (uint8_t)ng;
            stk[n] = b->rhs; neg[n++] = (uint8_t)ng;
            continue;
        }
        if (b->op == DVS_BIN_OR || b->op == DVS_BIN_AND) {
            /* a disjunction: plain only when one arm is constant false */
            int id = b->op == DVS_BIN_AND;
            dvs_expr_t x = _fc_truth(w, b->rhs) == id ? b->lhs
                         : _fc_truth(w, b->lhs) == id ? b->rhs : EXPR_NULL;
            if (x == EXPR_NULL) return 0;
            stk[n] = x; neg[n++] = (uint8_t)ng;
            continue;
        }
        switch (b->op) {
        case DVS_BIN_EQ: case DVS_BIN_NEQ: {
            int64_t c;
            dvs_expr_t x = EXPR_NULL;
            if (_fc_known(w, b->rhs, &c)) x = b->lhs;
            else if (_fc_known(w, b->lhs, &c)) x = b->rhs;
            if (x != EXPR_NULL && (c == 0 || c == 1) && _fc_bool_ite(sp, x) >= 0) {
                stk[n] = x; neg[n++] = (uint8_t)(ng ^ (c == 0) ^ (b->op == DVS_BIN_NEQ));
                continue;
            }
            break;
        }
        case DVS_BIN_LT: case DVS_BIN_LTE: case DVS_BIN_GT: case DVS_BIN_GTE:
        case DVS_BIN_ULT: case DVS_BIN_ULE: case DVS_BIN_UGT: case DVS_BIN_UGE:
        case DVS_BIN_SLT: case DVS_BIN_SLE: case DVS_BIN_SGT: case DVS_BIN_SGE:
            break;
        default: return 0;
        }
        w->stamp++; w->ns = 0; w->nodes = 0; w->bad = 0; w->weak = 0;
        _fc_scope(w, e);
        if (w->bad || w->weak) return 0;
    }
    return 1;
}

static int _fc_con_cmp(const void *a, const void *b) {
    const _FCon *x = (const _FCon *)a, *y = (const _FCon *)b;
    if (x->ns != y->ns) return (x->ns > y->ns) - (x->ns < y->ns);
    for (int i = 0; i < 3; i++)
        if (x->sc[i] != y->sc[i]) return (x->sc[i] > y->sc[i]) - (x->sc[i] < y->sc[i]);
    return 0;
}
static int _fc_grp_cmp(const void *a, const void *b) {
    const _FCon *x = (const _FCon *)a, *y = (const _FCon *)b;
    return (x->grp > y->grp) - (x->grp < y->grp);
}

/* Constraints written step by step come in order already. */
static void _fc_sort(_FCon *con, uint32_t n, int (*cmp)(const void *, const void *)) {
    for (uint32_t i = 1; i < n; i++)
        if (cmp(&con[i - 1], &con[i]) > 0) { qsort(con, n, sizeof(_FCon), cmp); return; }
}

/* A tabulated class: its relation (n-tuples, flat). */
typedef struct {
    uint64_t h; uint8_t n; int64_t lo[3], hi[3];
    int64_t *tup; uint32_t nt; int ok;
    uint64_t sz; uint32_t nc; int again;   /* formula nodes, constraints; met twice */
} _FRel;

/* Set the entries for a (partial) tuple: positions with bit i in `known`
 * have value t[i]. 0 when a known select index is out of its table (the
 * select is hard: no solution has it). */
static int _fc_set(_FWalk *w, unsigned known, const int64_t *t) {
    for (uint32_t i = 0; i < w->ne; i++) {
        const _FEnt *e = &w->ent[i];
        if (e->kind == 0) continue;
        if (!(known & (1u << e->pos))) { w->map[e->raw] = 0; continue; }
        w->map[e->raw] = i + 1;
        if (e->kind == 1) { w->vals[i] = t[e->pos]; continue; }
        int64_t x = t[e->pos];
        if (x < 0 || (uint64_t)x >= e->n) return 0;
        if (!_pinned_value(w->ctx, e->base + (uint32_t)x, &w->vals[i])) return 0;
    }
    return 1;
}

static int _fc_push(_FRel *R, const int64_t *t) {
    if (R->nt >= _FC_TUP_CAP) return 0;
    if ((R->nt & (R->nt - 1)) == 0 || R->nt == 0) {
        uint32_t cap = R->nt ? 2 * R->nt : 16;
        int64_t *p = (int64_t *)realloc(R->tup, (size_t)cap * R->n * sizeof(int64_t));
        if (!p) return 0;
        R->tup = p;
    }
    memcpy(R->tup + (size_t)R->nt * R->n, t, R->n * sizeof(int64_t));
    R->nt++;
    return 1;
}

/* Knuth estimate of the enumeration cost (evaluator nodes) of the order
 * `ord` from level `lvl`, the residuals from[0..m) (NULL: every constraint)
 * still open: up to 4 values spread over the level's domain are tried and
 * their subtrees scaled up. buf: 3 * nc residual slots. */
static double _fc_est(_FWalk *w, const _FCon *cons, uint32_t nc, const _FRel *R,
                      const int *ord, int lvl, const dvs_expr_t *from, uint32_t m,
                      int64_t *t, dvs_expr_t *buf) {
    dvs_ctx_t *ctx = w->ctx;
    uint64_t d = (uint64_t)(R->hi[ord[lvl]] - R->lo[ord[lvl]] + 1);
    /* 16 probes of the outer var: with most of its values dead, 4 can all
     * miss the live ones and make a deep-ITE order look cheap */
    unsigned K0 = lvl ? 4 : 16, K = d < K0 ? (unsigned)d : K0, km = 0;
    for (int l = 0; l <= lvl; l++) km |= 1u << ord[l];
    dvs_expr_t *to = buf + (size_t)lvl * nc, rs;
    double sum = 0;
    for (unsigned i = 0; i < K; i++) {
        t[ord[lvl]] = R->lo[ord[lvl]] + (K > 1 ? (int64_t)((d - 1) * i / (K - 1)) : 0);
        uint64_t s0 = ctx->ev_steps;
        uint32_t c = 0; int dead = 0;
        if (!_fc_set(w, km, t)) dead = 1;
        else for (uint32_t j = 0; j < m; j++) {
            int r3 = dvs_expr_truth3r_at(ctx, w->sp, from ? from[j] : cons[j].root,
                                         w->vids, w->vals, w->ne, &rs);
            if (r3 == 0) { dead = 1; break; }
            if (r3 == 2) to[c++] = rs;
        }
        sum += (double)(ctx->ev_steps - s0) + 1;
        if (!dead && lvl + 1 < (int)R->n)
            sum += _fc_est(w, cons, nc, R, ord, lvl + 1, to, c, t, buf);
    }
    return sum * (double)d / K;
}

/* `e` has a known value *c that no width or sign conversion changes: two
 * such values are equal in any context only when the numbers are. */
static int _fc_num(_FWalk *w, dvs_expr_t e, int64_t *c) {
    if (!_fc_known(w, e, c) || *c < 0) return 0;
    const ExprConst *k = (const ExprConst *)dvs_pool_ptr(&w->sp->pool, e);
    if (k->kind != EXPR_CONST) return 1;         /* a pinned var fits its width */
    unsigned bits = k->width - (k->is_signed ? 1u : 0u);
    return bits >= 63 || (*c >> bits) == 0;
}

/* Append to out[0..n) the values of scope position `pos` at which `e` (its
 * negation when `neg`) may hold: at any other value of it `e` is false,
 * whatever the other positions are. The new count, or -1 when that is not a
 * short list read off the formula (`x == c`, `x in {..}`, their
 * conjunctions and disjunctions). May repeat values. */
static int _fc_vals(_FWalk *w, const _FRel *R, dvs_expr_t e, int neg, int pos,
                    int64_t *out, int n, int cap, int depth) {
    dvs_problem_t *sp = w->sp;
    if (e == EXPR_NULL || depth > 64) return -1;
    const void *p = dvs_pool_ptr(&sp->pool, e);
    ExprKind k = *(const ExprKind *)p;
    int v;
    int64_t c;
    if (k == EXPR_CONST) return ((((const ExprConst *)p)->value != 0) ^ neg) ? -1 : n;
    if (k == EXPR_UNARY && ((const ExprUnary *)p)->op == DVS_UN_NOT)
        return _fc_vals(w, R, ((const ExprUnary *)p)->operand, !neg, pos, out, n, cap, depth + 1);
    if ((v = _fc_bool_ite(sp, e)) >= 0)
        return _fc_vals(w, R, ((const ExprITE *)p)->cond, neg ^ !v, pos, out, n, cap, depth + 1);
    dvs_expr_t x = EXPR_NULL;                    /* the var tested */
    const dvs_expr_t *el = NULL;                 /* against these */
    uint32_t ne = 0;
    if (k == EXPR_BINARY) {
        const ExprBinary *b = (const ExprBinary *)p;
        if (b->op == DVS_BIN_AND || b->op == DVS_BIN_OR) {
            int a = _fc_vals(w, R, b->lhs, neg, pos, out, n, cap, depth + 1);
            if ((b->op == DVS_BIN_OR) == !neg)   /* either side may hold */
                return a < 0 ? -1 : _fc_vals(w, R, b->rhs, neg, pos, out, a, cap, depth + 1);
            return a >= 0 ? a : _fc_vals(w, R, b->rhs, neg, pos, out, n, cap, depth + 1);
        }
        if (b->op != DVS_BIN_EQ && b->op != DVS_BIN_NEQ) return -1;
        if (_fc_known(w, b->rhs, &c)) { x = b->lhs; el = &b->rhs; }
        else if (_fc_known(w, b->lhs, &c)) { x = b->rhs; el = &b->lhs; }
        else return -1;
        int ng = neg ^ (b->op == DVS_BIN_NEQ);
        int64_t a;
        if (_fc_num(w, b->lhs, &a) && _fc_num(w, b->rhs, &c))
            return ((a == c) ^ ng) ? -1 : n;
        if ((c == 0 || c == 1) && _fc_bool_ite(sp, x) >= 0)
            return _fc_vals(w, R, x, ng ^ (c == 0), pos, out, n, cap, depth + 1);
        if (ng) return -1;
        ne = 1;
    } else if (k == EXPR_IN_SET && !neg) {
        x = ((const ExprInSet *)p)->value;
        ne = ((const ExprInSet *)p)->n_elems;
        el = expr_in_set_elems(sp, e);
    } else return -1;
    uint32_t r, rr;
    const _TLook *sl = NULL;
    /* by class: w->map has no entry for a position not set yet */
    if (!_is_var(sp, x, &r) || r >= w->nv || _fc_class(w, r, &c, &rr, &sl) != 1 ||
        rr != w->fsc[pos]) return -1;
    /* values that no width or sign conversion changes: equal only when the
     * numbers are */
    const Variable *xv = &w->ctx->vars[r];
    unsigned bits = xv->width - ((xv->flags & VAR_SIGNED) ? 1u : 0u);
    if (R->lo[pos] < 0 || (bits < 63 && (R->hi[pos] >> bits) != 0)) return -1;
    for (uint32_t i = 0; i < ne; i++) {
        if (n >= cap || !_fc_num(w, el[i], &c)) return -1;
        if (c >= R->lo[pos] && c <= R->hi[pos]) out[n++] = c;
    }
    return n;
}

static int _fc_i64_cmp(const void *a, const void *b) {
    int64_t x = *(const int64_t *)a, y = *(const int64_t *)b;
    return (x > y) - (x < y);
}

/* The most values `_fc_vals` lists for one level of the enumeration. */
#define _FC_VALS_CAP 256

/* The values worth trying at position `pos` given the open residuals
 * e[0..m): the shortest list one of them gives, ascending and distinct, in
 * out (2 * _FC_VALS_CAP slots). -1: every value. */
static int _fc_try(_FWalk *w, const _FRel *R, const _FCon *cons, const dvs_expr_t *from,
                   uint32_t m, int pos, int64_t *out) {
    int best = -1;
    int64_t *tmp = out + _FC_VALS_CAP;
    for (uint32_t j = 0; j < m && best != 0; j++) {
        int k = _fc_vals(w, R, from ? from[j] : cons[j].root, 0, pos, tmp, 0,
                         _FC_VALS_CAP, 0);
        if (k < 0 || (best >= 0 && k >= best)) continue;
        best = k;
        memcpy(out, tmp, (size_t)k * sizeof(int64_t));
    }
    if (best < 2) return best;
    qsort(out, (size_t)best, sizeof(int64_t), _fc_i64_cmp);
    int u = 1;
    for (int i = 1; i < best; i++) if (out[i] != out[u - 1]) out[u++] = out[i];
    return u;
}

/* Index the constraints by the outer position's values: idx[at[x]..at[x+1])
 * are those not already true at its value lo + x (`x == A -> ...` matters at
 * A only), idx[0..at[0]) those to evaluate at every value. 0: no memory. */
static int _fc_index(_FWalk *w, const _FRel *R, const _FCon *cons, uint32_t nc, int pos,
                     uint32_t **at, uint32_t **idx) {
    uint32_t d = (uint32_t)(R->hi[pos] - R->lo[pos] + 1);
    int64_t buf[8];
    uint32_t *a = (uint32_t *)calloc((size_t)d + 3, sizeof(uint32_t)), *x = NULL;
    if (!a) return 0;
    /* pass 0 counts value v in a[v + 2]; pass 1 fills from a[v + 1], which
     * ends as the end of v's list, i.e. the start of v + 1's */
    uint32_t every = 0;
    for (int pass = 0; pass < 2; pass++) {
        if (pass) {
            uint32_t sum = every;
            for (uint32_t v = 0; v < d + 3; v++) { sum += a[v]; a[v] = sum; }
            x = (uint32_t *)malloc(((size_t)sum + 1) * sizeof(uint32_t));
            if (!x) { free(a); return 0; }
            every = 0;
        }
        for (uint32_t j = 0; j < nc; j++) {
            int k = _fc_vals(w, R, cons[j].root, 1, pos, buf, 0, 8, 0);
            if (k < 0) { if (pass) x[every] = j; every++; continue; }
            for (int i = 0; i < k; i++) {
                int dup = 0;
                for (int q = 0; q < i; q++) dup |= buf[q] == buf[i];
                uint32_t v = (uint32_t)(buf[i] - R->lo[pos]);
                if (dup) continue;
                if (pass) x[a[v + 1]++] = j;
                else a[v + 2]++;
            }
        }
    }
    *at = a; *idx = x;
    return 1;
}

/* A factor over one or two vars of at most 64 values each, as bits: row i
 * is value lo + i of the first of two vars (one row for a one-var factor),
 * bit j value lo + j of the last. m[] gets the points where `e` (its
 * negation when `neg`) holds. 0 when `e` is not made of `x == c` and
 * `x in {..}` over the scope, constants and connectives, or a value could
 * change by a conversion (the rules of `_fc_vals`): the evaluator decides. */
#define _FC_BITS 64
static int _fc_bits(_FWalk *w, const _FRel *R, dvs_expr_t e, int neg, uint64_t *m, int depth) {
    dvs_problem_t *sp = w->sp;
    if (e == EXPR_NULL || depth > 24) return 0;
    const void *p = dvs_pool_ptr(&sp->pool, e);
    ExprKind k = *(const ExprKind *)p;
    int col = R->n - 1, v;
    uint32_t rows = col ? (uint32_t)(R->hi[0] - R->lo[0] + 1) : 1;
    uint64_t full = ~0ull >> (63 - (R->hi[col] - R->lo[col]));
    int64_t c, a;
    int val = -1;                                /* a constant truth */
    dvs_expr_t x = EXPR_NULL;
    const dvs_expr_t *el = NULL;
    uint32_t ne = 0;
    if (k == EXPR_UNARY && ((const ExprUnary *)p)->op == DVS_UN_NOT)
        return _fc_bits(w, R, ((const ExprUnary *)p)->operand, !neg, m, depth + 1);
    if (k == EXPR_CONST) val = ((const ExprConst *)p)->value != 0;
    else if (k == EXPR_ITE) {
        if ((v = _fc_bool_ite(sp, e)) < 0) return 0;
        return _fc_bits(w, R, ((const ExprITE *)p)->cond, neg ^ !v, m, depth + 1);
    } else if (k == EXPR_BINARY) {
        const ExprBinary *b = (const ExprBinary *)p;
        if (b->op == DVS_BIN_AND || b->op == DVS_BIN_OR) {
            uint64_t t[_FC_BITS];
            if (!_fc_bits(w, R, b->lhs, neg, m, depth + 1) ||
                !_fc_bits(w, R, b->rhs, neg, t, depth + 1)) return 0;
            if ((b->op == DVS_BIN_OR) == !neg) for (uint32_t i = 0; i < rows; i++) m[i] |= t[i];
            else for (uint32_t i = 0; i < rows; i++) m[i] &= t[i];
            return 1;
        }
        if (b->op != DVS_BIN_EQ && b->op != DVS_BIN_NEQ) return 0;
        neg ^= b->op == DVS_BIN_NEQ;
        if (_fc_num(w, b->rhs, &c)) { x = b->lhs; el = &b->rhs; }
        else if (_fc_num(w, b->lhs, &c)) { x = b->rhs; el = &b->lhs; }
        else return 0;
        if (_fc_num(w, x, &a)) val = a == c;
        else if ((c == 0 || c == 1) && _fc_bool_ite(sp, x) >= 0)
            return _fc_bits(w, R, x, neg ^ (c == 0), m, depth + 1);
        ne = 1;
    } else if (k == EXPR_IN_SET) {
        x = ((const ExprInSet *)p)->value;
        ne = ((const ExprInSet *)p)->n_elems;
        el = expr_in_set_elems(sp, e);
    } else return 0;
    if (val >= 0) {
        for (uint32_t i = 0; i < rows; i++) m[i] = val ^ neg ? full : 0;
        return 1;
    }
    uint32_t r;
    int ei;
    if (!_is_var(sp, x, &r) || (ei = _fc_entry(w, r)) < 0) return 0;
    const _FEnt *en = &w->ent[ei];
    if (en->kind != 1) return 0;
    int pos = en->pos;
    const Variable *xv = &w->ctx->vars[r];
    unsigned bits = xv->width - ((xv->flags & VAR_SIGNED) ? 1u : 0u);
    if (R->lo[pos] < 0 || (bits < 63 && (R->hi[pos] >> bits) != 0)) return 0;
    uint64_t s = 0;
    for (uint32_t i = 0; i < ne; i++) {
        if (!_fc_num(w, el[i], &c)) return 0;
        if (c >= R->lo[pos] && c <= R->hi[pos]) s |= 1ull << (c - R->lo[pos]);
    }
    if (neg) s = ~s;
    if (pos == col) for (uint32_t i = 0; i < rows; i++) m[i] = s & full;
    else for (uint32_t i = 0; i < rows; i++) m[i] = (s >> i) & 1 ? full : 0;
    return 1;
}

/* Tabulate by `_fc_bits`: 1 done, 0 not that small or simple. The general
 * enumeration costs ~8 us for 7 x 7 values, a third of the whole compile of
 * a small implication chain; this well under 1 us. */
static int _fc_tab_bits(_FWalk *w, const _FCon *cons, uint32_t nc, _FRel *R) {
    if (R->n > 2) return 0;
    w->fns = R->n;
    for (int q = 0; q < R->n; q++) w->fsc[q] = cons->sc[q];
    for (int q = 0; q < R->n; q++) if (R->hi[q] - R->lo[q] >= _FC_BITS) return 0;
    int col = R->n - 1;
    uint32_t rows = col ? (uint32_t)(R->hi[0] - R->lo[0] + 1) : 1;
    uint64_t all[_FC_BITS], m[_FC_BITS];
    for (uint32_t i = 0; i < rows; i++) all[i] = ~0ull;
    for (uint32_t c = 0; c < nc; c++) {
        if (!_fc_bits(w, R, cons[c].root, 0, m, 0)) return 0;
        for (uint32_t i = 0; i < rows; i++) all[i] &= m[i];
    }
    uint32_t nt = 0;
    for (uint32_t i = 0; i < rows; i++) nt += (uint32_t)__builtin_popcountll(all[i]);
    R->nt = 0;
    if (!nt) return 1;
    R->tup = (int64_t *)malloc((size_t)nt * R->n * sizeof(int64_t));
    if (!R->tup) return 0;
    int64_t *o = R->tup;
    for (uint32_t i = 0; i < rows; i++)
        for (uint64_t b = all[i]; b; b &= b - 1) {
            if (col) *o++ = R->lo[0] + (int64_t)i;
            *o++ = R->lo[col] + __builtin_ctzll(b);
        }
    R->nt = nt;
    return 1;
}

/* Tabulate the factor's constraints cons[0..nc) into R (scope w->fsc,
 * entries built). 1 done, 0 declined. *fn: whether functional. */
static int _fc_tab(_FWalk *w, const _FCon *cons, uint32_t nc, _FRel *R, int *fn) {
    dvs_ctx_t *ctx = w->ctx; dvs_problem_t *sp = w->sp;
    unsigned n = R->n, all = (1u << n) - 1;
    uint64_t evals = 0;
    int64_t t[3];
    /* und[l*nc ..]: what is still undecided of each constraint after level l
     * (its residual sub-tree: a deep ITE over the first var is walked once) */
    dvs_expr_t *und = (dvs_expr_t *)malloc(3 * (size_t)(nc ? nc : 1) * sizeof(dvs_expr_t));
    if (!und) return 0;
    ctx->ev_map = w->map;
    int ok = 1;
    *fn = 0;
    uint64_t full = 1, widest = 0;
    for (unsigned i = 0; i < n; i++) {
        uint64_t d = (uint64_t)(R->hi[i] - R->lo[i] + 1);
        full = full > _FC_EVAL_CAP ? full : full * d;    /* d <= _FC_DOM_CAP */
        if (d > widest) widest = d;
    }
    int small = w->size * _FC_SIZE_MUL < widest;
    uint64_t pcap = small ? _FC_CHEAP_CAP : _FC_EVAL_CAP;
    /* functional: y == f(the others) */
    for (uint32_t c = 0; c < nc && !*fn; c++) {
        const ExprBinary *b = (const ExprBinary *)dvs_pool_ptr(&sp->pool, cons[c].root);
        if (b->kind != EXPR_BINARY || b->op != DVS_BIN_EQ) continue;
        for (int side = 0; side < 2 && !*fn; side++) {
            uint32_t v;
            dvs_expr_t ve = side ? b->rhs : b->lhs, fe = side ? b->lhs : b->rhs;
            if (!_is_var(sp, ve, &v) || v >= w->nv || (!w->map[v] && _fc_entry(w, v) < 0)) continue;
            const _FEnt *en = &w->ent[w->map[v] - 1];
            if (en->kind != 1) continue;
            int y = en->pos;
            w->nodes = 0;
            if (_fc_walk(w, fe, 2, y) || w->bad) { w->bad = 0; continue; }
            /* enumerate the other positions */
            unsigned in = all & ~(1u << y);
            int ix[2], ni = 0;
            uint64_t prod = 1;
            for (unsigned i = 0; i < n; i++)
                if (in & (1u << i)) { ix[ni++] = (int)i; prod *= (uint64_t)(R->hi[i] - R->lo[i] + 1); }
            if (prod * (nc + 1) > pcap) continue;
            int good = 1;
            R->nt = 0;
            for (uint64_t q = 0; q < prod && good; q++) {
                uint64_t r = q;
                for (int j = ni - 1; j >= 0; j--) {
                    uint64_t d = (uint64_t)(R->hi[ix[j]] - R->lo[ix[j]] + 1);
                    t[ix[j]] = R->lo[ix[j]] + (int64_t)(r % d); r /= d;
                }
                if (!_fc_set(w, in, t)) continue;
                int64_t yv;
                if (dvs_expr_value_at(ctx, sp, fe, w->vids, w->vals, w->ne, &yv) != 0) { good = 0; break; }
                /* y's own reading of yv: the full check below decides */
                if (yv < R->lo[y] || yv > R->hi[y]) {
                    t[y] = yv;   /* outside y's bounds: no tuple, if the EQ agrees */
                    _fc_set(w, all, t);
                    if (dvs_expr_truth3_at(ctx, sp, cons[c].root, w->vids, w->vals, w->ne) != 1) good = 0;
                    continue;
                }
                t[y] = yv;
                if (!_fc_set(w, all, t)) continue;
                int keep = 1;
                for (uint32_t k = 0; k < nc && keep; k++) {
                    int r3 = dvs_expr_truth3_at(ctx, sp, cons[k].root, w->vids, w->vals, w->ne);
                    evals++;
                    if (r3 == 2) { good = 0; break; }
                    if (k == c && r3 != 1) good = 0;     /* wraps: not functional */
                    keep = r3 == 1;
                }
                if (good && keep && !_fc_push(R, t)) good = 0;
            }
            if (good) *fn = 1;
        }
    }
    if (*fn) goto done;
    /* constant side: k == f(all positions) (a pinned end state): one
     * value_at per full tuple, keep those equal to k */
    for (uint32_t c = 0; c < nc && !*fn; c++) {
        const ExprBinary *b = (const ExprBinary *)dvs_pool_ptr(&sp->pool, cons[c].root);
        if (b->kind != EXPR_BINARY || b->op != DVS_BIN_EQ) continue;
        for (int side = 0; side < 2 && !*fn; side++) {
            dvs_expr_t ke = side ? b->rhs : b->lhs, fe = side ? b->lhs : b->rhs;
            int reads = 0;
            for (unsigned i = 0; i < n && !reads; i++) {
                w->nodes = 0;
                reads = _fc_walk(w, ke, 2, (int)i) || w->bad;
                w->bad = 0;
            }
            if (reads) continue;
            uint64_t prod = 1;
            for (unsigned i = 0; i < n; i++) prod *= (uint64_t)(R->hi[i] - R->lo[i] + 1);
            if (prod * (nc + 1) > pcap) continue;
            int64_t kv;
            if (!_fc_set(w, 0, t) ||
                dvs_expr_value_at(ctx, sp, ke, w->vids, w->vals, w->ne, &kv) != 0) continue;
            /* outer position: the widest; with it known, the ITEs it
             * decides are resolved once (a deep ITE over the state) */
            int o = 0;
            for (unsigned i = 1; i < n; i++)
                if (R->hi[i] - R->lo[i] > R->hi[o] - R->lo[o]) o = (int)i;
            uint64_t din = prod / (uint64_t)(R->hi[o] - R->lo[o] + 1);
            dvs_expr_t rf = fe;
            int good = 1;
            uint64_t s1 = ctx->ev_steps;
            R->nt = 0;
            for (uint64_t q = 0; q < prod && good; q++) {
                if ((q & 1023) == 1023 && ctx->ev_steps - s1 > _FC_STEP_CAP) { good = 0; break; }
                uint64_t r = q % din;
                for (int j = (int)n - 1; j >= 0; j--) {
                    if (j == o) continue;
                    uint64_t d = (uint64_t)(R->hi[j] - R->lo[j] + 1);
                    t[j] = R->lo[j] + (int64_t)(r % d); r /= d;
                }
                t[o] = R->lo[o] + (int64_t)(q / din);
                if (q % din == 0) {
                    rf = fe;
                    if (_fc_set(w, 1u << o, t)) {
                        for (int g = 0; g < 4096; g++) {
                            const ExprITE *it = (const ExprITE *)dvs_pool_ptr(&sp->pool, rf);
                            if (it->kind != EXPR_ITE) break;
                            int r3 = dvs_expr_truth3_at(ctx, sp, it->cond, w->vids, w->vals, w->ne);
                            if (r3 == 2) break;
                            rf = r3 ? it->then_e : it->else_e;
                        }
                    }
                }
                if (!_fc_set(w, all, t)) continue;
                int64_t fv;
                if (dvs_expr_value_at(ctx, sp, rf, w->vids, w->vals, w->ne, &fv) != 0) { good = 0; break; }
                /* equal int64 values are equal under the EQ; distinct
                 * non-negative ones differ (both are within their widths);
                 * otherwise the EQ decides */
                if (fv != kv) {
                    if (fv >= 0 && kv >= 0) continue;
                    int r3 = dvs_expr_truth3_at(ctx, sp, cons[c].root, w->vids, w->vals, w->ne);
                    if (r3 == 0) continue;
                    if (r3 == 2) { good = 0; break; }
                }
                int keep = 1;
                for (uint32_t k = 0; k < nc && keep; k++) {
                    if (k == c) continue;
                    int r3 = dvs_expr_truth3_at(ctx, sp, cons[k].root, w->vids, w->vals, w->ne);
                    evals++;
                    if (r3 == 2) { good = 0; break; }
                    keep = r3 == 1;
                }
                if (good && keep && !_fc_push(R, t)) good = 0;
            }
            if (good) *fn = 1;
        }
    }
    if (*fn) goto done;
    if (small && full > _FC_CHEAP_CAP) { ok = 0; goto done; }
    /* general: enumerate in the order that leaves the fewest constraints
     * undecided (probed at the low values), pruning with truth3 */
    {
        /* the order with the least estimated evaluator work (a deep ITE
         * over one var wants that var first) */
        static const int perm[6][3] = { {0,1,2}, {1,0,2}, {0,2,1}, {2,0,1}, {1,2,0}, {2,1,0} };
        int ord[3] = { 0, 1, 2 };
        double best = -1;
        for (unsigned pi = 0; pi < (n == 3 ? 6u : n == 2 ? 2u : 1u); pi++) {
            const int *pp = perm[pi];
            double e = _fc_est(w, cons, nc, R, pp, 0, NULL, nc, t, und);
            if (best < 0 || e < best) { best = e; memcpy(ord, pp, sizeof ord); }
        }
        if (getenv("DVS_FC_EST")) fprintf(stderr, "[dvs] fc-est %.3g ord %d%d%d\n", best, ord[0], ord[1], ord[2]);
        /* ~3 ns a node: past ~0.3 s the enumeration would hit the cap anyway
         * (a dense relation such as desc's 1000 x 1000 step) */
        if (best > _FC_EST_CAP) { ok = 0; goto done; }
        R->nt = 0;
        uint64_t d[3];
        for (unsigned s = 0; s < n; s++) d[s] = (uint64_t)(R->hi[ord[s]] - R->lo[ord[s]] + 1);
        uint32_t cnt[3] = { 0, 0, 0 };
        uint64_t ix[3] = { 0, 0, 0 };
        int lvl = 0;
        /* the values to try at each level (tn < 0: all) */
        int64_t *tv = (int64_t *)malloc(3 * 2 * _FC_VALS_CAP * sizeof(int64_t));
        uint32_t *at = NULL, *idx = NULL;
        int tn[3] = { -1, -1, -1 };
        if (!tv) { ok = 0; goto done; }
        if (nc > 1 && !_fc_index(w, R, cons, nc, ord[0], &at, &idx)) {
            free(tv); ok = 0; goto done;
        }
        if (full > _FC_SAMP_BOX && n > 1) {
            uint32_t hit = 0;
            for (uint32_t i = 0; i < _FC_SAMP_N; i++) {
                uint64_t r = _fc_mix(0x51ED270B27FE8B5Dull, i) % full;
                for (unsigned q = 0; q < n; q++) {
                    uint64_t dq = (uint64_t)(R->hi[q] - R->lo[q] + 1);
                    t[q] = R->lo[q] + (int64_t)(r % dq); r /= dq;
                }
                if (!_fc_set(w, all, t)) continue;
                uint32_t x0 = (uint32_t)(t[ord[0]] - R->lo[ord[0]]), m = nc, every = nc, j = 0;
                if (at) { every = at[0]; m = every + (at[x0 + 1] - at[x0]); }
                for (; j < m; j++) {
                    uint32_t c = !at ? j : j < every ? idx[j] : idx[at[x0] + (j - every)];
                    evals++;
                    if (dvs_expr_truth3_at(ctx, sp, cons[c].root, w->vids, w->vals, w->ne) == 0) break;
                }
                hit += j == m;
            }
            if (2 * hit > _FC_SAMP_N ||
                (double)hit / _FC_SAMP_N * (double)full > 1.2 * _FC_POST_CAP) {
                free(tv); free(at); free(idx); ok = 0; goto done;
            }
        }
        if (n == 1) tn[0] = _fc_try(w, R, cons, NULL, nc, ord[0], tv);
        unsigned km[3] = { 1u << ord[0], (1u << ord[0]) | (1u << ord[1]), all };
        uint64_t s0 = ctx->ev_steps, tick = 0;
        while (lvl >= 0 && ok) {
            if ((++tick & 1023) == 0 && (evals > _FC_EVAL_CAP ||
                ctx->ev_steps - s0 > _FC_STEP_CAP)) { ok = 0; break; }
            if (ix[lvl] >= (tn[lvl] < 0 ? d[lvl] : (uint64_t)tn[lvl])) { ix[lvl] = 0; lvl--; if (lvl >= 0) ix[lvl]++; continue; }
            t[ord[lvl]] = tn[lvl] < 0 ? R->lo[ord[lvl]] + (int64_t)ix[lvl]
                                      : tv[(size_t)lvl * 2 * _FC_VALS_CAP + ix[lvl]];
            int adv = 0;
            if (!_fc_set(w, km[lvl], t)) adv = 1;
            else {
                /* only the constraints undecided one level up */
                uint32_t m = lvl ? cnt[lvl - 1] : nc;
                const dvs_expr_t *from = lvl ? und + (size_t)(lvl - 1) * nc : NULL;
                dvs_expr_t *to = und + (size_t)lvl * nc, rs;
                cnt[lvl] = 0;
                const uint32_t *own = NULL;
                uint32_t every = m;
                if (at && lvl == 0) {
                    uint32_t x0 = (uint32_t)(t[ord[0]] - R->lo[ord[0]]);
                    every = at[0]; own = idx + at[x0];
                    m = every + (at[x0 + 1] - at[x0]);
                }
                for (uint32_t j = 0; j < m; j++) {
                    dvs_expr_t e = from ? from[j]
                                 : cons[!own ? j : j < every ? idx[j] : own[j - every]].root;
                    int r3 = dvs_expr_truth3r_at(ctx, sp, e, w->vids, w->vals, w->ne, &rs);
                    evals++;
                    if (r3 == 0) { adv = 1; break; }
                    if (r3 == 2 && lvl == (int)n - 1) { ok = 0; break; }
                    if (r3 == 2) to[cnt[lvl]++] = rs;
                }
            }
            if (!ok) break;
            if (!adv && lvl == (int)n - 1) { if (!_fc_push(R, t)) ok = 0; adv = 1; }
            if (adv) { ix[lvl]++; continue; }
            lvl++;
            tn[lvl] = d[lvl] <= 8 ? -1
                    : _fc_try(w, R, cons, und + (size_t)(lvl - 1) * nc, cnt[lvl - 1], ord[lvl],
                              tv + (size_t)lvl * 2 * _FC_VALS_CAP);
        }
        free(tv); free(at); free(idx);
        if (evals > _FC_EVAL_CAP || ctx->ev_steps - s0 > _FC_STEP_CAP) ok = 0;
    }
done:
    ctx->ev_map = NULL;
    free(und);
    return ok;
}

/* ---- 2c.2: chains of factor tables get a redundant reach ----
 * A factor is a step x_k -> x_k+1 (binary) or x_k -c_k-> x_k+1 (ternary,
 * the label c_k is a var in no other factor). Steps linked through their
 * shared x vars into a path, with the same relation and the same roles, get
 * one reach: layers x_0..x_L (F=1), label c_k or a fixed aux 0. */
typedef struct { uint32_t sc[3]; uint8_t ns; uint32_t ri; } _FFac;

/* The limits `_fc_post` puts on the from/to values of a step. */
#define _FC_POST_HI ((int64_t)1 << 40)
static int _fc_link_dom(int64_t lo, int64_t hi) {
    return lo >= 0 && hi >= lo && hi <= _FC_POST_HI && hi - lo < _FC_DOM_CAP;
}

static int _fc_post(dvs_ctx_t *ctx, const _FRel *R, const _FFac *fa, const uint32_t *wf,
                    const int8_t *wfrom, const int8_t *lab, uint32_t L, uint32_t *zero,
                    const _FRel *rel, const uint32_t *un, uint32_t gp, uint32_t gn) {
    const _FFac *f0 = &fa[wf[0]];
    int pf = wfrom[0], pt = -1, pl = lab[wf[0]];
    for (int q = 0; q < f0->ns; q++) if (q != pf && q != pl) pt = q;
    if (pt < 0) return 0;
    int64_t lo = R->lo[pf] < R->lo[pt] ? R->lo[pf] : R->lo[pt];
    int64_t hi = R->hi[pf] > R->hi[pt] ? R->hi[pf] : R->hi[pt];
    if (!_fc_link_dom(lo, hi)) return 0;
    /* one-var factors on the end vars (e.g. the step from a pinned start)
     * become end steps from/to a sentinel state SEN = hi + 1 */
    uint32_t xf = fa[wf[0]].sc[pf], xl = fa[wf[L - 1]].sc[pt];
    /* allowed end values: the var's one-var factor and the projection of
     * the walk's neighbour step (gp before, gn after; UINT32_MAX: none) */
    uint32_t D = (uint32_t)(hi - lo + 1);
    uint8_t *A = (uint8_t *)malloc(2u * (size_t)D), *B = (uint8_t *)malloc(D);
    if (!A || !B) { free(A); free(B); return 0; }
    int U0 = 0, U1 = 0;
    for (int e = 0; e < 2; e++) {
        uint32_t x = e ? xl : xf, g = e ? gn : gp;
        uint8_t *a = A + (size_t)e * D;
        int on = 0;
        memset(a, 1, D);
        const _FFac *gu[2] = { un[x] ? &fa[un[x] - 1] : NULL, g != UINT32_MAX ? &fa[g] : NULL };
        for (int j = 0; j < 2; j++) {
            if (!gu[j]) continue;
            const _FRel *Q = &rel[gu[j]->ri];
            int pq = -1;
            for (int q = 0; q < gu[j]->ns; q++) if (gu[j]->sc[q] == x) pq = q;
            if (!Q->ok || pq < 0) continue;
            memset(B, 0, D);
            for (uint32_t t = 0; t < Q->nt; t++) {
                int64_t v = Q->tup[(size_t)t * Q->n + pq];
                if (v >= lo && v <= hi) B[v - lo] = 1;
            }
            for (uint32_t i = 0; i < D; i++) a[i] &= B[i];
            on = 1;
        }
        if (e) U1 = on; else U0 = on;
    }
    free(B);
    uint32_t h0 = U0 ? 1 : 0, LL = L + h0 + (U1 ? 1 : 0);
    int64_t SEN = hi + 1;
    uint32_t N = D + ((U0 || U1) ? 1 : 0);
    uint32_t E = R->nt + (U0 ? D : 0) + (U1 ? D : 0);
    uint32_t *lay = (uint32_t *)malloc((2u * LL + 1) * sizeof(uint32_t));
    int64_t *st = (int64_t *)malloc((size_t)N * sizeof(int64_t));
    uint32_t *ef = (uint32_t *)malloc(2u * (size_t)E * sizeof(uint32_t) + 4);
    int64_t *el = (int64_t *)malloc((size_t)E * sizeof(int64_t) + 8);
    int rc = 0;
    if (!lay || !st || !ef || !el) goto out;
    uint32_t *lb = lay + LL + 1, *et = ef + E;
    if ((pl < 0 || U0 || U1) && *zero == UINT32_MAX) {
        if (!dvs_ctx_room(ctx, 1)) goto out;
        uint32_t z = ctx->n_vars;
        if (_init_aux_tiered(ctx, &ctx->vars[z], 1, VAR_AUX, 0, 0) != 0) goto out;
        ctx->n_vars = z + 1;
        if (ctx->watcher_heads) ctx->watcher_heads[z] = EXPR_NULL;
        *zero = z;
    }
    for (uint32_t k = 0; k < L; k++) {
        const _FFac *f = &fa[wf[k]];
        lay[h0 + k] = f->sc[pf];
        lb[h0 + k] = pl < 0 ? *zero : f->sc[pl];
        if (k + 1 == L) lay[h0 + L] = f->sc[pt];
    }
    for (uint32_t k = 0; k < L + 1; k++) {
        const Variable *x = &ctx->vars[lay[h0 + k]];
        if (x->width == 0 || x->width > 63 || VAR_IS_TIER2(x->flags)) goto out;
    }
    if (U0 || U1) {
        uint32_t ws = 1;
        while (ws < 62 && ((int64_t)1 << ws) <= SEN) ws++;
        uint32_t ne = (U0 ? 1u : 0u) + (U1 ? 1u : 0u);
        if (!dvs_ctx_room(ctx, ne)) goto out;
        for (uint32_t j = 0; j < ne; j++) {
            uint32_t z = ctx->n_vars;
            if (_init_aux_tiered(ctx, &ctx->vars[z], ws, VAR_AUX, SEN, SEN) != 0) goto out;
            ctx->n_vars = z + 1;
            if (ctx->watcher_heads) ctx->watcher_heads[z] = EXPR_NULL;
            if (j == 0 && U0) { lay[0] = z; lb[0] = *zero; }
            else { lay[LL] = z; lb[LL - 1] = *zero; }
        }
    }
    for (uint32_t i = 0; i < N; i++) st[i] = lo + (int64_t)i;   /* SEN last */
    /* tuples no step can use: the from (to) value is outside every from
     * (to) var's one-var factor (a var without one allows all). The reach
     * stays redundant; a loose step relation (fsm impl: 157k tuples, 70% of
     * the box) otherwise slows search */
    uint8_t *KF = (uint8_t *)calloc(2u * (size_t)D, 1), *KT = KF ? KF + D : NULL;
    if (!KF) goto out;
    for (int e = 0; e < 2; e++) {
        uint8_t *K = e ? KT : KF;
        for (uint32_t k = 0; k < L; k++) {
            uint32_t x = fa[wf[k]].sc[e ? pt : pf];
            const _FRel *Q = un[x] ? &rel[fa[un[x] - 1].ri] : NULL;
            if (!Q || !Q->ok) { memset(K, 1, D); break; }
            for (uint32_t t = 0; t < Q->nt; t++) {
                int64_t v = Q->tup[t];
                if (v >= lo && v <= hi) K[v - lo] = 1;
            }
        }
    }
    uint32_t E0 = 0;
    for (uint32_t e = 0; e < R->nt; e++) {
        const int64_t *t = R->tup + (size_t)e * R->n;
        if (!KF[t[pf] - lo] || !KT[t[pt] - lo]) continue;
        ef[E0] = (uint32_t)(t[pf] - lo); et[E0] = (uint32_t)(t[pt] - lo);
        el[E0] = pl < 0 ? 0 : t[pl];
        E0++;
    }
    free(KF);
    for (uint32_t i = 0; U0 && i < D; i++)
        if (A[i]) { ef[E0] = N - 1; et[E0] = i; el[E0] = 0; E0++; }
    for (uint32_t i = 0; U1 && i < D; i++)
        if (A[D + i]) { ef[E0] = i; et[E0] = N - 1; el[E0] = 0; E0++; }
    rc = dvs_reach_post(ctx, LL + 1, 1, lay, lb, N, st, E0, ef, el, et, 1) == 0;
out:
    free(lay); free(st); free(ef); free(el); free(A);
    return rc;
}

/* Find the chains among the factors fa[0..nf-1] and post them. Returns the
 * number posted; *nsteps the steps they cover, *ndec chains declined. */
static uint32_t _fc_chains(dvs_ctx_t *ctx, const _FFac *fa, uint32_t nf, const _FRel *rel,
                           uint32_t nrel, uint32_t nv, uint32_t *nsteps, uint32_t *ndec) {
    uint32_t npost = 0;
    *nsteps = 0; *ndec = 0;
    uint32_t *occ = (uint32_t *)calloc(nv, sizeof(uint32_t));
    uint32_t *deg = (uint32_t *)calloc(nv, sizeof(uint32_t));
    uint32_t *inc = (uint32_t *)malloc(2u * (size_t)nv * sizeof(uint32_t));
    int8_t *lab = (int8_t *)malloc(nf + 1), *lp = (int8_t *)malloc(nrel + 1);
    int8_t *wfrom = (int8_t *)malloc(nf + 1);
    uint8_t *ok = (uint8_t *)calloc(nf + 1, 1), *vis = (uint8_t *)calloc(nf + 1, 1);
    uint32_t *wf = (uint32_t *)malloc((nf + 1) * sizeof(uint32_t));
    uint32_t zero = UINT32_MAX;
    uint32_t *un = (uint32_t *)calloc(nv, sizeof(uint32_t));
    if (!occ || !deg || !inc || !lab || !lp || !wfrom || !ok || !vis || !wf || !un) goto out;
    for (uint32_t i = 0; i < nf; i++) if (fa[i].ns == 1) un[fa[i].sc[0]] = i + 1;
    for (uint32_t r = 0; r < nrel; r++) lp[r] = -1;
    for (uint32_t i = 0; i < nf; i++) {
        const _FRel *R = &rel[fa[i].ri];
        ok[i] = fa[i].ns >= 2 && R->ok && R->nt > 0 && R->nt <= _FC_POST_CAP;
        if (R->ok && R->nt > _FC_POST_CAP) ++*ndec;
        if (!ok[i]) continue;
        for (int q = 0; q < fa[i].ns; q++) occ[fa[i].sc[q]]++;
    }
    /* labels: interior ternary steps have one private var; ends take the
     * position their relation's interior steps use */
    for (uint32_t i = 0; i < nf; i++) {
        lab[i] = -1;
        if (!ok[i] || fa[i].ns != 3) continue;
        int c1 = 0, p = -1;
        for (int q = 0; q < 3; q++) if (occ[fa[i].sc[q]] == 1) { c1++; p = q; }
        if (c1 == 1) {
            lab[i] = (int8_t)p;
            int8_t *x = &lp[fa[i].ri];
            *x = *x == -1 ? (int8_t)p : (*x == p ? *x : -2);
        }
    }
    for (uint32_t i = 0; i < nf; i++) {
        if (!ok[i] || fa[i].ns != 3 || lab[i] >= 0) continue;
        int8_t p = lp[fa[i].ri];
        if (p >= 0 && occ[fa[i].sc[p]] == 1) lab[i] = p; else ok[i] = 0;
    }
    for (uint32_t i = 0; i < nf; i++) {
        if (!ok[i]) continue;
        for (int q = 0; q < fa[i].ns; q++) {
            if (q == lab[i]) continue;
            uint32_t v = fa[i].sc[q];
            if (deg[v] < 2) inc[2u * v + deg[v]] = i;
            deg[v]++;
        }
    }
    for (uint32_t s = 0; s < nf; s++) {
        if (!ok[s] || vis[s]) continue;
        int ps = -1;
        for (int q = 0; q < fa[s].ns; q++)
            if (q != lab[s] && deg[fa[s].sc[q]] != 2) { ps = q; break; }
        if (ps < 0) continue;                   /* inside a chain or a cycle */
        uint32_t L = 0, f = s;
        int pf = ps;
        for (;;) {
            vis[f] = 1; wf[L] = f; wfrom[L] = (int8_t)pf; L++;
            int pt = -1;
            for (int q = 0; q < fa[f].ns; q++) if (q != pf && q != lab[f]) pt = q;
            uint32_t u = fa[f].sc[pt];
            if (deg[u] != 2) break;
            uint32_t g = inc[2u * u] == f ? inc[2u * u + 1] : inc[2u * u];
            if (!ok[g] || vis[g]) break;
            pf = -1;
            for (int q = 0; q < fa[g].ns; q++) if (q != lab[g] && fa[g].sc[q] == u) pf = q;
            if (pf < 0) break;
            f = g;
        }
        /* split into runs with the same relation and roles */
        /* a run may mix classes of the same constraints over nested domain
         * boxes: the widest box's relation, cut to each step's domains (the
         * layer/label vars' own), is that step's relation */
        for (uint32_t a = 0; a < L; ) {
            uint32_t b = a + 1, best = fa[wf[a]].ri;
            while (b < L && wfrom[b] == wfrom[a] && lab[wf[b]] == lab[wf[a]]) {
                const _FRel *x = &rel[fa[wf[b]].ri], *y = &rel[best];
                if (x->h != y->h || x->n != y->n) break;
                int xin = 1, yin = 1;
                for (int q = 0; q < x->n; q++) {
                    if (x->lo[q] < y->lo[q] || x->hi[q] > y->hi[q]) xin = 0;
                    if (y->lo[q] < x->lo[q] || y->hi[q] > x->hi[q]) yin = 0;
                }
                if (!xin && !yin) break;
                if (!xin) best = fa[wf[b]].ri;
                b++;
            }
            if (b - a >= 2) {
                if (_fc_post(ctx, &rel[best], fa, wf + a, wfrom + a, lab, b - a, &zero, rel, un,
                            a ? wf[a - 1] : UINT32_MAX, b < L ? wf[b] : UINT32_MAX)) {
                    npost++; *nsteps += b - a;
                    if (getenv("DV_LOG"))
                        fprintf(stderr, "[dvs] factor chain: %u steps, %u tuples, %s\n", b - a,
                                rel[best].nt, lab[wf[a]] < 0 ? "binary" : "labelled");
                } else ++*ndec;
            }
            a = b;
        }
    }
out:
    free(occ); free(deg); free(inc); free(lab); free(lp); free(wfrom);
    free(ok); free(vis); free(wf); free(un);
    return npost;
}

/* 1 when a factor over the `ns` vars `sc` can be a step of a posted run:
 * every domain can be tabulated, and two of them can be layers. */
static int _fc_step_doms(dvs_ctx_t *ctx, const uint32_t *sc, int ns) {
    int nl = 0;
    for (int q = 0; q < ns; q++) {
        const Variable *x = &ctx->vars[sc[q]];
        int64_t lo = var_lo64(ctx, x), hi = var_hi64(ctx, x);
        if (hi < lo || (uint64_t)hi - (uint64_t)lo >= _FC_DOM_CAP) return 0;
        nl += _fc_link_dom(lo, hi);
    }
    return nl >= 2;
}

/* Build the entries of the factor cons[0..nc) and return its class hash
 * (w->bad: decline; w->size: formula nodes and select elements). The caller
 * clears the entries with `_fc_unmap`. */
static uint64_t _fc_class_hash(_FWalk *w, const _FCon *cons, uint32_t nc) {
    uint64_t hs = 0;
    w->fns = cons->ns;
    for (int q = 0; q < cons->ns; q++) w->fsc[q] = cons->sc[q];
    w->ne = 0; w->bad = 0; w->size = 0;
    for (uint32_t k = 0; k < nc; k++) {
        w->nodes = 0;
        uint64_t hk = _fc_walk(w, cons[k].root, 1, 0);
        w->size += w->nodes;
        hs += hk * 0x9E3779B97F4A7C15ull + (hk >> 29);   /* order-free */
    }
    for (uint32_t q = 0; q < w->ne; q++)
        if (w->ent[q].kind == 2) w->size += w->ent[q].n;
    return _fc_mix(hs, nc);
}
static void _fc_unmap(_FWalk *w) {
    for (uint32_t q = 0; q < w->ne; q++) w->map[w->vids[q]] = 0;
    w->ne = 0;
}

/* The class hash of a group, known before it is tabulated. */
typedef struct { uint64_t h; int st; } _FPre;    /* st 0: not yet, 1: known, 2: declined */
/* formulas larger than this are not hashed ahead: desc has a step of 40k
 * nodes per layer, which the declined-class shortcut never walks again */
#define _FC_PRE_NODES 4096

/* Can the factors a and b, which meet at a var that is at position qa of a
 * and qb of b, be two steps of one run? Only then is a table of either any
 * use. The tests are those of `_fc_chains` and `_fc_post`, so a no loses no
 * chain: the layer values fit, one class hash. The two domain boxes need not
 * be nested: a third step of the run may hold both. */
static int _fc_same_step(_FWalk *w, const _FCon *a, uint32_t na, _FPre *pa, int qa,
                         const _FCon *b, uint32_t nb, _FPre *pb, int qb, uint32_t size) {
    dvs_ctx_t *ctx = w->ctx;
    for (int q = 0; q < a->ns; q++) {
        const Variable *x = &ctx->vars[a->sc[q]], *y = &ctx->vars[b->sc[q]];
        int64_t xl = var_lo64(ctx, x), xh = var_hi64(ctx, x);
        int64_t yl = var_lo64(ctx, y), yh = var_hi64(ctx, y);
        if (xh < xl || yh < yl || (uint64_t)xh - (uint64_t)xl >= _FC_DOM_CAP ||
            (uint64_t)yh - (uint64_t)yl >= _FC_DOM_CAP) return 0;
        if ((q == qa || q == qb) && (!_fc_link_dom(xl, xh) || !_fc_link_dom(yl, yh))) return 0;
    }
    if (size > _FC_PRE_NODES) return 1;
    for (int i = 0; i < 2; i++) {
        _FPre *p = i ? pb : pa;
        if (!p->st) {
            p->h = i ? _fc_class_hash(w, b, nb) : _fc_class_hash(w, a, na);
            p->st = w->bad ? 2 : 1;
            _fc_unmap(w);
        }
        if (p->st == 2) return 0;
    }
    return pa->h == pb->h;
}

/* cov: vars `_table_chains` already chained (their factors are skipped) */
static int _factor_chains(dvs_ctx_t *ctx, dvs_problem_t *sp, const uint8_t *cov) {
    if (!_table_reach_on() || !ctx->pin_has) return 0;
    uint32_t nv = ctx->pin_n < ctx->n_vars ? ctx->pin_n : ctx->n_vars;
    /* A run is two factors over 2-3 vars that share one but have different
     * scopes, so it needs 3 vars and 2 weak constraints; a plain comparison
     * is weak only over a select's result (_fc_walk). */
    if (nv < 3 || !_has_clauses(sp, 2, 0) || getenv("DVS_FC_OFF")) return 0;
    /* and 3 vars whose values `_fc_post` takes as layers */
    uint32_t nlay = 0;
    for (uint32_t v = 0; v < nv && nlay < 3; v++)
        nlay += !ctx->pin_has[v] && _resolve(ctx, v) == v &&
                _fc_link_dom(var_lo64(ctx, &ctx->vars[v]), var_hi64(ctx, &ctx->vars[v]));
    if (nlay < 3) return 0;
    uint64_t t0 = ctx->ev_steps;
    const char *log = getenv("DV_LOG");
    _FWalk w; memset(&w, 0, sizeof w);
    w.ctx = ctx; w.sp = sp; w.nv = nv;
    w.sel = (_TLook *)calloc(nv, sizeof(_TLook));
    w.sel_ok = (uint8_t *)calloc(nv, 1);
    w.mark = (uint32_t *)calloc(nv, sizeof(uint32_t));
    w.map = (uint32_t *)calloc(nv, sizeof(uint32_t));
    _FCon *con = NULL; uint32_t ncon = 0, ccap = 0;
    _FRel *rel = NULL; uint32_t nrel = 0, rcap = 0;
    uint32_t nwide = 0;                  /* weak constraints over 2-3 vars, fit for a step */
    uint32_t nfac = 0, ndecl = 0, nhit = 0, npost = 0, nstep = 0, npdec = 0;
    _FFac *fa = NULL; uint32_t nfa = 0;
    uint8_t *cand = NULL;
    _FPre *pre = NULL;
    uint8_t *tabbed = NULL;
    if (!w.sel || !w.sel_ok || !w.mark || !w.map) goto out;
    {
        _TChain tc = { ctx, sp, nv, NULL };
        for (dvs_expr_t c = sp->constraints_head; c != EXPR_NULL; ) {
            const ConstraintSpec *cs = (const ConstraintSpec *)dvs_pool_ptr(&sp->pool, c);
            c = cs->next;
            const ExprArraySelect *as = (const ExprArraySelect *)_tc_node(&tc, cs->root, EXPR_ARRAY_SELECT);
            uint32_t r, h;
            if (as && as->n_elems && _is_var(sp, as->result, &r) && _is_var(sp, as->index, &h)) {
                r = _resolve(ctx, r);
                if (r < nv && w.sel[r].n == 0) {
                    w.sel[r].base = as->base_var_id; w.sel[r].n = as->n_elems;
                    w.sel[r].h = _resolve(ctx, h);
                }
            }
        }
    }
    /* collect weak constraints over 2-3 free vars */
    for (dvs_expr_t c = sp->constraints_head; c != EXPR_NULL; ) {
        const ConstraintSpec *cs = (const ConstraintSpec *)dvs_pool_ptr(&sp->pool, c);
        c = cs->next;
        w.stamp++; w.ns = 0; w.nodes = 0; w.bad = 0; w.weak = 0; w.sig = 0;
        _fc_scope(&w, cs->root);
        if (w.bad || !w.weak || w.ns < 1) continue;
        if (ncon == ccap) {
            ccap = ccap ? 2 * ccap : 256;
            _FCon *p = (_FCon *)realloc(con, ccap * sizeof(_FCon));
            if (!p) goto out;
            con = p;
        }
        _FCon *f = &con[ncon++];
        f->ns = w.ns; f->root = cs->root; f->grp = 0; f->nodes = w.nodes; f->sig = w.sig;
        f->sc[0] = f->sc[1] = f->sc[2] = UINT32_MAX;
        for (int i = 0; i < w.ns; i++) f->sc[i] = w.sc[i];
        for (int i = 1; i < w.ns; i++)             /* sort the scope */
            for (int j = i; j > 0 && f->sc[j - 1] > f->sc[j]; j--) {
                uint32_t x = f->sc[j]; f->sc[j] = f->sc[j - 1]; f->sc[j - 1] = x;
            }
        /* a one-var factor is only ever read beside a chain's steps */
        if (f->ns > 1 && _fc_plain(&w, cs->root)) { ncon--; continue; }
        nwide += f->ns > 1 && _fc_step_doms(ctx, f->sc, f->ns);
    }
    if (nwide < 2) goto out;             /* a run is two such factors at least */
    _fc_sort(con, ncon, _fc_con_cmp);
    /* group ids: the first index of the group; a pair inside a triple joins it */
    {
        uint32_t first2 = ncon;
        for (uint32_t i = 0; i < ncon; i++) {
            con[i].grp = (i && !_fc_con_cmp(&con[i], &con[i - 1])) ? con[i - 1].grp : i;
            if (con[i].ns == 3 && first2 == ncon) first2 = i;
        }
        uint32_t *join = (uint32_t *)malloc((size_t)ncon * sizeof(uint32_t));
        if (!join) goto out;
        for (uint32_t i = 0; i < ncon; i++) join[i] = UINT32_MAX;
        static const int pr[3][2] = { {0, 1}, {0, 2}, {1, 2} };
        for (uint32_t i = first2; i < ncon; i++) {
            if (con[i].grp != i) continue;
            for (int q = 0; q < 3; q++) {
                _FCon key; memset(&key, 0, sizeof key);
                key.ns = 2; key.sc[0] = con[i].sc[pr[q][0]]; key.sc[1] = con[i].sc[pr[q][1]];
                key.sc[2] = UINT32_MAX;
                _FCon *m = (_FCon *)bsearch(&key, con, first2, sizeof(_FCon), _fc_con_cmp);
                if (m && join[m->grp] == UINT32_MAX) join[m->grp] = i;
            }
        }
        for (uint32_t i = 0; i < first2; i++) {
            uint32_t g = join[con[i].grp];
            if (g == UINT32_MAX) continue;
            con[i].grp = g; con[i].ns = 3;
            memcpy(con[i].sc, con[g].sc, sizeof con[i].sc);
        }
        free(join);
    }
    _fc_sort(con, ncon, _fc_grp_cmp);
    /* shape pre-pass (scopes only, before any tabulation): a factor can be
     * a chain step only if one of its link vars (not a ternary's private
     * label) is shared with exactly one other factor; a one-var factor is
     * kept only on a var of such a step. Saves tabulating a mesh's many
     * dense hop factors that never form a chain. (A var shared by 3
     * factors of which one would be declined is missed: not chained.)
     * And a run posts only from 2 steps of one relation (`_fc_chains`), so
     * keep a factor only if it, or a factor it shares a var with, meets
     * one of the same class (`_fc_same_step`) at such a link var, which is
     * the `to` of one and the `from` of the other, so not at one scope
     * position in both. A chain whose steps all differ, or whose values are
     * out of `_fc_post`'s range, then tabulates nothing. */
    cand = (uint8_t *)calloc(ncon, 1);
    pre = (_FPre *)calloc(ncon, sizeof(_FPre));
    {
        /* occ, deg, link[2] per var; constraints and nodes per group */
        uint32_t *occ = (uint32_t *)calloc(4u * (size_t)nv + 2u * (size_t)ncon, sizeof(uint32_t));
        uint8_t *onc = (uint8_t *)calloc(nv, 1);
        uint64_t *gsig = (uint64_t *)calloc(ncon, sizeof(uint64_t));
        if (!cand || !pre || !occ || !onc || !gsig) { free(occ); free(onc); free(gsig); goto out; }
        uint32_t *deg = occ + nv, *link = deg + nv, *gnc = link + 2u * (size_t)nv, *gsz = gnc + ncon;
        for (int pass = 0; pass < 4; pass++)
            for (uint32_t i = 0; i < ncon; ) {
                uint32_t j = i;
                while (j < ncon && con[j].grp == con[i].grp) j++;
                const _FCon *cs = con + i;
                uint32_t g = i;
                i = j;
                if (pass == 3) {
                    int on = 0;
                    for (int q = 0; q < cs->ns; q++) on |= onc[cs->sc[q]];
                    if (cs->ns < 2 || !on) cand[g] = (uint8_t)on;
                    continue;
                }
                if (cs->ns < 2) continue;
                if (pass == 0) {
                    gnc[g] = j - g;
                    for (uint32_t k = g; k < j; k++) { gsz[g] += con[k].nodes; gsig[g] += con[k].sig; }
                }
                int lb = -1, like = 0;
                if (pass > 0 && cs->ns == 3) {
                    int c1 = 0;
                    for (int q = 0; q < 3; q++) if (occ[cs->sc[q]] == 1) { c1++; lb = q; }
                    if (c1 != 1) lb = -1;
                }
                for (int q = 0; q < cs->ns; q++) {
                    uint32_t v = cs->sc[q];
                    if (pass == 0) occ[v]++;
                    else if (q == lb) continue;
                    else if (pass == 1) {
                        if (deg[v] < 2) link[2u * (size_t)v + deg[v]] = g;
                        deg[v]++;
                    } else if (deg[v] == 2) {
                        uint32_t o = link[2u * (size_t)v] == g ? link[2u * (size_t)v + 1]
                                                               : link[2u * (size_t)v];
                        cand[g] = 1;
                        if (!like && con[o].ns == cs->ns && con[o].sc[q] != v &&
                            gnc[o] == gnc[g] && gsz[o] == gsz[g] && gsig[o] == gsig[g]) {
                            int qo = 0;
                            while (con[o].sc[qo] != v) qo++;
                            like = _fc_same_step(&w, cs, gnc[g], &pre[g], q,
                                                 con + o, gnc[o], &pre[o], qo, gsz[g]);
                        }
                    }
                }
                if (pass == 2 && cov)
                    for (int q = 0; q < cs->ns; q++) if (cov[cs->sc[q]]) cand[g] = 0;
                if (pass == 2 && cand[g] && like)
                    for (int q = 0; q < cs->ns; q++) onc[cs->sc[q]] = 1;
            }
        free(occ); free(onc); free(gsig);
    }
    fa = (_FFac *)malloc((size_t)ncon * sizeof(_FFac));
    if (!fa) goto out;
    /* one-var factors last, and only on a var of a factor that has a table:
     * nothing else reads them */
    tabbed = (uint8_t *)calloc(nv, 1);
    if (!tabbed) goto out;
    for (int one = 0; one < 2; one++)
    for (uint32_t i = 0; i < ncon; ) {
        uint32_t j = i;
        while (j < ncon && con[j].grp == con[i].grp) j++;
        uint32_t nc = j - i;
        const _FCon *cs = con + i;
        const _FPre *pr = &pre[i];
        int skip = !cand[i] || (cs->ns == 1) != one || (one && !tabbed[cs->sc[0]]);
        i = j;
        if (skip) continue;
        nfac++;
        uint64_t f0 = ctx->ev_steps;
        /* the factor's scope and domains */
        _FRel R; memset(&R, 0, sizeof R);
        R.n = cs->ns;
        int ok = 1;
        for (int q = 0; q < R.n; q++) {
            const Variable *xv = &ctx->vars[cs->sc[q]];
            R.lo[q] = var_lo64(ctx, xv); R.hi[q] = var_hi64(ctx, xv);
            if (R.hi[q] < R.lo[q] || R.hi[q] - R.lo[q] >= _FC_DOM_CAP) ok = 0;
        }
        /* entries + class hash */
        w.ne = 0; w.bad = 0;
        uint64_t sz = 0;
        _FRel *got = NULL;
        /* a declined class already met twice: take another factor of its size
         * and domains for one more, without walking its formulas again (desc
         * has a step formula of 40k nodes per layer) */
        for (uint32_t k = 0; k < nc; k++) sz += cs[k].nodes;
        for (uint32_t r = 0; r < nrel && ok && !got; r++) {
            _FRel *x = &rel[r];
            if (!x->ok && x->again && x->sz == sz && x->nc == nc && x->n == R.n &&
                !memcmp(x->lo, R.lo, sizeof R.lo) && !memcmp(x->hi, R.hi, sizeof R.hi)) got = x;
        }
        R.h = pr->h; R.sz = sz; R.nc = nc;
        if (pr->st == 2) ok = 0;
        if (ok && !got && !pr->st) {
            R.h = _fc_class_hash(&w, cs, nc);
            if (w.bad) ok = 0;
        }
        int hit = got != NULL, fn = 0;
        if (ok && !got) {
            for (uint32_t r = 0; r < nrel && !got; r++) {
                _FRel *x = &rel[r];
                if (x->h == R.h && x->n == R.n && !memcmp(x->lo, R.lo, sizeof R.lo) &&
                    !memcmp(x->hi, R.hi, sizeof R.hi)) got = x;
            }
            if (got) hit = got->again = 1;
            else {
                R.ok = _fc_tab_bits(&w, cs, nc, &R);
                if (!R.ok) {
                    /* the size and entries, when the hash was made earlier */
                    if (pr->st) { _fc_unmap(&w); _fc_class_hash(&w, cs, nc); }
                    R.ok = _fc_tab(&w, cs, nc, &R, &fn);
                }
                if (R.ok && getenv("DVS_FC_CHECK")) {
                    for (uint32_t k = 0; k < nc; k++) _fc_walk(&w, cs[k].root, 1, 0);
                    /* debug: brute force over the whole product */
                    uint64_t d[3] = { 1, 1, 1 }, P = 1, cnt = 0;
                    for (int q = 0; q < R.n; q++) { d[q] = (uint64_t)(R.hi[q] - R.lo[q] + 1); P *= d[q]; }
                    ctx->ev_map = w.map;
                    for (uint64_t q = 0; q < P; q++) {
                        int64_t t[3]; uint64_t r = q;
                        for (int z = R.n - 1; z >= 0; z--) { t[z] = R.lo[z] + (int64_t)(r % d[z]); r /= d[z]; }
                        if (!_fc_set(&w, (1u << R.n) - 1, t)) continue;
                        int all1 = 1;
                        for (uint32_t k = 0; k < nc && all1; k++)
                            all1 = dvs_expr_truth_at(ctx, sp, cs[k].root, w.vids, w.vals, w.ne) == 1;
                        cnt += all1;
                    }
                    ctx->ev_map = NULL;
                    fprintf(stderr, "[dvs] factor-check: %s %llu vs %u\n",
                            cnt == R.nt ? "ok" : "MISMATCH", (unsigned long long)cnt, R.nt);
                }
                if (nrel == rcap) {
                    rcap = rcap ? 2 * rcap : 16;
                    _FRel *p = (_FRel *)realloc(rel, rcap * sizeof(_FRel));
                    if (!p) { free(R.tup); _fc_unmap(&w); goto out; }
                    rel = p;
                }
                rel[nrel] = R;
                got = &rel[nrel++];
            }
        }
        _fc_unmap(&w);
        if (!got || !got->ok) ndecl++;
        else {
            _FFac *x = &fa[nfa++];
            memcpy(x->sc, cs->sc, sizeof x->sc); x->ns = cs->ns; x->ri = (uint32_t)(got - rel);
            for (int q = 0; q < cs->ns; q++) tabbed[cs->sc[q]] = 1;
        }
        nhit += hit;
        if (log) {
            char sc[64], dm[96];
            if (cs->ns == 3) {
                snprintf(sc, sizeof sc, "%u,%u,%u", cs->sc[0], cs->sc[1], cs->sc[2]);
                snprintf(dm, sizeof dm, "%lld x %lld x %lld", (long long)(R.hi[0] - R.lo[0] + 1),
                         (long long)(R.hi[1] - R.lo[1] + 1), (long long)(R.hi[2] - R.lo[2] + 1));
            } else if (cs->ns == 1) {
                snprintf(sc, sizeof sc, "%u", cs->sc[0]);
                snprintf(dm, sizeof dm, "%lld", (long long)(R.hi[0] - R.lo[0] + 1));
            } else {
                snprintf(sc, sizeof sc, "%u,%u", cs->sc[0], cs->sc[1]);
                snprintf(dm, sizeof dm, "%lld x %lld", (long long)(R.hi[0] - R.lo[0] + 1),
                         (long long)(R.hi[1] - R.lo[1] + 1));
            }
            fprintf(stderr, "[dvs] factor: scope %s dom %s cons %u tuples %d%s%s %llu evals\n",
                    sc, dm, nc, got && got->ok ? (int)got->nt : -1, hit ? " cached" : "",
                    fn ? " functional" : "", (unsigned long long)(ctx->ev_steps - f0));
        }
    }
    if (nfa) npost = _fc_chains(ctx, fa, nfa, rel, nrel, nv, &nstep, &npdec);
out:
    if (nfac && log)
        fprintf(stderr, "[dvs] factors: %u (%u classes, %u cached, %u declined) chains %u "
                "(%u steps, %u declined) %llu evals\n", nfac, nrel, nhit, ndecl, npost, nstep, npdec,
                (unsigned long long)(ctx->ev_steps - t0));
    for (uint32_t r = 0; r < nrel; r++) free(rel[r].tup);
    free(rel); free(con); free(fa); free(cand); free(pre); free(tabbed);
    free(w.sel); free(w.sel_ok); free(w.mark); free(w.map);
    free(w.ent); free(w.vids); free(w.vals);
    ctx->ev_map = NULL;
    return 0;
}

/* Find every chain and post its reach. Returns the number posted.
 * cov (pin_n entries, may be NULL): marks the hop vars of posted chains. */
static int _table_chains(dvs_ctx_t *ctx, dvs_problem_t *sp, uint8_t *cov) {
    if (!_table_reach_on() || !ctx->pin_has) return 0;
    _TChain t = { ctx, sp, ctx->pin_n, NULL };
    uint32_t nv = t.nv;
    /* A chain has two hop vars and one each of N, X and C, all ORs, and a
     * constraint matches at most one of them (_tc_match). */
    if (nv < 2 || !_has_clauses(sp, 3, 1) || getenv("DVS_TC_OFF")) return 0;
    t.sel = (_TLook *)calloc(nv, sizeof(_TLook));
    _THop *hp = (_THop *)calloc(nv, sizeof(_THop));
    uint8_t *has_s = (uint8_t *)calloc(nv, 1);
    int64_t *sv = (int64_t *)calloc(nv, sizeof(int64_t));
    uint32_t *s_srcb = (uint32_t *)calloc(nv, sizeof(uint32_t));
    uint32_t *s_n = (uint32_t *)calloc(nv, sizeof(uint32_t));
    uint32_t *hs = (uint32_t *)calloc(nv, sizeof(uint32_t));
    int posted = 0;
    if (!t.sel || !hp || !has_s || !sv || !s_srcb || !s_n || !hs) goto out;
    for (dvs_expr_t c = sp->constraints_head; c != EXPR_NULL; ) {
        const ConstraintSpec *cs = (const ConstraintSpec *)dvs_pool_ptr(&sp->pool, c);
        c = cs->next;
        const ExprArraySelect *as = (const ExprArraySelect *)_tc_node(&t, cs->root, EXPR_ARRAY_SELECT);
        uint32_t r, h;
        if (as && as->n_elems && _is_var(sp, as->result, &r) && _is_var(sp, as->index, &h)) {
            r = _resolve(ctx, r);
            if (r < nv && t.sel[r].n == 0) {
                t.sel[r].base = as->base_var_id; t.sel[r].n = as->n_elems;
                t.sel[r].h = _resolve(ctx, h);
            }
        }
    }
    for (dvs_expr_t c = sp->constraints_head; c != EXPR_NULL; ) {
        const ConstraintSpec *cs = (const ConstraintSpec *)dvs_pool_ptr(&sp->pool, c);
        c = cs->next;
        _tc_match(&t, cs->root, hp, has_s, sv, s_srcb, s_n);
    }
    /* A hop links on when C, N and X agree on next hop, K, e and dst. */
    for (uint32_t h = 0; h < nv; h++) {
        _THop *x = &hp[h];
        int ok = x->has_c && x->has_n && x->has_x && x->kn == x->K && x->kx == x->K &&
                 x->dstb_x == x->dstb && x->n_x == x->n && x->e_x == x->e &&
                 x->nxt_n == x->nxt && x->nxt_x == x->nxt && x->nxt < nv;
        x->has_c = (uint8_t)ok;
        if (ok) hp[x->nxt].is_next = 1;
    }
    for (uint32_t h0 = 0; h0 < nv; h0++) {
        if (!has_s[h0] || !hp[h0].has_c || hp[h0].is_next) continue;
        const _THop *x0 = &hp[h0];
        if (s_srcb[h0] != x0->srcb || s_n[h0] != x0->n) continue;
        uint32_t L = 0, h = h0;
        int ok = 1, use_p = 1;
        for (;;) {
            if (L >= nv) { ok = 0; break; }        /* a cycle */
            hs[L++] = h;
            const _THop *x = &hp[h];
            if (!x->has_p || x->prtb != x0->prtb || x->part != x0->part || x->kp != x0->K)
                use_p = 0;
            if (!x->has_c) break;                  /* the last hop */
            if (x->srcb != x0->srcb || x->dstb != x0->dstb || x->n != x0->n ||
                x->K != x0->K || x->e != x0->e) { ok = 0; break; }
            h = x->nxt;
        }
        if (!ok || L < 2) continue;
        if (_tc_post(&t, hs, L, sv[h0], x0, use_p)) {
            posted++;
            if (cov) for (uint32_t i = 0; i < L; i++) cov[hs[i]] = 1;
        }
    }
out:
    free(t.sel); free(hp); free(has_s); free(sv); free(s_srcb); free(s_n); free(hs);
    return posted;
}

static uint32_t _value_to_var_x(dvs_ctx_t *ctx, dvs_problem_t *sp,
                                dvs_expr_t ref, uint32_t width) {
    if (ref == EXPR_NULL || dvs_stack_low(&ctx->stack_guard)) return EXPR_NULL;
    ExprKind k = *(ExprKind *)dvs_pool_ptr(&sp->pool, ref);

    if (ctx->n_wide_split) {
        uint32_t sg;
        if (_is_split_var(ctx, sp, ref)) return EXPR_NULL;
        if (k == EXPR_BINARY && _split_cmp_bool(ctx, sp, ref, &sg)) {
            if (sg != EXPR_NULL) _rel_note(ctx, sp, ref, sg);
            return sg;                     /* a comparison's value is 0 or 1 */
        }
    }
    if (k == EXPR_VAR) {
        ExprVar *ev = (ExprVar *)dvs_pool_ptr(&sp->pool, ref);
        return _resolve(ctx, ev->var_id);
    }
    if (k == EXPR_CONST) {
        ExprConst *ec = (ExprConst *)dvs_pool_ptr(&sp->pool, ref);
        if (ec->width) return _const_singleton_var(ctx, sp, ref, ec->width);
        if (!dvs_ctx_room(ctx, 1)) return EXPR_NULL;
        uint32_t cv_id = ctx->n_vars;
        uint32_t w = width ? width : 32;
        if (_init_aux_tiered(ctx, &ctx->vars[cv_id], w, VAR_AUX,
                             ec->value, ec->value) != 0)
            return EXPR_NULL;   /* B24 */
        ctx->n_vars = cv_id + 1;
        if (ctx->watcher_heads) ctx->watcher_heads[cv_id] = EXPR_NULL;
        return cv_id;
    }
    if (k == EXPR_UNARY) {
        /* `~c` / `-c` over a sized constant: fold it to a constant. The SMT2
         * lowering of bvudiv (and so bvsdiv) gives a zero divisor the value
         * `~0`, and with no arm here every division by a variable was left
         * uncompiled. Folded exactly as model validation evaluates it: in the
         * constant's own type, wrapped. A sized constant only, and only at
         * the requested width: an unsized one takes its width from context
         * (SV elaboration has already rewritten those). */
        ExprUnary *eu = (ExprUnary *)dvs_pool_ptr(&sp->pool, ref);
        int64_t fv; uint32_t fw; uint8_t fs;
        if (_fold_const_unary(sp, ref, &fv, &fw, &fs)) {
            if (width && width != fw) return EXPR_NULL;
            if (!dvs_ctx_room(ctx, 1)) return EXPR_NULL;
            uint32_t cv_id = ctx->n_vars;
            if (_init_aux_tiered(ctx, &ctx->vars[cv_id], fw,
                                 (uint8_t)(VAR_AUX | (fs ? VAR_SIGNED : 0)), fv, fv) != 0)
                return EXPR_NULL;
            ctx->n_vars = cv_id + 1;
            if (ctx->watcher_heads) ctx->watcher_heads[cv_id] = EXPR_NULL;
            return cv_id;
        }
        /* `~x` of a value: the bnot propagator, the same link a top-level
         * `r == ~x` gets. r takes x's width and signedness. bnot reverses the
         * order exactly: ~x == -x-1 when signed, (2^w-1) - x when unsigned --
         * at 64 bits too, since the bound patterns are then ordered unsigned
         * (var_b_lt). */
        if (eu->op == DVS_UN_INVERT) {
            uint32_t a_id = _value_to_var(ctx, sp, eu->operand, width);
            if (a_id == EXPR_NULL) return EXPR_NULL;
            uint32_t w = ctx->vars[a_id].width;
            uint8_t a_sf = ctx->vars[a_id].flags & VAR_SIGNED;
            if ((width && width != w) || w == 0 || w > 64) return EXPR_NULL;
            if (!dvs_ctx_room(ctx, 1)) return EXPR_NULL;      /* may move vars */
            uint32_t r_id = ctx->n_vars;
            int64_t lo, hi;
            if (a_sf) {
                hi = (w >= 64) ? INT64_MAX : ((int64_t)1 << (w - 1)) - 1;
                lo = -hi - 1;
            } else {
                lo = 0; hi = (w >= 64) ? (int64_t)UINT64_MAX : (int64_t)((1ULL << w) - 1);
            }
            if (_init_aux_tiered(ctx, &ctx->vars[r_id], w,
                                 (uint8_t)(VAR_AUX | a_sf), lo, hi) != 0)
                return EXPR_NULL;
            ctx->n_vars = r_id + 1;
            if (ctx->watcher_heads) ctx->watcher_heads[r_id] = EXPR_NULL;
            prop_add_bounds_bnot_64(ctx, r_id, a_id, 0);
            return r_id;
        }
        return EXPR_NULL;
    }
    if (k == EXPR_ITE) {
        /* A lookup into a constant table over one var: one reach. */
        uint32_t tr = _ite_table(ctx, sp, ref, width);
        if (tr != EXPR_NULL) return tr;
        ExprITE *ite = (ExprITE *)dvs_pool_ptr(&sp->pool, ref);

        /* Resolve condition to a boolean var ID. */
        uint32_t cond_id = EXPR_NULL;
        uint32_t cmp_vid; int64_t cmp_cv;
        int cond_ok = 0;

        if (_is_var(sp, ite->cond, &cond_id)) {
            /* true when not 0: the propagator reads a 0/1 guard */
            cond_id = _nonzero_guard(ctx, _resolve(ctx, cond_id));
            cond_ok = cond_id != EXPR_NULL;
        } else {
            /* Try the general Boolean materialiser first (handles AND/OR/
             * NOT and nested comparisons). Fall back to the legacy
             * single-comparison path below only if that fails. */
            uint32_t b = _bool_to_var(ctx, sp, ite->cond);
            if (b != EXPR_NULL) {
                cond_id = b;
                cond_ok = 1;
            }
            ExprKind ck = *(ExprKind *)dvs_pool_ptr(&sp->pool, ite->cond);
            uint32_t sg;
            if (!cond_ok && ck == EXPR_BINARY && ctx->n_wide_split
                    && _split_cmp_bool(ctx, sp, ite->cond, &sg)) {
                if (sg == EXPR_NULL) return EXPR_NULL;
                _rel_note(ctx, sp, ite->cond, sg);
                cond_id = sg;
                cond_ok = 1;
            }
            if (!cond_ok && ck == EXPR_BINARY && dvs_ctx_room(ctx, 2)) {
                ExprBinary *cmp = (ExprBinary *)dvs_pool_ptr(&sp->pool, ite->cond);
                if (cmp->op == DVS_BIN_EQ) {
                    int is_vc = _is_var(sp, cmp->lhs, &cmp_vid) &&
                                _is_const(sp, cmp->rhs, &cmp_cv);
                    int is_cv = !is_vc && _is_const(sp, cmp->lhs, &cmp_cv) &&
                                _is_var(sp, cmp->rhs, &cmp_vid);
                    if (is_vc || is_cv) {
                        cmp_vid = _resolve(ctx, cmp_vid);
                        uint32_t cv_w = ctx->vars[cmp_vid].width;
                        /* Guard boolean [0,1] — VAR_AUX: determined by propagation */
                        uint32_t gid = ctx->n_vars;
                        _init_tier0(&ctx->vars[gid], 1, VAR_AUX, 0, 1);
                        ctx->n_vars = gid + 1;
                        if (ctx->watcher_heads) ctx->watcher_heads[gid] = EXPR_NULL;
                        /* Const-var for comparison value — VAR_AUX singleton */
                        uint32_t cvc_id = ctx->n_vars;
                        if (_init_aux_tiered(ctx, &ctx->vars[cvc_id], cv_w,
                                             VAR_AUX, cmp_cv, cmp_cv) != 0)
                            return EXPR_NULL;   /* B24 */
                        ctx->n_vars = cvc_id + 1;
                        if (ctx->watcher_heads) ctx->watcher_heads[cvc_id] = EXPR_NULL;
                        /* guard ↔ (cmp_vid == cmp_cv) */
                        prop_add_reification_eq_32(ctx, gid, cmp_vid, cvc_id, 0);
                        cond_id = gid;
                        cond_ok = 1;
                    } else {
                        /* var-var EQ condition: guard ↔ (lhs_var == rhs_var)
                         * — needed for `select(store(rf, w_addr, w_data), r_addr)`
                         * rewrites which produce an outer ITE with cond
                         * `(= w_addr r_addr)`. */
                        uint32_t lhs_vid, rhs_vid;
                        if (_is_var(sp, cmp->lhs, &lhs_vid) &&
                            _is_var(sp, cmp->rhs, &rhs_vid) &&
                            dvs_ctx_room(ctx, 1)) {
                            lhs_vid = _resolve(ctx, lhs_vid);
                            rhs_vid = _resolve(ctx, rhs_vid);
                            uint32_t gid = ctx->n_vars;
                            _init_tier0(&ctx->vars[gid], 1, VAR_AUX, 0, 1);
                            ctx->n_vars = gid + 1;
                            if (ctx->watcher_heads) ctx->watcher_heads[gid] = EXPR_NULL;
                            prop_add_reification_eq_32(ctx, gid, lhs_vid, rhs_vid, 0);
                            _rel_note(ctx, sp, ite->cond, gid);
                            cond_id = gid;
                            cond_ok = 1;
                        }
                    }
                }
            }
        }
        if (!cond_ok) return EXPR_NULL;

        uint32_t then_id = _value_to_var(ctx, sp, ite->then_e, width);
        if (then_id == EXPR_NULL) return EXPR_NULL;
        uint32_t else_id = _value_to_var(ctx, sp, ite->else_e, width);
        if (else_id == EXPR_NULL) return EXPR_NULL;

        /* Create result var for this ITE — VAR_AUX: determined by propagation.
         * It is signed when the ITE is (both arms signed, dvs_sv.h), with the
         * signed range: an unsigned [0, 2^w-1] aux could not hold a negative
         * arm, and an SV cast above would read it with the wrong sign. */
        if (!dvs_ctx_room(ctx, 1)) return EXPR_NULL;
        uint32_t r_id = ctx->n_vars;
        /* With no width asked for (a shift amount, an extract's operand),
         * the ITE is as wide as its wider arm. A 32-bit default could not
         * hold a 64-bit arm's value, and ite_value compared that arm's
         * unsigned 64-bit bounds (hi 2^64-1, stored -1) in the narrow
         * result's order: `y >= z << (c ? z : 0)` came back unsat. */
        uint32_t w = width;
        if (!w) {
            uint32_t tw = ctx->vars[then_id].width, ew = ctx->vars[else_id].width;
            w = tw > ew ? tw : ew;
            if (!w) w = 32;
        }
        int sgn = _expr_has_signed(ctx, sp, ref, 0)
               && (ctx->vars[then_id].flags & VAR_SIGNED)
               && (ctx->vars[else_id].flags & VAR_SIGNED);
        int64_t min_val = 0;
        int64_t max_val = (w >= 64) ? (int64_t)UINT64_MAX
                        : (int64_t)((1ULL << w) - 1);
        if (sgn) {
            /* Signed ITE values of 63-64 bits sit next to the int64-domain
             * hazard (docs/signed_unsigned_ops_design.md, step 4): SMOD lowered
             * from typed operators came back wrongly UNSAT there. Decline. */
            max_val = (w >= 64) ? INT64_MAX : ((int64_t)1 << (w - 1)) - 1;
            min_val = -max_val - 1;
        }
        if (_init_aux_tiered(ctx, &ctx->vars[r_id], w,
                             (uint8_t)(VAR_AUX | (sgn ? VAR_SIGNED : 0)),
                             min_val, max_val) != 0)
            return EXPR_NULL;   /* B24 */
        ctx->n_vars = r_id + 1;
        if (ctx->watcher_heads) ctx->watcher_heads[r_id] = EXPR_NULL;
        prop_add_ite_value_64(ctx, r_id, cond_id, then_id, else_id, 0);
        _rel_note_eq(ctx, cond_id, 0, r_id, then_id);
        _rel_note_eq(ctx, cond_id, 1, r_id, else_id);
        return r_id;
    }
    if (k == EXPR_EXTRACT) {
        ExprExtract *ex = (ExprExtract *)dvs_pool_ptr(&sp->pool, ref);
        uint32_t sh = ex->hi_bit, sl = ex->lo_bit;
        uint32_t limb = _split_limb(ctx, sp, ex->operand, &sh, &sl);
        if (limb != EXPR_NULL) return _slice_var(ctx, limb, sh, sl, EXPR_NULL);
        if (ex->hi_bit > 63) return EXPR_NULL;   /* wider than a CDCL var */
        uint32_t src_id = _value_to_var(ctx, sp, ex->operand, 0);
        if (src_id == EXPR_NULL) return EXPR_NULL;
        return _slice_var(ctx, src_id, ex->hi_bit, ex->lo_bit, EXPR_NULL);
    }
    if (k == EXPR_CONCAT) {
        /* {hi, lo} as a value -- `{i[31], i[7], i[30:25], i[11:8]} != 0`, a
         * RISC-V branch offset -- through the propagator `var == {hi, lo}`
         * already uses. Both parts must be unsigned variables of exactly
         * their widths (the propagator reads their values as bits), and the
         * result at most 64 bits (a 64-bit result is read as uint64). */
        ExprConcat cat = *(ExprConcat *)dvs_pool_ptr(&sp->pool, ref);
        uint32_t lo_w = cat.lo_width;
        uint32_t hi_w = _expr_width(ctx, sp, cat.hi, 0);
        if (hi_w == 0 && width > lo_w) hi_w = (uint32_t)(width - lo_w);
        if (lo_w == 0 || hi_w == 0 || hi_w + lo_w > 64) return EXPR_NULL;
        uint32_t hi_id = _value_to_var(ctx, sp, cat.hi, hi_w);
        uint32_t lo_id = _value_to_var(ctx, sp, cat.lo, lo_w);
        if (hi_id == EXPR_NULL || lo_id == EXPR_NULL) return EXPR_NULL;
        if (ctx->vars[hi_id].width != hi_w || ctx->vars[lo_id].width != lo_w)
            return EXPR_NULL;
        if ((hi_id = _part_bits(ctx, hi_id)) == EXPR_NULL
                || (lo_id = _part_bits(ctx, lo_id)) == EXPR_NULL) return EXPR_NULL;
        if (!dvs_ctx_room(ctx, 1)) return EXPR_NULL;
        uint32_t r_id = ctx->n_vars;
        uint32_t out_w = (uint32_t)(hi_w + lo_w);
        if (_init_aux_tiered(ctx, &ctx->vars[r_id], out_w, VAR_AUX, 0,
                             out_w >= 64 ? (int64_t)UINT64_MAX
                                         : (int64_t)((1ULL << out_w) - 1)) != 0)
            return EXPR_NULL;
        ctx->n_vars = r_id + 1;
        if (ctx->watcher_heads) ctx->watcher_heads[r_id] = EXPR_NULL;
        prop_add_bounds_concat_64(ctx, r_id, hi_id, lo_id, (uint8_t)lo_w, 0);
        return r_id;
    }
    if (k == EXPR_EXTEND || k == EXPR_SV_CAST) {
        /* ExprExtend and ExprSvCast share a layout. The result takes the low
         * `from_bits` bits of the operand, extends them to `to_bits` (sign or
         * zero), and reads them as signed or unsigned: an extend keeps the
         * operand's signedness (dvs_sv.h), a cast names its own. */
        ExprExtend ee = *(ExprExtend *)dvs_pool_ptr(&sp->pool, ref);
        uint8_t src_signed = _expr_has_signed(ctx, sp, ee.operand, 0) ? 1 : 0;
        uint8_t dst_signed = (k == EXPR_SV_CAST)
            ? ((ExprSvCast *)dvs_pool_ptr(&sp->pool, ref))->dst_signed
            : src_signed;
        uint32_t from = ee.from_bits, to = ee.to_bits;
        if (from == 0 || to == 0 || to > 64 || from > to) return EXPR_NULL;
        uint32_t src_id = _value_to_var(ctx, sp, ee.operand, from);
        if (src_id == EXPR_NULL) return EXPR_NULL;
        /* The operand must be exactly `from` bits wide for "its value" and
         * "its low from bits" to be the same number. */
        if (ctx->vars[src_id].width != from) return EXPR_NULL;
        if (((ctx->vars[src_id].flags & VAR_SIGNED) != 0) != (src_signed != 0))
            return EXPR_NULL;

        /* Is the result the operand's VALUE for every value the operand can
         * take? Step 1 (extension) keeps v when it extends by v's own
         * signedness, or when v is non-negative and below 2^(from-1). Step 2
         * (reading at `to` bits per dst_signed) keeps it when it fits. Then a
         * bounds-equality link is exact. Domains only shrink, so deciding
         * this on the compile-time domain is sound. */
        int64_t slo = (int64_t)var_lo64(ctx, &ctx->vars[src_id]);
        int64_t shi = (int64_t)var_hi64(ctx, &ctx->vars[src_id]);
        int src_u64 = !src_signed && ctx->vars[src_id].width >= 64;
        int ok1 = ((ee.sign_extend != 0) == (src_signed != 0)) ||
                  (!src_u64 && slo >= 0 &&
                   (from >= 64 || shi < ((int64_t)1 << (from - 1))));
        int ok2 = dst_signed
            ? (!src_u64 && (to >= 64 || shi <= ((int64_t)1 << (to - 1)) - 1))
            : (src_u64 || slo >= 0);
        int preserve = ok1 && ok2;

        uint32_t r_id;
        int64_t rlo, rhi;
        if (dst_signed) {
            rhi = (to >= 64) ? INT64_MAX : (((int64_t)1 << (to - 1)) - 1);
            rlo = (to >= 64) ? INT64_MIN : -rhi - 1;
        } else {
            rlo = 0;
            rhi = (to >= 64) ? (int64_t)UINT64_MAX : (int64_t)((1ULL << to) - 1);
        }
        if (preserve) {
            /* The same value extended the same way again: reuse its var, so
             * operators over both see one variable (`c * c` is a square). */
            for (uint32_t i = 0; i < ctx->n_ext_memo; i++) {
                const DvsExtMemo *em = &ctx->ext_memo[i];
                if (em->src == src_id && em->to == to && em->sgn == dst_signed
                        && em->r < ctx->n_vars)
                    return em->r;
            }
            if (!dvs_ctx_room(ctx, 1)) return EXPR_NULL;
            r_id = ctx->n_vars;
            if (_init_aux_tiered(ctx, &ctx->vars[r_id], to,
                                 (uint8_t)(VAR_AUX | (dst_signed ? VAR_SIGNED : 0)),
                                 rlo, rhi) != 0)
                return EXPR_NULL;   /* B24 */
            ctx->n_vars = r_id + 1;
            if (ctx->watcher_heads) ctx->watcher_heads[r_id] = EXPR_NULL;
            int wide = _var_needs_wide(ctx, r_id) || _var_needs_wide(ctx, src_id);
            if (wide) prop_add_bounds_eq_64(ctx, r_id, src_id, 0);
            else      prop_add_bounds_eq_32(ctx, r_id, src_id, 0);
            /* r IS the operand's value: start it on the operand's domain, so an
             * operator above sees the real range at compile time. */
            if (!src_u64) {
                if (ctx_tighten_lb64(ctx, r_id, slo) == PROP_CONFLICT ||
                    ctx_tighten_ub64(ctx, r_id, shi) == PROP_CONFLICT)
                    return EXPR_NULL;
            }
            _note_ext_memo(ctx, src_id, r_id, to, dst_signed);
            return r_id;
        }

        /* A value-CHANGING conversion is a congruence mod 2^width: the
         * result is the unique value of its type congruent to the operand.
         * The modular bv add propagator with a zero addend states exactly
         * that, so chain one per step (widths 1..64). */
        if (to > 64) return EXPR_NULL;
        uint32_t cur = src_id;
        if (ee.sign_extend != src_signed && from < to) {
            /* Reinterpret the operand's `from`-bit pattern with the extension's
             * signedness first, so the next step extends it the right way. */
            if (!dvs_ctx_room(ctx, 1)) return EXPR_NULL;
            uint32_t mid = ctx->n_vars;
            int64_t mlo, mhi;
            if (ee.sign_extend) {
                mhi = ((int64_t)1 << (from - 1)) - 1; mlo = -mhi - 1;
            } else {
                mlo = 0; mhi = (int64_t)((1ULL << from) - 1);
            }
            if (_init_aux_tiered(ctx, &ctx->vars[mid], from,
                                 (uint8_t)(VAR_AUX | (ee.sign_extend ? VAR_SIGNED : 0)),
                                 mlo, mhi) != 0)
                return EXPR_NULL;
            ctx->n_vars = mid + 1;
            if (ctx->watcher_heads) ctx->watcher_heads[mid] = EXPR_NULL;
            uint32_t z = _const_guard(ctx, 0);
            if (z == EXPR_NULL) return EXPR_NULL;
            prop_add_bvadd_64(ctx, mid, cur, z, from, 0);
            cur = mid;
        }
        if (!dvs_ctx_room(ctx, 1)) return EXPR_NULL;
        r_id = ctx->n_vars;
        if (_init_aux_tiered(ctx, &ctx->vars[r_id], to,
                             (uint8_t)(VAR_AUX | (dst_signed ? VAR_SIGNED : 0)),
                             rlo, rhi) != 0)
            return EXPR_NULL;
        ctx->n_vars = r_id + 1;
        if (ctx->watcher_heads) ctx->watcher_heads[r_id] = EXPR_NULL;
        uint32_t z = _const_guard(ctx, 0);
        if (z == EXPR_NULL) return EXPR_NULL;
        prop_add_bvadd_64(ctx, r_id, cur, z, to, 0);
        return r_id;
    }
    if (k == EXPR_BINARY) {
        ExprBinary *eb = (ExprBinary *)dvs_pool_ptr(&sp->pool, ref);

        /* A comparison or Boolean connective is a 0/1 value, which is
         * _bool_to_var's job. Routing it there rather than duplicating the
         * reification logic keeps the two materialisers from diverging.
         * This does not recurse: _bool_to_var only calls back into
         * _value_to_var with a comparison's OPERAND, never the node itself. */
        if (_is_bool_op(eb->op))
            return _bool_to_var(ctx, sp, ref);

        /* R1: arithmetic/bitwise subtree. Materialise both operands (which may
         * themselves be arbitrary subtrees), allocate an aux result var of the
         * expression's natural width, and wire the matching propagator.
         *
         * Before this arm existed, _value_to_var fell off the end for every
         * EXPR_BINARY, so arithmetic compiled only where _compile_constraint
         * happened to special-case it inline: one operation, against a bare var
         * or const, under `==`. Everything else -- nested arithmetic, arithmetic
         * under `<`, arithmetic in an OR leaf -- reached no propagator and the
         * constraint was reported uncompiled. */
        uint32_t w = width;
        if (w == 0) w = _expr_width(ctx, sp, ref, 0);
        if (w == 0) w = 32;
        if (w > 64) return EXPR_NULL;   /* tier-2 operands: decline, don't guess */

        /* Operands of a bit-vector binary op share the result's width -- except
         * a shift amount, which is an independent value. Passing `w` down is
         * what materialises a constant operand at the right width. */
        /* A constant operand of a value op takes the signedness of the other
         * operand (see _const_to_var_like): materialised unsigned, a `-7` next
         * to a signed 64-bit x was the unsigned 2^64-7 to the 64-bit add
         * propagator, and `x + -7 >= 11` came back unsat. A shift amount is
         * an independent (non-negative) value and keeps the plain path. */
        int is_shift = (eb->op == DVS_BIN_LSHIFT || eb->op == DVS_BIN_RSHIFT ||
                        eb->op == DVS_BIN_ASHR);
        ExprKind lk_b = *(ExprKind *)dvs_pool_ptr(&sp->pool, eb->lhs);
        ExprKind rk_b = *(ExprKind *)dvs_pool_ptr(&sp->pool, eb->rhs);
        uint32_t b_w = is_shift ? 0 : w;
        uint32_t a_id, b_id;
        if (!is_shift && lk_b == EXPR_CONST && rk_b != EXPR_CONST) {
            b_id = _value_to_var(ctx, sp, eb->rhs, b_w);
            if (b_id == EXPR_NULL) return EXPR_NULL;
            a_id = _const_to_var_like(ctx, sp, eb->lhs, w, b_id, 0);
            if (a_id == EXPR_NULL) return EXPR_NULL;
        } else {
            a_id = _value_to_var(ctx, sp, eb->lhs, w);
            if (a_id == EXPR_NULL) return EXPR_NULL;
            if (!is_shift && rk_b == EXPR_CONST && lk_b != EXPR_CONST)
                b_id = _const_to_var_like(ctx, sp, eb->rhs, w, a_id, 0);
            else
                b_id = _value_to_var(ctx, sp, eb->rhs, b_w);
            if (b_id == EXPR_NULL) return EXPR_NULL;
        }

        if (!dvs_ctx_room(ctx, 1)) return EXPR_NULL;
        uint32_t r_id = ctx->n_vars;

        /* Signedness follows the operands: a signed operand means the result
         * is a signed value, and _init_aux_tiered's range check (and every
         * propagator that reads the bounds) must agree about which it is. */
        uint8_t flags = VAR_AUX;
        if ((ctx->vars[a_id].flags & VAR_SIGNED) ||
            (ctx->vars[b_id].flags & VAR_SIGNED))
            flags |= VAR_SIGNED;

        int64_t lo, hi;
        if (flags & VAR_SIGNED) {
            if (w >= 64) { lo = INT64_MIN; hi = INT64_MAX; }
            else { hi = ((int64_t)1 << (w - 1)) - 1; lo = -hi - 1; }
        } else {
            lo = 0;
            hi = (w >= 64) ? (int64_t)UINT64_MAX : (int64_t)((1ULL << w) - 1);
        }
        if (_init_aux_tiered(ctx, &ctx->vars[r_id], w, flags, lo, hi) != 0)
            return EXPR_NULL;
        ctx->n_vars = r_id + 1;
        if (ctx->watcher_heads) ctx->watcher_heads[r_id] = EXPR_NULL;

        {
            /* Integer propagators are exact only without wrap; give r the
             * exact result range when there is one (tighter nested ranges
             * keep the next operator up exact too). */
            int64_t elo, ehi; int erng;
            if (!_binop_exact(ctx, eb->op, r_id, a_id, b_id, &elo, &ehi, &erng))
                return EXPR_NULL;
            if (erng) {
                if (ctx_tighten_lb64(ctx, r_id, elo) == PROP_CONFLICT ||
                    ctx_tighten_ub64(ctx, r_id, ehi) == PROP_CONFLICT)
                    return EXPR_NULL;
            }
        }
        if (!_emit_binop_prop(ctx, eb->op, r_id, a_id, b_id))
            return EXPR_NULL;   /* operator with no propagator: leave uncompiled */
        {
            int64_t one;
            if (eb->op == DVS_BIN_LSHIFT && _is_const(sp, eb->lhs, &one) && one == 1)
                _p2_note(ctx, r_id, b_id);
        }
        return r_id;
    }
    return EXPR_NULL;
}

static uint32_t _value_to_var(dvs_ctx_t *ctx, dvs_problem_t *sp,
                               dvs_expr_t ref, uint32_t width) {
    if (ref == EXPR_NULL) return EXPR_NULL;
    uint32_t r;
    if (width > NODE_ARG_MAX || _node_is_leaf(sp, ref)) return _value_to_var_x(ctx, sp, ref, width);
    if (_node_get_equal(ctx, sp, ref, NODE_VALUE, width, &r)) return r;
    r = _value_to_var_x(ctx, sp, ref, width);
    if (r != EXPR_NULL) _node_put(ctx, _node_key(_node_first(ctx, sp, ref), NODE_VALUE, width), r);
    return r;
}

/** Materialise the constant `ref` as a singleton var to sit beside `peer`.
 *
 * The constant takes `peer`'s signedness, so both sides of an order
 * propagator (or both operands of an arithmetic one) are read in the same
 * order. `_value_to_var` alone makes every constant unsigned, and against a
 * signed 64-bit peer that is a different number: `(x << 4) < 1` pushed the
 * const's lower bound to INT64_MIN+1 -- a huge unsigned value -- and
 * `x + -7 >= 11` saw -7 as 2^64-7. Both were wrong unsats.
 *
 * `is_cmp`: the constant is a COMPARISON operand. Then it is also signed when
 * negative, and a value that does not fit `width` bits (200 against a signed
 * 8-bit peer) is held at 64 bits -- an order propagator does not wrap, so the
 * width is only storage. For an ARITHMETIC operand neither applies: the
 * result var inherits the operands' signedness and width and the bv*
 * propagators wrap there, so a negative constant beside an unsigned peer, or
 * an out-of-width constant, would compute a different value (`u4 12 + -1`
 * wrapped to a signed -5). Those decline (EXPR_NULL) exactly as before.
 */
static uint32_t _const_to_var_like(dvs_ctx_t *ctx, dvs_problem_t *sp,
                                   dvs_expr_t ref, uint32_t width, uint32_t peer,
                                   int is_cmp) {
    ExprConst *ec = (ExprConst *)dvs_pool_ptr(&sp->pool, ref);
    if (ec->width) return _const_singleton_var(ctx, sp, ref, ec->width);
    if (!dvs_ctx_room(ctx, 1)) return EXPR_NULL;
    uint8_t flags = VAR_AUX;
    if ((ctx->vars[peer].flags & VAR_SIGNED) || (is_cmp && ec->value < 0))
        flags |= VAR_SIGNED;
    uint32_t cv_id = ctx->n_vars;
    uint32_t w = width ? width : 32;
    if (_init_aux_tiered(ctx, &ctx->vars[cv_id], w, flags,
                         ec->value, ec->value) != 0) {
        int ok = 0;
        if (is_cmp && (flags & VAR_SIGNED))
            ok = _init_aux_tiered(ctx, &ctx->vars[cv_id], 64, flags,
                                  ec->value, ec->value) == 0;
        /* Otherwise fall back to the historical unsigned materialisation
         * (e.g. 200 beside a signed 8-bit peer), so nothing that compiled
         * before now declines. */
        if (!ok && !(is_cmp && ec->value < 0))
            ok = _init_aux_tiered(ctx, &ctx->vars[cv_id], w, VAR_AUX,
                                  ec->value, ec->value) == 0;
        if (!ok) return EXPR_NULL;
    }
    ctx->n_vars = cv_id + 1;
    if (ctx->watcher_heads) ctx->watcher_heads[cv_id] = EXPR_NULL;
    return cv_id;
}

/* Compile "the negation of root" as a constraint.  Used by the top-level
 * (not (or ...)) De Morgan rewrite and by recursive negation pushdown.
 * Returns 1 if compiled, 0 if could not be handled, -1 if UNSAT. */
static int _compile_neg_constraint(dvs_ctx_t *ctx, dvs_problem_t *sp, dvs_expr_t root) {
    if (root == EXPR_NULL) return -1;   /* (not nothing) = false = unsat */
    if (dvs_stack_low(&ctx->stack_guard)) return 0;   /* too deep: decline */

    ExprKind k = *(ExprKind *)dvs_pool_ptr(&sp->pool, root);
    if (k == EXPR_CONST) {
        ExprConst *ec = (ExprConst *)dvs_pool_ptr(&sp->pool, root);
        return (ec->value == 0) ? 1 : -1;
    }
    if (k == EXPR_VAR) {
        ExprVar *ev = (ExprVar *)dvs_pool_ptr(&sp->pool, root);
        uint32_t vid = _resolve(ctx, ev->var_id);
        /* == 0, not <= 0: a signed var is true when negative (B98). */
        if (ctx_tighten_lb64(ctx, vid, 0) == PROP_CONFLICT) return -1;
        if (ctx_tighten_ub64(ctx, vid, 0) == PROP_CONFLICT) return -1;
        return 1;
    }
    if (k == EXPR_UNARY) {
        ExprUnary *eu = (ExprUnary *)dvs_pool_ptr(&sp->pool, root);
        if (eu->op == DVS_UN_NOT) {
            /* (not (not X)) -> X */
            return _compile_constraint(ctx, sp, eu->operand);
        }
        return 0;
    }
    if (k == EXPR_BINARY) {
        ExprBinary *e = (ExprBinary *)dvs_pool_ptr(&sp->pool, root);
        /* not-or: De Morgan to AND of negs. */
        if (e->op == DVS_BIN_OR) {
            int r1 = _compile_neg_constraint(ctx, sp, e->lhs);
            if (r1 < 0) return r1;
            int r2 = _compile_neg_constraint(ctx, sp, e->rhs);
            if (r2 < 0) return r2;
            return (r1 == 0 || r2 == 0) ? 0 : 1;
        }
        /* not-and: would need DisjClause of negated leaves; punt for now. */
        if (e->op == DVS_BIN_AND) return 0;
        /* not-cmp: flip operator and use the standard var-const path. */
        uint32_t neg_op;
        int is_cmp = 1;
        switch (e->op) {
        case DVS_BIN_EQ:  neg_op = DVS_BIN_NEQ; break;
        case DVS_BIN_NEQ: neg_op = DVS_BIN_EQ;  break;
        case DVS_BIN_LT:  neg_op = DVS_BIN_GTE; break;
        case DVS_BIN_LTE: neg_op = DVS_BIN_GT;  break;
        case DVS_BIN_GT:  neg_op = DVS_BIN_LTE; break;
        case DVS_BIN_GTE: neg_op = DVS_BIN_LT;  break;
        default: is_cmp = 0; neg_op = e->op; break;
        }
        if (is_cmp) {
            uint32_t vid; int64_t cv;
            if (_is_var(sp, e->lhs, &vid) && _is_const(sp, e->rhs, &cv)) {
                vid = _resolve(ctx, vid);
                return _compile_var_const_cmp(ctx, neg_op, vid, cv, 0);
            }
            if (_is_const(sp, e->lhs, &cv) && _is_var(sp, e->rhs, &vid)) {
                vid = _resolve(ctx, vid);
                return _compile_var_const_cmp(ctx, neg_op, vid, cv, 1);
            }
        }
    }
    return 0;
}

/* _flatten_or for a tree _flatten_or rejects: a leaf that is not a
 * comparison (`b1 & b2`, a 1-bit ite over guards, a nested and) is reified to
 * a guard g by _bool_to_var and enters the clause as `g >= 1`. The
 * disjunction itself stays one DisjClause, whose watches propagate the last
 * open leaf; the guard's own propagators carry that into the leaf's operands.
 * Same contract as _flatten_or. */
static int _flatten_or_reify(dvs_ctx_t *ctx, dvs_problem_t *sp, dvs_expr_t ref,
                             OrClause *out, int max_clauses, int *any_true,
                             int depth) {
    if (ref == EXPR_NULL || depth > max_clauses) return -1;
    ExprKind k = *(ExprKind *)dvs_pool_ptr(&sp->pool, ref);
    if (k == EXPR_BINARY) {
        ExprBinary *e = (ExprBinary *)dvs_pool_ptr(&sp->pool, ref);
        if (e->op == DVS_BIN_OR) {
            int n_left = _flatten_or_reify(ctx, sp, e->lhs, out, max_clauses,
                                           any_true, depth + 1);
            if (n_left < 0) return -1;
            if (*any_true) return n_left;
            int n_right = _flatten_or_reify(ctx, sp, e->rhs, out + n_left,
                                            max_clauses - n_left, any_true,
                                            depth + 1);
            if (n_right < 0) return -1;
            return n_left + n_right;
        }
    }
    if (max_clauses < 1) return -1;
    OrClause leaf;
    int truth_known = 0, truth = 0;
    /* A split variable's id is its low limb: compare the whole of it
     * through its limb guard (_bool_to_var), never as a narrow leaf. */
    uint32_t sg;
    int split = ctx->n_wide_split && k == EXPR_BINARY && _split_cmp_bool(ctx, sp, ref, &sg);
    if (split && sg == EXPR_NULL) return -1;
    if (split) _rel_note(ctx, sp, ref, sg);
    int rc = split ? 0 : _classify_or_leaf(sp, ref, &leaf, &truth_known, &truth, 0);
    if (truth_known) {
        if (truth) *any_true = 1;
        return 0;
    }
    if (rc != 1) {
        uint32_t g = split ? sg : _bool_to_var(ctx, sp, ref);
        if (g == EXPR_NULL) return -1;
        leaf.var_id = g;
        leaf.op = DVS_BIN_GTE;
        leaf.constant = 1;
        leaf.rhs_var_id = UINT32_MAX;
    }
    out[0] = leaf;
    return 1;
}

/* Returns 1 if the constraint was compiled, 0 if it could not be handled. */
/* `!x`. */
static int _is_lnot(dvs_problem_t *sp, dvs_expr_t r) {
    if (r == EXPR_NULL || *(ExprKind *)dvs_pool_ptr(&sp->pool, r) != EXPR_UNARY) return 0;
    return ((ExprUnary *)dvs_pool_ptr(&sp->pool, r))->op == DVS_UN_NOT;
}

/* `!x` or an ite: the truth shapes the EQ/NEQ paths below don't take. */
static int _is_lnot_or_ite(dvs_problem_t *sp, dvs_expr_t r) {
    return _is_lnot(sp, r)
        || (r != EXPR_NULL && *(ExprKind *)dvs_pool_ptr(&sp->pool, r) == EXPR_ITE);
}

/* Whether r's value is 0 or 1 and equals its truth, so comparing it is
 * comparing truths: a `!`, a comparison or connective, the constants 0 and
 * 1, an unsigned 1-bit variable, an ite of two truths. */
static int _is_truth(dvs_ctx_t *ctx, dvs_problem_t *sp, dvs_expr_t r, int depth) {
    if (r == EXPR_NULL || depth > 32) return 0;
    ExprKind k = *(ExprKind *)dvs_pool_ptr(&sp->pool, r);
    if (k == EXPR_UNARY) return _is_lnot(sp, r);
    if (k == EXPR_ITE) {
        ExprITE *ei = (ExprITE *)dvs_pool_ptr(&sp->pool, r);
        return _is_truth(ctx, sp, ei->then_e, depth + 1)
            && _is_truth(ctx, sp, ei->else_e, depth + 1);
    }
    if (k == EXPR_BINARY) return _is_bool_op(((ExprBinary *)dvs_pool_ptr(&sp->pool, r))->op);
    if (k == EXPR_CONST) {
        int64_t v = ((ExprConst *)dvs_pool_ptr(&sp->pool, r))->value;
        return v == 0 || v == 1;
    }
    if (k == EXPR_VAR) {
        uint32_t id = _resolve(ctx, ((ExprVar *)dvs_pool_ptr(&sp->pool, r))->var_id);
        return id < ctx->n_vars && ctx->vars[id].width == 1
            && !(ctx->vars[id].flags & VAR_SIGNED);
    }
    return 0;
}

/* The split-var forms of a top-level binary constraint (items B2, B3,
 * E5.2): kept out of _compile_constraint so its recursive frame does not
 * hold their leaf and limb arrays. CMP_SPLIT_NONE when `root` is none of
 * them, else _compile_constraint's result. */
#define CMP_SPLIT_NONE 2
static DVS_NOINLINE int _compile_split_root(dvs_ctx_t *ctx, dvs_problem_t *sp,
                                            dvs_expr_t root) {
    /* ---- v == concat(...), v a split wide variable (item B2): each
     * leaf, cut at the limb edges of v and of the leaf, is a select of a
     * limb of v ---- */
    uint32_t leaf[DVS_SPLIT_CAT_MAX], off[DVS_SPLIT_CAT_MAX], v;
    uint32_t lkw[DVS_SPLIT_CAT_MAX];
    uint64_t lkv[DVS_SPLIT_CAT_MAX];
    DvsCatScan cs = { .ctx = ctx, .leaf = leaf, .off = off, .kv = lkv, .kw = lkw };
    uint32_t nl = _split_cat_match(&cs, sp, root, &v);
    if (nl) {
        const DvsWideSplit *s = _wide_split_of(ctx, v);
        for (uint32_t i = 0; i < nl; i++) {
            if (leaf[i] == UINT32_MAX) {
                /* Constant leaf: each piece of v is a one-value aux. */
                for (uint32_t b = 0; b < lkw[i]; ) {
                    uint32_t vb = off[i] + b, vlo = vb % 64;
                    uint32_t seg = 32 - vlo % 32;
                    if (lkw[i] - b < seg) seg = lkw[i] - b;
                    uint32_t vl = vb / 64 ? s->first + vb / 64 - 1 : s->var;
                    /* A zero-extended constant leaf is wider than 64
                     * bits: zeros above bit 63. */
                    uint64_t val = b >= 64 ? 0
                                 : (lkv[i] >> b) & (((uint64_t)1 << seg) - 1);
                    if (!dvs_ctx_room(ctx, 1)) return 0;
                    uint32_t kid = ctx->n_vars;
                    if (_init_aux_tiered(ctx, &ctx->vars[kid], seg, VAR_AUX,
                                         (int64_t)val, (int64_t)val) != 0) return 0;
                    ctx->n_vars = kid + 1;
                    if (ctx->watcher_heads) ctx->watcher_heads[kid] = EXPR_NULL;
                    _slice_var(ctx, vl, vlo + seg - 1, vlo, kid);
                    b += seg;
                }
                /* Item E1: fix each limb the leaf covers whole, so a
                 * compare against v (the frontend's wide constant is
                 * such a v) sees its value at compile time. */
                for (uint32_t li = 0; li < s->n_limbs; li++) {
                    uint32_t vl = li ? s->first + li - 1 : s->var;
                    uint32_t lb = 64 * li, lw = ctx->vars[vl].width;
                    if (lb < off[i] || lb + lw > off[i] + lkw[i] || (lb - off[i]) % 64)
                        continue;
                    uint32_t b = lb - off[i];
                    uint64_t val = b >= 64 ? 0 : lkv[i] >> b;
                    if (lw < 64) val &= ((uint64_t)1 << lw) - 1;
                    if (ctx_tighten_lb64(ctx, vl, (int64_t)val) == PROP_CONFLICT
                            || ctx_tighten_ub64(ctx, vl, (int64_t)val) == PROP_CONFLICT)
                        return -1;
                }
                continue;
            }
            const DvsWideSplit *ls = _wide_split_of(ctx, leaf[i]);
            uint32_t lid = ls ? leaf[i] : _resolve(ctx, leaf[i]);
            uint32_t w = ls ? ls->width : ctx->vars[lid].width;
            for (uint32_t b = 0; b < w; ) {
                uint32_t vb = off[i] + b, vli = vb / 64, vlo = vb % 64;
                uint32_t lli = ls ? b / 64 : 0, llo = b - 64 * lli;
                uint32_t lv = lli ? ls->first + lli - 1 : lid;
                /* At most 32 bits: a 64-bit slice reads its value as
                 * int64 (prop_add_bit_slice_64 caps r at INT64_MAX). */
                uint32_t seg = 32 - vlo % 32;
                if (32 - llo % 32 < seg) seg = 32 - llo % 32;
                if (w - b < seg) seg = w - b;
                uint32_t vl = vli ? s->first + vli - 1 : s->var;
                if (llo == 0 && ctx->vars[lv].width == seg
                        && !(ctx->vars[lv].flags & VAR_SIGNED)) {
                    _slice_var(ctx, vl, vlo + seg - 1, vlo, lv);
                } else {
                    uint32_t m = _slice_var(ctx, lv, llo + seg - 1, llo, EXPR_NULL);
                    if (m != EXPR_NULL) _slice_var(ctx, vl, vlo + seg - 1, vlo, m);
                }
                b += seg;
            }
        }
        return 1;
    }
    /* t == a & m or t == ~a, all split (item B3): per limb. */
    uint32_t aid[3];
    DvsCatScan as = { .ctx = ctx };
    if (_split_and_match(&as, sp, root, aid)) {
        const DvsWideSplit *st = _wide_split_of(ctx, aid[0]);
        const DvsWideSplit *sa = _wide_split_of(ctx, aid[1]);
        const DvsWideSplit *sm = aid[2] == UINT32_MAX ? NULL : _wide_split_of(ctx, aid[2]);
        for (uint32_t i = 0; i < st->n_limbs; i++) {
            uint32_t tl = i ? st->first + i - 1 : st->var;
            uint32_t al = i ? sa->first + i - 1 : sa->var;
            if (!sm) {
                if (prop_add_bounds_bnot_64(ctx, tl, al, 0) == EXPR_NULL) return 0;
                continue;
            }
            uint32_t ml = i ? sm->first + i - 1 : sm->var;
            if (prop_add_bounds_band_64(ctx, tl, al, ml, 0) == EXPR_NULL) return 0;
        }
        return 1;
    }
    /* r == a +/- b, all split, > 128 bits (item E5.2): ripple carry over
     * 32-bit chunks. r = a - b is a = r + b. Each chunk sum s is a
     * 34-bit aux: s = a_j + b_j (+ carry_in); r_j = s[cw-1:0], the next
     * carry_in = s[cw]. The carry out of the top chunk is dropped. */
    int asub = 0;
    if (_split_add_match(&as, sp, root, aid, &asub)) {
        uint32_t vr = aid[0], va = aid[1], vb = aid[2];
        if (asub) { vr = aid[1]; va = aid[0]; }
        const DvsWideSplit *sv[3] = { _wide_split_of(ctx, vr), _wide_split_of(ctx, va),
                                      _wide_split_of(ctx, vb) };
        uint32_t W = sv[0]->width, carry = EXPR_NULL;
        for (uint32_t o = 0; o < W; o += 32) {
            uint32_t cw = W - o < 32 ? W - o : 32, ch[3];
            for (int j = 0; j < 3; j++) {
                uint32_t limb = o / 64 ? sv[j]->first + o / 64 - 1 : sv[j]->var;
                ch[j] = _slice_var(ctx, limb, o % 64 + cw - 1, o % 64, EXPR_NULL);
                if (ch[j] == EXPR_NULL) return 0;
            }
            uint32_t s = _new_bits_var(ctx, 34);
            if (s == EXPR_NULL) return 0;
            if (carry == EXPR_NULL) {
                if (prop_add_bvadd_64(ctx, s, ch[1], ch[2], 34, 0) == EXPR_NULL) return 0;
            } else {
                uint32_t t = _new_bits_var(ctx, 34);
                if (t == EXPR_NULL
                        || prop_add_bvadd_64(ctx, t, ch[1], ch[2], 34, 0) == EXPR_NULL
                        || prop_add_bvadd_64(ctx, s, t, carry, 34, 0) == EXPR_NULL)
                    return 0;
            }
            _slice_var(ctx, s, cw - 1, 0, ch[0]);
            if (o + 32 < W) {
                carry = _slice_var(ctx, s, cw, cw, EXPR_NULL);
                if (carry == EXPR_NULL) return 0;
            }
        }
        return 1;
    }
    /* v OP const, v split (item B3): a guard over the limbs. */
    uint64_t kv[DVS_SPLIT_K_MAX];
    dvs_binop_t sop;
    DvsCatScan ks = { .ctx = ctx };
    uint32_t y;
    if (_split_cmp_match(&ks, sp, root, &v, &y, &sop, kv)) {
        const DvsWideSplit *ys = y == UINT32_MAX ? NULL : _wide_split_of(ctx, y);
        if (y != UINT32_MAX && !ys) return 0;
        uint32_t g = _split_cmp_guard(ctx, _wide_split_of(ctx, v), ys, sop, kv);
        if (g == EXPR_NULL) return 0;
        if (ctx_tighten_lb64(ctx, g, 1) == PROP_CONFLICT) return -1;
        /* The guard alone gives the limbs no bounds: bound them
         * directly (_split_bound_limbs; against a split y, the top limb
         * only, or every limb for ==). */
        const DvsWideSplit *s = _wide_split_of(ctx, v);
        if (!ys || _split_fixed_value(ctx, ys, kv))
            return _split_bound_limbs(ctx, s, sop, kv) < 0 ? -1 : 1;
        int lo_side = sop == DVS_BIN_GT || sop == DVS_BIN_GTE;
        int eq = sop == DVS_BIN_EQ;
        for (uint32_t i = s->n_limbs; i-- > 0 && sop != DVS_BIN_NEQ; ) {
            uint32_t l = i ? s->first + i - 1 : s->var;
            /* Top limb (or every limb for ==) against y's. */
            uint32_t yl = i ? ys->first + i - 1 : ys->var;
            dvs_binop_t o = eq ? DVS_BIN_EQ : lo_side ? DVS_BIN_GTE : DVS_BIN_LTE;
            uint32_t gl = _reify_cmp_var_var(ctx, o, l, yl);
            if (gl == EXPR_NULL) return 0;
            if (ctx_tighten_lb64(ctx, gl, 1) == PROP_CONFLICT) return -1;
            if (!eq) break;
        }
        return 1;
    }
    return CMP_SPLIT_NONE;
}

static int _compile_constraint(dvs_ctx_t *ctx, dvs_problem_t *sp, dvs_expr_t root) {
    if (root == EXPR_NULL) return 1; /* vacuously handled */
    /* Nesting deeper than the stack can hold: decline, so the constraint is
     * left to the bit-blaster or reported unknown, never crashes. */
    if (dvs_stack_low(&ctx->stack_guard)) return 0;

    ExprKind k = *(ExprKind *)dvs_pool_ptr(&sp->pool, root);

    /* ---- split wide variables (items B2, B3, E5.2) ---- */
    if (k == EXPR_BINARY && ctx->n_wide_split) {
        int rc = _compile_split_root(ctx, sp, root);
        if (rc != CMP_SPLIT_NONE) return rc;
    }

    /* A tier-2 variable against a constant: its wide bounds (item 4.4).
     * The narrow paths below read 64-bit bounds and must not see it. */
    if (k == EXPR_BINARY) {
        uint32_t wv; dvs_binop_t wop; uint64_t kw[2];
        if (_wide_cmp_match(ctx, sp, root, &wv, &wop, kw))
            return _compile_wide_var_const(ctx, wv, wop, kw);
        uint32_t wy;
        if (_wide_vv_match(ctx, sp, root, &wv, &wy, &wop))
            return _compile_wide_var_var(ctx, wv, wy, wop);
        uint32_t sid[3]; uint64_t ak[3][2]; int sub;
        if (_wide_arith_match(ctx, sp, root, sid, ak, &sub))
            return prop_add_wide_arith(ctx, sid, (const uint64_t (*)[2])ak,
                                       ctx->vars[sid[0]].width, sub, 0)
                   == EXPR_NULL ? 0 : 1;
        uint32_t zx, zn;
        if (_wide_zext_match(ctx, sp, root, &zx, &zn))
            return prop_add_wide_zext(ctx, zx, zn, 0) == EXPR_NULL ? 0 : 1;
    }

    /* (assert CONST): trivially decided at compile time. */
    if (k == EXPR_CONST) {
        ExprConst *ec = (ExprConst *)dvs_pool_ptr(&sp->pool, root);
        return (ec->value != 0) ? 1 : -1;
    }

    /* (assert (= #b1 <reified OR tree>)): peel to the plain OR tree.
     *
     * Verilator emits `x inside {a,b,c}` as
     *   (= #b1 (bvand #b1 (bvor (__Vbv (= x a)) (__Vbv (= x b)) ...)))
     * -- a BITWISE or over reified 1-bit guards, not a Boolean `or`. That root
     * is DVS_BIN_EQ, so it never reached the OR-tree flattener below; it compiled
     * instead to a chain of ITE guard propagators carrying no bound
     * information. `t_constraint_dist` therefore left a 32-bit variable at its
     * full domain and the search enumerated 2^32 values.
     *
     * Peeling is sound here because we only take this route when _flatten_or
     * accepts the tree, which means every leaf is a comparison or a reified
     * ite(P,1,0) and so is provably 0/1. Under that condition `bvand #b1` is
     * the identity and `== #b1` is exactly the disjunction, whatever width the
     * terms were declared at. Shapes the flattener rejects fall through and
     * keep their existing compilation, so this cannot regress them. */
    if (k == EXPR_BINARY) {
        ExprBinary *eq = (ExprBinary *)dvs_pool_ptr(&sp->pool, root);
        if (eq->op == DVS_BIN_EQ) {
            int64_t cv;
            dvs_expr_t other = EXPR_NULL;
            if (_is_const(sp, eq->lhs, &cv) && cv == 1)      other = eq->rhs;
            else if (_is_const(sp, eq->rhs, &cv) && cv == 1) other = eq->lhs;
            if (other != EXPR_NULL) {
                dvs_expr_t body = _strip_bool1(sp, other);
                if (body != EXPR_NULL && body != root) {
                    ExprKind bk = *(ExprKind *)dvs_pool_ptr(&sp->pool, body);
                    if (bk == EXPR_BINARY) {
                        ExprBinary *bb =
                            (ExprBinary *)dvs_pool_ptr(&sp->pool, body);
                        if (bb->op == DVS_BIN_OR) {
                            OrClause probe[MAX_OR_CLAUSES];
                            int any_true = 0;
                            if (_flatten_or(sp, body, probe, MAX_OR_CLAUSES,
                                            &any_true, 0) >= 0)
                                return _compile_constraint(ctx, sp, body);
                        }
                    }
                }
            }
        }
    }

    /* (assert (not X)): push the negation down so we can compile the
     * resulting positive constraint (which is the only shape our
     * downstream propagator wiring understands). De Morgan handles
     * not-or / not-and; comparison ops flip; double negation strips. */
    if (k == EXPR_UNARY) {
        ExprUnary *eu = (ExprUnary *)dvs_pool_ptr(&sp->pool, root);
        if (eu->op == DVS_UN_NOT) {
            dvs_expr_t inner = eu->operand;
            int64_t cv;
            if (_is_const(sp, inner, &cv)) {
                return (cv == 0) ? 1 : -1;
            }
            ExprKind ik = *(ExprKind *)dvs_pool_ptr(&sp->pool, inner);
            if (ik == EXPR_VAR) {
                /* (not var): var must be 0 -- not merely <= 0, since a
                 * signed var is true when negative (B98). */
                ExprVar *iv = (ExprVar *)dvs_pool_ptr(&sp->pool, inner);
                uint32_t vid = _resolve(ctx, iv->var_id);
                if (ctx_tighten_lb64(ctx, vid, 0) == PROP_CONFLICT) return -1;
                if (ctx_tighten_ub64(ctx, vid, 0) == PROP_CONFLICT) return -1;
                return 1;
            }
            if (ik == EXPR_UNARY) {
                /* (not (not X)) -> X */
                ExprUnary *iu = (ExprUnary *)dvs_pool_ptr(&sp->pool, inner);
                if (iu->op == DVS_UN_NOT) {
                    return _compile_constraint(ctx, sp, iu->operand);
                }
            }
            if (ik == EXPR_BINARY) {
                ExprBinary *ib = (ExprBinary *)dvs_pool_ptr(&sp->pool, inner);
                /* not-or: De Morgan -> AND of negated leaves; recurse via
                 * synthetic (not lhs) and (not rhs) constraints. We have
                 * no convenient way to build new ExprRefs inside compile,
                 * so do it by re-using _compile_constraint with a forged
                 * "negated" sub-tree: easier to inline the recursion.
                 *
                 * (not (or A B))  ==  (and (not A) (not B))
                 *   compile by treating both leaves as negated assertions. */
                if (ib->op == DVS_BIN_OR) {
                    int r1 = _compile_neg_constraint(ctx, sp, ib->lhs);
                    if (r1 < 0) return r1;
                    int r2 = _compile_neg_constraint(ctx, sp, ib->rhs);
                    if (r2 < 0) return r2;
                    return (r1 == 0 || r2 == 0) ? 0 : 1;
                }
                /* not-cmp: flip the operator and reuse the existing cmp
                 * compile path. */
                {
                    uint32_t neg_op;
                    int is_cmp = 1;
                    switch (ib->op) {
                    case DVS_BIN_EQ:  neg_op = DVS_BIN_NEQ; break;
                    case DVS_BIN_NEQ: neg_op = DVS_BIN_EQ;  break;
                    case DVS_BIN_LT:  neg_op = DVS_BIN_GTE; break;
                    case DVS_BIN_LTE: neg_op = DVS_BIN_GT;  break;
                    case DVS_BIN_GT:  neg_op = DVS_BIN_LTE; break;
                    case DVS_BIN_GTE: neg_op = DVS_BIN_LT;  break;
                    default: is_cmp = 0; neg_op = ib->op; break;
                    }
                    if (is_cmp) {
                        /* Reuse var/const cmp handling. */
                        uint32_t vid; int64_t cv2;
                        if (_is_var(sp, ib->lhs, &vid) && _is_const(sp, ib->rhs, &cv2)) {
                            vid = _resolve(ctx, vid);
                            int r = _compile_var_const_cmp(ctx, neg_op, vid, cv2, 0);
                            if (r != 0) return r;
                        } else if (_is_const(sp, ib->lhs, &cv2) && _is_var(sp, ib->rhs, &vid)) {
                            vid = _resolve(ctx, vid);
                            int r = _compile_var_const_cmp(ctx, neg_op, vid, cv2, 1);
                            if (r != 0) return r;
                        }
                        /* Fall through if neither shape matched. */
                    }
                }
            }
            /* Unrecognised negation shape: leave it for the constraint to
             * appear as uncompiled (and let the model-validation pass
             * catch any violation post-solve). */
        }
    }

    /* Boolean/BV assertion: (assert var) means var must be non-zero (true). */
    if (k == EXPR_VAR) {
        ExprVar *ev = (ExprVar *)dvs_pool_ptr(&sp->pool, root);
        uint32_t v_id = _resolve(ctx, ev->var_id);
        /* A signed var is also true when negative: != 0, not >= 1 (B98). */
        if (ctx->vars[v_id].flags & VAR_SIGNED)
            return _compile_var_const_cmp(ctx, DVS_BIN_NEQ, v_id, 0, 0);
        if (ctx_tighten_lb64(ctx, v_id, 1) == PROP_CONFLICT) return -1;
        return 1;
    }

    if (k == EXPR_BINARY) {
        ExprBinary *e = (ExprBinary *)dvs_pool_ptr(&sp->pool, root);
        uint32_t lid, rid2;

        /* Constant folding: CONST op CONST → evaluate at compile time */
        {
            int64_t lc, rc;
            if (_is_const(sp, e->lhs, &lc) && _is_const(sp, e->rhs, &rc)) {
                int truth;
                /* Two sized UNSIGNED constants (an SV unsigned context) order
                 * as unsigned: a 64-bit one may hold a pattern >= 2^63. */
                int uns = ((ExprConst *)dvs_pool_ptr(&sp->pool, e->lhs))->width &&
                          !((ExprConst *)dvs_pool_ptr(&sp->pool, e->lhs))->is_signed &&
                          ((ExprConst *)dvs_pool_ptr(&sp->pool, e->rhs))->width &&
                          !((ExprConst *)dvs_pool_ptr(&sp->pool, e->rhs))->is_signed;
                switch (e->op) {
                case DVS_BIN_EQ:  truth = (lc == rc); break;
                case DVS_BIN_NEQ: truth = (lc != rc); break;
                case DVS_BIN_LT:  truth = uns ? ((uint64_t)lc <  (uint64_t)rc) : (lc <  rc); break;
                case DVS_BIN_LTE: truth = uns ? ((uint64_t)lc <= (uint64_t)rc) : (lc <= rc); break;
                case DVS_BIN_GT:  truth = uns ? ((uint64_t)lc >  (uint64_t)rc) : (lc >  rc); break;
                case DVS_BIN_GTE: truth = uns ? ((uint64_t)lc >= (uint64_t)rc) : (lc >= rc); break;
                case DVS_BIN_AND: truth = (lc != 0 && rc != 0); break;
                case DVS_BIN_OR:  truth = (lc != 0 || rc != 0); break;
                default: truth = 1; break;
                }
                return truth ? 1 : -1;
            }
        }

        /* Two truths compared, one of them a logical not or an ite:
         * `(xor (not true) c)` from SMT-LIB arrives as `(!= (not 1) c)`. The
         * paths below take variables and constants, not a `!`; as guards it
         * is `gl != gr`. */
        if ((e->op == DVS_BIN_EQ || e->op == DVS_BIN_NEQ)
                && (_is_lnot_or_ite(sp, e->lhs) || _is_lnot_or_ite(sp, e->rhs))
                && _is_truth(ctx, sp, e->lhs, 0) && _is_truth(ctx, sp, e->rhs, 0)) {
            uint32_t gl = _bool_to_var(ctx, sp, e->lhs);
            uint32_t gr = gl == EXPR_NULL ? EXPR_NULL : _bool_to_var(ctx, sp, e->rhs);
            if (gr != EXPR_NULL) {
                if (e->op == DVS_BIN_EQ) prop_add_bounds_eq_32(ctx, gl, gr, 0);
                else                     prop_add_bounds_ne_32(ctx, gl, gr, 0);
                return 1;
            }
        }

        /* AND constraint: every conjunct must hold. Flatten the maximal AND
         * spine ITERATIVELY — a deep (and c1 (and c2 (and c3 ...))) chain, as
         * large graph-colouring / edge-matching instances build, would otherwise
         * recurse one C-stack frame per conjunct and overflow the stack (was
         * crash B10, CDCL half). Only raw DVS_BIN_AND spine nodes are flattened;
         * every other shape (incl. not-wrapped / OR) stays a leaf compiled
         * through the full _compile_constraint, so de Morgan / folding semantics
         * are unchanged. Returns -1 (contradiction) on the first unsat conjunct,
         * else 0 if any conjunct was dropped, else 1. */
        if (e->op == DVS_BIN_AND) {
            dvs_expr_t *stk = NULL;
            size_t n = 0, cap = 0;
            int any_dropped = 0;
            #define CC_PUSH(R) do {                                             \
                if (n == cap) { size_t nc = cap ? cap * 2 : 32;                 \
                    dvs_expr_t *t = (dvs_expr_t *)realloc(stk, nc * sizeof(dvs_expr_t)); \
                    if (!t) { free(stk); return 0; }                           \
                    stk = t; cap = nc; }                                        \
                stk[n++] = (R);                                                 \
            } while (0)
            CC_PUSH(e->rhs);
            CC_PUSH(e->lhs);
            while (n > 0) {
                dvs_expr_t r = stk[--n];
                ExprKind *ck = (ExprKind *)dvs_pool_ptr(&sp->pool, r);
                if (ck && *ck == EXPR_BINARY &&
                    ((const ExprBinary *)ck)->op == DVS_BIN_AND) {
                    const ExprBinary *cb = (const ExprBinary *)ck;
                    CC_PUSH(cb->rhs);
                    CC_PUSH(cb->lhs);
                    continue;
                }
                int ri = _compile_constraint(ctx, sp, r);
                if (ri < 0) { free(stk); return ri; }
                if (ri == 0) any_dropped = 1;
            }
            #undef CC_PUSH
            free(stk);
            return any_dropped ? 0 : 1;
        }

        /* OR tree of comparisons → DisjClause propagator (with
         * compile-time folding of always-true/always-false leaves and
         * stripping of `not`/`zero_extend` wrappers). */
        if (e->op == DVS_BIN_OR) {
            OrClause clauses[MAX_OR_CLAUSES];
            int any_true = 0;
            /* With split variables, _flatten_or would take a split
             * compare for a narrow one over the low limb. */
            int n = ctx->n_wide_split ? -1
                  : _flatten_or(sp, root, clauses, MAX_OR_CLAUSES, &any_true, 0);
            if (n < 0) {
                any_true = 0;
                n = _flatten_or_reify(ctx, sp, root, clauses, MAX_OR_CLAUSES,
                                      &any_true, 0);
            }
            if (any_true) {
                /* OR is entailed — no propagator needed. */
                return 1;
            }
            if (n == 0) {
                /* Every leaf folded to false: OR is unsatisfiable. */
                return -1;
            }
            if (n == 1) {
                /* Single surviving clause: enforce it directly. */
                OrClause *c = &clauses[0];
                uint32_t vid = _resolve(ctx, c->var_id);
                if (c->rhs_var_id == UINT32_MAX) {
                    int rc = _compile_var_const_cmp(ctx, c->op, vid,
                                                     c->constant, 0);
                    if (rc != 0) return rc;
                }
                /* fall through to disj_clause for var-var single-clause */
            }
            if (n >= 1 && n <= (int)MAX_OR_CLAUSES) {
                uint32_t vids[MAX_OR_CLAUSES];
                uint32_t ops[MAX_OR_CLAUSES];
                int64_t  cvs[MAX_OR_CLAUSES];
                uint32_t rvids[MAX_OR_CLAUSES];
                for (int i = 0; i < n; i++) {
                    vids[i] = _resolve(ctx, clauses[i].var_id);
                    ops[i]  = clauses[i].op;
                    cvs[i]  = clauses[i].constant;
                    rvids[i] = (clauses[i].rhs_var_id == UINT32_MAX)
                               ? UINT32_MAX
                               : _resolve(ctx, clauses[i].rhs_var_id);
                }
                uint32_t p0 = ctx->n_props;
                uint32_t ref = prop_add_disj_clause(ctx, (uint32_t)n,
                                                     vids, ops, cvs, 0,
                                                     rvids);
                if (ref == EXPR_NULL) return 0;
                _note_root_eq_set(ctx, sp, root, p0);
                for (int i = 0; i < n; i++)
                    if (rvids[i] != UINT32_MAX)
                        _rel_note_arm(ctx, ref, (uint32_t)i, ops[i], vids[i], rvids[i]);
                return 1;
            }
            /* Fallback: convert the whole OR tree to a Boolean guard via
             * _bool_to_var and tighten the guard to 1. This handles cases
             * the OrClause flattener can't (e.g. leaves are themselves OR
             * trees wrapped in `not`, or AND-of-comparisons leaves). */
            {
                int rc = _eq_set_root(ctx, sp, root);
                if (rc) return rc;
                uint32_t g = _bool_to_var(ctx, sp, root);
                if (g != EXPR_NULL) {
                    if (ctx_tighten_lb64(ctx, g, 1) == PROP_CONFLICT) return -1;
                    return 1;
                }
            }
            return 0;
        }

        /* Binary comparison: var op var */
        if (_is_var(sp, e->lhs, &lid) && _is_var(sp, e->rhs, &rid2)) {
            /* Resolve through alias table */
            lid = _resolve(ctx, lid);
            rid2 = _resolve(ctx, rid2);
            /* If aliased to same root: EQ is trivially true, NEQ is UNSAT */
            if (lid == rid2 && e->op == DVS_BIN_EQ)  return 1;
            if (lid == rid2 && e->op == DVS_BIN_NEQ) return -1;
            /* Use 64-bit propagators if either variable is promoted to tier-1+ */
            int wide = _var_needs_wide(ctx, lid) || _var_needs_wide(ctx, rid2);
            uint32_t w = wide ? 64 : (ctx->vars[lid].width > ctx->vars[rid2].width
                         ? ctx->vars[lid].width : ctx->vars[rid2].width);
            if (w <= 32) {
                switch (e->op) {
                case DVS_BIN_LTE: prop_add_bounds_le_32(ctx, lid, rid2, 0); return 1;
                case DVS_BIN_LT:  prop_add_bounds_lt_32(ctx, lid, rid2, 0); return 1;
                case DVS_BIN_EQ:  prop_add_bounds_eq_32(ctx, lid, rid2, 0); return 1;
                case DVS_BIN_NEQ: prop_add_bounds_ne_32(ctx, lid, rid2, 0); return 1;
                case DVS_BIN_GT:  prop_add_bounds_lt_32(ctx, rid2, lid, 0); return 1;
                case DVS_BIN_GTE: prop_add_bounds_le_32(ctx, rid2, lid, 0); return 1;
                default: break;
                }
            } else {
                switch (e->op) {
                case DVS_BIN_LTE: prop_add_bounds_le_64(ctx, lid, rid2, 0); return 1;
                case DVS_BIN_LT:  prop_add_bounds_lt_64(ctx, lid, rid2, 0); return 1;
                case DVS_BIN_EQ:  prop_add_bounds_eq_64(ctx, lid, rid2, 0); return 1;
                case DVS_BIN_NEQ: prop_add_bounds_ne_64(ctx, lid, rid2, 0); return 1;
                case DVS_BIN_GT:  prop_add_bounds_lt_64(ctx, rid2, lid, 0); return 1;
                case DVS_BIN_GTE: prop_add_bounds_le_64(ctx, rid2, lid, 0); return 1;
                default: break;
                }
            }
        }

        /* Binary comparison: var op const  or  const op var */
        {
            uint32_t vid2; int64_t cv2;
            if (_is_var(sp, e->lhs, &vid2) && _is_const(sp, e->rhs, &cv2)) {
                vid2 = _resolve(ctx, vid2);
                int r = _compile_var_const_cmp(ctx, e->op, vid2, cv2, 0);
                if (r != 0) return r;  /* 1 = compiled, -1 = UNSAT */
            } else if (_is_const(sp, e->lhs, &cv2) && _is_var(sp, e->rhs, &vid2)) {
                vid2 = _resolve(ctx, vid2);
                int r = _compile_var_const_cmp(ctx, e->op, vid2, cv2, 1);
                if (r != 0) return r;
            }
        }

        /* var != const: create const-var and NE propagator */
        {
            uint32_t vid3; int64_t cv3;
            if (e->op == DVS_BIN_NEQ) {
                int is_vc3 = _is_var(sp, e->lhs, &vid3) && _is_const(sp, e->rhs, &cv3);
                int is_cv3 = !is_vc3 && _is_const(sp, e->lhs, &cv3) && _is_var(sp, e->rhs, &vid3);
                if (is_vc3 || is_cv3) {
                    vid3 = _resolve(ctx, vid3);
                    if (dvs_ctx_room(ctx, 1)) {
                        uint32_t cv_id = ctx->n_vars;
                        /* At its own value, as in _compile_var_const_cmp. */
                        if (_init_const_singleton(ctx, &ctx->vars[cv_id], cv3,
                                ctx->vars[vid3].flags & VAR_SIGNED,
                                ctx->vars[vid3].width) != 0)
                            return 0;
                        ctx->n_vars = cv_id + 1;
                        if (ctx->watcher_heads) ctx->watcher_heads[cv_id] = EXPR_NULL;
                        prop_add_bounds_ne_32(ctx, vid3, cv_id, 0);
                        return 1;
                    }
                }
            }
        }

        /* r = a op b  (EQ with RHS binary expression) */
        /* r = a op b  (EQ with one side a var, other side a binary expr)
         * Handles both  var == dvs_binop_t(a, b)  and  dvs_binop_t(a, b) == var/const
         * Also handles const-var operand order: var == const * var */
        if (e->op == DVS_BIN_EQ) {
            dvs_expr_t var_side = EXPR_NULL, expr_side = EXPR_NULL;
            /* Determine which side is the "result" var and which is the expr */
            if (e->lhs != EXPR_NULL && e->rhs != EXPR_NULL) {
                ExprKind lk = *(ExprKind *)dvs_pool_ptr(&sp->pool, e->lhs);
                ExprKind rk = *(ExprKind *)dvs_pool_ptr(&sp->pool, e->rhs);
                if (lk == EXPR_VAR && rk == EXPR_BINARY) {
                    var_side = e->lhs; expr_side = e->rhs;
                } else if (lk == EXPR_BINARY && rk == EXPR_VAR) {
                    var_side = e->rhs; expr_side = e->lhs;
                }
                /* `r == a op b` computes `a op b` in r: the operator wraps at
                 * r's width. That is the operator's own (SV context) width only
                 * when r is exactly that wide; a narrower r is merely compared
                 * with the wider result -- leave that to the generic path. */
                if (var_side != EXPR_NULL) {
                    ExprBinary *xb = (ExprBinary *)dvs_pool_ptr(&sp->pool, expr_side);
                    ExprVar *xv = (ExprVar *)dvs_pool_ptr(&sp->pool, var_side);
                    if (!_is_bool_op(xb->op) &&
                        ctx->vars[_resolve(ctx, xv->var_id)].width !=
                            _expr_width(ctx, sp, expr_side, 0)) {
                        var_side = EXPR_NULL; expr_side = EXPR_NULL;
                    }
                }
                if (var_side != EXPR_NULL) {
                    /* handled below */
                } else if (lk == EXPR_BINARY && rk == EXPR_CONST) {
                    /* dvs_binop_t(...) == const: create a temp variable pinned to
                     * the constant, then directly compile dvs_binop_t with that
                     * temp as the result variable. No dvs_expr_t allocation in
                     * sp needed (pool may be full after finalization). */
                    ExprConst *rhs_c = (ExprConst *)dvs_pool_ptr(&sp->pool, e->rhs);
                    int64_t pin_val = rhs_c->value;
                    if (dvs_ctx_room(ctx, 1)) {
                        uint32_t r_id = ctx->n_vars;
                        Variable *rv = &ctx->vars[r_id];
                        /* The pin var IS the result of the binary op, and the
                         * modular bv* propagators wrap at the RESULT var's
                         * width. It used to be a fixed width-32 var, so a
                         * wider expression wrapped at 32 bits: `x + 1 == 0`
                         * over a 64-bit unsigned x was sat at x == 2^32-1
                         * (wrong sat), and `(x / -1) == 0` at x == INT64_MIN
                         * wrapped 2^63 to 0. Give it the expression's width,
                         * and its signedness (see _expr_has_signed). */
                        int pin_rc;
                        if (rhs_c->width)
                            pin_rc = _init_aux_tiered(ctx, rv, rhs_c->width,
                                (uint8_t)(VAR_AUX | (rhs_c->is_signed ? VAR_SIGNED : 0)),
                                pin_val, pin_val);
                        else
                            pin_rc = _init_const_singleton(ctx, rv, pin_val,
                                _expr_has_signed(ctx, sp, e->lhs, 0) ? VAR_SIGNED : 0,
                                _expr_width(ctx, sp, e->lhs, 0));
                        if (pin_rc == 0) {
                            ctx->n_vars = r_id + 1;
                            if (ctx->watcher_heads)
                                ctx->watcher_heads[r_id] = EXPR_NULL;
                            /* Directly compile: r_id == BinExpr(lhs). Shapes
                             * it does not take fall through to the generic
                             * comparison below. */
                            int brc = _compile_binexpr_eq_var(ctx, sp, e->lhs, r_id);
                            if (brc != 0) return brc;
                        }
                    }
                } else if (lk == EXPR_CONST && rk == EXPR_BINARY) {
                    /* const == dvs_binop_t(...): symmetric */
                    ExprConst *lhs_c = (ExprConst *)dvs_pool_ptr(&sp->pool, e->lhs);
                    int64_t pin_val = lhs_c->value;
                    if (dvs_ctx_room(ctx, 1)) {
                        uint32_t r_id = ctx->n_vars;
                        Variable *rv = &ctx->vars[r_id];
                        int pin_rc;
                        if (lhs_c->width)
                            pin_rc = _init_aux_tiered(ctx, rv, lhs_c->width,
                                (uint8_t)(VAR_AUX | (lhs_c->is_signed ? VAR_SIGNED : 0)),
                                pin_val, pin_val);
                        else
                            pin_rc = _init_const_singleton(ctx, rv, pin_val,
                                _expr_has_signed(ctx, sp, e->rhs, 0) ? VAR_SIGNED : 0,
                                _expr_width(ctx, sp, e->rhs, 0));
                        if (pin_rc == 0) {   /* width: see the lhs case above */
                            ctx->n_vars = r_id + 1;
                            if (ctx->watcher_heads)
                                ctx->watcher_heads[r_id] = EXPR_NULL;
                            int brc = _compile_binexpr_eq_var(ctx, sp, e->rhs, r_id);
                            if (brc != 0) return brc;
                        }
                    }
                }
            }
            /* Also handle: var == EXPR_UNARY(op, var) */
            if (var_side == EXPR_NULL && e->lhs != EXPR_NULL && e->rhs != EXPR_NULL) {
                ExprKind lk2 = *(ExprKind *)dvs_pool_ptr(&sp->pool, e->lhs);
                ExprKind rk2 = *(ExprKind *)dvs_pool_ptr(&sp->pool, e->rhs);
                if (lk2 == EXPR_VAR && rk2 == EXPR_UNARY) {
                    ExprVar *ev2 = (ExprVar *)dvs_pool_ptr(&sp->pool, e->lhs);
                    ExprUnary *eu = (ExprUnary *)dvs_pool_ptr(&sp->pool, e->rhs);
                    uint32_t r2 = _resolve(ctx, ev2->var_id);
                    uint32_t a2;
                    if (_is_var(sp, eu->operand, &a2)
                            && _def_width(ctx, sp, r2, eu->operand) == ctx->vars[r2].width) {
                        a2 = _resolve(ctx, a2);
                        switch (eu->op) {
                        case DVS_UN_NEG:
                            prop_add_unary_neg_32(ctx, r2, a2, 0); return 1;
                        case DVS_UN_INVERT:
                            prop_add_bounds_bnot_64(ctx, r2, a2, 0); return 1;
                        default: break;
                        }
                    }
                } else if (lk2 == EXPR_UNARY && rk2 == EXPR_VAR) {
                    ExprUnary *eu = (ExprUnary *)dvs_pool_ptr(&sp->pool, e->lhs);
                    ExprVar *ev2 = (ExprVar *)dvs_pool_ptr(&sp->pool, e->rhs);
                    uint32_t r2 = _resolve(ctx, ev2->var_id);
                    uint32_t a2;
                    if (_is_var(sp, eu->operand, &a2)
                            && _def_width(ctx, sp, r2, eu->operand) == ctx->vars[r2].width) {
                        a2 = _resolve(ctx, a2);
                        switch (eu->op) {
                        case DVS_UN_NEG:
                            prop_add_unary_neg_32(ctx, r2, a2, 0); return 1;
                        case DVS_UN_INVERT:
                            prop_add_bounds_bnot_64(ctx, r2, a2, 0); return 1;
                        default: break;
                        }
                    }
                }
            }
            if (var_side != EXPR_NULL && expr_side != EXPR_NULL) {
                ExprVar *ev = (ExprVar *)dvs_pool_ptr(&sp->pool, var_side);
                uint32_t r_id = _resolve(ctx, ev->var_id);
                /* Delegate to _compile_binexpr_eq_var first — handles reified
                 * comparisons (r ↔ a op b) before falling through to arithmetic. */
                {
                    int rc_d = _compile_binexpr_eq_var(ctx, sp, expr_side, r_id);
                    if (rc_d != 0) return rc_d;
                }
                ExprBinary *binop = (ExprBinary *)dvs_pool_ptr(&sp->pool, expr_side);
                uint32_t a_id, b_id;
                int64_t cv;
                int has_var_var = _is_var(sp, binop->lhs, &a_id) && _is_var(sp, binop->rhs, &b_id);
                int has_const_var = _is_const(sp, binop->lhs, &cv) && _is_var(sp, binop->rhs, &b_id);
                int has_var_const = _is_var(sp, binop->lhs, &a_id) && _is_const(sp, binop->rhs, &cv);
                if (has_var_var || has_const_var || has_var_const) {
                    /* For var-const or const-var: create a compile-time
                     * const-variable (domain = [cv, cv]) so the propagator
                     * sees two var IDs. */
                    /* The const operand must be materialised at the
                     * OPERAND's width, not a hard-coded 32. A width-48
                     * `(bvand v #xffffffffffff)` built its mask as a tier-0
                     * width-32 variable, so the bounds engine saw the mask as
                     * 2^32-1 and "proved" `(bvugt (bvand v mask) #x800000000000)`
                     * unsatisfiable -- a wrong UNSAT, reachable in the default
                     * engine. Operands of a BV binary op share the result's
                     * width, so that is the width to use. (B25, same family as
                     * B24: see _init_aux_tiered.) */
                    uint32_t cv_w = ctx->vars[r_id].width;
                    if (has_var_const && !has_var_var) {
                        /* a_id is set, cv is the constant on the right.
                         * Create a const-var for cv. */
                        if (dvs_ctx_room(ctx, 1)) {
                            b_id = ctx->n_vars;
                            Variable *cv_var = &ctx->vars[b_id];
                            /* Same signedness as the var operand: an unsigned
                             * INT64_MIN beside a signed 64-bit x is 2^63 to
                             * the 64-bit propagators (wrong unsat on
                             * `r == INT64_MIN - x`). Fall back to unsigned
                             * when the value does not fit signed. */
                            uint8_t sf = (ctx->vars[_resolve(ctx, a_id)].flags & VAR_SIGNED);
                            if ((!sf || _init_aux_tiered(ctx, cv_var, cv_w, sf, cv, cv) != 0) &&
                                _init_aux_tiered(ctx, cv_var, cv_w, 0, cv, cv) != 0)
                                return 0;   /* leave uncompiled */
                            ctx->n_vars = b_id + 1;
                            if (ctx->watcher_heads)
                                ctx->watcher_heads[b_id] = EXPR_NULL;
                            has_var_var = 1;
                        }
                    }
                    if (has_const_var && !has_var_var) {
                        /* cv is the constant on the left, b_id is the var on the right. */
                        if (dvs_ctx_room(ctx, 1)) {
                            a_id = ctx->n_vars;
                            Variable *cv_var = &ctx->vars[a_id];
                            uint8_t sf = (ctx->vars[_resolve(ctx, b_id)].flags & VAR_SIGNED);
                            if ((!sf || _init_aux_tiered(ctx, cv_var, cv_w, sf, cv, cv) != 0) &&
                                _init_aux_tiered(ctx, cv_var, cv_w, 0, cv, cv) != 0)
                                return 0;   /* leave uncompiled (see above) */
                            ctx->n_vars = a_id + 1;
                            if (ctx->watcher_heads)
                                ctx->watcher_heads[a_id] = EXPR_NULL;
                            has_var_var = 1;
                        }
                    }
                    if (has_var_var) {
                        int64_t elo, ehi; int erng;
                        if (!_binop_exact(ctx, binop->op, r_id, a_id, b_id,
                                          &elo, &ehi, &erng))
                            has_var_var = 0;   /* not exact: generic path */
                    }
                    if (has_var_var) {
                        /* Modular fixed-width ADD/SUB/MUL/SHL first, exactly as
                         * the primary _compile_binary route does. Without this
                         * the arithmetic below is plain INTEGER arithmetic, so
                         * `(= (bvadd v #xffffffff) #x00000000)` -- satisfiable
                         * at v == 1 by wrapping -- was reported `unsat`. The
                         * primary route has wrapped since the bv* propagators
                         * landed; this second route (a comparison whose operand
                         * is a binary op) was never updated, which is why the
                         * bug showed only for widths >= 32, where the two
                         * routes diverge. B27. */
                        uint32_t rw_mod = ctx->vars[r_id].width;
                        if (rw_mod >= 1 && rw_mod <= 64) {
                            switch (binop->op) {
                            case DVS_BIN_ADD:
                                prop_add_bvadd_64(ctx, r_id, a_id, b_id, (uint8_t)rw_mod, 0); return 1;
                            case DVS_BIN_SUB:
                                prop_add_bvsub_64(ctx, r_id, a_id, b_id, (uint8_t)rw_mod, 0); return 1;
                            case DVS_BIN_MUL:
                                prop_add_bvmul_64(ctx, r_id, a_id, b_id, (uint8_t)rw_mod, 0); return 1;
                            case DVS_BIN_LSHIFT:
                                prop_add_bvshl_64(ctx, r_id, a_id, b_id, (uint8_t)rw_mod, 0); return 1;
                            default: break;
                            }
                        }
                        /* Use 64-bit propagators if any operand is promoted */
                        int wide = _var_needs_wide(ctx, r_id) ||
                                   _var_needs_wide(ctx, a_id) ||
                                   _var_needs_wide(ctx, b_id);
                        uint32_t w = wide ? 64 : ctx->vars[r_id].width;
                        if (w <= 32) {
                            switch (binop->op) {
                            case DVS_BIN_ADD: prop_add_bounds_add_32(ctx, r_id, a_id, b_id, 0); return 1;
                            case DVS_BIN_SUB: prop_add_bounds_add_32(ctx, a_id, r_id, b_id, 0); return 1;
                            case DVS_BIN_MUL: prop_add_bounds_mul_32(ctx, r_id, a_id, b_id, 0); return 1;
                            case DVS_BIN_DIV: prop_add_bounds_div_32(ctx, r_id, a_id, b_id, 0); return 1;
                            case DVS_BIN_MOD: prop_add_bounds_mod_32(ctx, r_id, a_id, b_id, 0); return 1;
                            case DVS_BIN_BAND: prop_add_bounds_band_64(ctx, r_id, a_id, b_id, 0); return 1;
                            case DVS_BIN_BOR:  prop_add_bounds_bor_64(ctx, r_id, a_id, b_id, 0); return 1;
                            case DVS_BIN_BXOR: prop_add_bounds_bxor_64(ctx, r_id, a_id, b_id, 0); return 1;
                            case DVS_BIN_LSHIFT: prop_add_bounds_shl_64(ctx, r_id, a_id, b_id, 0); return 1;
                            case DVS_BIN_RSHIFT: prop_add_bounds_lshr_64(ctx, r_id, a_id, b_id, 0); return 1;
                            case DVS_BIN_ASHR:   prop_add_bounds_lshr_64(ctx, r_id, a_id, b_id, 0); return 1;
                            default: break;
                            }
                        } else {
                            switch (binop->op) {
                            case DVS_BIN_ADD: prop_add_bounds_add_64(ctx, r_id, a_id, b_id, 0); return 1;
                            case DVS_BIN_SUB: prop_add_bounds_add_64(ctx, a_id, r_id, b_id, 0); return 1;
                            case DVS_BIN_MUL: prop_add_bounds_mul_64(ctx, r_id, a_id, b_id, 0); return 1;
                            case DVS_BIN_DIV: prop_add_bounds_div_64(ctx, r_id, a_id, b_id, 0); return 1;
                            case DVS_BIN_MOD: prop_add_bounds_mod_64(ctx, r_id, a_id, b_id, 0); return 1;
                            case DVS_BIN_BAND: prop_add_bounds_band_64(ctx, r_id, a_id, b_id, 0); return 1;
                            case DVS_BIN_BOR:  prop_add_bounds_bor_64(ctx, r_id, a_id, b_id, 0); return 1;
                            case DVS_BIN_BXOR: prop_add_bounds_bxor_64(ctx, r_id, a_id, b_id, 0); return 1;
                            case DVS_BIN_LSHIFT: prop_add_bounds_shl_64(ctx, r_id, a_id, b_id, 0); return 1;
                            case DVS_BIN_RSHIFT: prop_add_bounds_lshr_64(ctx, r_id, a_id, b_id, 0); return 1;
                            case DVS_BIN_ASHR:   prop_add_bounds_lshr_64(ctx, r_id, a_id, b_id, 0); return 1;
                            default: break;
                            }
                        }
                    }
                }
            }
        }

        /* The generic materialise-both-sides comparison fallback that used to
         * be sketched here lives at the END of this function instead -- see
         * "Generic comparison" below. It has to run after the specialised
         * r == extend/extract/concat/select handlers further down, which give
         * far tighter bounds for the shapes they recognise; a catch-all placed
         * here would preempt every one of them. */
    }
    /* ---- EXPR_ITE at constraint root ---- */
    if (k == EXPR_ITE) {
        ExprITE *ite = (ExprITE *)dvs_pool_ptr(&sp->pool, root);

        /* Check if this is an ITE-as-value inside an EQ: handled above.
         * Here we handle ITE as a constraint: if(cond) then else else.
         * Both branches are constraint expressions. */

        /* Determine if cond is a variable or expression */
        uint32_t cond_var_id;
        int cond_is_var = _is_var(sp, ite->cond, &cond_var_id);

        if (!cond_is_var) {
            /* Cond is a constant or expression -- check if it's a constant */
            int64_t cond_val;
            if (_is_const(sp, ite->cond, &cond_val)) {
                /* Static condition: compile only the active branch */
                if (cond_val != 0)
                    return _compile_constraint(ctx, sp, ite->then_e);
                else
                    return _compile_constraint(ctx, sp, ite->else_e);
            }
            /* Cond is an expression: reify it below. */
        }

        /* Reify the condition as a 0/1 guard and compile each branch gated
         * by it (else: by its negation). Every branch goes through
         * _compile_gated_constraint, which has no unconditional effects. The
         * old per-shape paths compiled branches with _compile_constraint and
         * gated only the propagators they could find -- the last one, or one
         * off by one -- so compile-time tightenings, merges and the rest of
         * the propagators applied whichever way the condition went (B53). */
        uint32_t g;
        if (cond_is_var) {
            g = _nonzero_guard(ctx, _resolve(ctx, cond_var_id));
            if (g == EXPR_NULL) return 0;
        } else {
            g = _bool_to_var(ctx, sp, ite->cond);
            if (g == EXPR_NULL) return 0;
        }
        int then_rc = _compile_gated_constraint(ctx, sp, ite->then_e, g);
        if (then_rc < 0) return then_rc;
        int else_rc = 1;
        int64_t else_cv;
        if (ite->else_e != EXPR_NULL &&
            !(_is_const(sp, ite->else_e, &else_cv) && else_cv != 0)) {
            uint32_t ng = _invert_guard(ctx, g);
            if (ng == EXPR_NULL) return 0;
            else_rc = _compile_gated_constraint(ctx, sp, ite->else_e, ng);
            if (else_rc < 0) return else_rc;
        }
        return (then_rc > 0 && else_rc > 0) ? 1 : 0;
    }

    /* ---- r == extend(a): zero/sign extend compilation ---- */
    if (k == EXPR_BINARY) {
        ExprBinary *e_ext = (ExprBinary *)dvs_pool_ptr(&sp->pool, root);
        if (e_ext->op == DVS_BIN_EQ && e_ext->lhs != EXPR_NULL && e_ext->rhs != EXPR_NULL) {
            ExprKind ext_lk = *(ExprKind *)dvs_pool_ptr(&sp->pool, e_ext->lhs);
            ExprKind ext_rk = *(ExprKind *)dvs_pool_ptr(&sp->pool, e_ext->rhs);
            dvs_expr_t ext_var_side = EXPR_NULL, ext_ext_side = EXPR_NULL;
            if (ext_lk == EXPR_VAR && ext_rk == EXPR_EXTEND) {
                ext_var_side = e_ext->lhs; ext_ext_side = e_ext->rhs;
            } else if (ext_lk == EXPR_EXTEND && ext_rk == EXPR_VAR) {
                ext_var_side = e_ext->rhs; ext_ext_side = e_ext->lhs;
            }
            if (ext_var_side != EXPR_NULL && ext_ext_side != EXPR_NULL) {
                ExprVar *ev = (ExprVar *)dvs_pool_ptr(&sp->pool, ext_var_side);
                uint32_t r_id = _resolve(ctx, ev->var_id);
                ExprExtend *ext = (ExprExtend *)dvs_pool_ptr(&sp->pool, ext_ext_side);
                /* Materialise the operand (could be EXTRACT, ITE, or
                 * any value-producing expr — yosys produces all of
                 * these). Without this fallback, the EQ binding
                 * dropped silently and the validator flagged the
                 * resulting model as a (zext ...) mismatch. */
                /* This handler equates r with the operand's VALUE, which is
                 * the extension's value only when the extension preserves it:
                 * zero-extending an unsigned operand, or sign-extending a
                 * signed one, of exactly `from_bits` bits. Anything else goes
                 * to the generic path (_value_to_var's extend arm). */
                int ext_sgn = _expr_has_signed(ctx, sp, ext->operand, 0);
                uint32_t operand_id = EXPR_NULL;
                if ((ext->sign_extend != 0) == (ext_sgn != 0) &&
                    _expr_width(ctx, sp, ext->operand, 0) == ext->from_bits)
                    operand_id = _value_to_var(ctx, sp, ext->operand, ext->from_bits);
                if (operand_id != EXPR_NULL) {
                    if (!ext->sign_extend) {
                        /* Zero-extend: r in [0, (1<<from_bits)-1]; r == operand
                         * exactly (extra bits are zero), so bounds_eq is sound. */
                        int64_t max_val = (ext->from_bits < 64)
                            ? ((int64_t)1 << ext->from_bits) - 1
                            : INT64_MAX;
                        if (ctx_tighten_lb64(ctx, r_id, 0) == PROP_CONFLICT)
                            return -1;
                        if (ctx_tighten_ub64(ctx, r_id, max_val) == PROP_CONFLICT)
                            return -1;
                        if (ctx_tighten_lb64(ctx, operand_id, 0) == PROP_CONFLICT)
                            return -1;
                        if (ctx_tighten_ub64(ctx, operand_id, max_val) == PROP_CONFLICT)
                            return -1;
                        /* Link r and operand via EQ propagator */
                        prop_add_bounds_eq_64(ctx, r_id, operand_id, 0);
                        return 1;
                    }
                    /* Sign-extend: the bounds+equality model
                     *   r ∈ [-2^(from-1), 2^(from-1)-1],  r == operand
                     * is sound ONLY when the result var is SIGNED — then the
                     * negative range is represented correctly and r equals the
                     * operand's signed value. For an UNSIGNED result var the
                     * negative lower bound wraps to a high sliver (a split
                     * domain), which the old code mis-modeled as a contiguous
                     * range → spurious compile-time UNSAT (e.g. a 64-bit result).
                     * For that case leave it UNCOMPILED (return 0): CDCL drops
                     * it, the model-validation net re-checks it against the full
                     * problem, and an unknown escalates to bitblast (which lowers
                     * sign-extend exactly). Never a wrong answer. */
                    if (!(ctx->vars[r_id].flags & VAR_SIGNED))
                        return 0;
                    {
                        int64_t min_val = -((int64_t)1 << (ext->from_bits - 1));
                        int64_t max_val = ((int64_t)1 << (ext->from_bits - 1)) - 1;
                        if (ctx_tighten_lb64(ctx, r_id, min_val) == PROP_CONFLICT)
                            return -1;
                        if (ctx_tighten_ub64(ctx, r_id, max_val) == PROP_CONFLICT)
                            return -1;
                        if (ctx_tighten_lb64(ctx, operand_id, min_val) == PROP_CONFLICT)
                            return -1;
                        if (ctx_tighten_ub64(ctx, operand_id, max_val) == PROP_CONFLICT)
                            return -1;
                        prop_add_bounds_eq_64(ctx, r_id, operand_id, 0);
                        return 1;
                    }
                }
            }
        }
    }

    /* ---- r == extract(a, hi, lo): bit-slice compilation ---- */
    if (k == EXPR_BINARY) {
        ExprBinary *e_ex = (ExprBinary *)dvs_pool_ptr(&sp->pool, root);
        if (e_ex->op == DVS_BIN_EQ && e_ex->lhs != EXPR_NULL && e_ex->rhs != EXPR_NULL) {
            ExprKind ex_lk = *(ExprKind *)dvs_pool_ptr(&sp->pool, e_ex->lhs);
            ExprKind ex_rk = *(ExprKind *)dvs_pool_ptr(&sp->pool, e_ex->rhs);
            dvs_expr_t var_side = EXPR_NULL, ex_side = EXPR_NULL;
            if (ex_lk == EXPR_VAR && ex_rk == EXPR_EXTRACT) {
                var_side = e_ex->lhs; ex_side = e_ex->rhs;
            } else if (ex_lk == EXPR_EXTRACT && ex_rk == EXPR_VAR) {
                var_side = e_ex->rhs; ex_side = e_ex->lhs;
            }
            if (var_side != EXPR_NULL && ex_side != EXPR_NULL) {
                ExprVar *ev = (ExprVar *)dvs_pool_ptr(&sp->pool, var_side);
                uint32_t r_id = _resolve(ctx, ev->var_id);
                ExprExtract *ex = (ExprExtract *)dvs_pool_ptr(&sp->pool, ex_side);
                uint32_t operand_id, sh = ex->hi_bit, sl = ex->lo_bit;
                uint32_t limb = _split_limb(ctx, sp, ex->operand, &sh, &sl);
                if (limb != EXPR_NULL
                        || (sh < 64 && _is_var(sp, ex->operand, &operand_id))) {
                    operand_id = limb != EXPR_NULL ? limb : _resolve(ctx, operand_id);
                    /* r is then the select's value itself: share it. */
                    if (ctx->vars[r_id].width == sh - sl + 1
                            && !(ctx->vars[r_id].flags & VAR_SIGNED))
                        _slice_var(ctx, operand_id, sh, sl, r_id);
                    else
                        _add_slice(ctx, r_id, operand_id, sh, sl);
                    return 1;
                }
            }
        }
    }


    /* ---- r == concat(hi, lo): bit concatenation ---- */
    if (k == EXPR_BINARY) {
        ExprBinary *e_cat = (ExprBinary *)dvs_pool_ptr(&sp->pool, root);
        if (e_cat->op == DVS_BIN_EQ && e_cat->lhs != EXPR_NULL && e_cat->rhs != EXPR_NULL) {
            ExprKind cat_lk = *(ExprKind *)dvs_pool_ptr(&sp->pool, e_cat->lhs);
            ExprKind cat_rk = *(ExprKind *)dvs_pool_ptr(&sp->pool, e_cat->rhs);
            dvs_expr_t cat_var_side = EXPR_NULL, cat_cat_side = EXPR_NULL;
            if (cat_lk == EXPR_VAR && cat_rk == EXPR_CONCAT) {
                cat_var_side = e_cat->lhs; cat_cat_side = e_cat->rhs;
            } else if (cat_lk == EXPR_CONCAT && cat_rk == EXPR_VAR) {
                cat_var_side = e_cat->rhs; cat_cat_side = e_cat->lhs;
            }
            if (cat_var_side != EXPR_NULL && cat_cat_side != EXPR_NULL) {
                ExprVar *ev = (ExprVar *)dvs_pool_ptr(&sp->pool, cat_var_side);
                uint32_t r_id = _resolve(ctx, ev->var_id);
                ExprConcat *cat = (ExprConcat *)dvs_pool_ptr(&sp->pool, cat_cat_side);
                /* Materialise hi and lo to vars. Const operands need
                 * to become aux singleton vars so the concat propagator
                 * has a real var to watch on each side. Without this,
                 * a (concat #b0 v27) (very common in yosys output)
                 * silently dropped the binding constraint. */
                uint32_t r_w = ctx->vars[r_id].width;
                uint32_t lo_w = cat->lo_width;
                uint32_t hi_w = (r_w >= lo_w) ? (uint32_t)(r_w - lo_w) : 0;
                /* The concat propagator reads a 64-bit result as uint64
                 * (_concat_u64), which needs r unsigned and both parts
                 * unsigned variables of exactly their widths. Before that it
                 * reasoned in signed int64, and a result >= 2^63 gave
                 * spurious conflicts (`r == concat(c,b)` with `r > K` or
                 * `c != 0`: wrong `unsat`). Anything else at 64 bits stays
                 * uncompiled (return 0): the model-validation net re-checks
                 * it and CDCL degrades to `unknown`. */
                if (r_w > 64) return 0;
                /* The propagator takes hi as the rest of r and both parts as
                 * unsigned: a narrower r would cut hi, a signed part would
                 * enter with its sign. The generic path does those. */
                uint32_t cat_w = _def_width(ctx, sp, r_id, cat_cat_side);
                int whole = cat_w == r_w && hi_w != 0
                    && (r_w == 64 || (!_expr_has_signed(ctx, sp, cat->hi, 0)
                                      && !_expr_has_signed(ctx, sp, cat->lo, 0)));
                uint32_t hi_id = whole ? _value_to_var(ctx, sp, cat->hi, hi_w) : EXPR_NULL;
                uint32_t lo_id = whole ? _value_to_var(ctx, sp, cat->lo, lo_w) : EXPR_NULL;
                /* The generic path has no variable for a concat over 64 bits.
                 * A hi of up to 64 bits, computed at its own width, keeps
                 * every bit: the propagator then holds hi to what r can take.
                 * At a 64-bit r it needs hi in exactly hi_w bits. */
                if (!whole && cat_w > 64 && hi_w != 0
                        && _zext_width(ctx, sp, cat->hi) <= 64) {
                    uint32_t own = _expr_width(ctx, sp, cat->hi, 0);
                    hi_id = _value_to_var(ctx, sp, cat->hi, own);
                    lo_id = _value_to_var(ctx, sp, cat->lo, lo_w);
                    if (hi_id == EXPR_NULL || lo_id == EXPR_NULL
                            || ctx->vars[hi_id].width > 64
                            || ((ctx->vars[hi_id].flags & VAR_SIGNED)
                                && ctx->vars[hi_id].width != own)
                            || ((ctx->vars[lo_id].flags & VAR_SIGNED)
                                && ctx->vars[lo_id].width != lo_w))
                        return 0;
                    if ((hi_id = _part_bits(ctx, hi_id)) == EXPR_NULL
                            || (lo_id = _part_bits(ctx, lo_id)) == EXPR_NULL)
                        return 0;
                    if (r_w == 64 && ctx->vars[hi_id].width != hi_w) {
                        uint32_t part = _new_bits_var(ctx, hi_w);
                        if (part == EXPR_NULL) return 0;
                        prop_add_bounds_eq_64(ctx, part, hi_id, 0);
                        hi_id = part;
                    }
                }
                if (r_w == 64 && hi_id != EXPR_NULL && lo_id != EXPR_NULL
                        && ((ctx->vars[r_id].flags | ctx->vars[hi_id].flags
                             | ctx->vars[lo_id].flags) & VAR_SIGNED
                            || ctx->vars[hi_id].width != hi_w
                            || ctx->vars[lo_id].width != lo_w))
                    return 0;
                if (hi_id != EXPR_NULL && lo_id != EXPR_NULL) {
                    prop_add_bounds_concat_64(ctx, r_id, hi_id, lo_id,
                                              cat->lo_width, 0);
                    return 1;
                }
            }
        }
    }

    /* ---- EXPR_ITE as value inside EQ: r == (cond ? a : b) ---- */
    if (k == EXPR_BINARY) {
        ExprBinary *e = (ExprBinary *)dvs_pool_ptr(&sp->pool, root);
        if (e->op == DVS_BIN_EQ) {
            /* Check for var == ITE pattern */
            dvs_expr_t var_side = EXPR_NULL, ite_side = EXPR_NULL;
            if (e->lhs != EXPR_NULL && e->rhs != EXPR_NULL) {
                ExprKind lk = *(ExprKind *)dvs_pool_ptr(&sp->pool, e->lhs);
                ExprKind rk = *(ExprKind *)dvs_pool_ptr(&sp->pool, e->rhs);
                if (lk == EXPR_VAR && rk == EXPR_ITE) {
                    var_side = e->lhs; ite_side = e->rhs;
                } else if (lk == EXPR_ITE && rk == EXPR_VAR) {
                    var_side = e->rhs; ite_side = e->lhs;
                }
            }
            if (var_side != EXPR_NULL && ite_side != EXPR_NULL) {
                ExprVar *ev = (ExprVar *)dvs_pool_ptr(&sp->pool, var_side);
                uint32_t r_id = _resolve(ctx, ev->var_id);
                ExprITE *ite = (ExprITE *)dvs_pool_ptr(&sp->pool, ite_side);

                uint32_t cond_id, a_id, b_id;
                int64_t then_cv, else_cv;
                int cond_ok = _is_var(sp, ite->cond, &cond_id);
                int then_ok = _is_var(sp, ite->then_e, &a_id);
                int else_ok = _is_var(sp, ite->else_e, &b_id);
                if (cond_ok) {
                    cond_id = _nonzero_guard(ctx, _resolve(ctx, cond_id));
                    cond_ok = cond_id != EXPR_NULL;
                }
                if (then_ok) a_id    = _resolve(ctx, a_id);
                if (else_ok) b_id    = _resolve(ctx, b_id);

                /* Promote const then/else branches to const-vars. These are
                 * int32 slots: a negative or larger constant (whose value also
                 * depends on the context width) is left to the fallback. */
                if (cond_ok && !then_ok && _is_const(sp, ite->then_e, &then_cv) &&
                    then_cv >= 0 && then_cv <= INT32_MAX &&
                    dvs_ctx_room(ctx, 1)) {
                    a_id = ctx->n_vars;
                    _init_tier0(&ctx->vars[a_id], 32, 0, then_cv, then_cv);
                    ctx->n_vars = a_id + 1;
                    if (ctx->watcher_heads) ctx->watcher_heads[a_id] = EXPR_NULL;
                    then_ok = 1;
                }
                if (cond_ok && !else_ok && _is_const(sp, ite->else_e, &else_cv) &&
                    else_cv >= 0 && else_cv <= INT32_MAX &&
                    dvs_ctx_room(ctx, 1)) {
                    b_id = ctx->n_vars;
                    _init_tier0(&ctx->vars[b_id], 32, 0, else_cv, else_cv);
                    ctx->n_vars = b_id + 1;
                    if (ctx->watcher_heads) ctx->watcher_heads[b_id] = EXPR_NULL;
                    else_ok = 1;
                }

                if (cond_ok && then_ok && else_ok) {
                    prop_add_ite_value_64(ctx, r_id, cond_id, a_id, b_id, 0);
                    _rel_note_eq(ctx, cond_id, 0, r_id, a_id);
                    _rel_note_eq(ctx, cond_id, 1, r_id, b_id);
                    return 1;
                }

                /* Fallback: handle ITE with comparison cond or nested ITE
                 * branches by recursively materialising the ITE chain. */
                {
                    uint32_t val_w = _def_width(ctx, sp, r_id, ite_side);
                    uint32_t ite_var = val_w > 64 ? EXPR_NULL
                                     : _value_to_var(ctx, sp, ite_side, val_w);
                    if (ite_var != EXPR_NULL) {
                        int wide = _var_needs_wide(ctx, r_id) ||
                                   _var_needs_wide(ctx, ite_var);
                        if (wide) prop_add_bounds_eq_64(ctx, r_id, ite_var, 0);
                        else      prop_add_bounds_eq_32(ctx, r_id, ite_var, 0);
                        return 1;
                    }
                }
            }
        }
    }

    /* ---- EXPR_ARRAY_SELECT: result = base[index] ---- */
    if (k == EXPR_ARRAY_SELECT) {
        ExprArraySelect *as = (ExprArraySelect *)dvs_pool_ptr(&sp->pool, root);
        uint32_t r_id, idx_id;
        if (!_is_var(sp, as->result, &r_id)) return 0;
        if (!_is_var(sp, as->index, &idx_id)) return 0;
        r_id   = _resolve(ctx, r_id);
        idx_id = _resolve(ctx, idx_id);
        uint32_t base = as->base_var_id;
        uint32_t n = as->n_elems;

        /* An empty array has no index in range, so the select is false,
         * as an out-of-range index is below (and in BV-SAT and the
         * SMT-LIB2 emitter). */
        if (n == 0) return -1;
        /* Every element pinned: a constant table, one reach, any size. */
        if (_select_table(ctx, r_id, idx_id, base, n)) return 1;
        /* Flat guard-reified select is O(n) propagators. Benchmarking showed it
         * wins over the vsc-layer ITE chain only up to ~64 elements and degrades
         * past ~96 (2n guard propagators fire poorly at scale), so the vsc layer
         * only routes n<=64 here; keep the cap aligned. */
        if (n > 64) return 0;

        /* Tighten index to [0, n-1] */
        if (ctx_tighten_lb64(ctx, idx_id, 0) == PROP_CONFLICT) return -1;
        if (ctx_tighten_ub64(ctx, idx_id, (int64_t)(n - 1)) == PROP_CONFLICT) return -1;

        /* For each element i, create: guard_i ↔ (idx == i), then
         * guard_i → (result == base[i]).
         * Uses ReificationEq for the guard link and bounds_eq for the
         * conditional equality. */
        for (uint32_t i = 0; i < n; i++) {
            if (base + i >= ctx->n_vars_capacity) return 0;
            /* An element merged by `x == y` lives on as the kept var. */
            uint32_t elem_id = _resolve(ctx, base + i);

            /* Create guard variable [0,1] */
            if (!dvs_ctx_room(ctx, 1)) return 0;
            uint32_t gid = ctx->n_vars;
            Variable *gv = &ctx->vars[gid];
            _init_tier0(gv, 1, 0, 0, 1);
            ctx->n_vars = gid + 1;
            if (ctx->watcher_heads) ctx->watcher_heads[gid] = EXPR_NULL;
            if (gid < 64) ctx->unassigned_mask |= (1ULL << gid);

            /* Create const-var for index value i */
            if (!dvs_ctx_room(ctx, 1)) return 0;
            uint32_t cv_id = ctx->n_vars;
            Variable *cvv = &ctx->vars[cv_id];
            _init_tier0(cvv, 32, 0, (int64_t)i, (int64_t)i);
            ctx->n_vars = cv_id + 1;
            if (ctx->watcher_heads) ctx->watcher_heads[cv_id] = EXPR_NULL;

            /* guard ↔ (idx == i) */
            prop_add_reification_eq_32(ctx, gid, idx_id, cv_id, 0);

            /* guard → (result == base[i]): guard-gated EQ propagator.
             * Width-aware like every other EQ site: unlike the reification
             * adder, prop_add_bounds_eq_32 does not promote itself, and on a
             * tier-1 var (any unsigned 32-bit or 33..64-bit field) it reads
             * the unused tier-0 lo/hi slots, so r was never tied to base[i]
             * (wrong models). */
            uint32_t props_before = ctx->n_props;
            if (_var_needs_wide(ctx, r_id) || _var_needs_wide(ctx, elem_id))
                prop_add_bounds_eq_64(ctx, r_id, elem_id, 0);
            else
                prop_add_bounds_eq_32(ctx, r_id, elem_id, 0);
            _rel_note_eq(ctx, gid, 0, r_id, elem_id);
            /* Gate the EQ propagator with the guard */
            for (uint32_t pi = props_before; pi < ctx->n_props; pi++) {
                if (ctx->prop_guard_vars && pi < ctx->n_prop_refs_capacity) {
                    ctx->prop_guard_vars[pi] = gid;
                    if (pi < ctx->guard_ix_nprops) ctx->guard_ix_dirty = 1;
                }
            }
        }
        return 1;
    }

    /* ---- EXPR_REACH: a walk over a labelled graph, natively (dvs_reach.c).
     * Gated (soft, ite branch) in _compile_gated_constraint. */
    if (k == EXPR_REACH)
        return _compile_reach(ctx, sp, root, EXPR_NULL);

    /* ---- EXPR_SUM: result == sum of var_ids[] ---- */
    if (k == EXPR_SUM) {
        ExprSum *es = (ExprSum *)dvs_pool_ptr(&sp->pool, root);
        uint32_t r_id = EXPR_NULL;
        int64_t rc = 0;
        int const_result = _is_const(sp, es->result, &rc);
        if (const_result) {
            /* An unsigned negative is a pattern >= 2^63: no int64 value. */
            if (rc < 0 && !((ExprConst *)dvs_pool_ptr(&sp->pool, es->result))->is_signed)
                return 0;
            if (es->n_vars == 0) return rc == 0 ? 1 : -1;
        } else {
            if (!_is_var(sp, es->result, &r_id)) return 0;
            r_id = _resolve(ctx, r_id);
        }

        dvs_expr_t *sum_refs = (dvs_expr_t *)(es + 1);
        uint32_t ns = es->n_vars;
        /* Any summand count: a large sum's ids go in a heap buffer. */
        uint32_t local_ids[64];
        uint32_t *summand_ids = local_ids;
        if (ns > 64u) {
            summand_ids = (uint32_t *)DVS_ALLOC(ctx->alloc, (size_t)ns * sizeof *summand_ids);
            if (!summand_ids) return 0;
        }

        uint32_t ref = EXPR_NULL;
        uint32_t i = 0;
        for (; i < ns; i++) {
            if (!_is_var(sp, sum_refs[i], &summand_ids[i])) break;
            summand_ids[i] = _resolve(ctx, summand_ids[i]);
        }
        if (i == ns && const_result)
            r_id = _sum_const_var(ctx, ns, summand_ids, rc);
        if (i == ns && r_id != EXPR_NULL)
            ref = prop_add_sum_eq_32(ctx, r_id, ns, summand_ids, 0);
        if (summand_ids != local_ids)
            DVS_RELEASE(ctx->alloc, summand_ids, (size_t)ns * sizeof *summand_ids);
        return (ref != EXPR_NULL) ? 1 : 0;
    }

    /* ---- EXPR_COUNTONES: result == popcount(operand) ---- */
    if (k == EXPR_COUNTONES) {
        ExprCountones *ec = (ExprCountones *)dvs_pool_ptr(&sp->pool, root);
        uint32_t r_id, x_id;
        int64_t rc;
        if (!_is_var(sp, ec->operand, &x_id)) return 0;
        x_id = _resolve(ctx, x_id);
        /* A constant count (`countones(k, x)`): a one-value variable, so x
         * is still drawn by its popcount (_pd_draw_pc). */
        if (_is_const(sp, ec->result, &rc)) {
            if (rc < 0 || rc > 64) return -1;
            r_id = _adjacent_const_var(ctx, x_id, rc, 0);
            if (r_id == EXPR_NULL) return 0;
        } else {
            if (!_is_var(sp, ec->result, &r_id)) return 0;
            r_id = _resolve(ctx, r_id);
        }
        uint32_t ref = prop_add_countones_32(ctx, r_id, x_id, 0);
        return (ref != EXPR_NULL) ? 1 : 0;
    }

    /* ---- EXPR_CLOG2: result == ceil(log2(operand)) ---- */
    if (k == EXPR_CLOG2) {
        ExprClog2 *ec = (ExprClog2 *)dvs_pool_ptr(&sp->pool, root);
        uint32_t r_id, x_id;
        if (!_is_var(sp, ec->result, &r_id)) return 0;
        if (!_is_var(sp, ec->operand, &x_id)) return 0;
        r_id = _resolve(ctx, r_id);
        x_id = _resolve(ctx, x_id);
        uint32_t ref = prop_add_clog2_32(ctx, r_id, x_id, 0);
        return (ref != EXPR_NULL) ? 1 : 0;
    }

    /* ---- EXPR_IN_SET: value in {elem0, elem1, ...} ---- */
    if (k == EXPR_IN_SET) {
        ExprInSet *eis = (ExprInSet *)dvs_pool_ptr(&sp->pool, root);
        dvs_expr_t *elem_refs = (dvs_expr_t *)(eis + 1);
        uint32_t ne = eis->n_elems;
        if (ne == 0) return -1;  /* empty set -> UNSAT */
        /* A non-constant element (`x inside {y, 5}`) or value: reify below. */
        for (uint32_t i = 0; i < ne; i++)
            if (!_is_const(sp, elem_refs[i], &(int64_t){0})) goto reify_root;
        uint32_t vid;
        if (!_is_var(sp, eis->value, &vid)) goto reify_root;
        vid = _resolve(ctx, vid);

        /* Extract constant values from the element ExprRefs */
        int32_t *vals = (int32_t *)__builtin_alloca(ne * sizeof(int32_t));
        int64_t *vals64 = (int64_t *)__builtin_alloca(ne * sizeof(int64_t));
        int fits32 = 1;
        for (uint32_t i = 0; i < ne; i++) {
            int64_t cv;
            if (!_is_const(sp, elem_refs[i], &cv)) return 0;
            vals64[i] = cv;
            if (cv < INT32_MIN || cv > INT32_MAX) fits32 = 0;
            vals[i] = (int32_t)cv;
        }

        /* The 32-bit propagator reads the inline bounds, which only a tier-0
         * variable keeps: an unsigned 32-bit or wider one stores 64-bit bounds,
         * and the 32-bit template then saw [0,0] and never rejected a value
         * outside the set. Choose by the variable's storage, not the values. */
        if (!VAR_IS_TIER0(ctx->vars[vid].flags)) fits32 = 0;
        uint32_t ref = fits32 ? prop_add_in_set_32(ctx, vid, ne, vals, 0)
                              : prop_add_in_set_64(ctx, vid, ne, vals64, 0);
        return (ref != EXPR_NULL) ? 1 : 0;
    }

    /* ---- EXPR_IN_RANGES: value in [lo0,hi0] U ... U [lo{n-1},hi{n-1}] ---- */
    if (k == EXPR_IN_RANGES) {
        ExprInRanges *eir = (ExprInRanges *)dvs_pool_ptr(&sp->pool, root);
        uint32_t nr = eir->n_ranges;
        if (nr == 0) return -1;  /* empty union -> UNSAT */

        dvs_expr_t *lo_refs = (dvs_expr_t *)(eir + 1);
        dvs_expr_t *hi_refs = lo_refs + nr;
        int64_t *los = (int64_t *)__builtin_alloca(nr * sizeof(int64_t));
        int64_t *his = (int64_t *)__builtin_alloca(nr * sizeof(int64_t));
        for (uint32_t i = 0; i < nr; i++) {
            /* A non-constant bound (`x in [y:20]`): reify below. */
            if (!_is_const(sp, lo_refs[i], &los[i])) goto reify_root;
            if (!_is_const(sp, hi_refs[i], &his[i])) goto reify_root;
        }
        uint32_t vid;
        if (!_is_var(sp, eir->value, &vid)) goto reify_root;
        vid = _resolve(ctx, vid);

        /* A single range degenerates to plain bound tightening (and lets the
         * value picker use the contiguous interval directly). */
        if (nr == 1) {
            if (ctx_tighten_lb64(ctx, vid, los[0]) == PROP_CONFLICT) return -1;
            if (ctx_tighten_ub64(ctx, vid, his[0]) == PROP_CONFLICT) return -1;
            return 1;
        }
        uint32_t ref = prop_add_in_ranges_64(ctx, vid, nr, los, his, 0);
        return (ref != EXPR_NULL) ? 1 : 0;
    }

    /* ---- EXPR_IN_RANGE: value in [lo, hi] ---- */
    if (k == EXPR_IN_RANGE) {
        ExprInRange *eir = (ExprInRange *)dvs_pool_ptr(&sp->pool, root);
        uint32_t vid;
        int64_t lo_val, hi_val;
        /* A non-constant bound or value (`x in [y:20]`): reify below. */
        if (!_is_var(sp, eir->value, &vid)) goto reify_root;
        vid = _resolve(ctx, vid);
        if (!_is_const(sp, eir->lo, &lo_val)) goto reify_root;
        if (!_is_const(sp, eir->hi, &hi_val)) goto reify_root;

        /* Compile-time bound tightening */
        if (ctx_tighten_lb64(ctx, vid, lo_val) == PROP_CONFLICT) return -1;
        if (ctx_tighten_ub64(ctx, vid, hi_val) == PROP_CONFLICT) return -1;
        return 1;
    }

    /* ---- EXPR_UNARY at constraint root ---- */
    if (k == EXPR_UNARY) {
        ExprUnary *eu = (ExprUnary *)dvs_pool_ptr(&sp->pool, root);

        /* Pattern: UNARY as a boolean constraint (e.g. !expr).
         * DVS_UN_NOT(expr): compile expr, then negate by adding != 0.
         * For now, handle DVS_UN_NOT of a comparison: !cmp -> negate the cmp. */
        if (eu->op == DVS_UN_NOT) {
            /* Check if operand is a binary comparison */
            if (eu->operand != EXPR_NULL) {
                ExprKind ok2 = *(ExprKind *)dvs_pool_ptr(&sp->pool, eu->operand);
                if (ok2 == EXPR_BINARY) {
                    ExprBinary *inner = (ExprBinary *)dvs_pool_ptr(&sp->pool, eu->operand);
                    /* Negate the comparison operator */
                    dvs_binop_t negated;
                    switch (inner->op) {
                    case DVS_BIN_EQ:  negated = DVS_BIN_NEQ; break;
                    case DVS_BIN_NEQ: negated = DVS_BIN_EQ;  break;
                    case DVS_BIN_LT:  negated = DVS_BIN_GTE; break;
                    case DVS_BIN_LTE: negated = DVS_BIN_GT;  break;
                    case DVS_BIN_GT:  negated = DVS_BIN_LTE; break;
                    case DVS_BIN_GTE: negated = DVS_BIN_LT;  break;
                    default:      return 0;  /* can't negate non-comparison */
                    }
                    /* Build a synthetic ExprBinary with the negated op.
                     * We can reuse the lhs/rhs from inner since they
                     * point into the sp pool which is read-only here.
                     * Create a temporary ExprBinary on the stack. */
                    /* We can't call _compile_constraint with a stack-local
                     * dvs_expr_t, so handle var-const, var-var, and const-const
                     * directly with the negated operator. */
                    uint32_t lid, rid2;
                    int64_t cv, lc2, rc2;

                    /* Constant folding: CONST negated_op CONST */
                    if (_is_const(sp, inner->lhs, &lc2) && _is_const(sp, inner->rhs, &rc2)) {
                        int truth;
                        /* As in the CONST op CONST fold: two sized unsigned
                         * constants order as unsigned (a 64-bit pattern may be
                         * >= 2^63). */
                        const ExprConst *lce = (const ExprConst *)dvs_pool_ptr(&sp->pool, inner->lhs);
                        const ExprConst *rce = (const ExprConst *)dvs_pool_ptr(&sp->pool, inner->rhs);
                        int uns = lce->width && !lce->is_signed && rce->width && !rce->is_signed;
                        uint64_t ul = (uint64_t)lc2, ur = (uint64_t)rc2;
                        switch (negated) {
                        case DVS_BIN_EQ:  truth = (lc2 == rc2); break;
                        case DVS_BIN_NEQ: truth = (lc2 != rc2); break;
                        case DVS_BIN_LT:  truth = uns ? (ul <  ur) : (lc2 <  rc2); break;
                        case DVS_BIN_LTE: truth = uns ? (ul <= ur) : (lc2 <= rc2); break;
                        case DVS_BIN_GT:  truth = uns ? (ul >  ur) : (lc2 >  rc2); break;
                        case DVS_BIN_GTE: truth = uns ? (ul >= ur) : (lc2 >= rc2); break;
                        default:      truth = 1;             break;
                        }
                        return truth ? 1 : -1;
                    }
                    if (_is_var(sp, inner->lhs, &lid) && _is_var(sp, inner->rhs, &rid2)) {
                        lid = _resolve(ctx, lid);
                        rid2 = _resolve(ctx, rid2);
                        /* Same-var special cases */
                        if (lid == rid2) {
                            if (negated == DVS_BIN_EQ)  return 1;   /* v == v: tautology */
                            if (negated == DVS_BIN_NEQ) return -1;  /* v != v: UNSAT */
                        }
                        /* Select 32- vs 64-bit propagators by width. Installing a
                         * 32-bit propagator on a wide (64-bit / tier-1-promoted)
                         * var truncates its bounds and never reaches fixpoint ->
                         * dvs_solver_propagate spins forever. Mirror the width-aware
                         * dispatch used for the non-negated comparison site. */
                        int neg_wide = _var_needs_wide(ctx, lid) || _var_needs_wide(ctx, rid2);
                        uint32_t neg_w = neg_wide ? 64
                            : (ctx->vars[lid].width > ctx->vars[rid2].width
                               ? ctx->vars[lid].width : ctx->vars[rid2].width);
                        if (neg_w <= 32) {
                            switch (negated) {
                            case DVS_BIN_LTE: prop_add_bounds_le_32(ctx, lid, rid2, 0); return 1;
                            case DVS_BIN_LT:  prop_add_bounds_lt_32(ctx, lid, rid2, 0); return 1;
                            case DVS_BIN_EQ:  prop_add_bounds_eq_32(ctx, lid, rid2, 0); return 1;
                            case DVS_BIN_NEQ: prop_add_bounds_ne_32(ctx, lid, rid2, 0); return 1;
                            case DVS_BIN_GT:  prop_add_bounds_lt_32(ctx, rid2, lid, 0); return 1;
                            case DVS_BIN_GTE: prop_add_bounds_le_32(ctx, rid2, lid, 0); return 1;
                            default: break;
                            }
                        } else {
                            switch (negated) {
                            case DVS_BIN_LTE: prop_add_bounds_le_64(ctx, lid, rid2, 0); return 1;
                            case DVS_BIN_LT:  prop_add_bounds_lt_64(ctx, lid, rid2, 0); return 1;
                            case DVS_BIN_EQ:  prop_add_bounds_eq_64(ctx, lid, rid2, 0); return 1;
                            case DVS_BIN_NEQ: prop_add_bounds_ne_64(ctx, lid, rid2, 0); return 1;
                            case DVS_BIN_GT:  prop_add_bounds_lt_64(ctx, rid2, lid, 0); return 1;
                            case DVS_BIN_GTE: prop_add_bounds_le_64(ctx, rid2, lid, 0); return 1;
                            default: break;
                            }
                        }
                    }
                    /* var NEQ const: create const-var + NE propagator.
                     * Width-aware: a wide (64-bit / tier-1-promoted) var — e.g.
                     * a materialised 64-bit concat aux — must use the 64-bit
                     * const var + ne_64. Installing the 32-bit const var + ne_32
                     * on a wide var truncates the bounds and yields a spurious
                     * `unsat` (same width-blindness class as the negated two-var
                     * site / B9). */
                    if (negated == DVS_BIN_NEQ) {
                        int is_vc = _is_var(sp, inner->lhs, &lid) && _is_const(sp, inner->rhs, &cv);
                        int is_cv = !is_vc && _is_const(sp, inner->lhs, &cv) && _is_var(sp, inner->rhs, &lid);
                        if ((is_vc || is_cv) && dvs_ctx_room(ctx, 1)) {
                            lid = _resolve(ctx, lid);
                            int nc_wide = _var_needs_wide(ctx, lid)
                                          || ctx->vars[lid].width > 32;
                            uint32_t cv_id = ctx->n_vars;
                            if (_init_aux_tiered(ctx, &ctx->vars[cv_id],
                                                 nc_wide ? 64 : 32, 0, cv, cv) != 0)
                                return 0;   /* B24: leave uncompiled */
                            ctx->n_vars = cv_id + 1;
                            if (ctx->watcher_heads) ctx->watcher_heads[cv_id] = EXPR_NULL;
                            if (nc_wide)
                                prop_add_bounds_ne_64(ctx, lid, cv_id, 0);
                            else
                                prop_add_bounds_ne_32(ctx, lid, cv_id, 0);
                            return 1;
                        }
                    }
                    /* var EQ/cmp const: delegate to _compile_var_const_cmp */
                    if (_is_var(sp, inner->lhs, &lid) && _is_const(sp, inner->rhs, &cv)) {
                        lid = _resolve(ctx, lid);
                        int r = _compile_var_const_cmp(ctx, negated, lid, cv, 0);
                        if (r != 0) return r;
                    }
                    if (_is_const(sp, inner->lhs, &cv) && _is_var(sp, inner->rhs, &lid)) {
                        lid = _resolve(ctx, lid);
                        int r = _compile_var_const_cmp(ctx, negated, lid, cv, 1);
                        if (r != 0) return r;
                    }
                    /* NOT(EQ(ITE_chain, var)) or NOT(EQ(var, ITE_chain)):
                     * materialize the ITE into an aux var and add a NE constraint. */
                    if (negated == DVS_BIN_NEQ) {
                        ExprKind lk3 = *(ExprKind *)dvs_pool_ptr(&sp->pool, inner->lhs);
                        ExprKind rk3 = *(ExprKind *)dvs_pool_ptr(&sp->pool, inner->rhs);
                        dvs_expr_t ite_s = EXPR_NULL; uint32_t v_id;
                        if (lk3 == EXPR_ITE && _is_var(sp, inner->rhs, &v_id))
                            ite_s = inner->lhs;
                        else if (rk3 == EXPR_ITE && _is_var(sp, inner->lhs, &v_id))
                            ite_s = inner->rhs;
                        if (ite_s != EXPR_NULL) {
                            v_id = _resolve(ctx, v_id);
                            uint32_t val_w = _def_width(ctx, sp, v_id, ite_s);
                            uint32_t ite_var = val_w > 64 ? EXPR_NULL
                                             : _value_to_var(ctx, sp, ite_s, val_w);
                            if (ite_var != EXPR_NULL) {
                                if (val_w > 32 || _var_needs_wide(ctx, v_id)
                                        || _var_needs_wide(ctx, ite_var))
                                    prop_add_bounds_ne_64(ctx, v_id, ite_var, 0);
                                else
                                    prop_add_bounds_ne_32(ctx, v_id, ite_var, 0);
                                return 1;
                            }
                        }
                    }
                }
            }
        }
    }

    /* ---- Generic comparison: materialise both sides, compare var-var ---- *
     *
     * The last resort for a comparison whose operands none of the specialised
     * shapes above recognised: `x < a + 1`, `j + 1 == k + 2`, arithmetic on
     * both sides at any depth. It is reachable for arbitrary shapes only
     * because _value_to_var has an EXPR_BINARY arm (R1); before that, every
     * such constraint fell through to "uncompiled" and, on the DPI path, was
     * silently dropped.
     *
     * Deliberately LAST. Every handler above encodes a shape it recognises
     * more tightly than a pair of aux vars and a bounds propagator can -- the
     * zero-extend handler, for instance, tightens both operands to the source
     * width at compile time. Running this first would compile those correctly
     * but far more weakly, which shows up as lost propagation rather than a
     * wrong answer, and so would not be caught by a solve-level test. */
    if (k == EXPR_BINARY) {
        ExprBinary *e_gc = (ExprBinary *)dvs_pool_ptr(&sp->pool, root);
        switch (e_gc->op) {
        case DVS_BIN_EQ: case DVS_BIN_NEQ: case DVS_BIN_LT:
        case DVS_BIN_LTE: case DVS_BIN_GT: case DVS_BIN_GTE: {
            uint32_t lw = _expr_width(ctx, sp, e_gc->lhs, 0);
            uint32_t rw = _expr_width(ctx, sp, e_gc->rhs, 0);
            uint32_t w = lw > rw ? lw : rw;
            if (w == 0) w = 32;
            if (w > 64) break;   /* tier-2: decline rather than mis-encode */
            /* A constant side is materialised against the OTHER side's
             * signedness (see _const_to_var_like). */
            ExprKind lk_gc = *(ExprKind *)dvs_pool_ptr(&sp->pool, e_gc->lhs);
            ExprKind rk_gc = *(ExprKind *)dvs_pool_ptr(&sp->pool, e_gc->rhs);
            uint32_t lv = EXPR_NULL, rv = EXPR_NULL;
            if (lk_gc == EXPR_CONST && rk_gc != EXPR_CONST) {
                rv = _value_to_var(ctx, sp, e_gc->rhs, w);
                if (rv == EXPR_NULL) break;
                lv = _const_to_var_like(ctx, sp, e_gc->lhs, w, rv, 1);
                if (lv == EXPR_NULL) break;
            } else if (rk_gc == EXPR_CONST && lk_gc != EXPR_CONST) {
                lv = _value_to_var(ctx, sp, e_gc->lhs, w);
                if (lv == EXPR_NULL) break;
                rv = _const_to_var_like(ctx, sp, e_gc->rhs, w, lv, 1);
                if (rv == EXPR_NULL) break;
            } else {
                lv = _value_to_var(ctx, sp, e_gc->lhs, w);
                if (lv == EXPR_NULL) break;
                rv = _value_to_var(ctx, sp, e_gc->rhs, w);
                if (rv == EXPR_NULL) break;
            }
            int wide = _var_needs_wide(ctx, lv) || _var_needs_wide(ctx, rv);
            if (!wide && w <= 32) {
                switch (e_gc->op) {
                case DVS_BIN_LTE: prop_add_bounds_le_32(ctx, lv, rv, 0); return 1;
                case DVS_BIN_LT:  prop_add_bounds_lt_32(ctx, lv, rv, 0); return 1;
                case DVS_BIN_EQ:  prop_add_bounds_eq_32(ctx, lv, rv, 0); return 1;
                case DVS_BIN_NEQ: prop_add_bounds_ne_32(ctx, lv, rv, 0); return 1;
                case DVS_BIN_GT:  prop_add_bounds_lt_32(ctx, rv, lv, 0); return 1;
                case DVS_BIN_GTE: prop_add_bounds_le_32(ctx, rv, lv, 0); return 1;
                default: break;
                }
            } else {
                switch (e_gc->op) {
                case DVS_BIN_LTE: prop_add_bounds_le_64(ctx, lv, rv, 0); return 1;
                case DVS_BIN_LT:  prop_add_bounds_lt_64(ctx, lv, rv, 0); return 1;
                case DVS_BIN_EQ:  prop_add_bounds_eq_64(ctx, lv, rv, 0); return 1;
                case DVS_BIN_NEQ: prop_add_bounds_ne_64(ctx, lv, rv, 0); return 1;
                case DVS_BIN_GT:  prop_add_bounds_lt_64(ctx, rv, lv, 0); return 1;
                case DVS_BIN_GTE: prop_add_bounds_le_64(ctx, rv, lv, 0); return 1;
                default: break;
                }
            }
            break;
        }
        default: break;
        }
    }

    /* ---- Last resort: reify the whole root and pin the guard true ---- *
     *
     * Whatever the root is, if _bool_to_var can turn it into a 0/1 guard then
     * asserting the constraint is asserting that guard. This is what makes a
     * NEGATED membership (`!(x in [a..b])`) compile: the DVS_UN_NOT handler above
     * only knows how to flip a comparison operator, so it declines anything
     * else, and `not` of a range had no other route.
     *
     * Like the generic comparison above, this must stay last -- every handler
     * before it either encodes its shape more tightly or, for the ones that
     * return 0, has already decided the shape is better left to the complete
     * engine. The membership handlers jump here for a value, element or bound
     * that is not a plain variable or constant: _bool_to_var lowers the
     * membership to reified comparisons. */
reify_root:
    {
        uint32_t g = _bool_to_var(ctx, sp, root);
        if (g != EXPR_NULL) {
            if (ctx_tighten_lb64(ctx, g, 1) == PROP_CONFLICT) return -1;
            return 1;
        }
    }

    /* Unhandled expression type */
    return 0;
}

/* Recursively collect DVS_BIN_EQ(var,var) pairs from a constraint tree
 * (including those nested inside DVS_BIN_AND) into the alias table.
 * This lets the compile-time UNSAT check detect contradictions like
 * eq(x,y) + ne(x,y) via alias resolution before search. */
static void _collect_eq_aliases(const dvs_ctx_t *ctx, uint32_t *alias,
                                dvs_problem_t *sp, dvs_expr_t ref) {
    /* The aliases are an optimisation: past the stack, collect no more. */
    if (ref == EXPR_NULL
        || dvs_stack_low((dvs_stack_guard_t *)&ctx->stack_guard)) return;
    ExprKind k = *(ExprKind *)dvs_pool_ptr(&sp->pool, ref);
    if (k != EXPR_BINARY) return;
    ExprBinary *e = (ExprBinary *)dvs_pool_ptr(&sp->pool, ref);
    if (e->op == DVS_BIN_AND) {
        _collect_eq_aliases(ctx, alias, sp, e->lhs);
        _collect_eq_aliases(ctx, alias, sp, e->rhs);
    } else if (e->op == DVS_BIN_EQ) {
        uint32_t lid, rid;
        /* `x == y` makes x and y the same VALUE only when they read their
         * bits the same way; across signedness SV compares a reinterpreted
         * value (and elaboration wraps one side in a cast anyway). */
        if (_is_var(sp, e->lhs, &lid) && _is_var(sp, e->rhs, &rid) &&
            lid < ctx->n_vars && rid < ctx->n_vars &&
            (ctx->vars[lid].flags & VAR_SIGNED) == (ctx->vars[rid].flags & VAR_SIGNED) &&
            /* The domain merge below is 64-bit: no wide intersection yet. */
            !VAR_IS_TIER2(ctx->vars[lid].flags) && !VAR_IS_TIER2(ctx->vars[rid].flags) &&
            /* A split var's slot is only its limb 0 (item B2). */
            !_wide_split_of(ctx, lid) && !_wide_split_of(ctx, rid))
            _alias_union(alias, lid, rid);
    }
}

/* ------------------------------------------------------------------ */
/* Duplicate definitions                                               */
/* ------------------------------------------------------------------ */
/*
 * Two variables defined by the same expression, `v == E` and `w == E`, are
 * equal. A front-end that lifts every operand into a variable writes one
 * definition per mention: pyvsc's `abs(x)` names x three times (condition and
 * both arms), so `b & 127` had three variables, the search could give them
 * three different values, and only pinning b showed the conflict (pyvsc F5).
 * Merged into one variable through the alias table, they cannot disagree.
 * Expressions are compared with their variables resolved through the table,
 * so merging `zext(s)`'s copies makes `zext(s) - (b & 127)`'s copies equal
 * too: the pass repeats until nothing merges. Only an unconditional top-level
 * `var == expr` (or inside a top-level &&) counts, and only between variables
 * of one width and signedness, so the merge never changes a value.
 */
#define CSE_MAX_DEPTH  32
#define CSE_MAX_PASSES 8

typedef struct { uint64_t h; uint32_t var; dvs_expr_t e; } CseDef;

static uint64_t _cse_mix(uint64_t h, uint64_t x) {
    h ^= x + 0x9E3779B97F4A7C15ULL + (h << 6) + (h >> 2);
    return h;
}

/* What the two walks below found for nodes with several operands: a hash per
 * node, or the pairs of nodes that are the same. Operands are shared, and
 * following every path takes time exponential in the depth. A failure is not
 * kept: it ends the walk. Small expressions never use the table: nodes above
 * CSE_MEMO_DEPTH are walked again. Without memory everything is. */
#define CSE_MEMO_DEPTH 4
typedef struct { uint64_t key, val; } CseEntry;
typedef struct { CseEntry *t; uint32_t n, cap; } CseMemo;

static uint32_t _cse_slot(const CseEntry *t, uint32_t cap, uint64_t key) {
    uint32_t i = (uint32_t)((key * 0x9E3779B97F4A7C15ULL) >> 32) & (cap - 1);
    while (t[i].key && t[i].key != key) i = (i + 1) & (cap - 1);
    return i;
}

static int _cse_known(const CseMemo *m, uint64_t key, int depth, uint64_t *val) {
    if (depth < CSE_MEMO_DEPTH || !m->cap) return 0;
    const CseEntry *e = &m->t[_cse_slot(m->t, m->cap, key)];
    if (!e->key) return 0;
    *val = e->val;
    return 1;
}

/* Returns val. */
static uint64_t _cse_keep(CseMemo *m, uint64_t key, int depth, uint64_t val) {
    if (depth < CSE_MEMO_DEPTH) return val;
    if (2 * (m->n + 1) > m->cap) {
        uint32_t cap = m->cap ? 2 * m->cap : 64;
        CseEntry *t = cap ? (CseEntry *)calloc(cap, sizeof *t) : NULL;
        if (!t) return val;
        for (uint32_t i = 0; i < m->cap; i++)
            if (m->t[i].key) t[_cse_slot(t, cap, m->t[i].key)] = m->t[i];
        free(m->t);
        m->t = t;
        m->cap = cap;
    }
    CseEntry *e = &m->t[_cse_slot(m->t, m->cap, key)];
    if (!e->key) m->n++;
    e->key = key;
    e->val = val;
    return val;
}

/* A structural hash of r, its variables resolved; 0 when r holds a node the
 * pass does not compare. */
static uint64_t _cse_hash(dvs_problem_t *sp, uint32_t *alias, uint32_t nv,
                          CseMemo *m, dvs_expr_t r, int depth) {
    if (r == EXPR_NULL || depth > CSE_MAX_DEPTH) return 0;
    ExprKind k = *(ExprKind *)dvs_pool_ptr(&sp->pool, r);
    uint64_t h = _cse_mix(0x5ca1ab1eULL, (uint64_t)k), a, b, c;
    switch (k) {
    case EXPR_CONST: {
        ExprConst *e = (ExprConst *)dvs_pool_ptr(&sp->pool, r);
        h = _cse_mix(h, (uint64_t)e->value);
        return _cse_mix(h, ((uint64_t)e->width << 8) | e->is_signed) | 1;
    }
    case EXPR_VAR: {
        uint32_t id = ((ExprVar *)dvs_pool_ptr(&sp->pool, r))->var_id;
        if (id >= nv) return 0;
        return _cse_mix(h, _alias_find(alias, id)) | 1;
    }
    case EXPR_BINARY: {
        ExprBinary e = *(ExprBinary *)dvs_pool_ptr(&sp->pool, r);
        if (_cse_known(m, r, depth, &h)) return h;
        if (!(a = _cse_hash(sp, alias, nv, m, e.lhs, depth + 1))) return 0;
        if (!(b = _cse_hash(sp, alias, nv, m, e.rhs, depth + 1))) return 0;
        return _cse_keep(m, r, depth, _cse_mix(_cse_mix(_cse_mix(h, (uint64_t)e.op), a), b) | 1);
    }
    case EXPR_UNARY: {
        ExprUnary e = *(ExprUnary *)dvs_pool_ptr(&sp->pool, r);
        if (!(a = _cse_hash(sp, alias, nv, m, e.operand, depth + 1))) return 0;
        return _cse_mix(_cse_mix(h, (uint64_t)e.op), a) | 1;
    }
    case EXPR_ITE: {
        ExprITE e = *(ExprITE *)dvs_pool_ptr(&sp->pool, r);
        if (_cse_known(m, r, depth, &h)) return h;
        if (!(a = _cse_hash(sp, alias, nv, m, e.cond, depth + 1))) return 0;
        if (!(b = _cse_hash(sp, alias, nv, m, e.then_e, depth + 1))) return 0;
        if (!(c = _cse_hash(sp, alias, nv, m, e.else_e, depth + 1))) return 0;
        return _cse_keep(m, r, depth, _cse_mix(_cse_mix(_cse_mix(h, a), b), c) | 1);
    }
    case EXPR_EXTEND: {
        ExprExtend e = *(ExprExtend *)dvs_pool_ptr(&sp->pool, r);
        if (!(a = _cse_hash(sp, alias, nv, m, e.operand, depth + 1))) return 0;
        h = _cse_mix(h, ((uint64_t)e.from_bits << 24) | ((uint64_t)e.to_bits << 8) | e.sign_extend);
        return _cse_mix(h, a) | 1;
    }
    case EXPR_SV_CAST: {
        ExprSvCast e = *(ExprSvCast *)dvs_pool_ptr(&sp->pool, r);
        if (!(a = _cse_hash(sp, alias, nv, m, e.operand, depth + 1))) return 0;
        h = _cse_mix(h, ((uint64_t)e.from_bits << 24) | ((uint64_t)e.to_bits << 8)
                        | ((uint64_t)e.dst_signed << 1) | e.sign_extend);
        return _cse_mix(h, a) | 1;
    }
    case EXPR_EXTRACT: {
        ExprExtract e = *(ExprExtract *)dvs_pool_ptr(&sp->pool, r);
        if (!(a = _cse_hash(sp, alias, nv, m, e.operand, depth + 1))) return 0;
        return _cse_mix(_cse_mix(h, ((uint64_t)e.hi_bit << 16) | e.lo_bit), a) | 1;
    }
    case EXPR_CONCAT: {
        ExprConcat e = *(ExprConcat *)dvs_pool_ptr(&sp->pool, r);
        if (_cse_known(m, r, depth, &h)) return h;
        if (!(a = _cse_hash(sp, alias, nv, m, e.hi, depth + 1))) return 0;
        if (!(b = _cse_hash(sp, alias, nv, m, e.lo, depth + 1))) return 0;
        return _cse_keep(m, r, depth, _cse_mix(_cse_mix(_cse_mix(h, e.lo_width), a), b) | 1);
    }
    default:
        return 0;
    }
}

/* Whether a and b are the same expression, their variables resolved. */
static int _cse_same(dvs_problem_t *sp, uint32_t *alias, uint32_t nv,
                     CseMemo *m, dvs_expr_t a, dvs_expr_t b, int depth) {
    if (a == b) return 1;
    if (a == EXPR_NULL || b == EXPR_NULL || depth > CSE_MAX_DEPTH) return 0;
    ExprKind k = *(ExprKind *)dvs_pool_ptr(&sp->pool, a);
    if (k != *(ExprKind *)dvs_pool_ptr(&sp->pool, b)) return 0;
    const uint64_t pair = ((uint64_t)a << 32) | b;
    uint64_t one;
#define SAME(x, y) _cse_same(sp, alias, nv, m, (x), (y), depth + 1)
    switch (k) {
    case EXPR_CONST: {
        ExprConst x = *(ExprConst *)dvs_pool_ptr(&sp->pool, a);
        ExprConst y = *(ExprConst *)dvs_pool_ptr(&sp->pool, b);
        return x.value == y.value && x.width == y.width && x.is_signed == y.is_signed;
    }
    case EXPR_VAR: {
        uint32_t x = ((ExprVar *)dvs_pool_ptr(&sp->pool, a))->var_id;
        uint32_t y = ((ExprVar *)dvs_pool_ptr(&sp->pool, b))->var_id;
        return x < nv && y < nv && _alias_find(alias, x) == _alias_find(alias, y);
    }
    case EXPR_BINARY: {
        ExprBinary x = *(ExprBinary *)dvs_pool_ptr(&sp->pool, a);
        ExprBinary y = *(ExprBinary *)dvs_pool_ptr(&sp->pool, b);
        if (x.op != y.op) return 0;
        if (_cse_known(m, pair, depth, &one)) return 1;
        return SAME(x.lhs, y.lhs) && SAME(x.rhs, y.rhs) && _cse_keep(m, pair, depth, 1);
    }
    case EXPR_UNARY: {
        ExprUnary x = *(ExprUnary *)dvs_pool_ptr(&sp->pool, a);
        ExprUnary y = *(ExprUnary *)dvs_pool_ptr(&sp->pool, b);
        return x.op == y.op && SAME(x.operand, y.operand);
    }
    case EXPR_ITE: {
        ExprITE x = *(ExprITE *)dvs_pool_ptr(&sp->pool, a);
        ExprITE y = *(ExprITE *)dvs_pool_ptr(&sp->pool, b);
        if (_cse_known(m, pair, depth, &one)) return 1;
        return SAME(x.cond, y.cond) && SAME(x.then_e, y.then_e) && SAME(x.else_e, y.else_e)
            && _cse_keep(m, pair, depth, 1);
    }
    case EXPR_EXTEND: {
        ExprExtend x = *(ExprExtend *)dvs_pool_ptr(&sp->pool, a);
        ExprExtend y = *(ExprExtend *)dvs_pool_ptr(&sp->pool, b);
        return x.sign_extend == y.sign_extend && x.from_bits == y.from_bits
            && x.to_bits == y.to_bits && SAME(x.operand, y.operand);
    }
    case EXPR_SV_CAST: {
        ExprSvCast x = *(ExprSvCast *)dvs_pool_ptr(&sp->pool, a);
        ExprSvCast y = *(ExprSvCast *)dvs_pool_ptr(&sp->pool, b);
        return x.sign_extend == y.sign_extend && x.dst_signed == y.dst_signed
            && x.from_bits == y.from_bits && x.to_bits == y.to_bits
            && SAME(x.operand, y.operand);
    }
    case EXPR_EXTRACT: {
        ExprExtract x = *(ExprExtract *)dvs_pool_ptr(&sp->pool, a);
        ExprExtract y = *(ExprExtract *)dvs_pool_ptr(&sp->pool, b);
        return x.hi_bit == y.hi_bit && x.lo_bit == y.lo_bit && SAME(x.operand, y.operand);
    }
    case EXPR_CONCAT: {
        ExprConcat x = *(ExprConcat *)dvs_pool_ptr(&sp->pool, a);
        ExprConcat y = *(ExprConcat *)dvs_pool_ptr(&sp->pool, b);
        if (x.lo_width != y.lo_width) return 0;
        if (_cse_known(m, pair, depth, &one)) return 1;
        return SAME(x.hi, y.hi) && SAME(x.lo, y.lo) && _cse_keep(m, pair, depth, 1);
    }
    default:
        return 0;
    }
#undef SAME
}

/* The `var == expr` definitions under r (r, or the conjuncts of a top-level
 * &&): appended to *defs. Returns -1 when memory runs out. */
static int _cse_collect(const dvs_ctx_t *ctx, dvs_problem_t *sp, dvs_expr_t r,
                        CseDef **defs, uint32_t *n, uint32_t *cap, int depth) {
    if (r == EXPR_NULL || depth > CSE_MAX_DEPTH) return 0;
    ExprKind k = *(ExprKind *)dvs_pool_ptr(&sp->pool, r);
    if (k != EXPR_BINARY) return 0;
    ExprBinary e = *(ExprBinary *)dvs_pool_ptr(&sp->pool, r);
    if (e.op == DVS_BIN_AND) {
        if (_cse_collect(ctx, sp, e.lhs, defs, n, cap, depth + 1) < 0) return -1;
        return _cse_collect(ctx, sp, e.rhs, defs, n, cap, depth + 1);
    }
    if (e.op != DVS_BIN_EQ) return 0;
    uint32_t id, id2;
    int64_t cv;
    dvs_expr_t def;
    if (_is_var(sp, e.lhs, &id) && !_is_var(sp, e.rhs, &id2) && !_is_const(sp, e.rhs, &cv))
        def = e.rhs;
    else if (_is_var(sp, e.rhs, &id) && !_is_var(sp, e.lhs, &id2) && !_is_const(sp, e.lhs, &cv))
        def = e.lhs;
    else
        return 0;
    if (id >= ctx->n_vars) return 0;
    if (*n == *cap) {
        uint32_t nc = *cap ? 2 * *cap : 64;
        CseDef *d = (CseDef *)realloc(*defs, nc * sizeof(CseDef));
        if (!d) return -1;
        *defs = d; *cap = nc;
    }
    (*defs)[(*n)++] = (CseDef){ 0, id, def };
    return 0;
}

static int _cse_cmp(const void *a, const void *b) {
    uint64_t x = ((const CseDef *)a)->h, y = ((const CseDef *)b)->h;
    return x < y ? -1 : x > y;
}

/* Merge the variables of duplicate definitions (see above). Best effort: out
 * of memory, it merges what it has. */
static void _cse_definitions(dvs_ctx_t *ctx, dvs_problem_t *sp) {
    CseDef *defs = NULL;
    uint32_t n = 0, cap = 0;
    for (dvs_expr_t c = sp->constraints_head; c != EXPR_NULL; ) {
        ConstraintSpec *cs = (ConstraintSpec *)dvs_pool_ptr(&sp->pool, c);
        if (_cse_collect(ctx, sp, cs->root, &defs, &n, &cap, 0) < 0) break;
        c = cs->next;
    }
    uint32_t *alias = ctx->var_alias;
    CseMemo same = { NULL, 0, 0 };      /* stays true: variables only merge */
    for (int pass = 0; pass < CSE_MAX_PASSES && n > 1; pass++) {
        CseMemo hash = { NULL, 0, 0 };  /* of this pass's merges */
        for (uint32_t i = 0; i < n; i++)
            defs[i].h = _cse_hash(sp, alias, ctx->n_vars, &hash, defs[i].e, 0);
        free(hash.t);
        qsort(defs, n, sizeof(CseDef), _cse_cmp);
        int merged = 0;
        for (uint32_t i = 0; i < n; ) {
            uint32_t j = i + 1;
            while (j < n && defs[j].h == defs[i].h) j++;
            for (uint32_t a = i; a < j && defs[a].h; a++) {
                for (uint32_t b = a + 1; b < j; b++) {
                    uint32_t va = _alias_find(alias, defs[a].var);
                    uint32_t vb = _alias_find(alias, defs[b].var);
                    const Variable *x = &ctx->vars[va], *y = &ctx->vars[vb];
                    if (va == vb || x->width != y->width
                            || (x->flags & VAR_SIGNED) != (y->flags & VAR_SIGNED)
                            || VAR_IS_TIER2(x->flags)    /* 64-bit domain merge */
                            || _wide_split_of(ctx, va) || _wide_split_of(ctx, vb))
                        continue;
                    if (!_cse_same(sp, alias, ctx->n_vars, &same, defs[a].e, defs[b].e, 0))
                        continue;
                    _alias_union(alias, va, vb);
                    merged = 1;
                }
            }
            i = j;
        }
        if (!merged) break;
    }
    free(same.t);
    free(defs);
}

/* ------------------------------------------------------------------ */
/* dvs_solver_compile                                                      */
/* ------------------------------------------------------------------ */

static int _solver_compile_body(dvs_ctx_t *ctx, dvs_problem_t *sp);

/* Builder-API expressions follow SystemVerilog sizing and signedness rules
 * (dvs_sv.h). Every compile path below works on the ELABORATED problem, in
 * which those rules have been made explicit -- constants sized at the type
 * they are used at, value-changing conversions spelled out as EXPR_SV_CAST --
 * so no propagator has to infer a context. The copy (if one was needed) lives
 * only for the duration of the compile: nothing the context keeps points into
 * the problem pool. */
/* A problem that cannot be elaborated must be refused, not compiled as it
 * stands: un-elaborated, its expressions would be read under different sizing
 * rules from the ones they were written for, and an undeclared variable would
 * silently be a zero-initialised slot. */
static int _elab_error_code(int err) {
    switch (err) {
    case DVS_SV_ERR_NOMEM:       return DVS_COMPILE_NOMEM;
    case DVS_SV_ERR_UNKNOWN_VAR: return DVS_COMPILE_BAD_VAR;
    default:                     return DVS_COMPILE_UNSUPPORTED_WIDTH;
    }
}

/* DV_LOG: name each constraint the compile leaves uncompiled, one line each
 * (`cdcl-uncompiled: <expr>`). The search ignores such a constraint and the
 * model-validation net checks it afterwards. Like the SMT2 driver's
 * diagnostics, the line goes to stderr, or is appended to the file DV_LOG
 * names when its value contains '/' or '.'. */
static void _log_uncompiled(const dvs_ctx_t *ctx, const dvs_problem_t *sp,
                            dvs_expr_t root) {
    const char *log = getenv("DV_LOG");
    if (!log || !*log) return;
    char line[1024];
    dvs_expr_dump(ctx, sp, root, 0, line, sizeof line);
    FILE *f = (strchr(log, '/') || strchr(log, '.')) ? fopen(log, "a") : NULL;
    fprintf(f ? f : stderr, "cdcl-uncompiled: %s\n", line);
    if (f) fclose(f);
}

#ifdef DVS_STEP_CHECK
dvs_problem_t *dvs_sc_problem;   /* the step checker validates models against it */
int dvs_sc_uncompiled;           /* and needs to know if compile left some out */
#endif

/* Memory ran out part-way (the pool, a table, the prop-id space): a failed
 * allocation can leave a constraint unenforced or be read as a conflict, so
 * neither "compiled" nor "unsat" can be trusted. Report NOMEM instead. */
static int _nomem_check(const dvs_ctx_t *ctx, int rc) {
    if (ctx->pool.overflow && rc != DVS_COMPILE_UNSUPPORTED_WIDTH &&
        rc != DVS_COMPILE_BAD_VAR)
        return DVS_COMPILE_NOMEM;
    return rc;
}

static int _solver_compile(dvs_ctx_t *ctx, dvs_problem_t *sp) {
    if (sp && (sp->n_arrays || sp->n_foreachs)) return DVS_COMPILE_ARRAYS;
    if (sp && sp->n_dists && dvs_problem_check_dists(sp, NULL, 0))
        return DVS_COMPILE_DIST_RAND;
    if (ctx) ctx->problem_fp = sp ? dvs_problem_fingerprint(sp) : 0;
    if (ctx) ctx->wmemo_epoch++;
#ifdef DVS_STEP_CHECK
    /* The checker validates models against the problem after the call, and
     * a caller may free it then: keep a copy. */
    free(dvs_sc_problem);
    dvs_sc_problem = NULL;
    if (sp) {
        size_t n = sizeof(dvs_problem_t) + sp->pool.capacity;
        dvs_sc_problem = (dvs_problem_t *)malloc(n);
        if (dvs_sc_problem) memcpy(dvs_sc_problem, sp, n);
    }
#endif
    int err = 0;
    dvs_problem_t *esp = dvs_sv_elaborate(sp, NULL, NULL, &err);
    if (!err && esp == sp) esp = dvs_sv_lower_typed(sp, NULL, NULL, &err);
    if (err) return _elab_error_code(err);
    dvs_problem_t *msp = dvs_sv_rewrite_masks(esp, NULL, NULL);
    _node_forget(ctx);
    int rc = _nomem_check(ctx, _solver_compile_body(ctx, msp));
    _node_forget(ctx);
    /* What compile allocated is permanent: a restore never frees it. */
    ctx->pool_floor = dvs_spool_mark(&ctx->pool);
    dvs_sv_release(esp, msp);
    dvs_sv_release(sp, esp);
#ifdef DVS_STEP_CHECK
    dvs_sc_uncompiled = rc > 0;
#endif
    return rc;
}

int dvs_solver_compile(dvs_ctx_t *ctx, dvs_problem_t *sp) {
    /* The engine choice (dvs_engine.c) settles the result the caller and the
     * oracle see: OK when bit-blast takes what CDCL left incomplete. */
    if (!ctx || !ctx->oracle) return dvs_engine_compile(ctx, sp, _solver_compile(ctx, sp));
    double t0 = dvs_oracle_clock_ms();
    int rc = dvs_engine_compile(ctx, sp, _solver_compile(ctx, sp));
    dvs_oracle_on_compile(ctx, sp, rc, dvs_oracle_clock_ms() - t0);
    return rc;
}

/* ---- Static known bits (docs/structural_reasoning_design.md, Principle 1) --
 * Bits of an unsigned variable that a top-level constraint fixes: x[h:l] ==
 * c, x == c, and x == {pieces} with known pieces (a field split writes
 * `a[0] == 1` as a == {f1, f0}, f0 == 1, hence two passes). They hold in every
 * solution, so a propagator may use them with no literal in its explanation.
 * Only the initial compile records them: an incremental add may be retracted
 * (checkpoints, scopes), and so may anything read from current bounds (pins). */

/* Known bits of e at width *w: mask and value, or 0 when e's width is unknown
 * or above 64. */
static int _sk_expr(const dvs_ctx_t *ctx, dvs_problem_t *sp, dvs_expr_t e, uint32_t *w,
                    uint64_t *km, uint64_t *kv, int depth) {
    if (e == EXPR_NULL || depth > 32) return 0;
    const ExprKind *k = (const ExprKind *)dvs_pool_ptr(&sp->pool, e);
    switch (*k) {
    case EXPR_CONST: {
        const ExprConst *c = (const ExprConst *)k;
        if (c->width == 0 || c->width > 64) return 0;
        *w = c->width;
        *km = c->width == 64 ? ~(uint64_t)0 : (((uint64_t)1 << c->width) - 1);
        *kv = (uint64_t)c->value & *km;
        return 1;
    }
    case EXPR_VAR: {
        uint32_t id = ((const ExprVar *)k)->var_id;
        if (id < ctx->n_vars) id = _resolve(ctx, id);
        if (id >= ctx->n_vars || ctx->vars[id].width == 0 || ctx->vars[id].width > 64
                || (ctx->vars[id].flags & VAR_SIGNED))
            return 0;
        *w = ctx->vars[id].width;
        *km = id < ctx->sk_n ? ctx->sk_mask[id] : 0;
        *kv = id < ctx->sk_n ? ctx->sk_val[id] : 0;
        return 1;
    }
    case EXPR_CONCAT: {
        const ExprConcat *c = (const ExprConcat *)k;
        uint32_t hw, lw;
        uint64_t hm, hv, lm, lv;
        if (!_sk_expr(ctx, sp, c->hi, &hw, &hm, &hv, depth + 1)
                || !_sk_expr(ctx, sp, c->lo, &lw, &lm, &lv, depth + 1)
                || lw != c->lo_width || hw + lw > 64)
            return 0;
        *w = hw + lw;
        *km = lw == 64 ? lm : (hm << lw) | lm;
        *kv = lw == 64 ? lv : (hv << lw) | lv;
        return 1;
    }
    default:
        return 0;
    }
}

static void _sk_note(dvs_ctx_t *ctx, uint32_t id, uint64_t m, uint64_t v) {
    if (id < ctx->n_vars) id = _resolve(ctx, id);   /* x == y kept one var */
    if (id >= ctx->sk_n || m == 0) return;
    /* Two facts that disagree make the problem unsat; compile finds that, so
     * keep the first rather than record a contradiction. */
    uint64_t both = ctx->sk_mask[id] & m;
    if ((ctx->sk_val[id] & both) != (v & both)) return;
    ctx->sk_mask[id] |= m;
    ctx->sk_val[id] |= v & m;
}

static void _sk_root(dvs_ctx_t *ctx, dvs_problem_t *sp, dvs_expr_t r, int depth) {
    if (r == EXPR_NULL || depth > 64) return;
    const ExprBinary *b = (const ExprBinary *)dvs_pool_ptr(&sp->pool, r);
    if (b->kind != EXPR_BINARY) return;
    if (b->op == DVS_BIN_AND) {
        _sk_root(ctx, sp, b->lhs, depth + 1);
        _sk_root(ctx, sp, b->rhs, depth + 1);
        return;
    }
    if (b->op != DVS_BIN_EQ) return;
    for (int side = 0; side < 2; side++) {
        dvs_expr_t x = side ? b->rhs : b->lhs, y = side ? b->lhs : b->rhs;
        const ExprKind *xk = (const ExprKind *)dvs_pool_ptr(&sp->pool, x);
        uint32_t yw, xw;
        uint64_t ym, yv, xm, xv;
        if (!_sk_expr(ctx, sp, y, &yw, &ym, &yv, 0)) continue;
        if (*xk == EXPR_VAR) {
            uint32_t id = ((const ExprVar *)xk)->var_id;
            if (_sk_expr(ctx, sp, x, &xw, &xm, &xv, 0) && xw == yw)
                _sk_note(ctx, id, ym, yv);
        } else if (*xk == EXPR_EXTRACT) {
            const ExprExtract *ex = (const ExprExtract *)xk;
            const ExprKind *ok = (const ExprKind *)dvs_pool_ptr(&sp->pool, ex->operand);
            uint32_t n = ex->hi_bit - ex->lo_bit + 1;
            if (*ok != EXPR_VAR || ex->hi_bit < ex->lo_bit || n != yw
                    || !_sk_expr(ctx, sp, ex->operand, &xw, &xm, &xv, 0) || ex->hi_bit >= xw)
                continue;
            _sk_note(ctx, ((const ExprVar *)ok)->var_id, ym << ex->lo_bit, yv << ex->lo_bit);
        }
    }
}

static void _static_known_bits(dvs_ctx_t *ctx, dvs_problem_t *sp) {
    dvs_ctx_free(ctx, ctx->sk_mask, (size_t)ctx->sk_n * sizeof(uint64_t));
    dvs_ctx_free(ctx, ctx->sk_val, (size_t)ctx->sk_n * sizeof(uint64_t));
    ctx->sk_mask = ctx->sk_val = NULL;
    ctx->sk_n = 0;
    uint32_t n = ctx->n_vars;
    if (n == 0 || getenv("DV_NO_STATIC_BITS")) return;
    ctx->sk_mask = (uint64_t *)DVS_ALLOC(ctx->alloc, (size_t)n * sizeof(uint64_t));
    ctx->sk_val  = (uint64_t *)DVS_ALLOC(ctx->alloc, (size_t)n * sizeof(uint64_t));
    if (!ctx->sk_mask || !ctx->sk_val) {
        dvs_ctx_free(ctx, ctx->sk_mask, (size_t)n * sizeof(uint64_t));
        dvs_ctx_free(ctx, ctx->sk_val, (size_t)n * sizeof(uint64_t));
        ctx->sk_mask = ctx->sk_val = NULL;
        return;
    }
    memset(ctx->sk_mask, 0, (size_t)n * sizeof(uint64_t));
    memset(ctx->sk_val, 0, (size_t)n * sizeof(uint64_t));
    ctx->sk_n = n;
    for (int pass = 0; pass < 2; pass++)
        for (dvs_expr_t c = sp->constraints_head; c != EXPR_NULL; ) {
            const ConstraintSpec *cs = (const ConstraintSpec *)dvs_pool_ptr(&sp->pool, c);
            _sk_root(ctx, sp, cs->root, 0);
            c = cs->next;
        }
}

/* ---- Power-of-two facts (docs/structural_reasoning_design.md, part 4) ----
 * A top-level `(x & (x - 1)) == 0` says x is 0 or a power of two: x == 1 << k
 * for a new index k in [0, w] (1 << w is 0 at width w). The constraint stays;
 * k gives the search a variable whose values are the exponents, and a product
 * with x becomes a shift by k (_mul_as_shift). Initial compile only. */

/* The front end names intermediates (`t == x - 1`, `u == x & t`, `u == 0`),
 * so a variable with a top-level definition `v == <binary>` reads as that
 * definition. def[] is indexed by resolved variable id. */
static const ExprBinary *_p2_binary(dvs_ctx_t *ctx, dvs_problem_t *sp,
                                    const dvs_expr_t *def, dvs_expr_t e) {
    uint32_t id;
    if (_is_var(sp, e, &id)) {
        id = _resolve(ctx, id);
        if (id >= ctx->n_vars || def[id] == EXPR_NULL) return NULL;
        e = def[id];
    }
    const ExprBinary *b = (const ExprBinary *)dvs_pool_ptr(&sp->pool, e);
    return b->kind == EXPR_BINARY ? b : NULL;
}

/* x's resolved id when e is `x - 1` with x a variable, else UINT32_MAX. */
static uint32_t _p2_dec_of(dvs_ctx_t *ctx, dvs_problem_t *sp, const dvs_expr_t *def,
                           dvs_expr_t e) {
    const ExprBinary *b = _p2_binary(ctx, sp, def, e);
    int64_t c;
    uint32_t id;
    if (b && b->op == DVS_BIN_SUB && _is_const(sp, b->rhs, &c) && c == 1
            && _is_var(sp, b->lhs, &id))
        return _resolve(ctx, id);
    return UINT32_MAX;
}

static void _p2_fact(dvs_ctx_t *ctx, dvs_problem_t *sp, const dvs_expr_t *def,
                     dvs_expr_t r, int depth) {
    if (r == EXPR_NULL || depth > 64) return;
    const ExprBinary *b = (const ExprBinary *)dvs_pool_ptr(&sp->pool, r);
    if (b->kind != EXPR_BINARY) return;
    if (b->op == DVS_BIN_AND) {
        _p2_fact(ctx, sp, def, b->lhs, depth + 1);
        _p2_fact(ctx, sp, def, b->rhs, depth + 1);
        return;
    }
    if (b->op != DVS_BIN_EQ) return;
    int64_t z;
    dvs_expr_t m = EXPR_NULL;
    if (_is_const(sp, b->rhs, &z) && z == 0) m = b->lhs;
    else if (_is_const(sp, b->lhs, &z) && z == 0) m = b->rhs;
    if (m == EXPR_NULL) return;
    const ExprBinary *a = _p2_binary(ctx, sp, def, m);
    if (!a || a->op != DVS_BIN_BAND) return;
    uint32_t xid;
    if (_is_var(sp, a->lhs, &xid) && _resolve(ctx, xid) == _p2_dec_of(ctx, sp, def, a->rhs)) ;
    else if (_is_var(sp, a->rhs, &xid) && _resolve(ctx, xid) == _p2_dec_of(ctx, sp, def, a->lhs)) ;
    else return;
    xid = _resolve(ctx, xid);
    const Variable *xv = &ctx->vars[xid];
    uint32_t w = xv->width;
    if ((xv->flags & VAR_SIGNED) || w == 0 || w > 64) return;
    if (_p2_index(ctx, xid) != UINT32_MAX) return;
    if (!dvs_ctx_room(ctx, 2)) return;
    uint32_t one = ctx->n_vars, k = one + 1;
    if (_init_aux_tiered(ctx, &ctx->vars[one], w, VAR_AUX, 1, 1) != 0) return;
    /* k is a decision variable and x follows from it (_is_defined in
     * dvs_search.c): drawing x would almost never give a power of two. */
    if (_init_aux_tiered(ctx, &ctx->vars[k], w, 0, 0, (int64_t)w) != 0) return;
    ctx->n_vars = k + 1;
    if (ctx->watcher_heads) ctx->watcher_heads[one] = ctx->watcher_heads[k] = EXPR_NULL;
    if (k < 64) ctx->unassigned_mask |= 1ULL << k;
    prop_add_bvshl_64(ctx, xid, one, k, (uint8_t)w, 0);
    if (xid < ctx->box_skip_n) ctx->box_skip[xid] = 1;
    _p2_note(ctx, xid, k);
}

/* ---- Division links (docs/structural_reasoning_design.md, part 4) ----
 * For q = a div b and r = a rem b on the same operands (SMT-LIB bvudiv/bvurem
 * or bvsdiv/bvsrem, lowered with their zero-divisor guard), a == q * b + r
 * mod 2^w for every a and b, b == 0 included (x rem 0 == x). Adding it as a
 * redundant modular link lets the search decide q, b and r and have a follow,
 * where the division propagators learn one bound of a per conflict. It is
 * not the division's definition (that would need r < |b| and no overflow),
 * only implied by it, so it needs no side conditions. */

/* Strip same-width reinterpreting casts. */
static dvs_expr_t _dl_strip(dvs_problem_t *sp, dvs_expr_t e) {
    for (int i = 0; i < 4 && e != EXPR_NULL; i++) {
        ExprKind k = *(const ExprKind *)dvs_pool_ptr(&sp->pool, e);
        if (k != EXPR_SV_CAST && k != EXPR_EXTEND) break;
        const ExprExtend *x = (const ExprExtend *)dvs_pool_ptr(&sp->pool, e);
        if (x->from_bits != x->to_bits) break;
        e = x->operand;
    }
    return e;
}

static int _dl_var(dvs_ctx_t *ctx, dvs_problem_t *sp, dvs_expr_t e, uint32_t *id) {
    if (!_is_var(sp, _dl_strip(sp, e), id)) return 0;
    *id = _resolve(ctx, *id);
    return 1;
}

/* def = ite(b == 0, z, a OP b), casts allowed around each piece. Returns OP
 * (DVS_BIN_DIV or DVS_BIN_MOD) with *a, *b, or -1. A remainder's z must be a
 * (x rem 0 == x); a quotient's z is irrelevant to the link (q * 0 == 0). */
static int _dl_match(dvs_ctx_t *ctx, dvs_problem_t *sp, dvs_expr_t def,
                     uint32_t *a, uint32_t *b) {
    def = _dl_strip(sp, def);
    if (*(const ExprKind *)dvs_pool_ptr(&sp->pool, def) != EXPR_ITE) return -1;
    const ExprITE *t = (const ExprITE *)dvs_pool_ptr(&sp->pool, def);
    const ExprBinary *c = (const ExprBinary *)dvs_pool_ptr(&sp->pool, t->cond);
    const ExprBinary *o = (const ExprBinary *)dvs_pool_ptr(&sp->pool, _dl_strip(sp, t->else_e));
    int64_t z;
    uint32_t cb;
    if (c->kind != EXPR_BINARY || c->op != DVS_BIN_EQ || !_is_const(sp, c->rhs, &z) || z != 0
            || !_dl_var(ctx, sp, c->lhs, &cb))
        return -1;
    if (o->kind != EXPR_BINARY || (o->op != DVS_BIN_DIV && o->op != DVS_BIN_MOD)
            || !_dl_var(ctx, sp, o->lhs, a) || !_dl_var(ctx, sp, o->rhs, b) || *b != cb)
        return -1;
    if (o->op == DVS_BIN_MOD) {
        uint32_t za;
        if (!_dl_var(ctx, sp, t->then_e, &za) || za != *a) return -1;
    }
    return (int)o->op;
}

#define DL_MAX 64
static void _divrem_links(dvs_ctx_t *ctx, dvs_problem_t *sp) {
    static int on = -1;
    if (on < 0) on = getenv("DV_NO_DIVREM_LINK") == NULL;
    if (!on) return;
    /* Top-level `v == <guarded div or rem>`: a variable can have several
     * definitions (aliases), so read the roots rather than one per variable. */
    struct { uint32_t v, a, b; int op; } d[DL_MAX];
    uint32_t nd = 0;
    for (dvs_expr_t c = sp->constraints_head; c != EXPR_NULL && nd < DL_MAX; ) {
        const ConstraintSpec *cs = (const ConstraintSpec *)dvs_pool_ptr(&sp->pool, c);
        const ExprBinary *e = (const ExprBinary *)dvs_pool_ptr(&sp->pool, cs->root);
        uint32_t v, a, b;
        int op;
        if (e->kind == EXPR_BINARY && e->op == DVS_BIN_EQ && _is_var(sp, e->lhs, &v)
                && (op = _dl_match(ctx, sp, e->rhs, &a, &b)) >= 0) {
            d[nd].v = _resolve(ctx, v); d[nd].a = a; d[nd].b = b; d[nd].op = op;
            nd++;
        }
        c = cs->next;
    }
    for (uint32_t i = 0; i < nd; i++) {
        if (d[i].op != (int)DVS_BIN_DIV) continue;
        uint32_t q = d[i].v, a = d[i].a, b = d[i].b;
        uint32_t w = ctx->vars[q].width;
        if (w == 0 || w > 64) continue;
        uint32_t kb = _p2_index(ctx, b);
        for (uint32_t j = 0; j < nd; j++) {
            if (d[j].op != (int)DVS_BIN_MOD || d[j].a != a) continue;
            if (d[j].b != b && (kb == UINT32_MAX || _p2_index(ctx, d[j].b) != kb)) continue;
            /* The unsigned w-bit patterns: q and r are the typed results,
             * a and b the operands as the user declared them. */
            const uint32_t ids[4] = { q, d[j].v, a, b };
            int ok = 1;
            for (int t = 0; t < 4; t++)
                if (ctx->vars[ids[t]].width != w || (ctx->vars[ids[t]].flags & VAR_SIGNED)) ok = 0;
            if (!ok || !dvs_ctx_room(ctx, 1)) break;
            uint32_t t = ctx->n_vars;
            int64_t hi = (w >= 64) ? (int64_t)UINT64_MAX : (int64_t)((1ULL << w) - 1);
            if (_init_aux_tiered(ctx, &ctx->vars[t], w, VAR_AUX, 0, hi) != 0) return;
            ctx->n_vars = t + 1;
            if (ctx->watcher_heads) ctx->watcher_heads[t] = EXPR_NULL;
            if (kb != UINT32_MAX) prop_add_bvshl_64(ctx, t, q, kb, (uint8_t)w, 0);
            else                  prop_add_bvmul_64(ctx, t, q, b, (uint8_t)w, 0);
            prop_add_bvadd_64(ctx, a, t, d[j].v, (uint8_t)w, 0);
            break;
        }
    }
}

static void _pow2_facts(dvs_ctx_t *ctx, dvs_problem_t *sp) {
    uint32_t n = ctx->n_vars;
    if (!_pow2_rewrite_on() || n == 0) return;
    dvs_expr_t *def = (dvs_expr_t *)DVS_ALLOC(ctx->alloc, (size_t)n * sizeof(dvs_expr_t));
    if (!def) return;
    for (uint32_t i = 0; i < n; i++) def[i] = EXPR_NULL;
    for (dvs_expr_t c = sp->constraints_head; c != EXPR_NULL; ) {
        const ConstraintSpec *cs = (const ConstraintSpec *)dvs_pool_ptr(&sp->pool, c);
        const ExprBinary *b = (const ExprBinary *)dvs_pool_ptr(&sp->pool, cs->root);
        uint32_t id;
        ExprKind rk = b->kind == EXPR_BINARY
            ? *(const ExprKind *)dvs_pool_ptr(&sp->pool, b->rhs) : EXPR_VAR;
        if (b->kind == EXPR_BINARY && b->op == DVS_BIN_EQ && _is_var(sp, b->lhs, &id)
                && (rk == EXPR_BINARY || rk == EXPR_ITE || rk == EXPR_SV_CAST
                    || rk == EXPR_EXTEND)) {
            id = _resolve(ctx, id);
            if (id < n && def[id] == EXPR_NULL) def[id] = b->rhs;
        }
        c = cs->next;
    }
    /* `v == 1 << k`, recorded before the walk: the product may come first. */
    for (uint32_t i = 0; i < n; i++) {
        if (def[i] == EXPR_NULL) continue;
        const ExprBinary *b = (const ExprBinary *)dvs_pool_ptr(&sp->pool, def[i]);
        int64_t one;
        uint32_t k;
        if (b->kind == EXPR_BINARY && b->op == DVS_BIN_LSHIFT
                && _is_const(sp, b->lhs, &one) && one == 1
                && _is_var(sp, b->rhs, &k))
            _p2_note(ctx, i, k);
    }
    for (dvs_expr_t c = sp->constraints_head; c != EXPR_NULL; ) {
        const ConstraintSpec *cs = (const ConstraintSpec *)dvs_pool_ptr(&sp->pool, c);
        _p2_fact(ctx, sp, def, cs->root, 0);
        c = cs->next;
    }
    _divrem_links(ctx, sp);
    dvs_ctx_free(ctx, def, (size_t)n * sizeof(dvs_expr_t));
}

static int _solver_compile_body(dvs_ctx_t *ctx, dvs_problem_t *sp) {
    uint32_t n = sp->n_vars;
    /* A new problem: what earlier contexts learnt about it, if anything
     * (_solver_solve). */
    dvs_thrash_recall(ctx, ctx->problem_fp);

    /* The per-variable tables. Compile-time aux variables (ITE chains,
     * reification guards, const-vars) and incremental adds grow them
     * (dvs_ctx_reserve_vars). A problem with no variables has them too: its
     * constraints are constant, and a false one makes it unsat. */
    if (dvs_ctx_reserve_vars(ctx, n ? n : 1) != 0) return -1;

    ctx->n_vars         = n;
    ctx->n_decl_vars    = n;
    dvs_ctx_free(ctx, ctx->dist_late, ctx->var_order_n);
    ctx->dist_late      = NULL;
    ctx->dist_sp        = NULL;
    dvs_ctx_free(ctx, ctx->var_order, ctx->var_order_n * sizeof *ctx->var_order);
    ctx->var_order      = NULL;
    ctx->var_order_n    = 0;
    /* Initialise unassigned_mask -- set after variable init below */
    ctx->unassigned_mask = 0;

    /* Item B2: wide variables named only through selects that each lie
     * within one 64-bit limb are solved as narrow limb variables. split[id]
     * marks them (_wide_split_scan clears any other use). */
    uint8_t *split = NULL;
    ctx->n_wide_split = 0;
    if (dvs_wide_accept && dvs_wide_split) {
        uint32_t n_cand = 0;
        for (dvs_expr_t r = sp->vars_head; r != EXPR_NULL; ) {
            const VarSpec *vs = (const VarSpec *)dvs_pool_ptr(&sp->pool, r);
            if (vs->var_id < n && vs->width > 64 && vs->hi == INT64_MAX
                    && (vs->lo == 0 || vs->lo == INT64_MIN)) {
                if (!split) {
                    split = (uint8_t *)DVS_ALLOC(ctx->alloc, n);
                    if (!split) return -1;
                    memset(split, 0, n);
                }
                split[vs->var_id] = 1;
                n_cand++;
            }
            r = vs->next;
        }
        if (split && _wide_split_scan(ctx, sp, split, n) != 0) {
            DVS_RELEASE(ctx->alloc, split, n);
            return -1;
        }
        if (split && ctx->wide_split_cap < n_cand) {
            DvsWideSplit *t = (DvsWideSplit *)dvs_ctx_resize(ctx, ctx->wide_split,
                                  ctx->wide_split_cap * sizeof *t, n_cand * sizeof *t);
            if (!t) { DVS_RELEASE(ctx->alloc, split, n); return -1; }
            ctx->wide_split = t;
            ctx->wide_split_cap = n_cand;
        }
    }

    /* Walk the VarSpec linked list (stored in sp's pool) */
    dvs_expr_t ref = sp->vars_head;
    int have_wide = 0;

    while (ref != EXPR_NULL) {
        VarSpec *vs = (VarSpec *)dvs_pool_ptr(&sp->pool, ref);
        uint32_t id = vs->var_id;

        /* Ids must be exactly 0..n-1, each declared once. A gap leaves a
         * zero-initialised slot that expressions could name; a duplicate
         * overwrites one declaration with another. */
        if (id >= n || vs->width == 0) { if (split) DVS_RELEASE(ctx->alloc, split, n); return DVS_COMPILE_BAD_VAR; }

        Variable *v = &ctx->vars[id];
        if (v->width != 0) { if (split) DVS_RELEASE(ctx->alloc, split, n); return DVS_COMPILE_BAD_VAR; }   /* declared twice */
        uint8_t  flags = VAR_DECLARED;
        if (vs->is_signed) flags |= VAR_SIGNED;
        if (vs->kind == DVS_VAR_AUX) flags |= VAR_AUX;
        if (vs->order) {
            if (!ctx->var_order) {
                ctx->var_order = (uint16_t *)DVS_ALLOC(ctx->alloc, n * sizeof *ctx->var_order);
                if (!ctx->var_order) { if (split) DVS_RELEASE(ctx->alloc, split, n); return -1; }
                memset(ctx->var_order, 0, n * sizeof *ctx->var_order);
                ctx->var_order_n = n;
            }
            ctx->var_order[id] = vs->order;
        }

        int rc;
        if (split && split[id]) {
            /* Limb 0 (bits 63:0) in the variable's own slot, unsigned: the
             * selects read bits. The upper limbs are made after this loop. */
            rc = _init_tier1(ctx, v, 64, (uint8_t)(flags & ~VAR_SIGNED), 0,
                             (int64_t)UINT64_MAX);
            ctx->wide_split[ctx->n_wide_split++] = (DvsWideSplit){
                .var = id, .first = 0, .width = vs->width,
                .n_limbs = (vs->width + 63) / 64 };
        } else if (vs->width < 32) {
            _init_tier0(v, vs->width, flags, vs->lo, vs->hi);
            rc = 0;
        } else if (vs->width == 32 && (flags & VAR_SIGNED)) {
            _init_tier0(v, vs->width, flags, vs->lo, vs->hi);
            rc = 0;
        } else if (vs->width == 32 && !(flags & VAR_SIGNED)) {
            rc = _init_tier1(ctx, v, vs->width, flags, vs->lo, vs->hi);
        } else if (vs->width <= 64) {
            rc = _init_tier1(ctx, v, vs->width, flags, vs->lo, vs->hi);
        } else if (dvs_wide_accept && vs->width <= DVS_WIDE_SEARCH_MAX
                   && vs->hi == INT64_MAX
                   && (vs->lo == 0 || vs->lo == INT64_MIN)) {
            /* The wide path (item 4.2 onwards): full declared range; the
             * VarSpec's int64 lo/hi cannot hold a wide bound, so callers
             * (smt2 frontend, builder) declare a wide variable with the
             * "no bound" sentinel hi == INT64_MAX. Any other lo/hi is a real
             * declared range, which this path would silently drop (a 128-bit
             * var declared 0..1000 could come back > 1000), so such a var
             * falls through to the UNSUPPORTED_WIDTH refusal below until
             * declared wide bounds are honoured. _wide_gate below refuses
             * the problem if a constraint touches the variable in a way the
             * wide propagators do not support. */
            rc = dvs_var_init_wide(ctx, v, vs->width, flags, NULL, NULL);
            have_wide = 1;
        } else {
            /* Tier-2 (> 64 bits) is initialised but NOT searchable, and the
             * two halves of that fail in opposite directions:
             *
             *   - var_lo64/var_hi64 have no tier-2 arm, so they read the
             *     WideBoundsN header (n_limbs, _pad) as the `lo` field. A
             *     65-bit variable with no constraints at all came back with
             *     the domain [2, 0] -- empty -- and the solve reported UNSAT
             *     on a problem that constrains nothing.
             *   - trail_record_lb/ub DO refuse tier-2 ("Phase 6"), but
             *     ctx_tighten_lb64/ub64 ignore that failure, so a tightening
             *     silently does not happen and PROP_OK is returned anyway.
             *
             * Fixing only the reads would trade a false UNSAT for something
             * worse: constraints on a >64-bit variable would compile, appear
             * to propagate, and be quietly unenforced. So decline the whole
             * problem instead, and say which variable and how wide. The
             * bit-blaster handles these widths correctly, and a caller that
             * escalates on this code gets a right answer rather than a wrong
             * one from here. */
            if (split) DVS_RELEASE(ctx->alloc, split, n);
            return DVS_COMPILE_UNSUPPORTED_WIDTH;
        }

        if (rc != 0) { if (split) DVS_RELEASE(ctx->alloc, split, n); return -1; }
        ref = vs->next;
    }
    if (split) DVS_RELEASE(ctx->alloc, split, n);

    /* The split variables' upper limbs: aux, decided once nothing else is
     * open; their values are free bits unless a select constrains them. */
    for (uint32_t i = 0; i < ctx->n_wide_split; i++) {
        DvsWideSplit *s = &ctx->wide_split[i];
        for (uint32_t k = 1; k < s->n_limbs; k++) {
            uint32_t bits = s->width - 64 * k > 64 ? 64 : s->width - 64 * k;
            uint32_t id = _new_bits_var(ctx, bits);
            if (id == EXPR_NULL) return -1;
            if (k == 1) s->first = id;
        }
    }

    /* A wide variable is accepted only when everything that names it is
     * something the wide propagators enforce; else refuse the whole
     * problem (never compile it with a constraint left unenforced). */
    if (have_wide || ctx->n_wide_split) {
        int grc = _wide_gate(ctx, sp, 0);
        if (grc != 0) return grc;
        /* Item C1: wrap-around add/sub chains the search cannot refute. */
        if (_wide_offset_unsat(ctx, sp)) return -2;
    }

    /* Build unassigned_mask: set bits for non-singleton, non-aliased variables */
    if (n <= 64) {
        uint64_t mask = 0;
        for (uint32_t i = 0; i < n; i++) {
            /* Skip aliased (non-root) variables */
            if (ctx->var_alias && ctx->var_alias[i] != i) continue;
            Variable *v = &ctx->vars[i];
            if (VAR_IS_TIER2(v->flags)) {
                /* Declared full range (above): never a singleton. */
                mask |= (1ULL << i);
                continue;
            }
            int64_t lo = var_lo64(ctx, v);
            int64_t hi = var_hi64(ctx, v);
            if (lo != hi) mask |= (1ULL << i);
        }
        ctx->unassigned_mask = mask;
    }

    /* ---- The per-propagator tables (prop_refs for checkpoint/restore,
     * guard variables, constraint ids). Propagator creation grows them
     * (dvs_ctx_reserve_props). ---- */
    if (dvs_ctx_reserve_props(ctx, sp->n_constraints + sp->n_alldiffs + 64u) != 0)
        return -1;

    /* ---- Build var alias table (union-find for DVS_BIN_EQ(var,var)) ---- */
    {
        /* var_alias starts as the identity (dvs_ctx_reserve_vars). */
        {

            /* Pre-scan: collect unconditional DVS_BIN_EQ(var, var) constraints,
             * including those nested inside DVS_BIN_AND trees. */
            dvs_expr_t scan = sp->constraints_head;
            while (scan != EXPR_NULL) {
                ConstraintSpec *cs = (ConstraintSpec *)dvs_pool_ptr(&sp->pool, scan);
                _collect_eq_aliases(ctx, ctx->var_alias, sp, cs->root);
                scan = cs->next;
            }
            _cse_definitions(ctx, sp);

            /* Merge domains: for each non-root, intersect with root */
            for (uint32_t i = 0; i < n; i++) {
                uint32_t root_id = _alias_find(ctx->var_alias, i);
                if (root_id != i) {
                    Variable *rv = &ctx->vars[root_id];
                    Variable *iv = &ctx->vars[i];
                    /* Intersect domains */
                    int64_t new_lo, new_hi;
                    if (VAR_IS_TIER0(rv->flags) && VAR_IS_TIER0(iv->flags)) {
                        new_lo = rv->lo > iv->lo ? rv->lo : iv->lo;
                        new_hi = rv->hi < iv->hi ? rv->hi : iv->hi;
                        if (new_lo > new_hi) return -2; /* UNSAT */
                        rv->lo = (int32_t)new_lo;
                        rv->hi = (int32_t)new_hi;
                    } else {
                        /* A tier-1 side (32-bit unsigned or 64-bit) used to be
                         * skipped, so the root kept its own domain and every
                         * read of the aliased var returned values outside the
                         * var's declared range (`u32 x in [0,11] == u64 y in
                         * [2^31-8, 2^31+7]` came back sat at 0, 0). Same
                         * signedness is guaranteed (above), so tightening the
                         * root by the alias's bounds -- the sign-aware 64-bit
                         * tighteners order unsigned 64-bit patterns right -- is
                         * the intersection. Across widths (u40 == u64) the
                         * alias's bounds are first moved into the root's order. */
                        int64_t lo, hi;
                        int cl = var_bound_to_order(iv, rv, var_lo64(ctx, iv), &lo);
                        int ch = var_bound_to_order(iv, rv, var_hi64(ctx, iv), &hi);
                        if (cl > 0 || ch < 0
                            || (cl == 0 && ctx_tighten_lb64(ctx, root_id, lo) == PROP_CONFLICT)
                            || (ch == 0 && ctx_tighten_ub64(ctx, root_id, hi) == PROP_CONFLICT))
                            return -2;   /* UNSAT */
                    }
                    /* Mark aliased var as singleton pointing to root value.
                     * It won't be in the unassigned set. */
                }
            }
        }
    }

    /* Variables the box-rejection tier need not draw (see _box_sample in
     * dvs_search.c): `v == <expression>` defines v from other variables, so
     * pinning those fixes it. A front-end lifts every arithmetic operand into
     * such a variable; drawing it independently would almost never agree. */
    {
        uint32_t nd = ctx->n_decl_vars;
        dvs_ctx_free(ctx, ctx->box_skip, ctx->box_skip_n);
        uint8_t *bs = nd ? (uint8_t *)DVS_ALLOC(ctx->alloc, nd) : NULL;
        if (bs) memset(bs, 0, nd);
        ctx->box_skip = bs;
        ctx->box_skip_n = bs ? nd : 0;
        for (dvs_expr_t c = sp->constraints_head; bs && c != EXPR_NULL; ) {
            ConstraintSpec *cs = (ConstraintSpec *)dvs_pool_ptr(&sp->pool, c);
            ExprKind k = *(ExprKind *)dvs_pool_ptr(&sp->pool, cs->root);
            if (k == EXPR_BINARY) {
                ExprBinary *eb = (ExprBinary *)dvs_pool_ptr(&sp->pool, cs->root);
                uint32_t id, id2;
                uint32_t iw;
                int sx;
                int64_t cv;
                if (eb->op == DVS_BIN_EQ) {
                    if (_is_var_maybe_extend(sp, eb->lhs, &id, &iw, &sx) && id < nd
                            && !_is_var_maybe_extend(sp, eb->rhs, &id2, &iw, &sx)
                            && !_is_const(sp, eb->rhs, &cv))
                        bs[id] = 1;
                    else if (_is_var_maybe_extend(sp, eb->rhs, &id, &iw, &sx) && id < nd
                            && !_is_var_maybe_extend(sp, eb->lhs, &id2, &iw, &sx)
                            && !_is_const(sp, eb->lhs, &cv))
                        bs[id] = 1;
                }
            }
            c = cs->next;
        }
    }

    /* Linear equalities over two or more declared variables, for the
     * count-weighted value choice (eq_grp in dvs_ctx.h). An equality that
     * defines a variable (box_skip, above) is left out: the weight already
     * skips the variable it defines. */
    {
        if (ctx->eq_grp_off) {
            dvs_ctx_free(ctx, ctx->eq_grp, (size_t)ctx->eq_grp_off[ctx->n_eq_grp] * sizeof(uint32_t));
            dvs_ctx_free(ctx, ctx->eq_grp_off, (size_t)(ctx->n_eq_grp + 1u) * sizeof(uint32_t));
        }
        ctx->eq_grp = NULL; ctx->eq_grp_off = NULL; ctx->n_eq_grp = 0;
        uint32_t nd = ctx->n_decl_vars, ng = 0, nv = 0, ids[64], m;
        for (int pass = 0; pass < 2; pass++) {
            ng = nv = 0;
            for (dvs_expr_t c = sp->constraints_head; c != EXPR_NULL; ) {
                ConstraintSpec *cs = (ConstraintSpec *)dvs_pool_ptr(&sp->pool, c);
                c = cs->next;
                if (*(ExprKind *)dvs_pool_ptr(&sp->pool, cs->root) != EXPR_BINARY) continue;
                ExprBinary *eb = (ExprBinary *)dvs_pool_ptr(&sp->pool, cs->root);
                if (eb->op != DVS_BIN_EQ) continue;
                m = 0;
                if (!_lin_collect(sp, eb->lhs, ids, &m, 64u)
                        || !_lin_collect(sp, eb->rhs, ids, &m, 64u)) continue;
                int skip = m < 2;
                for (uint32_t j = 0; j < m && !skip; j++)
                    if (ids[j] >= nd || (ctx->box_skip && ctx->box_skip[ids[j]])) skip = 1;
                if (skip) continue;
                if (pass == 1) {
                    ctx->eq_grp_off[ng] = nv;
                    memcpy(ctx->eq_grp + nv, ids, m * sizeof(uint32_t));
                }
                ng++; nv += m;
            }
            if (pass == 0) {
                if (!ng) break;
                ctx->eq_grp = (uint32_t *)DVS_ALLOC(ctx->alloc, nv * sizeof(uint32_t));
                ctx->eq_grp_off = (uint32_t *)DVS_ALLOC(ctx->alloc, (ng + 1u) * sizeof(uint32_t));
                if (!ctx->eq_grp || !ctx->eq_grp_off) {
                    if (ctx->eq_grp) dvs_ctx_free(ctx, ctx->eq_grp, nv * sizeof(uint32_t));
                    if (ctx->eq_grp_off) dvs_ctx_free(ctx, ctx->eq_grp_off, (ng + 1u) * sizeof(uint32_t));
                    ctx->eq_grp = NULL; ctx->eq_grp_off = NULL;
                    break;
                }
            } else {
                ctx->eq_grp_off[ng] = nv;
                ctx->n_eq_grp = ng;
            }
        }
    }

    _static_known_bits(ctx, sp);
    ctx->n_p2 = 0;
    ctx->p2_on = 1;
    _pow2_facts(ctx, sp);
    _pin_facts(ctx, sp);

    /* ---- Walk ConstraintSpec list → create propagators ---- *
     * Item E2: with split vars, a constraint comparing two split vars whose
     * limbs are not all fixed (`distinct`, `a != b`) waits for pass 1, after
     * _split_bound_fixpoint has fixed the limbs the bounds fix: its guards
     * then skip equal fixed limbs (_split_limb_same). */
    int n_uncompiled = 0;
    uint32_t n_defer = 0, defer_cap = 0;
    dvs_expr_t *defer = NULL;
    for (int wpass = 0; wpass < 2; wpass++) {
        if (wpass == 1) {
            if (!n_defer) break;
            if (_split_bound_fixpoint(ctx, sp) < 0) { free(defer); return -2; }
        }
        dvs_expr_t cref = wpass ? EXPR_NULL : sp->constraints_head;
        uint32_t di = 0;
        for (;;) {
            if (wpass) {
                if (di == n_defer) break;
                cref = defer[di++];
            } else if (cref == EXPR_NULL) {
                break;
            }
            ConstraintSpec *cs = (ConstraintSpec *)dvs_pool_ptr(&sp->pool, cref);
            dvs_expr_t cur = cref;
            cref = cs->next;
            if (!wpass && ctx->n_wide_split && _split_defer(ctx, sp, cs->root, 0)) {
                if (n_defer == defer_cap) {
                    uint32_t nc = defer_cap ? 2 * defer_cap : 16;
                    dvs_expr_t *nd = (dvs_expr_t *)realloc(defer, nc * sizeof *nd);
                    if (nd) { defer = nd; defer_cap = nc; }
                }
                if (n_defer < defer_cap) { defer[n_defer++] = cur; continue; }
                /* out of memory: compile it now (guards over every limb) */
            }
            uint32_t props_before_c = ctx->n_props;
            int r = _compile_constraint(ctx, sp, cs->root);
            if (r < 0) { free(defer); return -2; }  /* -2 = UNSAT at compile time */
            if (r == 0) { n_uncompiled++; _log_uncompiled(ctx, sp, cs->root); }
            /* Tag all newly created propagators with this constraint's ID */
            if (cs->constraint_id && ctx->prop_constraint_id) {
                for (uint32_t pi = props_before_c;
                     pi < ctx->n_props && pi < ctx->n_prop_refs_capacity; pi++) {
                    ctx->prop_constraint_id[pi] = cs->constraint_id;
                }
            }
        }
    }
    free(defer);
    {
        /* the mesh-hop pass first; the general factor pass skips its vars */
        uint8_t *cov = ctx->pin_has ? (uint8_t *)calloc((size_t)ctx->pin_n + 1, 1) : NULL;
        int nch = _table_chains(ctx, sp, cov);
        if (nch && getenv("DV_LOG"))
            fprintf(stderr, "[dvs] table-chain reach: %d posted\n", nch);
        _factor_chains(ctx, sp, cov);
        free(cov);
    }
    dvs_pin_facts_free(ctx);
    if (ctx->n_wide_split && _split_bound_fixpoint(ctx, sp) < 0) return -2;

    if (_pow2_rewrite_on() && !getenv("DV_NO_SLICE_MOD"))
        prop_add_lowslice_mod_links(ctx);
    ctx->p2_on = 0;

    /* ---- Walk AllDiffSpec list -> create AllDifferent propagators ---- */
    dvs_expr_t adref = sp->allDiff_head;
    while (adref != EXPR_NULL) {
        AllDiffSpec *ad = (AllDiffSpec *)dvs_pool_ptr(&sp->pool, adref);
        const uint32_t *spec_vids = (const uint32_t *)(ad + 1);
        /* Variables merged by an `x == y` constraint are one variable, so
         * map each through the alias table; two that map to the same one
         * can never differ. */
        uint32_t *vids = malloc((ad->n_vars ? ad->n_vars : 1) * sizeof *vids);
        if (!vids) return DVS_COMPILE_NOMEM;
        int rc = 0, over32 = 0;
        for (uint32_t i = 0; i < ad->n_vars && !rc; i++) {
            vids[i] = _resolve(ctx, spec_vids[i]);
            if (vids[i] >= ctx->n_vars) rc = DVS_COMPILE_BAD_VAR;
            else if (ctx->vars[vids[i]].width > 64) rc = DVS_COMPILE_UNSUPPORTED_WIDTH;
            else over32 |= ctx->vars[vids[i]].width > 32;
            for (uint32_t j = 0; j < i && !rc; j++)
                if (vids[j] == vids[i]) rc = -2;  /* UNSAT */
        }
        if (!rc && over32) {
            /* The all-different propagator reads 32-bit values: with a wider
             * member, each pair is a != of its own. */
            for (uint32_t i = 1; i < ad->n_vars && !rc; i++)
                for (uint32_t j = 0; j < i && !rc; j++)
                    if (prop_add_bounds_ne_64(ctx, vids[i], vids[j], 0) == EXPR_NULL)
                        rc = DVS_COMPILE_NOMEM;
        } else if (!rc && ad->n_vars >= 2 &&
                   prop_add_all_different(ctx, ad->n_vars, vids, 1) == EXPR_NULL) {
            rc = DVS_COMPILE_NOMEM;
        }
        free(vids);
        if (rc) return rc;
        adref = ad->next;
    }

    /* ---- Walk SoftSpec list -> create assumption-gated propagators ---- */
    ctx->n_assumptions = 0;
    ctx->soft_kept_n = 0;
    ctx->assumption_var_ids = NULL;
    ctx->assumption_priorities = NULL;
    ctx->assumption_active = NULL;

    if (sp->n_softs > 0) {
        uint32_t ns = sp->n_softs;
        /* Allocate assumption tracking arrays */
        uint32_t av_ref = dvs_spool_alloc(&ctx->pool,
                                          ns * (uint32_t)sizeof(uint32_t),
                                          (uint32_t)_Alignof(uint32_t));
        uint32_t ap_ref = dvs_spool_alloc(&ctx->pool,
                                          ns * (uint32_t)sizeof(uint32_t),
                                          (uint32_t)_Alignof(uint32_t));
        uint32_t aa_ref = dvs_spool_alloc(&ctx->pool,
                                          DVS_SOFT_WORDS(ns) * (uint32_t)sizeof(uint64_t),
                                          (uint32_t)_Alignof(uint64_t));
        if (av_ref != EXPR_NULL && ap_ref != EXPR_NULL && aa_ref != EXPR_NULL) {
            ctx->assumption_var_ids = (uint32_t *)dvs_spool_ptr(&ctx->pool, av_ref);
            ctx->assumption_priorities = (uint32_t *)dvs_spool_ptr(&ctx->pool, ap_ref);
            ctx->assumption_active = (uint64_t *)dvs_spool_ptr(&ctx->pool, aa_ref);

            uint32_t aidx = 0;
            dvs_expr_t sref = sp->softs_head;
            while (sref != EXPR_NULL) {
                SoftSpec *ss = (SoftSpec *)dvs_pool_ptr(&sp->pool, sref);

                /* Create an assumption boolean variable [0,1], pinned to 1 */
                uint32_t avar_id = ctx->n_vars;
                if (dvs_ctx_room(ctx, 1)) {
                    Variable *av = &ctx->vars[avar_id];
                    av->lo = 1; av->hi = 1;   /* pinned to 1 = active */
                    av->width = 1; av->flags = 0;
                    av->holes_offset = 0; av->_pad = 0;
                    ctx->n_vars = avar_id + 1;

                    if (ctx->watcher_heads)
                        ctx->watcher_heads[avar_id] = EXPR_NULL;
                    /* Assumption var is singleton 1, no unassigned bit */

                    /* Record assumption metadata */
                    ctx->assumption_var_ids[aidx] = avar_id;
                    ctx->assumption_priorities[aidx] = ss->priority;

                    /* Compile the soft constraint body.
                     * For var-const comparisons, use Implication propagators
                     * (which have built-in guard semantics via avar_id)
                     * instead of _compile_constraint which does compile-time
                     * tightening that can't be undone by guard relaxation. */
                    /* Gated by avar_id, so relaxing the soft (avar := 0)
                     * removes all of it. The old fallback compiled the body
                     * with _compile_constraint and gated only its new
                     * propagators: compile-time tightenings and merges made
                     * the soft constraint hard (B53). A body that cannot be
                     * compiled gated (a reach over refs wider than 63 bits
                     * among them) is counted, not dropped. */
                    if (_compile_gated_constraint(ctx, sp, ss->root, avar_id) == 0) {
                        n_uncompiled++;
                        _log_uncompiled(ctx, sp, ss->root);
                    }

                    aidx++;
                }
                sref = ss->next;
            }
            ctx->n_assumptions = aidx;
            /* All assumptions start active */
            dvs_soft_activate_all(ctx);
        }
    }

    /* ---- Walk DistSpec list -> store dist metadata per variable ----
     * Newest first, so the first added of a variable's records is written
     * last and wins. A record read per call (has_exprs) is set on each solve
     * by dvs_solver_eval_dists; when the problem has one, every record is
     * listed for it, as it decides between a variable's records. */
    if (sp->n_dists > 0) {
        /* The per-var dist_offsets table, all 0 (none) */
        dvs_ctx_enable_dists(ctx);
        uint32_t n_dyn = 0, any_dyn = 0;
        for (dvs_expr_t dref = sp->dists_head; dref != EXPR_NULL;) {
            const DistSpec *ds = (const DistSpec *)dvs_pool_ptr(&sp->pool, dref);
            any_dyn |= ds->has_exprs;
            dref = ds->next;
        }
        if (any_dyn) {
            ctx->dist_dyn = dvs_spool_alloc(&ctx->pool, sp->n_dists * (uint32_t)sizeof(DistDyn),
                                            (uint32_t)_Alignof(DistDyn));
            if (ctx->dist_dyn == EXPR_NULL) ctx->dist_dyn = 0;
        }
        /* A distribution that reads RAND variables: they are solved in
         * earlier solve-order stages (dvs_problem_dist_order, which may add
         * stages), and the distribution is evaluated when the search decides
         * its variable (dvs_dist_refresh). */
        uint8_t *kinds = NULL;
        const uint32_t nd = ctx->n_decl_vars < sp->n_vars ? ctx->n_decl_vars : sp->n_vars;
        if (ctx->dist_dyn && nd) {
            uint16_t *ord = (uint16_t *)calloc(sp->n_vars, sizeof *ord);
            kinds = (uint8_t *)calloc(sp->n_vars, 1);
            if (!ord || !kinds) { free(ord); free(kinds); return -1; }
            for (dvs_expr_t r = sp->vars_head; r != EXPR_NULL;) {
                const VarSpec *vs = (const VarSpec *)dvs_pool_ptr(&sp->pool, r);
                if (vs->var_id < sp->n_vars) {
                    ord[vs->var_id] = vs->order;
                    kinds[vs->var_id] = vs->kind;
                }
                r = vs->next;
            }
            int orc = dvs_problem_dist_order(sp, ord, NULL, 0);
            if (orc < 0) { free(ord); free(kinds); return DVS_COMPILE_DIST_RAND; }
            if (orc == 1) {
                if (!ctx->var_order) {
                    ctx->var_order = (uint16_t *)DVS_ALLOC(ctx->alloc, nd * sizeof *ctx->var_order);
                    if (ctx->var_order) ctx->var_order_n = nd;
                }
                if (ctx->var_order)
                    ctx->dist_late = (uint8_t *)DVS_ALLOC(ctx->alloc, ctx->var_order_n);
                if (!ctx->var_order || !ctx->dist_late) {
                    free(ord); free(kinds);
                    return -1;
                }
                memset(ctx->dist_late, 0, ctx->var_order_n);
                for (uint32_t i = 0; i < ctx->var_order_n && i < sp->n_vars; i++)
                    ctx->var_order[i] = ord[i];
            } else {
                free(kinds);
                kinds = NULL;
            }
            free(ord);
        }
        {

            dvs_expr_t dref = sp->dists_head;
            while (dref != EXPR_NULL) {
                DistSpec *ds = (DistSpec *)dvs_pool_ptr(&sp->pool, dref);
                uint32_t vid = _resolve(ctx, ds->var_id);  /* x == y merged */
                uint32_t ne = ds->n_entries;
                dvs_dist_entry_t *src_entries = (dvs_dist_entry_t *)(ds + 1);

                /* Allocate DistMeta + trailing DistMetaEntry array in pool */
                uint32_t dm_total = (uint32_t)sizeof(DistMeta) +
                                    ne * (uint32_t)sizeof(DistMetaEntry);
                uint32_t dm_ref = dvs_spool_alloc(&ctx->pool, dm_total,
                                                  (uint32_t)_Alignof(DistMeta));
                if (dm_ref != EXPR_NULL && vid < ctx->n_vars_capacity) {
                    DistMeta *dm = (DistMeta *)dvs_spool_ptr(&ctx->pool, dm_ref);
                    dm->n_entries = ne;
                    dm->_pad = 0;
                    DistMetaEntry *dme = (DistMetaEntry *)(dm + 1);

                    uint64_t cum = 0;
                    for (uint32_t i = 0; i < ne && !ds->has_exprs; i++) {
                        dme[i].lo = src_entries[i].lo;
                        dme[i].hi = src_entries[i].hi;
                        dme[i].weight = src_entries[i].weight;
                        dme[i].is_per_value = src_entries[i].is_per_value;
                        dme[i]._dmpad[0] = dme[i]._dmpad[1] = dme[i]._dmpad[2] = 0;

                        /* Compute effective weight for this entry */
                        uint64_t ew;
                        if (src_entries[i].weight == 0) {
                            ew = 0;
                        } else if (src_entries[i].is_per_value) {
                            /* := weight: each value gets 'weight', so total is weight * count */
                            uint64_t count = (uint64_t)(src_entries[i].hi - src_entries[i].lo) + 1u;
                            ew = (uint64_t)src_entries[i].weight * count;
                        } else {
                            /* :/ weight: the entire range shares 'weight' */
                            ew = (uint64_t)src_entries[i].weight;
                        }
                        cum += ew;
                        dme[i].cum_weight = cum;
                    }
                    if (!ds->has_exprs) ctx->dist_offsets[vid] = dm_ref;
                    if (ctx->dist_dyn) {
                        uint32_t reads = 0, nr = 0;
                        if (kinds && ds->has_exprs) {
                            uint32_t rd[256];   /* dvs_problem_dist_order: at most 256 */
                            nr = dvs_dist_rand_reads(sp, ds, kinds, rd, 256);
                            if (nr > 256) nr = 256;
                            reads = nr ? dvs_spool_alloc(&ctx->pool, nr * (uint32_t)sizeof(uint32_t),
                                                         (uint32_t)_Alignof(uint32_t))
                                       : 0;
                            if (reads == EXPR_NULL) {
                                free(kinds);
                                return -1;
                            }
                            if (nr) {
                                memcpy(dvs_spool_ptr(&ctx->pool, reads), rd, nr * sizeof *rd);
                                if (vid < ctx->var_order_n) ctx->dist_late[vid] = 1;
                            }
                        }
                        DistDyn *dd = (DistDyn *)dvs_spool_ptr(&ctx->pool, ctx->dist_dyn);
                        dd[n_dyn++] = (DistDyn){ dref, vid, dm_ref, reads, nr };
                    }
                }
                dref = ds->next;
            }
        }
        ctx->n_dist_dyn = n_dyn;
        free(kinds);
    }

    /* The per-variable hole lists (randc) and value counts are part of the
     * per-variable tables (dvs_ctx_reserve_vars), empty until used. */

    /* ---- Exact domains for single-variable equality disjunctions ---- */
    /*
     * `x inside {a, b, c}` compiles to a DisjClause of `x == k` disjuncts.
     * _disj_hull tightens x to [min k, max k], but the GAPS stay in the
     * domain and the search enumerates them blind. Measured: five 8-bit vars
     * each restricted to {0x10,0x20,0x30,0x40,0x50} do not solve in 10 s,
     * while the same five over a contiguous {0x10..0x14} solve in 2 ms -- the
     * gaps are the entire cost. Punching them out as holes makes the first
     * decision legal by construction. (t_constraint_unpacked_array.)
     *
     * Why this is safe:
     * - Only UNCONDITIONAL propagators qualify. A DisjClause inside an ITE
     *   branch or under a soft-constraint assumption carries a guard var, and
     *   its solution set is only the constant set *when the guard holds*.
     * - The fact is static -- it depends on the clause constants, not on the
     *   trail -- so the holes are installed once, at level 0, and never need
     *   retracting. var_holes_head is re-zeroed by every compile, so nothing
     *   leaks into a later problem.
     * - Holes feed value SELECTION, not the bounds/conflict engine, so a hole
     *   cannot manufacture a conflict. The one bounds-visible effect is
     *   dvs_solver_exclude_value's boundary tightening, which is sound precisely
     *   because the disjunction is unconditional.
     *
     * Width is capped at 32 because dvs_solver_exclude_value compares against the
     * initial domain with bare signed operators; at width >= 64 the bounds are
     * bit patterns and those compares hit the 2^63 cliff (B22).
     */
    if (ctx->var_holes_head && ctx->prop_refs) {
        const char *hoff_env = getenv("DV_DISJ_HOLES");
        if (!(hoff_env && hoff_env[0] == '0')) {
            /* Cap the punch-out so a sparse set over a wide span (`x inside
             * {1, 1000000}`) cannot turn compile into a linear scan. */
            const uint64_t max_holes = 4096u;
            int64_t vals[MAX_DISJ_CLAUSES];

            for (uint32_t pi = 0; pi < ctx->n_props; pi++) {
                if (ctx->prop_guard_vars &&
                    pi < ctx->n_prop_refs_capacity &&
                    ctx->prop_guard_vars[pi] != EXPR_NULL)
                    continue;   /* conditional: the set only holds under a guard */

                Propagator *p =
                    (Propagator *)dvs_spool_ptr(&ctx->pool, ctx->prop_refs[pi]);
                uint32_t vid = 0;
                uint32_t nv = prop_disj_eq_set(p, &vid, vals, MAX_DISJ_CLAUSES);
                if (nv == 0 || vid >= ctx->n_vars) continue;
                if (ctx->vars[vid].width > 32) continue;

                /* Insertion sort -- nv <= MAX_DISJ_CLAUSES (16). */
                for (uint32_t a = 1; a < nv; a++) {
                    int64_t k = vals[a];
                    uint32_t b = a;
                    while (b > 0 && vals[b - 1] > k) { vals[b] = vals[b - 1]; b--; }
                    vals[b] = k;
                }

                uint64_t span = (uint64_t)(vals[nv - 1] - vals[0]) + 1u;
                if (span <= (uint64_t)nv) continue;  /* contiguous: no gaps */
                if (span - (uint64_t)nv > max_holes) continue;

                for (uint32_t a = 0; a + 1 < nv; a++)
                    for (int64_t x = vals[a] + 1; x < vals[a + 1]; x++)
                        dvs_solver_exclude_value(ctx, vid, x);
                /* x takes one of nv values, whatever its bounds say. */
                if (ctx->var_n_values && (ctx->var_n_values[vid] == 0
                                          || nv < ctx->var_n_values[vid]))
                    ctx->var_n_values[vid] = nv;
            }
        }
    }

    /* The solve reports a conflict among the relations (dvs_relate.h).
     * Before the snapshot: it makes guard variables, which a reset must find. */
    _rel_collect_all(ctx, sp);
    (void)dvs_relate_check(ctx);
    if (!ctx->rel_conflict && dvs_relate_watch(ctx) != 0) return -1;

    /* ---- Save initial variable state for dvs_solver_reset() ---- */
    /* Use ctx->n_vars (not n) to include assumption vars from soft constraints */
    {
        uint32_t save_n = ctx->n_vars;
        uint32_t iv_ref = dvs_spool_alloc(&ctx->pool,
                                          save_n * (uint32_t)sizeof(Variable),
                                          (uint32_t)_Alignof(Variable));
        if (iv_ref != EXPR_NULL) {
            ctx->initial_vars = (Variable *)dvs_spool_ptr(&ctx->pool, iv_ref);
            memcpy(ctx->initial_vars, ctx->vars, save_n * sizeof(Variable));
            ctx->initial_n_vars = save_n;
            ctx->initial_vars_cap = save_n;

            /* For tier-1 vars, also save the WideBounds64 contents.
             * The initial_vars[] have correct holes_offset values, so we
             * can restore from there. The WideBounds64 data at those offsets
             * will be overwritten during solving. Save a copy. */
            for (uint32_t i = 0; i < save_n; i++) {
                Variable *v = &ctx->vars[i];
                if (VAR_IS_TIER1(v->flags) && v->holes_offset != 0) {
                    /* The initial_vars[i].holes_offset points to the same
                     * WideBounds64 in the pool. We need a separate copy. */
                    uint32_t wb_ref = dvs_spool_alloc(&ctx->pool,
                                                      (uint32_t)sizeof(WideBounds64),
                                                      (uint32_t)_Alignof(WideBounds64));
                    if (wb_ref != EXPR_NULL) {
                        WideBounds64 *src = (WideBounds64 *)dvs_spool_ptr(&ctx->pool, v->holes_offset);
                        WideBounds64 *dst = (WideBounds64 *)dvs_spool_ptr(&ctx->pool, wb_ref);
                        *dst = *src;
                        /* Point initial_vars[i].holes_offset to the saved copy */
                        ctx->initial_vars[i].holes_offset = wb_ref;
                    }
                } else if (VAR_IS_TIER2(v->flags) && v->holes_offset != 0) {
                    /* Same for a tier-2 var's WideBoundsN. */
                    uint32_t wb_ref = dvs_wide_clone(ctx, v->holes_offset);
                    if (wb_ref != EXPR_NULL)
                        ctx->initial_vars[i].holes_offset = wb_ref;
                }
            }
        } else {
            ctx->initial_vars   = NULL;
            ctx->initial_n_vars = 0;
            ctx->initial_vars_cap = 0;
        }
    }

    /* Negative-cycle detection over the difference relations just compiled
     * (dvs_diffcycle.h). */
    if (diffcycle_build(ctx) < 0) return -1;

    /* Return count of uncompiled constraints (0 = all compiled, >0 = partial,
       negative values reserved for hard errors above). */
    return n_uncompiled;
}

/* ------------------------------------------------------------------ */
/* Relations between variables (dvs_relate.h)                          */
/* ------------------------------------------------------------------ */

typedef struct { uint32_t id, width; int sg; } RelVar;

/* `r` as a variable read whole: directly, or reinterpreted at its own width
 * (how the front ends spell a signed compare). */
static int _rel_var(const dvs_ctx_t *ctx, dvs_problem_t *sp, dvs_expr_t r, RelVar *o) {
    int cast = -1;
    if (r == EXPR_NULL) return 0;
    uint32_t cw = 0;
    if (*(ExprKind *)dvs_pool_ptr(&sp->pool, r) == EXPR_SV_CAST) {
        const ExprSvCast *c = (const ExprSvCast *)dvs_pool_ptr(&sp->pool, r);
        if (c->from_bits != c->to_bits) return 0;
        cast = c->dst_signed != 0;
        cw = c->to_bits;
        r = c->operand;
    }
    if (!_is_var(sp, r, &o->id) || o->id >= ctx->n_vars) return 0;
    const Variable *v = &ctx->vars[o->id];
    /* A split variable's own slot is only its lowest limb. */
    const DvsWideSplit *ws = _wide_split_of(ctx, o->id);
    o->width = ws ? ws->width : v->width;
    o->sg = cast >= 0 ? cast : (v->flags & VAR_SIGNED) != 0;
    o->id = _resolve(ctx, o->id);
    /* Merged with a variable of another width: distances wrap elsewhere. */
    if (!ws && ctx->vars[o->id].width != o->width) return 0;
    o->id = DVS_REL_KEY(o->id, ws != NULL);
    return o->width != 0 && (cast < 0 || cw == o->width);
}

/* `r` as variable + constant, modulo the variable's width. `x ^ (sign bit)`
 * is one: flipping the top bit adds it. The SMT front end spells a signed
 * compare as an unsigned one of two of those. */
static int _rel_sum(const dvs_ctx_t *ctx, dvs_problem_t *sp, dvs_expr_t r,
                    RelVar *o, uint64_t *c) {
    *c = 0;
    if (_rel_var(ctx, sp, r, o)) return 1;
    if (r == EXPR_NULL || *(ExprKind *)dvs_pool_ptr(&sp->pool, r) != EXPR_BINARY) return 0;
    const ExprBinary *e = (const ExprBinary *)dvs_pool_ptr(&sp->pool, r);
    if (e->op != DVS_BIN_ADD && e->op != DVS_BIN_SUB && e->op != DVS_BIN_BXOR) return 0;
    dvs_expr_t x = e->lhs, k = e->rhs;
    int64_t kv;
    if (e->op != DVS_BIN_SUB && _is_const(sp, x, &kv)) { x = e->rhs; k = e->lhs; }
    if (!_is_const(sp, k, &kv) || !_rel_var(ctx, sp, x, o)) return 0;
    if (kv != 0) {
        /* The sum wraps at the variable's width only if the constant has it. */
        const ExprConst *kc = (const ExprConst *)dvs_pool_ptr(&sp->pool, k);
        if (o->width > 64 || kc->width != o->width) return 0;
        if (e->op == DVS_BIN_BXOR
                && ((uint64_t)kv ^ (1ull << (o->width - 1u))) << (64u - o->width)) return 0;
    }
    *c = e->op == DVS_BIN_SUB ? 0u - (uint64_t)kv : (uint64_t)kv;
    return 1;
}

/* The comparison `e` as a relation, negated for neg. 0 when it is none. */
static int _rel_of(dvs_ctx_t *ctx, dvs_problem_t *sp, const ExprBinary *e, int neg,
                   dvs_rel_t *out) {
    int swap = 0, sg = -1;                 /* sg: the operator's own order */
    dvs_rel_t r;
    memset(&r, 0, sizeof r);
    r.guard = r.disj = EXPR_NULL;
    switch (e->op) {
    case DVS_BIN_EQ:  r.kind = DVS_REL_EQ; break;
    case DVS_BIN_NEQ: r.kind = DVS_REL_NE; break;
    case DVS_BIN_SLT: sg = 1; r.kind = DVS_REL_LT; break;
    case DVS_BIN_ULT: sg = 0; r.kind = DVS_REL_LT; break;
    case DVS_BIN_LT:  r.kind = DVS_REL_LT; break;
    case DVS_BIN_SLE: sg = 1; r.kind = DVS_REL_LE; break;
    case DVS_BIN_ULE: sg = 0; r.kind = DVS_REL_LE; break;
    case DVS_BIN_LTE: r.kind = DVS_REL_LE; break;
    case DVS_BIN_SGT: sg = 1; r.kind = DVS_REL_LT; swap = 1; break;
    case DVS_BIN_UGT: sg = 0; r.kind = DVS_REL_LT; swap = 1; break;
    case DVS_BIN_GT:  r.kind = DVS_REL_LT; swap = 1; break;
    case DVS_BIN_SGE: sg = 1; r.kind = DVS_REL_LE; swap = 1; break;
    case DVS_BIN_UGE: sg = 0; r.kind = DVS_REL_LE; swap = 1; break;
    case DVS_BIN_GTE: r.kind = DVS_REL_LE; swap = 1; break;
    default: return 0;
    }
    if (neg) {
        if (r.kind == DVS_REL_EQ)      r.kind = DVS_REL_NE;
        else if (r.kind == DVS_REL_NE) r.kind = DVS_REL_EQ;
        else { r.kind = r.kind == DVS_REL_LT ? DVS_REL_LE : DVS_REL_LT; swap = !swap; }
    }
    const int eq = r.kind == DVS_REL_EQ || r.kind == DVS_REL_NE;
    RelVar x, y;
    uint64_t cx, cy;
    if (!_rel_sum(ctx, sp, e->lhs, &x, &cx) || !_rel_sum(ctx, sp, e->rhs, &y, &cy)) return 0;
    if (x.width != y.width) return 0;
    if (sg < 0) {
        if (x.sg != y.sg) return 0;        /* compared after a conversion */
        sg = x.sg;
    }
    if (!eq && (cx != 0 || cy != 0)) return 0;
    r.a = swap ? y.id : x.id;
    r.b = swap ? x.id : y.id;
    r.c = eq ? cy - cx : 0;                        /* x + cx == y + cy */
    r.width = x.width;
    r.is_signed = (uint8_t)(!eq && sg);
    *out = r;
    return 1;
}

/* Record the relations a hard constraint states: those it is, or conjoins. */
static void _rel_collect(dvs_ctx_t *ctx, dvs_problem_t *sp, dvs_expr_t ref, int neg) {
    if (ref == EXPR_NULL || dvs_stack_low(&ctx->stack_guard)) return;
    ExprKind kind = *(ExprKind *)dvs_pool_ptr(&sp->pool, ref);
    if (kind == EXPR_UNARY) {
        const ExprUnary *u = (const ExprUnary *)dvs_pool_ptr(&sp->pool, ref);
        if (u->op == DVS_UN_NOT) _rel_collect(ctx, sp, u->operand, !neg);
        return;
    }
    if (kind != EXPR_BINARY) return;
    const ExprBinary *e = (const ExprBinary *)dvs_pool_ptr(&sp->pool, ref);
    if (e->op == (neg ? DVS_BIN_OR : DVS_BIN_AND)) {
        _rel_collect(ctx, sp, e->lhs, neg);
        _rel_collect(ctx, sp, e->rhs, neg);
        return;
    }
    dvs_rel_t r;
    if (_rel_of(ctx, sp, e, neg, &r)) dvs_relate_add(ctx, &r);
}

/* g <-> ref was compiled: record it when ref is a relation. */
static void _rel_note(dvs_ctx_t *ctx, dvs_problem_t *sp, dvs_expr_t ref, uint32_t g) {
    if (*(ExprKind *)dvs_pool_ptr(&sp->pool, ref) != EXPR_BINARY) return;
    dvs_rel_t r;
    if (!_rel_of(ctx, sp, (const ExprBinary *)dvs_pool_ptr(&sp->pool, ref), 0, &r)) return;
    if (r.a == r.b) return;                /* decided: g is fixed, or folded */
    r.guard = g;
    r.both = 1;
    dvs_relate_add(ctx, &r);
}

/* The relation `kind` over two compiled variables, held under a guard. 0 when
 * it is not worth recording: a fixed side leaves it to bounds, and 0/1
 * variables are the solver's own logic. */
static int _rel_vars(dvs_ctx_t *ctx, dvs_rel_kind_t kind, uint32_t x, uint32_t y, dvs_rel_t *r) {
    x = _resolve(ctx, x); y = _resolve(ctx, y);
    const Variable *vx = &ctx->vars[x], *vy = &ctx->vars[y];
    if (x == y || vx->width != vy->width || vx->width < 2 || VAR_IS_TIER2((vx->flags | vy->flags))
            || ((vx->flags ^ vy->flags) & VAR_SIGNED)
            || var_lo64(ctx, vx) == var_hi64(ctx, vx)
            || var_lo64(ctx, vy) == var_hi64(ctx, vy)) return 0;
    memset(r, 0, sizeof *r);
    r->kind  = (uint8_t)kind;
    r->a     = DVS_REL_KEY(x, 0);
    r->b     = DVS_REL_KEY(y, 0);
    r->width = vx->width;
    r->is_signed = kind >= DVS_REL_LE && (vx->flags & VAR_SIGNED);
    r->disj  = EXPR_NULL;
    return 1;
}

/* g => x == y was compiled (neg: !g => x == y). */
static void _rel_note_eq(dvs_ctx_t *ctx, uint32_t g, int neg, uint32_t x, uint32_t y) {
    dvs_rel_t r;
    if (!_rel_vars(ctx, DVS_REL_EQ, x, y, &r)) return;
    r.guard = _resolve(ctx, g);
    r.neg   = neg != 0;
    dvs_relate_add(ctx, &r);
}

/* Arm `arm` of the DisjClause `disj` is `x op y`. */
static void _rel_note_arm(dvs_ctx_t *ctx, uint32_t disj, uint32_t arm, uint32_t op,
                          uint32_t x, uint32_t y) {
    dvs_rel_kind_t k = op == DVS_BIN_EQ ? DVS_REL_EQ : op == DVS_BIN_NEQ ? DVS_REL_NE
                     : (op == DVS_BIN_LT || op == DVS_BIN_GT) ? DVS_REL_LT : DVS_REL_LE;
    int swap = op == DVS_BIN_GT || op == DVS_BIN_GTE;
    dvs_rel_t r;
    if (!_rel_vars(ctx, k, swap ? y : x, swap ? x : y, &r)) return;
    r.guard = DVS_REL_UNOPENED;
    r.disj  = disj;
    r.arm   = arm;
    dvs_relate_add(ctx, &r);
}

int dvs_relate_open_disj(dvs_ctx_t *ctx, uint32_t disj, const uint8_t *arms, uint32_t *g) {
    uint32_t vid[MAX_DISJ_CLAUSES], op[MAX_DISJ_CLAUSES], rhs[MAX_DISJ_CLAUSES];
    int64_t  k[MAX_DISJ_CLAUSES];
    const uint32_t n = ((const DisjClause_t *)dvs_spool_ptr(&ctx->pool, disj))->n_clauses;
    for (uint32_t i = 0; i < n; i++) {
        /* Read again each time: a guard can move the pool. */
        const DisjClause_t *d = (const DisjClause_t *)dvs_spool_ptr(&ctx->pool, disj);
        vid[i] = d->clauses[i].var_id;
        op[i]  = d->clauses[i].op;
        k[i]   = d->clauses[i].constant;
        rhs[i] = d->clauses[i].rhs_var_id;
        if (!arms[i]) continue;
        g[i] = _reify_cmp_var_var(ctx, (dvs_binop_t)op[i], vid[i], rhs[i]);
        if (g[i] == EXPR_NULL) return -1;
        vid[i] = g[i]; op[i] = DVS_BIN_GTE; k[i] = 1; rhs[i] = UINT32_MAX;
    }
    return prop_add_disj_clause(ctx, n, vid, op, k, 0, rhs) == EXPR_NULL ? -1 : 0;
}

static void _rel_collect_all(dvs_ctx_t *ctx, dvs_problem_t *sp) {
    for (dvs_expr_t c = sp->constraints_head; c != EXPR_NULL; ) {
        const ConstraintSpec *cs = (const ConstraintSpec *)dvs_pool_ptr(&sp->pool, c);
        _rel_collect(ctx, sp, cs->root, 0);
        c = cs->next;
    }
}

/* ------------------------------------------------------------------ */
/* dvs_solver_add_constraint — incremental constraint addition            */
/* ------------------------------------------------------------------ */

static int _solver_add_constraint_body(dvs_ctx_t *ctx, dvs_problem_t *aux_sp,
                                       uint32_t guard);

/* Type of a variable the incremental problem references but does not declare. */
static int _ctx_var_type(void *ud, uint32_t vid, uint32_t *w, uint8_t *sgn) {
    dvs_ctx_t *ctx = (dvs_ctx_t *)ud;
    if (vid >= ctx->n_vars) return -1;
    *w = ctx->vars[vid].width;
    *sgn = (ctx->vars[vid].flags & VAR_SIGNED) ? 1 : 0;
    return 0;
}

static int _solver_add_constraint(dvs_ctx_t *ctx, dvs_problem_t *aux_sp,
                                  uint32_t guard) {
    int err = 0;
    dvs_problem_t *esp = dvs_sv_elaborate(aux_sp, _ctx_var_type, ctx, &err);
    if (!err && esp == aux_sp) esp = dvs_sv_lower_typed(aux_sp, _ctx_var_type, ctx, &err);
    if (err) return _elab_error_code(err);
    dvs_problem_t *msp = dvs_sv_rewrite_masks(esp, _ctx_var_type, ctx);
    _node_forget(ctx);
    int rc = _nomem_check(ctx, _solver_add_constraint_body(ctx, msp, guard));
    _node_forget(ctx);
    dvs_sv_release(esp, msp);
    dvs_sv_release(aux_sp, esp);
    return rc;
}

int dvs_solver_add_constraint(dvs_ctx_t *ctx, dvs_problem_t *aux_sp) {
    /* Only CDCL serves this (dvs_engine.h). */
    if (dvs_engine_need_cdcl(ctx) != 0) return -1;
    /* Another problem now: keep this context's memory, but stop sharing it
     * under the old problem's key. */
    if (ctx) ctx->problem_fp = 0;
    if (ctx) ctx->wmemo_epoch++;
    dvs_search_discard(ctx);
    int rc = _solver_add_constraint(ctx, aux_sp, EXPR_NULL);
    if (ctx && ctx->oracle) dvs_oracle_on_add(ctx, aux_sp, rc, EXPR_NULL);
    return rc;
}

int dvs_solver_add_constraint_guarded(dvs_ctx_t *ctx, dvs_problem_t *aux_sp,
                                      uint32_t guard) {
    if (dvs_engine_need_cdcl(ctx) != 0) return -1;
    if (!ctx || guard == EXPR_NULL || guard >= ctx->n_vars) return DVS_COMPILE_BAD_VAR;
    guard = _resolve(ctx, guard);
    {
        const Variable *g = &ctx->vars[guard];
        if (g->width == 0 || var_lo64(ctx, g) < 0 || var_hi64(ctx, g) > 1)
            return DVS_COMPILE_BAD_VAR;
    }
    ctx->problem_fp = 0;
    ctx->wmemo_epoch++;
    dvs_search_discard(ctx);
    int rc = _solver_add_constraint(ctx, aux_sp, guard);
    if (ctx->oracle) dvs_oracle_on_add(ctx, aux_sp, rc, guard);
    return rc;
}

/* Make the group arrays cover `n` variables; new entries belong to no group. */
static int _grp_reserve(dvs_ctx_t *ctx, uint32_t n) {
    if (n <= ctx->grp_n) return 0;
    uint32_t cap = ctx->grp_n ? ctx->grp_n : 64u;
    while (cap < n) cap *= 2u;
    uint32_t *of = (uint32_t *)dvs_ctx_resize(ctx, ctx->grp_of,
                                              (size_t)ctx->grp_n * sizeof *of,
                                              (size_t)cap * sizeof *of);
    if (!of) return -1;
    ctx->grp_of = of;
    uint8_t *pr = (uint8_t *)dvs_ctx_resize(ctx, ctx->grp_pres, ctx->grp_n, cap);
    if (!pr) return -1;
    ctx->grp_pres = pr;
    for (uint32_t i = ctx->grp_n; i < cap; i++) { of[i] = EXPR_NULL; pr[i] = 0; }
    ctx->grp_n = cap;
    return 0;
}

/* Variables from `base` on are new: none belongs to a group, whatever an
 * add a restore undid left at the same ids. */
static void _grp_forget_from(dvs_ctx_t *ctx, uint32_t base) {
    for (uint32_t i = base; i < ctx->grp_n; i++) {
        ctx->grp_of[i] = EXPR_NULL;
        ctx->grp_pres[i] = 0;
    }
}

int dvs_solver_mark_first(dvs_ctx_t *ctx, uint32_t var) {
    if (!ctx || var >= ctx->n_vars) return DVS_COMPILE_BAD_VAR;
    var = _resolve(ctx, var);           /* the variable decided */
    const Variable *v = &ctx->vars[var];
    if (v->width == 0 || var_lo64(ctx, v) < 0 || var_hi64(ctx, v) > 1)
        return DVS_COMPILE_BAD_VAR;
    if (_grp_reserve(ctx, var + 1u) != 0) return DVS_COMPILE_NOMEM;
    ctx->grp_pres[var] = 2;
    return 0;
}

int dvs_solver_set_mark(dvs_ctx_t *ctx, uint32_t var, int mark) {
    if (!ctx || var >= ctx->n_vars) return DVS_COMPILE_BAD_VAR;
    if (mark == DVS_MARK_FIRST) return dvs_solver_mark_first(ctx, var);
    if (mark != DVS_MARK_NONE && mark != DVS_MARK_ZERO) return DVS_COMPILE_BAD_VAR;
    var = _resolve(ctx, var);
    const Variable *v = &ctx->vars[var];
    if (v->width == 0 || var_lo64(ctx, v) < 0 || var_hi64(ctx, v) > 1)
        return DVS_COMPILE_BAD_VAR;
    if (_grp_reserve(ctx, var + 1u) != 0) return DVS_COMPILE_NOMEM;
    ctx->grp_pres[var] = (uint8_t)mark;
    return 0;
}

void dvs_grp_trim(dvs_ctx_t *ctx) {
    if (ctx && ctx->grp_of) _grp_forget_from(ctx, ctx->n_vars);
}

/* The members of `guard`'s group, ids [base, end): each is fixed to its
 * lower bound while the group is absent, `!guard -> v <= lo`. */
static int _grp_add_members(dvs_ctx_t *ctx, uint32_t guard, uint32_t base,
                            uint32_t end) {
    if (_grp_reserve(ctx, end > guard + 1u ? end : guard + 1u) != 0) return -1;
    if (!ctx->grp_pres[guard]) ctx->grp_pres[guard] = 1;
    if (base >= end) return 0;
    uint32_t absent = _invert_guard(ctx, guard);
    if (absent == EXPR_NULL) return -1;
    for (uint32_t i = base; i < end; i++) {
        const Variable *v = &ctx->vars[i];
        ctx->grp_of[i] = guard;
        uint32_t r = VAR_IS_TIER0(v->flags)
            ? prop_add_implication_32(ctx, absent, i, var_lo32(v), 1, 0)
            : prop_add_implication_64(ctx, absent, i, var_lo64(ctx, v), 1, 0);
        if (r == EXPR_NULL) return -1;
    }
    return 0;
}

/* Record the variables an incremental add created, as they stand after its
 * compile, in the dvs_solver_reset() snapshot. Without this a reset restored
 * only the variables of the original compile: the auxiliaries of a later
 * (assert) kept whatever the previous search left in them -- the values of the
 * last model, or of the point where a timed-out search stopped -- so the next
 * solve was confined to them, and answered a wrong `unsat` as soon as a new
 * constraint disagreed (B67: `(assert (bvult (bvadd a b) #x80))`, sat with
 * a = b = 0, then `a = 5`, `b = 7` was unsat; Verilator's XOR-hash asserts
 * after a CDCL timeout).
 *
 * The add runs right after a reset, at level 0, so the state captured is
 * implied by the constraints alone. Ids below `base` are not touched: they
 * belong to the compile snapshot or to an earlier add. Returns -1 when the
 * pool cannot hold the snapshot; the add then fails rather than leave a
 * variable a reset cannot restore. */
static int _snapshot_added_vars(dvs_ctx_t *ctx, uint32_t base) {
    if (!ctx->initial_vars) return 0;          /* no snapshot: reset is a no-op */
    uint32_t n = ctx->n_vars;
    if (base > ctx->initial_n_vars) base = ctx->initial_n_vars;  /* close a gap */
    if (n <= base) return 0;
    if (n > ctx->initial_vars_cap) {
        uint32_t cap = ctx->initial_vars_cap * 2;
        if (cap < n + 64) cap = n + 64;
        if (ctx->n_vars_capacity && cap > ctx->n_vars_capacity)
            cap = ctx->n_vars_capacity > n ? ctx->n_vars_capacity : n;
        uint32_t ref = dvs_spool_alloc(&ctx->pool, cap * (uint32_t)sizeof(Variable),
                                      (uint32_t)_Alignof(Variable));
        if (ref == EXPR_NULL) return -1;
        Variable *grown = (Variable *)dvs_spool_ptr(&ctx->pool, ref);
        memcpy(grown, ctx->initial_vars, ctx->initial_n_vars * sizeof(Variable));
        ctx->initial_vars = grown;
        ctx->initial_vars_cap = cap;
    }
    for (uint32_t i = base; i < n; i++) {
        Variable *v = &ctx->vars[i];
        ctx->initial_vars[i] = *v;
        if (VAR_IS_TIER1(v->flags) && v->holes_offset != 0) {
            /* As at compile: the snapshot keeps its own copy of the wide
             * bounds, since the live copy changes during search. */
            uint32_t wb_ref = dvs_spool_alloc(&ctx->pool, (uint32_t)sizeof(WideBounds64),
                                             (uint32_t)_Alignof(WideBounds64));
            if (wb_ref == EXPR_NULL) return -1;
            *(WideBounds64 *)dvs_spool_ptr(&ctx->pool, wb_ref) =
                *(WideBounds64 *)dvs_spool_ptr(&ctx->pool, v->holes_offset);
            ctx->initial_vars[i].holes_offset = wb_ref;
        }
    }
    ctx->initial_n_vars = n;
    return 0;
}

/* Apply distribution record `d` if its guard holds: its variable's slot
 * gets its DistMeta, with the entries evaluated now (0 when every weight is
 * 0). A record whose guard does not hold leaves the slot. */
static void _dist_eval(dvs_ctx_t *ctx, const dvs_problem_t *sp, const DistDyn *d) {
    const DistSpec *ds = (const DistSpec *)dvs_pool_ptr(&sp->pool, d->spec);
    if (!ds->has_exprs) {
        ctx->dist_offsets[d->var] = d->dm;
        return;
    }
    int on = 1;
    if (ds->guard != EXPR_NULL && dvs_expr_truth(ctx, sp, ds->guard, &on)) {
        ctx->dist_unread = 1;
        return;
    }
    if (!on) return;
    DistMeta *dm = (DistMeta *)dvs_spool_ptr(&ctx->pool, d->dm);
    DistMetaEntry *dme = (DistMetaEntry *)(dm + 1);
    const dvs_dist_entry_ex_t *e = (const dvs_dist_entry_ex_t *)(ds + 1);
    int any = 0;
    for (uint32_t i = 0; i < ds->n_entries; i++) {
        int64_t lo = 0, hi = 0;
        uint32_t w = 0;
        if (dvs_expr_weight(ctx, sp, e[i].weight, &w)
                || (w && (dvs_expr_bound(ctx, sp, e[i].lo, &lo)
                          || dvs_expr_bound(ctx, sp, e[i].hi, &hi)))) {
            ctx->dist_unread = 1;
            w = 0;
        }
        dme[i].lo = lo;
        dme[i].hi = hi;
        dme[i].weight = w;
        dme[i].is_per_value = e[i].is_per_value;
        any |= w != 0;
    }
    ctx->dist_offsets[d->var] = any ? d->dm : 0;
}

static int _dist_is_late(const dvs_ctx_t *ctx, uint32_t var) {
    return ctx->dist_late && var < ctx->var_order_n && ctx->dist_late[var];
}

void dvs_solver_eval_dists(dvs_ctx_t *ctx, const dvs_problem_t *sp) {
    if (!ctx || !ctx->n_dist_dyn) return;
    ctx->dist_sp = sp;
    ctx->dist_unread = 0;
    const DistDyn *dd = (const DistDyn *)dvs_spool_ptr(&ctx->pool, ctx->dist_dyn);
    for (uint32_t k = 0; k < ctx->n_dist_dyn; k++) ctx->dist_offsets[dd[k].var] = 0;
    /* Newest first: the first added record that holds is written last. The
     * records of a variable whose distribution reads RAND values wait for
     * the search (dvs_dist_refresh). */
    for (uint32_t k = 0; k < ctx->n_dist_dyn; k++)
        if (!_dist_is_late(ctx, dd[k].var)) _dist_eval(ctx, sp, &dd[k]);
}

void dvs_dist_refresh(dvs_ctx_t *ctx, uint32_t var) {
    if (!_dist_is_late(ctx, var) || !ctx->dist_sp || !ctx->dist_offsets) return;
    const DistDyn *dd = (const DistDyn *)dvs_spool_ptr(&ctx->pool, ctx->dist_dyn);
    ctx->dist_offsets[var] = 0;
    for (uint32_t k = 0; k < ctx->n_dist_dyn; k++) {
        if (dd[k].var != var) continue;
        /* Its stage is open, so the variables it reads are decided; one
         * that is not (a decision made out of stage) leaves it out. */
        const uint32_t *rd = dd[k].n_reads
            ? (const uint32_t *)dvs_spool_ptr(&ctx->pool, dd[k].reads) : NULL;
        int fixed = 1;
        for (uint32_t i = 0; i < dd[k].n_reads && fixed; i++) {
            const Variable *v = &ctx->vars[_resolve(ctx, rd[i])];
            fixed = var_lo64(ctx, v) == var_hi64(ctx, v);
        }
        if (fixed) _dist_eval(ctx, ctx->dist_sp, &dd[k]);
    }
}

/* ---- An add names only variables that exist ----
 * A variable an add's items name must be declared by an earlier problem (or
 * made by the compile), or by the add itself. Anything else -- an id gap, an
 * id past the end -- read an all-zero slot, a variable with domain {0}: after
 * a refused add, the next one's constraints over the refused add's variables
 * answered unsat (B119). SMT-LIB problems skip SV elaboration, which checks
 * this for the others. Walked before the add changes anything. */
typedef struct {
    const dvs_ctx_t *ctx;
    dvs_problem_t   *sp;
    uint32_t         base, hi;     /* the add's new ids lie in [base, hi) */
    const uint8_t   *mine;         /* mine[id - base]: the add declares id */
    uint32_t        *seen;         /* open-addressed set of visited refs + 1 */
    uint32_t         seen_cap, n_seen;
    dvs_expr_t      *st;
    uint32_t         n_st, st_cap;
    int              bad, oom;
    int              wide;         /* _wide_gate: `bad` = names a tier-2 var
                                    * (1: outside the supported set, 2: at all);
                                    * 3: _wide_split_scan (clears cand[id]) */
    uint8_t         *cand;         /* wide == 3: cand[id], id < hi: may split */
    const uint32_t  *wid;          /* wide == 3: declared widths (DvsCatScan) */
    int              in_source;    /* walking a SourceSpec's ids */
} KnownWalk;

static void _kw_id(KnownWalk *w, uint32_t id) {
    if (w->wide == 3) {
        /* A source group is a randomization hint, not a use: limb 0 keeps
         * the variable's id, so its group still holds it. */
        if (id < w->hi && !w->in_source) w->cand[id] = 0;
        return;
    }
    if (w->wide) {
        if (id < w->ctx->n_vars && VAR_IS_TIER2(w->ctx->vars[id].flags)) w->bad = 1;
        else if (!w->in_source && _wide_split_of(w->ctx, id)) w->bad = 1;
        return;
    }
    int ok = id < w->base ? w->ctx->vars[id].width != 0
                          : id < w->hi && w->mine[id - w->base];
    if (!ok) w->bad = 1;
}

static void _kw_push(KnownWalk *w, dvs_expr_t r) {
    if (r == EXPR_NULL || w->bad || w->oom) return;
    if (2 * (w->n_seen + 1) > w->seen_cap) {
        uint32_t cap = w->seen_cap ? 2 * w->seen_cap : 256;
        uint32_t *t = (uint32_t *)DVS_ALLOC(w->ctx->alloc, (size_t)cap * sizeof *t);
        if (!t) { w->oom = 1; return; }
        memset(t, 0, (size_t)cap * sizeof *t);
        for (uint32_t i = 0; i < w->seen_cap; i++) {
            uint32_t e = w->seen[i];
            if (!e) continue;
            uint32_t j = (e * 2654435761u) & (cap - 1);
            while (t[j]) j = (j + 1) & (cap - 1);
            t[j] = e;
        }
        if (w->seen) DVS_RELEASE(w->ctx->alloc, w->seen, (size_t)w->seen_cap * sizeof *w->seen);
        w->seen = t;
        w->seen_cap = cap;
    }
    uint32_t key = r + 1, j = (key * 2654435761u) & (w->seen_cap - 1);
    while (w->seen[j]) {
        if (w->seen[j] == key) return;
        j = (j + 1) & (w->seen_cap - 1);
    }
    w->seen[j] = key;
    w->n_seen++;
    if (w->n_st == w->st_cap) {
        uint32_t cap = w->st_cap ? 2 * w->st_cap : 256;
        dvs_expr_t *t = (dvs_expr_t *)DVS_RESIZE(w->ctx->alloc, w->st,
                            (size_t)w->st_cap * sizeof *t, (size_t)cap * sizeof *t);
        if (!t) { w->oom = 1; return; }
        w->st = t;
        w->st_cap = cap;
    }
    w->st[w->n_st++] = r;
}

static void _kw_visit(KnownWalk *w, dvs_expr_t r) {
    dvs_problem_t *sp = w->sp;
    void *n = dvs_pool_ptr(&sp->pool, r);
    switch (*(const ExprKind *)n) {
    case EXPR_VAR:    _kw_id(w, ((const ExprVar *)n)->var_id); break;
    case EXPR_BINARY: {
        /* `v OP K` / `v OP y` over a split (scanning: splittable) v, nested
         * in a boolean expression: _bool_to_var gives it the limb guard
         * (item D3). */
        if (w->wide) {
            DvsCatScan cs = { .ctx = w->ctx, .wid = w->wide == 3 ? w->wid : NULL,
                              .cand = w->cand, .n = w->hi };
            uint32_t sv, sy; dvs_binop_t so; uint64_t sk[DVS_SPLIT_K_MAX];
            if (_split_cmp_match(&cs, sp, r, &sv, &sy, &so, sk)) break;
        }
        _kw_push(w, ((const ExprBinary *)n)->lhs);
        _kw_push(w, ((const ExprBinary *)n)->rhs); break;
    }
    case EXPR_UNARY:  _kw_push(w, ((const ExprUnary *)n)->operand); break;
    case EXPR_ITE:    _kw_push(w, ((const ExprITE *)n)->cond);
                      _kw_push(w, ((const ExprITE *)n)->then_e);
                      _kw_push(w, ((const ExprITE *)n)->else_e); break;
    case EXPR_IN_RANGE: _kw_push(w, ((const ExprInRange *)n)->value);
                      _kw_push(w, ((const ExprInRange *)n)->lo);
                      _kw_push(w, ((const ExprInRange *)n)->hi); break;
    case EXPR_IN_SET: {
        const ExprInSet *e = (const ExprInSet *)n;
        _kw_push(w, e->value);
        dvs_expr_t *el = expr_in_set_elems(sp, r);
        for (uint32_t i = 0; i < e->n_elems; i++) _kw_push(w, el[i]);
        break;
    }
    case EXPR_IN_RANGES: {
        const ExprInRanges *e = (const ExprInRanges *)n;
        _kw_push(w, e->value);
        dvs_expr_t *lo = expr_in_ranges_los(sp, r), *hi = expr_in_ranges_his(sp, r);
        for (uint32_t i = 0; i < e->n_ranges; i++) { _kw_push(w, lo[i]); _kw_push(w, hi[i]); }
        break;
    }
    case EXPR_EXTEND:  _kw_push(w, ((const ExprExtend *)n)->operand); break;
    case EXPR_EXTRACT: {
        /* A select within one limb of a split (or, scanning, splittable)
         * wide variable is a narrow use of it (item B2). */
        const ExprExtract *ex = (const ExprExtract *)n;
        uint32_t id, h = ex->hi_bit, l = ex->lo_bit;
        if (w->wide == 3 && _is_var(sp, ex->operand, &id) && id < w->hi && w->cand[id]
                && h >= l && h / 64 == l / 64)
            break;   /* bounds rechecked by the gate (_split_limb) */
        if ((w->wide == 1 || w->wide == 2)
                && _split_limb(w->ctx, sp, ex->operand, &h, &l) != EXPR_NULL)
            break;
        _kw_push(w, ex->operand);
        break;
    }
    case EXPR_SV_CAST: _kw_push(w, ((const ExprSvCast *)n)->operand); break;
    case EXPR_CAST:    _kw_push(w, ((const ExprCast *)n)->operand); break;
    case EXPR_CONCAT:  _kw_push(w, ((const ExprConcat *)n)->hi);
                       _kw_push(w, ((const ExprConcat *)n)->lo); break;
    case EXPR_SUM: {
        const ExprSum *e = (const ExprSum *)n;
        _kw_push(w, e->result);
        const dvs_expr_t *refs = (const dvs_expr_t *)(e + 1);   /* summand exprs */
        for (uint32_t i = 0; i < e->n_vars; i++) _kw_push(w, refs[i]);
        break;
    }
    case EXPR_REACH: {
        const ExprReach *e = (const ExprReach *)n;
        const dvs_expr_t *refs = dvs_reach_refs(e);
        for (uint64_t i = 0; i < dvs_reach_n_refs(e); i++) _kw_push(w, refs[i]);
        break;
    }
    case EXPR_COUNTONES: _kw_push(w, ((const ExprCountones *)n)->result);
                         _kw_push(w, ((const ExprCountones *)n)->operand); break;
    case EXPR_CLOG2:   _kw_push(w, ((const ExprClog2 *)n)->result);
                       _kw_push(w, ((const ExprClog2 *)n)->operand); break;
    case EXPR_ARRAY_SELECT: {
        const ExprArraySelect *e = (const ExprArraySelect *)n;
        for (uint32_t i = 0; i < e->n_elems; i++) _kw_id(w, e->base_var_id + i);
        _kw_push(w, e->result);
        _kw_push(w, e->index);
        break;
    }
    default: break;
    }
}

static void _kw_root(KnownWalk *w, dvs_expr_t root) {
    _kw_push(w, root);
    while (w->n_st && !w->bad && !w->oom) _kw_visit(w, w->st[--w->n_st]);
}

/* Walk everything in `sp` that names variables: constraints, softs,
 * alldiffs, sources and dists. Stops at the first `bad`. */
/* One top-level constraint root for _kw_problem (a conjunct of a root's
 * AND spine: _compile_constraint compiles each conjunct as a root). */
static void _kw_top(KnownWalk *w, dvs_problem_t *sp, dvs_expr_t root) {
    uint32_t wv, wy; dvs_binop_t wop; uint64_t kw[2];
    uint32_t sid[3]; uint64_t ak[3][2]; int sub;
    /* `v == concat(...)` of a split (scanning: splittable) v names only
     * narrow leaves; _compile_constraint lowers it per limb. */
    DvsCatScan cat = { .ctx = w->ctx, .wid = w->wid, .cand = w->cand, .n = w->hi };
    int is_cat = (w->wide == 1 || w->wide == 3)
        && _split_cat_match(&cat, sp, root, &wv) != 0;
    uint64_t skv[DVS_SPLIT_K_MAX];
    if (!is_cat && (w->wide == 1 || w->wide == 3))
        is_cat = _split_cmp_match(&cat, sp, root, &wv, &wy, &wop, skv);
    uint32_t aid[3];
    if (!is_cat && (w->wide == 1 || w->wide == 3))
        is_cat = _split_and_match(&cat, sp, root, aid);
    int asub;
    if (!is_cat && (w->wide == 1 || w->wide == 3))
        is_cat = _split_add_match(&cat, sp, root, aid, &asub);
    if (!is_cat
            && !(w->wide == 1 && (_wide_cmp_match(w->ctx, sp, root, &wv, &wop, kw)
                           || _wide_vv_match(w->ctx, sp, root, &wv, &wy, &wop)
                           || _wide_arith_match(w->ctx, sp, root, sid, ak, &sub)
                           || _wide_zext_match(w->ctx, sp, root, &wv, &wy))))
        _kw_root(w, root);
}

static void _kw_problem(KnownWalk *w, dvs_problem_t *sp) {
    for (dvs_expr_t c = sp->constraints_head; c != EXPR_NULL && !w->bad && !w->oom; ) {
        const ConstraintSpec *cs = (const ConstraintSpec *)dvs_pool_ptr(&sp->pool, c);
        /* Walk the AND spine (item B3: the frontend writes an n-ary
         * `distinct` as an AND of !=); past the stack, the rest whole. */
        dvs_expr_t stk[64];
        uint32_t n = 0;
        stk[n++] = cs->root;
        while (n > 0 && !w->bad && !w->oom) {
            dvs_expr_t r = stk[--n];
            const ExprBinary *b = (r != EXPR_NULL
                && *(ExprKind *)dvs_pool_ptr(&sp->pool, r) == EXPR_BINARY)
                ? (const ExprBinary *)dvs_pool_ptr(&sp->pool, r) : NULL;
            if (b && b->op == DVS_BIN_AND && n + 2 <= 64) {
                stk[n++] = b->rhs;
                stk[n++] = b->lhs;
                continue;
            }
            if (b && b->op == DVS_BIN_AND) _kw_root(w, r);
            else _kw_top(w, sp, r);
        }
        c = cs->next;
    }
    for (dvs_expr_t c = sp->softs_head; c != EXPR_NULL && !w->bad && !w->oom; ) {
        const SoftSpec *ss = (const SoftSpec *)dvs_pool_ptr(&sp->pool, c);
        _kw_root(w, ss->root);
        c = ss->next;
    }
    for (dvs_expr_t c = sp->allDiff_head; c != EXPR_NULL && !w->bad; ) {
        const AllDiffSpec *ad = (const AllDiffSpec *)dvs_pool_ptr(&sp->pool, c);
        const uint32_t *ids = (const uint32_t *)(ad + 1);
        for (uint32_t i = 0; i < ad->n_vars; i++) _kw_id(w, ids[i]);
        c = ad->next;
    }
    for (dvs_expr_t c = sp->sources_head; c != EXPR_NULL && !w->bad; ) {
        const SourceSpec *ss = (const SourceSpec *)dvs_pool_ptr(&sp->pool, c);
        const uint32_t *ids = source_spec_vars(sp, c);
        w->in_source = 1;
        for (uint32_t i = 0; i < ss->n_vars; i++) _kw_id(w, ids[i]);
        w->in_source = 0;
        c = ss->next;
    }
    for (dvs_expr_t c = sp->dists_head; c != EXPR_NULL && !w->bad && !w->oom; ) {
        const DistSpec *ds = (const DistSpec *)dvs_pool_ptr(&sp->pool, c);
        _kw_id(w, ds->var_id);
        for (uint32_t i = 0; i < dist_spec_n_exprs(ds); i++) _kw_root(w, dist_spec_expr(ds, i));
        c = ds->next;
    }
}

/* ---- The wide gate ----
 * Called by _solver_compile_body once tier-2 variables are initialised,
 * before anything reads a constraint. 0 when every constraint, soft,
 * alldiff, source and dist naming a tier-2 variable is one the wide
 * propagators enforce; DVS_COMPILE_UNSUPPORTED_WIDTH otherwise; -1 when
 * memory runs out. Supported so far: a hard constraint that is a tier-2
 * variable compared (== != < <= > >=) with a constant (_wide_cmp_match)
 * or with another tier-2 variable of its width and signedness
 * (_wide_vv_match), or `r == a + b` / `r == a - b` modulo 2^width
 * (_wide_arith_match). Those roots are skipped before the walk. */
static int _wide_gate(const dvs_ctx_t *ctx, dvs_problem_t *sp, int strict) {
    KnownWalk w;
    memset(&w, 0, sizeof w);
    w.ctx = ctx; w.sp = sp; w.wide = strict ? 2 : 1;
    _kw_problem(&w, sp);
    if (w.seen) DVS_RELEASE(ctx->alloc, w.seen, (size_t)w.seen_cap * sizeof *w.seen);
    if (w.st)   DVS_RELEASE(ctx->alloc, w.st,   (size_t)w.st_cap * sizeof *w.st);
    if (w.oom) return -1;
    return w.bad ? DVS_COMPILE_UNSUPPORTED_WIDTH : 0;
}

/* Item B2: clear cand[id] (id < n) for each variable `sp` names other than
 * through a select within one 64-bit limb. -1 if memory runs out. */
static int _wide_split_scan(const dvs_ctx_t *ctx, dvs_problem_t *sp, uint8_t *cand, uint32_t n) {
    KnownWalk w;
    memset(&w, 0, sizeof w);
    w.ctx = ctx; w.sp = sp; w.wide = 3; w.cand = cand; w.hi = n;
    uint32_t *wid = (uint32_t *)DVS_ALLOC(ctx->alloc, (size_t)n * sizeof *wid);
    if (!wid) return -1;
    memset(wid, 0, (size_t)n * sizeof *wid);
    for (dvs_expr_t r = sp->vars_head; r != EXPR_NULL; ) {
        const VarSpec *vs = (const VarSpec *)dvs_pool_ptr(&sp->pool, r);
        if (vs->var_id < n)
            wid[vs->var_id] = (vs->width & 0x7fffffffu) | (vs->is_signed ? 0x80000000u : 0);
        r = vs->next;
    }
    w.wid = wid;
    /* A concat root accepted with a splittable leaf is void once a later
     * use clears that leaf: walk again until nothing changes. */
    for (uint32_t before = 0, after = 1; before != after && !w.oom; ) {
        before = 0;
        for (uint32_t i = 0; i < n; i++) before += cand[i];
        if (w.seen) memset(w.seen, 0, (size_t)w.seen_cap * sizeof *w.seen);
        w.n_seen = 0; w.n_st = 0;
        _kw_problem(&w, sp);
        after = 0;
        for (uint32_t i = 0; i < n; i++) after += cand[i];
    }
    DVS_RELEASE(ctx->alloc, wid, (size_t)n * sizeof *wid);
    if (w.seen) DVS_RELEASE(ctx->alloc, w.seen, (size_t)w.seen_cap * sizeof *w.seen);
    if (w.st)   DVS_RELEASE(ctx->alloc, w.st,   (size_t)w.st_cap * sizeof *w.st);
    return w.oom ? -1 : 0;
}

/* 0 if every name in `sp` exists, DVS_COMPILE_BAD_VAR if one does not, -1 if
 * memory ran out. `base` is the context's n_vars before the add. */
static int _add_names_known(const dvs_ctx_t *ctx, dvs_problem_t *sp, uint32_t base) {
    KnownWalk w;
    memset(&w, 0, sizeof w);
    w.ctx = ctx; w.sp = sp; w.base = base; w.hi = base;
    for (dvs_expr_t r = sp->vars_head; r != EXPR_NULL; ) {
        const VarSpec *vs = (const VarSpec *)dvs_pool_ptr(&sp->pool, r);
        if (vs->var_id >= w.hi) w.hi = vs->var_id + 1;
        r = vs->next;
    }
    uint8_t *mine = NULL;
    size_t nm = w.hi - base;
    if (nm) {
        mine = (uint8_t *)DVS_ALLOC(ctx->alloc, nm);
        if (!mine) return -1;
        memset(mine, 0, nm);
        for (dvs_expr_t r = sp->vars_head; r != EXPR_NULL; ) {
            const VarSpec *vs = (const VarSpec *)dvs_pool_ptr(&sp->pool, r);
            if (vs->var_id >= base) mine[vs->var_id - base] = 1;
            r = vs->next;
        }
    }
    w.mine = mine;
    _kw_problem(&w, sp);
    if (mine) DVS_RELEASE(ctx->alloc, mine, nm);
    if (w.seen) DVS_RELEASE(ctx->alloc, w.seen, (size_t)w.seen_cap * sizeof *w.seen);
    if (w.st) DVS_RELEASE(ctx->alloc, w.st, (size_t)w.st_cap * sizeof *w.st);
    return w.oom ? -1 : w.bad ? DVS_COMPILE_BAD_VAR : 0;
}

static int _solver_add_constraint_body(dvs_ctx_t *ctx, dvs_problem_t *aux_sp,
                                       uint32_t guard) {
    TrailEntry *add_trail_top = ctx->trail_top;
    int n_uncompiled = 0;

    /* A guarded add gates hard constraints only: a soft constraint is gated
     * by its own assumption, and a distribution or an all-different has no
     * gated form. */
    if (guard != EXPR_NULL && (aux_sp->softs_head != EXPR_NULL
            || aux_sp->dists_head != EXPR_NULL || aux_sp->allDiff_head != EXPR_NULL))
        return DVS_COMPILE_ADD_UNSUPPORTED;

    /* ---- What an add cannot take, refused before anything changes ----
     * A distribution with expressions is
     * evaluated on each solve from its problem (dvs_solver_eval_dists), which
     * an add does not keep; nor may an added one share a variable with a
     * compiled one that is, as that evaluation rewrites the variable's slot. */
    for (dvs_expr_t d = aux_sp->dists_head; d != EXPR_NULL; ) {
        const DistSpec *ds = (const DistSpec *)dvs_pool_ptr(&aux_sp->pool, d);
        if (ds->has_exprs) return DVS_COMPILE_ADD_UNSUPPORTED;
        if (ctx->n_dist_dyn && ds->var_id < ctx->n_vars) {
            uint32_t vid = _resolve(ctx, ds->var_id);
            const DistDyn *dd = (const DistDyn *)dvs_spool_ptr(&ctx->pool, ctx->dist_dyn);
            for (uint32_t k = 0; k < ctx->n_dist_dyn; k++)
                if (dd[k].var == vid) return DVS_COMPILE_ADD_UNSUPPORTED;
        }
        d = ds->next;
    }

    /* An add naming a tier-2 variable: only what the wide paths enforce,
     * and nothing guarded (the guarded compile reads 64-bit bounds). */
    for (uint32_t i = 0; i < ctx->n_vars; i++) {
        if (!VAR_IS_TIER2(ctx->vars[i].flags) && !ctx->n_wide_split) continue;
        int grc = _wide_gate(ctx, aux_sp, guard != EXPR_NULL);
        if (grc != 0) return grc;
        break;
    }

    /* ---- Add new variables ----
     * Builder's vars_head is LIFO, so we need to walk twice: first
     * to find the max new var id (giving us the right ctx->n_vars
     * target), then to actually initialise. Otherwise lower-id new
     * vars get skipped because the LIFO walk has already pushed
     * ctx->n_vars past them. */
    uint32_t init_base_n_vars = ctx->n_vars;
    {
        uint32_t want = ctx->n_vars;
        dvs_expr_t vref = aux_sp->vars_head;
        while (vref != EXPR_NULL) {
            VarSpec *vs = (VarSpec *)dvs_pool_ptr(&aux_sp->pool, vref);
            /* A var the context has may be re-declared (a no-op) only if a
             * problem declared it, at the same width. An id the compile took
             * for an internal variable is an error: it used to be read as
             * that variable, and a new `x3 == x0 + 3` over the aux of a
             * compiled `x2 == x1 + 1000` answered unsat (B118). Checked
             * before anything changes. */
            if (vs->var_id < init_base_n_vars) {
                const Variable *v = &ctx->vars[vs->var_id];
                if (!(v->flags & VAR_DECLARED) || v->width != vs->width)
                    return DVS_COMPILE_BAD_VAR;
            } else if (vs->width == 0) {
                return DVS_COMPILE_BAD_VAR;
            } else if (vs->width > 64) {
                /* Not searchable (see dvs_solver_compile's variable loop).
                 * Refused here, not part-way through initialising the new
                 * variables: that left the context half-changed, and a solve
                 * on it answered unsat (B119). */
                return DVS_COMPILE_UNSUPPORTED_WIDTH;
            }
            if (vs->var_id + 1 > want)
                want = vs->var_id + 1;
            vref = vs->next;
        }
        int nk = _add_names_known(ctx, aux_sp, init_base_n_vars);
        if (nk != 0) return nk;
        if (dvs_ctx_reserve_vars(ctx, want) != 0) return -1;
        ctx->n_vars = want;
    }

    dvs_expr_t vref = aux_sp->vars_head;
    while (vref != EXPR_NULL) {
        VarSpec *vs = (VarSpec *)dvs_pool_ptr(&aux_sp->pool, vref);
        uint32_t id = vs->var_id;

        if (id >= ctx->n_vars_capacity) return -1;  /* no room */

        /* "New" means added to the dvs_problem_t this call. Use the
         * pre-call n_vars as the discriminator. Vars at ids below
         * that boundary already exist in the solver context and
         * mustn't be re-initialised (the walk above checked them). */
        if (id >= init_base_n_vars) {
            /* New variable: initialise it */
            Variable *v = &ctx->vars[id];
            uint8_t flags = VAR_DECLARED;
            if (vs->is_signed) flags |= VAR_SIGNED;
            if (vs->kind == DVS_VAR_AUX) flags |= VAR_AUX;

            int rc;
            if (vs->width < 32) {
                _init_tier0(v, vs->width, flags, vs->lo, vs->hi);
                rc = 0;
            } else if (vs->width == 32 && (flags & VAR_SIGNED)) {
                _init_tier0(v, vs->width, flags, vs->lo, vs->hi);
                rc = 0;
            } else if (vs->width == 32 && !(flags & VAR_SIGNED)) {
                rc = _init_tier1(ctx, v, vs->width, flags, vs->lo, vs->hi);
            } else if (vs->width <= 64) {
                rc = _init_tier1(ctx, v, vs->width, flags, vs->lo, vs->hi);
            } else {
                /* Not searchable — see dvs_solver_compile's variable loop. */
                return DVS_COMPILE_UNSUPPORTED_WIDTH;
            }
            if (rc != 0) return -1;

            /* Update n_vars to include this and any gaps */
            if (id + 1 > ctx->n_vars)
                ctx->n_vars = id + 1;
        }
        vref = vs->next;
    }

    /* ---- Groups ----
     * The variables this add declares belong to the guard's group, or to
     * none. Before any constraint is compiled, so the members' absent values
     * are in force when the constraints first propagate. */
    if (ctx->grp_of) _grp_forget_from(ctx, init_base_n_vars);
    if (guard != EXPR_NULL
            && _grp_add_members(ctx, guard, init_base_n_vars, ctx->n_vars) != 0)
        return -1;

    /* ---- Conflicts with the relations already in force ----
     * Found before the constraints compile, and kept apart from the bounds
     * (dvs_relate.h). They still compile: the scope's state must hold them. */
    if (guard == EXPR_NULL) {
        _rel_collect_all(ctx, aux_sp);
        (void)dvs_relate_check(ctx);
    }

    /* ---- Compile new constraints ---- */
    dvs_expr_t cref = aux_sp->constraints_head;
    while (cref != EXPR_NULL) {
        ConstraintSpec *cs = (ConstraintSpec *)dvs_pool_ptr(&aux_sp->pool, cref);
        int r = guard == EXPR_NULL ? _compile_constraint(ctx, aux_sp, cs->root)
                                   : _compile_gated_constraint(ctx, aux_sp, cs->root, guard);
        if (r < 0) return -2;  /* UNSAT at compile time */
        if (r == 0) { n_uncompiled++; _log_uncompiled(ctx, aux_sp, cs->root); }
        cref = cs->next;
    }

    /* ---- Compile new AllDifferent constraints ---- */
    dvs_expr_t adref = aux_sp->allDiff_head;
    while (adref != EXPR_NULL) {
        AllDiffSpec *ad = (AllDiffSpec *)dvs_pool_ptr(&aux_sp->pool, adref);
        uint32_t *vids = (uint32_t *)(ad + 1);
        uint32_t pref = prop_add_all_different(ctx, ad->n_vars, vids, 1);
        if (pref == EXPR_NULL) return -1;
        adref = ad->next;
    }

    /* ---- Compile new soft constraints ----
     * As dvs_solver_compile's SoftSpec walk: each gets an assumption
     * variable pinned to 1 that gates its body, ranked by its priority with
     * the softs of the compile and of earlier adds. The assumption arrays
     * are pool memory, so they are copied into larger ones; a restore puts
     * back the old (CheckpointMark). */
    if (aux_sp->n_softs > 0) {
        uint32_t old_n = ctx->n_assumptions, ns = old_n + aux_sp->n_softs;
        uint32_t av_ref = dvs_spool_alloc(&ctx->pool, ns * (uint32_t)sizeof(uint32_t),
                                          (uint32_t)_Alignof(uint32_t));
        uint32_t ap_ref = dvs_spool_alloc(&ctx->pool, ns * (uint32_t)sizeof(uint32_t),
                                          (uint32_t)_Alignof(uint32_t));
        uint32_t aa_ref = dvs_spool_alloc(&ctx->pool,
                                          DVS_SOFT_WORDS(ns) * (uint32_t)sizeof(uint64_t),
                                          (uint32_t)_Alignof(uint64_t));
        if (av_ref == EXPR_NULL || ap_ref == EXPR_NULL || aa_ref == EXPR_NULL) return -1;
        uint32_t *av = (uint32_t *)dvs_spool_ptr(&ctx->pool, av_ref);
        uint32_t *ap = (uint32_t *)dvs_spool_ptr(&ctx->pool, ap_ref);
        uint64_t *aa = (uint64_t *)dvs_spool_ptr(&ctx->pool, aa_ref);
        memset(aa, 0, DVS_SOFT_WORDS(ns) * sizeof *aa);
        if (old_n) {
            memcpy(av, ctx->assumption_var_ids, old_n * sizeof *av);
            memcpy(ap, ctx->assumption_priorities, old_n * sizeof *ap);
            memcpy(aa, ctx->assumption_active, DVS_SOFT_WORDS(old_n) * sizeof *aa);
        }
        ctx->assumption_var_ids = av;
        ctx->assumption_priorities = ap;
        ctx->assumption_active = aa;
        for (dvs_expr_t sref = aux_sp->softs_head; sref != EXPR_NULL; ) {
            SoftSpec *ss = (SoftSpec *)dvs_pool_ptr(&aux_sp->pool, sref);
            uint32_t avar_id = ctx->n_vars;
            if (!dvs_ctx_room(ctx, 1)) return -1;
            Variable *v = &ctx->vars[avar_id];
            v->lo = 1; v->hi = 1;             /* pinned to 1 = active */
            v->width = 1; v->flags = 0;
            v->holes_offset = 0; v->_pad = 0;
            ctx->n_vars = avar_id + 1;
            if (ctx->watcher_heads) ctx->watcher_heads[avar_id] = EXPR_NULL;
            uint32_t aidx = ctx->n_assumptions++;
            av[aidx] = avar_id;
            ap[aidx] = ss->priority;
            dvs_soft_activate(ctx, aidx);
            /* A body that cannot be compiled gated is counted, not dropped. */
            if (_compile_gated_constraint(ctx, aux_sp, ss->root, avar_id) == 0) {
                n_uncompiled++;
                _log_uncompiled(ctx, aux_sp, ss->root);
            }
            sref = ss->next;
        }
    }

    /* ---- Relations under a condition (dvs_relate.h) ---- */
    if (!ctx->rel_conflict && dvs_relate_watch(ctx) != 0) return -1;

    /* ---- Store new distributions ----
     * As dvs_solver_compile's DistSpec walk (constant entries only, checked
     * above). Of a variable's records the first added wins: one compiled or
     * added earlier keeps its slot, and of this problem's the last in the
     * (newest-first) list is taken. */
    if (aux_sp->n_dists > 0) {
        dvs_ctx_enable_dists(ctx);
        if (!ctx->dist_offsets) return -1;
        for (dvs_expr_t dref = aux_sp->dists_head; dref != EXPR_NULL; ) {
            const DistSpec *ds = (const DistSpec *)dvs_pool_ptr(&aux_sp->pool, dref);
            uint32_t vid = _resolve(ctx, ds->var_id);
            dvs_expr_t next = ds->next;
            int older = 0;
            for (dvs_expr_t o = next; o != EXPR_NULL && !older; ) {
                const DistSpec *os = (const DistSpec *)dvs_pool_ptr(&aux_sp->pool, o);
                older = _resolve(ctx, os->var_id) == vid;
                o = os->next;
            }
            if (older || vid >= ctx->n_vars || ctx->dist_offsets[vid] != 0) {
                dref = next;
                continue;
            }
            uint32_t ne = ds->n_entries;
            const dvs_dist_entry_t *src = (const dvs_dist_entry_t *)(ds + 1);
            uint32_t dm_ref = dvs_spool_alloc(&ctx->pool,
                (uint32_t)sizeof(DistMeta) + ne * (uint32_t)sizeof(DistMetaEntry),
                (uint32_t)_Alignof(DistMeta));
            if (dm_ref == EXPR_NULL) return -1;
            DistMeta *dm = (DistMeta *)dvs_spool_ptr(&ctx->pool, dm_ref);
            dm->n_entries = ne;
            dm->_pad = 0;
            DistMetaEntry *dme = (DistMetaEntry *)(dm + 1);
            uint64_t cum = 0;
            for (uint32_t i = 0; i < ne; i++) {
                dme[i].lo = src[i].lo;
                dme[i].hi = src[i].hi;
                dme[i].weight = src[i].weight;
                dme[i].is_per_value = src[i].is_per_value;
                dme[i]._dmpad[0] = dme[i]._dmpad[1] = dme[i]._dmpad[2] = 0;
                /* := weighs each value, :/ the whole range */
                uint64_t ew = src[i].weight == 0 ? 0
                    : src[i].is_per_value
                        ? (uint64_t)src[i].weight * ((uint64_t)(src[i].hi - src[i].lo) + 1u)
                        : (uint64_t)src[i].weight;
                cum += ew;
                dme[i].cum_weight = cum;
            }
            ctx->dist_offsets[vid] = dm_ref;
            dref = next;
        }
    }

    /* ---- Inside a checkpoint scope, log the bounds compile set ----
     * A constraint compiled to a bound tightening has no propagator: if a
     * reset rewound the scope's trail, nothing would re-derive it. Taken
     * before propagation, so no consequence of a soft constraint is fixed. */
    if (ctx->n_checkpoints > 0) {
        for (TrailEntry *t = ctx->trail_top; t && t != add_trail_top; t = t->prev) {
            if (t->kind != TRAIL_LB && t->kind != TRAIL_UB) continue;
            const Variable *tv = &ctx->vars[t->var_id];
            int is_lb = t->kind == TRAIL_LB;
            if (dvs_scope_log_bound(ctx, t->var_id, is_lb,
                                    is_lb ? var_lo64(ctx, tv) : var_hi64(ctx, tv)) != 0)
                return -1;
        }
    }

    /* ---- At the root, the bounds compile set join the reset snapshot ----
     * Outside every checkpoint the constraint is permanent, but a bound
     * tightening has no propagator to re-derive it: the next reset restored
     * the snapshot and dropped it, so `(assert (= a #x5)) (check-sat)
     * (check-sat)` answered the second from a context without it. New
     * variables are snapshotted whole below. */
    if (ctx->n_checkpoints == 0 && ctx->initial_vars) {
        for (TrailEntry *t = ctx->trail_top; t && t != add_trail_top; t = t->prev) {
            if (t->kind != TRAIL_LB && t->kind != TRAIL_UB) continue;
            uint32_t id = t->var_id;
            if (id >= init_base_n_vars || id >= ctx->initial_n_vars) continue;
            const Variable *v = &ctx->vars[id];
            Variable *iv = &ctx->initial_vars[id];
            if (VAR_IS_TIER0(v->flags)) {
                iv->lo = v->lo;
                iv->hi = v->hi;
            } else if (VAR_IS_TIER1(v->flags) && v->holes_offset && iv->holes_offset) {
                *(WideBounds64 *)dvs_spool_ptr(&ctx->pool, iv->holes_offset) =
                    *(const WideBounds64 *)dvs_spool_ptr(&ctx->pool, v->holes_offset);
            }
        }
    }

    if (_snapshot_added_vars(ctx, init_base_n_vars) < 0) return -1;

    /* ---- Run propagation to fixpoint ----
     * Not with soft constraints in the context: propagated active, they
     * conflict with each other or a hard constraint, which only the solve
     * resolves by relaxing them (dvs_solver_compile does not propagate). */
    if (ctx->rel_conflict) return -2;      /* refuted: nothing to propagate */
    if (ctx->n_assumptions > 0) return n_uncompiled;
    PropResult pr = dvs_solver_propagate(ctx);
    if (pr == PROP_CONFLICT && ctx->prop_aborted) {
        /* Abandoned (trail cap), not refuted: leave the verdict to the solve,
         * which re-propagates under its own deadline. */
        ctx->prop_aborted = 0;
        return n_uncompiled + 1;
    }
    if (pr == PROP_CONFLICT) return -2;

    return n_uncompiled;
}

/* ------------------------------------------------------------------ */
/* dvs_solver_add_array_vars — bulk-create element variables               */
/* ------------------------------------------------------------------ */

int dvs_solver_add_array_vars(dvs_ctx_t *ctx,
                          uint32_t elem_var_base,
                          uint32_t n_elems,
                          uint8_t  width,
                          uint8_t  is_signed,
                          int64_t  lo,
                          int64_t  hi) {
    /* Only CDCL serves this (dvs_engine.h). */
    if (dvs_engine_need_cdcl(ctx) != 0) return -1;
    uint32_t end = elem_var_base + n_elems;
    /* New variables only: initialising an id the context has would reset a
     * variable propagators already watch, the compile's own included (B118). */
    if (elem_var_base < ctx->n_vars) return DVS_COMPILE_BAD_VAR;
    if (end < elem_var_base || dvs_ctx_reserve_vars(ctx, end) != 0) return -1;

    uint8_t flags = VAR_DECLARED | (is_signed ? VAR_SIGNED : 0);
    for (uint32_t i = elem_var_base; i < end; i++) {
        Variable *v = &ctx->vars[i];
        int rc;
        if (width < 32) {
            _init_tier0(v, width, flags, lo, hi);
            rc = 0;
        } else if (width == 32 && is_signed) {
            _init_tier0(v, width, flags, lo, hi);
            rc = 0;
        } else if (width == 32 && !is_signed) {
            rc = _init_tier1(ctx, v, width, flags, lo, hi);
        } else if (width <= 64) {
            rc = _init_tier1(ctx, v, width, flags, lo, hi);
        } else {
            /* Not searchable — see dvs_solver_compile's variable loop. */
            return DVS_COMPILE_UNSUPPORTED_WIDTH;
        }
        if (rc != 0) return -1;
        if (ctx->watcher_heads) ctx->watcher_heads[i] = EXPR_NULL;
    }
    if (end > ctx->n_vars) ctx->n_vars = end;
    if (ctx->grp_of) _grp_forget_from(ctx, elem_var_base);
    return _snapshot_added_vars(ctx, elem_var_base);
}

