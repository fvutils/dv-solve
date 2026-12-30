/*
 * dvs_solver_validate_model — post-solve sanity check.
 *
 * Walks every top-level ConstraintSpec in the original dvs_problem_t and
 * evaluates its root expression under the current variable assignment.
 * A 0 value means the constraint is violated; this catches silent
 * constraint-drop bugs that the compile path would otherwise hide
 * behind a DVS_SOLVE_OK result.
 *
 * Expressions are evaluated under the builder API's SystemVerilog sizing
 * and signedness rules (dvs_sv.h), independently of the engines (which run on
 * the SV-elaborated problem). Expressions involving arrays / sums /
 * countones / clog2, a division by zero, or a type wider than 64 bits are
 * skipped (skip flag) rather than misreported.
 */
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdio.h>
#include <stdarg.h>
#include "dvs_ctx.h"
#include "dvs_problem.h"

/* The engines read a node's 32-bit `kind` through an ExprKind pointer. */
_Static_assert(sizeof(ExprKind) == sizeof(uint32_t), "ExprKind is 32 bits");
#include "dvs_sv.h"
#include "dvs_i128.h"

/* Walk an expression tree and check whether it references any aux var
 * whose current domain is wider than a singleton. Such a constraint may
 * be unfinished by propagation rather than truly violated; treating it
 * as a violation produces false positives. */
static int _has_loose_aux(const dvs_ctx_t *ctx, const dvs_problem_t *sp,
                           dvs_expr_t ref) {
    if (ref == EXPR_NULL) return 0;
    ExprKind k = *(ExprKind *)dvs_pool_ptr(&sp->pool, ref);
    switch (k) {
    case EXPR_VAR: {
        ExprVar *ev = (ExprVar *)dvs_pool_ptr(&sp->pool, ref);
        if (ev->var_id >= ctx->n_vars) return 0;
        uint32_t resolved = ev->var_id;
        if (ctx->var_alias) {
            while (ctx->var_alias[resolved] != resolved)
                resolved = ctx->var_alias[resolved];
        }
        const Variable *v = &ctx->vars[resolved];
        if (!(v->flags & VAR_AUX)) return 0;
        int64_t lo = var_lo64(ctx, v);
        int64_t hi = var_hi64(ctx, v);
        return lo != hi;
    }
    case EXPR_BINARY: {
        ExprBinary *eb = (ExprBinary *)dvs_pool_ptr(&sp->pool, ref);
        return _has_loose_aux(ctx, sp, eb->lhs)
            || _has_loose_aux(ctx, sp, eb->rhs);
    }
    case EXPR_UNARY: {
        ExprUnary *eu = (ExprUnary *)dvs_pool_ptr(&sp->pool, ref);
        return _has_loose_aux(ctx, sp, eu->operand);
    }
    case EXPR_ITE: {
        ExprITE *ei = (ExprITE *)dvs_pool_ptr(&sp->pool, ref);
        return _has_loose_aux(ctx, sp, ei->cond)
            || _has_loose_aux(ctx, sp, ei->then_e)
            || _has_loose_aux(ctx, sp, ei->else_e);
    }
    case EXPR_EXTEND: {
        ExprExtend *ee = (ExprExtend *)dvs_pool_ptr(&sp->pool, ref);
        return _has_loose_aux(ctx, sp, ee->operand);
    }
    case EXPR_CAST: {
        ExprCast *ec = (ExprCast *)dvs_pool_ptr(&sp->pool, ref);
        return _has_loose_aux(ctx, sp, ec->operand);
    }
    case EXPR_EXTRACT: {
        ExprExtract *ex = (ExprExtract *)dvs_pool_ptr(&sp->pool, ref);
        return _has_loose_aux(ctx, sp, ex->operand);
    }
    case EXPR_CONCAT: {
        ExprConcat *ec = (ExprConcat *)dvs_pool_ptr(&sp->pool, ref);
        return _has_loose_aux(ctx, sp, ec->hi)
            || _has_loose_aux(ctx, sp, ec->lo);
    }
    default: return 0;
    }
}


/* ------------------------------------------------------------------ */
/* SystemVerilog evaluation (IEEE 1800 sizing and signedness)          */
/*                                                                     */
/* An INDEPENDENT implementation of the rules in dvs_sv.h: the engines */
/* run on the elaborated problem, the validator evaluates the problem  */
/* the caller built. Every value below is a 2's-complement number of a */
/* known (width, signedness) type, held already wrapped to that type.  */
/* A constraint that needs a wider type than the evaluator holds,      */
/* divides by zero, or uses a construct it does not model is SKIPPED,  */
/* never reported.                                                     */
/* ------------------------------------------------------------------ */

/* Values are held in the widest integer the compiler offers: 128 bits where
 * available (so a 65..128-bit SMT-LIB constant or context still evaluates),
 * else 64 (MSVC, or -DDVS_NO_INT128; see dvs_i128.h). A type wider than that
 * is SKIPPED -- never misreported. */
#if defined(DVS_HAVE_INT128)
typedef __int128          VI;
typedef unsigned __int128 VU;
#define V_MAXW 128
#else
typedef int64_t           VI;
typedef uint64_t          VU;
#define V_MAXW 64
#endif

typedef struct { uint32_t w; uint8_t s; } VTy;

static VU _mask_for(uint32_t w) {
    if (w == 0 || w >= V_MAXW) return ~(VU)0;
    return ((VU)1 << w) - 1;
}

/* The value of pattern `u` read as a `w`-bit number of signedness `s`. */
static VI _wrap(VU u, uint32_t w, uint8_t s) {
    if (w == 0 || w >= V_MAXW) return (VI)u;
    VU m = ((VU)1 << w) - 1;
    u &= m;
    if (s && ((u >> (w - 1)) & 1u)) u |= ~m;
    return (VI)u;
}

static const Variable *_var_of(const dvs_ctx_t *ctx, uint32_t id) {
    uint32_t r = id;
    if (ctx->var_alias) {
        while (ctx->var_alias[r] != r) r = ctx->var_alias[r];
    }
    return &ctx->vars[r];
}

/* Nested deeper than the stack can hold: the constraint is skipped, as one
 * with a node the validator does not evaluate is. The guard is a cache, so
 * writing it through the const context is harmless. */
static int _deep(const dvs_ctx_t *ctx) {
    return dvs_stack_low((dvs_stack_guard_t *)&ctx->stack_guard);
}

static int _vis_arith(dvs_binop_t op) {
    switch (op) {
    case DVS_BIN_ADD: case DVS_BIN_SUB: case DVS_BIN_MUL: case DVS_BIN_DIV: case DVS_BIN_MOD:
    case DVS_BIN_BAND: case DVS_BIN_BOR: case DVS_BIN_BXOR:
        return 1;
    default:
        return 0;
    }
}

/* Self-determined type of a node. */
/* A wide var split into 64-bit limb vars (item B2): its slot holds limb 0 at
 * width 64, so the declared width and value come from the split table. */
static const DvsWideSplit *_split_of(const dvs_ctx_t *ctx, uint32_t id) {
    for (uint32_t i = 0; i < ctx->n_wide_split; i++)
        if (ctx->wide_split[i].var == id) return &ctx->wide_split[i];
    return NULL;
}

static VTy _vtype(const dvs_ctx_t *ctx, const dvs_problem_t *sp, dvs_expr_t ref,
                  int *skip) {
    VTy t = { 1, 0 };
    ((dvs_ctx_t *)ctx)->ev_steps++;
    if (ref == EXPR_NULL || _deep(ctx)) { *skip = 1; return t; }
    ExprKind k = *(ExprKind *)dvs_pool_ptr(&sp->pool, ref);
    switch (k) {
    case EXPR_VAR: {
        ExprVar *ev = (ExprVar *)dvs_pool_ptr(&sp->pool, ref);
        if (ev->var_id >= ctx->n_vars) { *skip = 1; return t; }
        const DvsWideSplit *ws = _split_of(ctx, ev->var_id);
        t.w = ws ? ws->width : ctx->vars[ev->var_id].width;
        t.s = (!ws && (ctx->vars[ev->var_id].flags & VAR_SIGNED)) ? 1 : 0;
        break;
    }
    case EXPR_CONST: {
        uint32_t w; uint8_t s;
        dvs_sv_const_type((ExprConst *)dvs_pool_ptr(&sp->pool, ref), &w, &s);
        t.w = w; t.s = s;
        break;
    }
    case EXPR_CONST_WIDE: {
        const ExprConstWide *ec = (const ExprConstWide *)dvs_pool_ptr(&sp->pool, ref);
        t.w = (uint32_t)ec->width;
        t.s = ec->is_signed ? 1 : 0;
        break;
    }
    case EXPR_BINARY: {
        ExprBinary *eb = (ExprBinary *)dvs_pool_ptr(&sp->pool, ref);
        if (_vis_arith(eb->op)) {
            VTy a = _vtype(ctx, sp, eb->lhs, skip);
            VTy b = _vtype(ctx, sp, eb->rhs, skip);
            t.w = a.w > b.w ? a.w : b.w;
            t.s = (uint8_t)(a.s && b.s);
        } else if (eb->op == DVS_BIN_LSHIFT || eb->op == DVS_BIN_RSHIFT ||
                   eb->op == DVS_BIN_ASHR) {
            t = _vtype(ctx, sp, eb->lhs, skip);
        } else if (eb->op == DVS_BIN_LSHR) {
            t.w = _vtype(ctx, sp, eb->lhs, skip).w;
        } else if (dvs_binop_is_typed(eb->op) && !dvs_binop_is_typed_cmp(eb->op)) {
            VTy a = _vtype(ctx, sp, eb->lhs, skip);
            VTy b = _vtype(ctx, sp, eb->rhs, skip);
            t.w = a.w > b.w ? a.w : b.w;
            t.s = (uint8_t)dvs_binop_typed_signed(eb->op);
        }
        break;
    }
    case EXPR_UNARY: {
        ExprUnary *eu = (ExprUnary *)dvs_pool_ptr(&sp->pool, ref);
        if (eu->op != DVS_UN_NOT) t = _vtype(ctx, sp, eu->operand, skip);
        break;
    }
    case EXPR_ITE: {
        ExprITE *ei = (ExprITE *)dvs_pool_ptr(&sp->pool, ref);
        VTy a = _vtype(ctx, sp, ei->then_e, skip);
        VTy b = _vtype(ctx, sp, ei->else_e, skip);
        t.w = a.w > b.w ? a.w : b.w;
        t.s = (uint8_t)(a.s && b.s);
        break;
    }
    case EXPR_EXTEND: {
        ExprExtend *ee = (ExprExtend *)dvs_pool_ptr(&sp->pool, ref);
        t.w = ee->to_bits;
        t.s = _vtype(ctx, sp, ee->operand, skip).s;
        break;
    }
    case EXPR_SV_CAST: {
        ExprSvCast *ec = (ExprSvCast *)dvs_pool_ptr(&sp->pool, ref);
        t.w = ec->to_bits;
        t.s = ec->dst_signed ? 1 : 0;
        break;
    }
    case EXPR_CAST: {
        ExprCast *ec = (ExprCast *)dvs_pool_ptr(&sp->pool, ref);
        t.w = ec->to_bits;
        t.s = ec->to_signed ? 1 : 0;
        break;
    }
    case EXPR_EXTRACT: {
        ExprExtract *ex = (ExprExtract *)dvs_pool_ptr(&sp->pool, ref);
        t.w = (uint32_t)(ex->hi_bit - ex->lo_bit + 1);
        break;
    }
    case EXPR_CONCAT: {
        ExprConcat *ec = (ExprConcat *)dvs_pool_ptr(&sp->pool, ref);
        t.w = (uint32_t)(_vtype(ctx, sp, ec->hi, skip).w + ec->lo_width);
        break;
    }
    default:
        break;      /* comparisons, connectives, membership: 1-bit unsigned */
    }
    if (t.w == 0) t.w = 1;
    return t;
}

static VI _ev(const dvs_ctx_t *ctx, const dvs_problem_t *sp, dvs_expr_t ref,
              uint32_t W, uint8_t S, int *skip);

/* Truth value of a node evaluated in its own type. */
static int _truth(const dvs_ctx_t *ctx, const dvs_problem_t *sp, dvs_expr_t ref,
                  int *skip) {
    VTy t = _vtype(ctx, sp, ref, skip);
    if (*skip) return 0;
    if (t.w > V_MAXW) { *skip = 1; return 0; }
    return _ev(ctx, sp, ref, t.w, t.s, skip) != 0;
}

/* An operand of a typed operator: its own value, read with the operator's
 * signedness `s` and extended to w by it. */
static VI _typed_opnd(const dvs_ctx_t *ctx, const dvs_problem_t *sp, dvs_expr_t r,
                      uint32_t w, uint8_t s, int *skip) {
    VTy t = _vtype(ctx, sp, r, skip);
    if (*skip) return 0;
    if (t.w > V_MAXW || w > V_MAXW) { *skip = 1; return 0; }
    VI v = _ev(ctx, sp, r, t.w, t.s, skip);
    if (*skip) return 0;
    return _wrap((VU)_wrap((VU)v & _mask_for(t.w), t.w, s), w, s);
}

/* A typed operator (DVS_BIN_ULT .. DVS_BIN_LSHR) at its own type; division
 * by zero as SMT-LIB defines it. */
static VI _typed(const dvs_ctx_t *ctx, const dvs_problem_t *sp, const ExprBinary *eb,
                 int *skip) {
    int op = eb->op;
    VTy a = _vtype(ctx, sp, eb->lhs, skip);
    VTy b = _vtype(ctx, sp, eb->rhs, skip);
    if (*skip) return 0;
    uint8_t s = (uint8_t)dvs_binop_typed_signed(op);
    if (op == DVS_BIN_LSHR) {
        uint32_t w = a.w;
        VU x = (VU)_typed_opnd(ctx, sp, eb->lhs, w, 0, skip) & _mask_for(w);
        VU n = (VU)_typed_opnd(ctx, sp, eb->rhs, b.w, 0, skip) & _mask_for(b.w);
        if (*skip) return 0;
        return n >= w ? 0 : _wrap(x >> (int)n, w, 0);
    }
    uint32_t w = a.w > b.w ? a.w : b.w;
    VI x = _typed_opnd(ctx, sp, eb->lhs, w, s, skip);
    VI y = _typed_opnd(ctx, sp, eb->rhs, w, s, skip);
    if (*skip) return 0;
    VU M = _mask_for(w), ux = (VU)x & M, uy = (VU)y & M;
    switch (op) {
    case DVS_BIN_ULT: return ux <  uy;
    case DVS_BIN_ULE: return ux <= uy;
    case DVS_BIN_UGT: return ux >  uy;
    case DVS_BIN_UGE: return ux >= uy;
    case DVS_BIN_SLT: return x <  y;
    case DVS_BIN_SLE: return x <= y;
    case DVS_BIN_SGT: return x >  y;
    case DVS_BIN_SGE: return x >= y;
    case DVS_BIN_UDIV: return _wrap(uy ? ux / uy : M, w, 0);
    case DVS_BIN_UREM: return _wrap(uy ? ux % uy : ux, w, 0);
    case DVS_BIN_SDIV:
        if (y == 0) return x < 0 ? 1 : -1;
        if (y == -1) return _wrap((VU)0 - (VU)x, w, 1);    /* MIN / -1 wraps */
        return _wrap((VU)(x / y), w, 1);
    case DVS_BIN_SREM:
        if (y == 0) return x;
        if (y == -1) return 0;
        return _wrap((VU)(x % y), w, 1);                   /* the dividend's sign */
    case DVS_BIN_SMOD: {
        if (y == 0) return x;
        VI r = y == -1 ? 0 : x % y;
        if (r != 0 && ((r < 0) != (y < 0))) r += y;        /* the divisor's sign */
        return _wrap((VU)r, w, 1);
    }
    default: *skip = 1; return 0;
    }
}

/* `l op r` for a comparison op, in the comparison's own context. */
static int _cmp(const dvs_ctx_t *ctx, const dvs_problem_t *sp, dvs_binop_t op,
                dvs_expr_t l, dvs_expr_t r, int *skip) {
    VTy a = _vtype(ctx, sp, l, skip);
    VTy b = _vtype(ctx, sp, r, skip);
    if (*skip) return 0;
    uint32_t w = a.w > b.w ? a.w : b.w;
    uint8_t  s = (uint8_t)(a.s && b.s);
    if (w > V_MAXW) { *skip = 1; return 0; }
    VI x = _ev(ctx, sp, l, w, s, skip);
    VI y = _ev(ctx, sp, r, w, s, skip);
    if (*skip) return 0;
    VU ux = (VU)x & _mask_for(w), uy = (VU)y & _mask_for(w);
    switch (op) {
    case DVS_BIN_EQ:  return ux == uy;
    case DVS_BIN_NEQ: return ux != uy;
    case DVS_BIN_LT:  return s ? x <  y : ux <  uy;
    case DVS_BIN_LTE: return s ? x <= y : ux <= uy;
    case DVS_BIN_GT:  return s ? x >  y : ux >  uy;
    case DVS_BIN_GTE: return s ? x >= y : ux >= uy;
    default: *skip = 1; return 0;
    }
}

static int _vtype_var_signed(const dvs_ctx_t *ctx, uint32_t vid) {
    return !_split_of(ctx, vid) && (ctx->vars[vid].flags & VAR_SIGNED);
}

/* A var's model value in its own type (exact), as get-value reads it. */
static VI _var_own(const dvs_ctx_t *ctx, uint32_t vid, int *skip) {
    if (vid >= ctx->n_vars) { *skip = 1; return 0; }
    if (ctx->ev_vids) {
        /* An override (dvs_expr_truth_at): the given values, in the var's
         * own type; a var without one is not judged. */
        uint32_t i0 = 0, i1 = ctx->ev_n;
        if (ctx->ev_map) {
            if (!ctx->ev_map[vid]) { *skip = 1; return 0; }
            i0 = ctx->ev_map[vid] - 1; i1 = i0 + 1;
        }
        for (uint32_t i = i0; i < i1 && i < ctx->ev_n; i++) {
            if (ctx->ev_vids[i] != vid) continue;
            const DvsWideSplit *ows = _split_of(ctx, vid);
            uint32_t w = ows ? ows->width : ctx->vars[vid].width;
            if (w > 64) { *skip = 1; return 0; }
            uint8_t s = ows ? 0 : ((ctx->vars[vid].flags & VAR_SIGNED) ? 1 : 0);
            return _wrap((VU)(uint64_t)ctx->ev_vals[i], w, s);
        }
        *skip = 1; return 0;
    }
    const DvsWideSplit *ws = _split_of(ctx, vid);
    if (ws) {
        /* Unsigned; read from the limbs, as get-value does. */
        if (ws->width > V_MAXW || ws->n_limbs > 2) { *skip = 1; return 0; }
        uint64_t lw[2] = { 0, 0 };
        if (dvs_solver_get_value_wide(ctx, vid, lw, ws->n_limbs) != 0) {
            *skip = 1; return 0;
        }
        VU u = 0;
        for (uint32_t i = ws->n_limbs; i-- > 0; )
            u = ((u << 32) << 32) | lw[i];
        return _wrap(u, ws->width, 0);
    }
    const Variable *dv = &ctx->vars[vid];
    if (dv->width > 64) { *skip = 1; return 0; }
    uint8_t vs = (dv->flags & VAR_SIGNED) ? 1 : 0;
    /* The model's value on either engine (dvs_engine.h). */
    int64_t v = dvs_solver_get_value(ctx, vid);
    /* An unsigned 64-bit var's bound is its bit pattern. */
    VI own = vs ? (VI)v : (VI)(VU)(uint64_t)v;
    own = _wrap((VU)own, dv->width, vs);
    return own;
}

static VI _ev(const dvs_ctx_t *ctx, const dvs_problem_t *sp, dvs_expr_t ref,
              uint32_t W, uint8_t S, int *skip) {
    if (*skip) return 0;
    ((dvs_ctx_t *)ctx)->ev_steps++;
    if (ref == EXPR_NULL || W > V_MAXW || _deep(ctx)) { *skip = 1; return 0; }
    VU M = _mask_for(W);
    ExprKind k = *(ExprKind *)dvs_pool_ptr(&sp->pool, ref);
    switch (k) {
    case EXPR_CONST: {
        ExprConst *ec = (ExprConst *)dvs_pool_ptr(&sp->pool, ref);
        uint32_t cw; uint8_t cs;
        dvs_sv_const_type(ec, &cw, &cs);
        if (cw > V_MAXW) { *skip = 1; return 0; }
        /* The int64 `value` spells the constant's low 64 bits; a wider one is
         * sign-extended when signed, else zero-extended (the bit-blaster's
         * reading). Extend by the constant's own signedness, read per the
         * context. */
        VI own = cs ? (VI)ec->value : (VI)(VU)(uint64_t)ec->value;
        own = _wrap((VU)own, cw, cs);
        return _wrap((VU)own, W, S);
    }
    case EXPR_CONST_WIDE: {
        const ExprConstWide *ec = (const ExprConstWide *)dvs_pool_ptr(&sp->pool, ref);
        if (ec->width > V_MAXW) { *skip = 1; return 0; }
        VU u = 0;
        for (uint32_t i = ec->n_limbs; i-- > 0; )
            u = ((u << 32) << 32) | ec->limbs[i];   /* two steps: defined at 64 */
        VI own = _wrap(u, (uint32_t)ec->width, ec->is_signed ? 1 : 0);
        return _wrap((VU)own, W, S);
    }
    case EXPR_VAR: {
        ExprVar *ev = (ExprVar *)dvs_pool_ptr(&sp->pool, ref);
        VI own = _var_own(ctx, ev->var_id, skip);
        if (*skip) return 0;
        return _wrap((VU)own, W, S);
    }
    case EXPR_BINARY: {
        ExprBinary *eb = (ExprBinary *)dvs_pool_ptr(&sp->pool, ref);
        dvs_binop_t op = eb->op;
        if (dvs_binop_is_typed(op)) {
            /* Self-determined: its own type's value, extended to the context
             * by that type's signedness. */
            VTy t = _vtype(ctx, sp, ref, skip);
            VI v = _typed(ctx, sp, eb, skip);
            if (*skip) return 0;
            return _wrap((VU)_wrap((VU)v, t.w, t.s), W, S);
        }
        if (_vis_arith(op)) {
            VI a = _ev(ctx, sp, eb->lhs, W, S, skip);
            VI b = _ev(ctx, sp, eb->rhs, W, S, skip);
            if (*skip) return 0;
            VU ua = (VU)a & M, ub = (VU)b & M;
            switch (op) {
            case DVS_BIN_ADD:  return _wrap(ua + ub, W, S);
            case DVS_BIN_SUB:  return _wrap(ua - ub, W, S);
            case DVS_BIN_MUL:  return _wrap(ua * ub, W, S);
            case DVS_BIN_BAND: return _wrap(ua & ub, W, S);
            case DVS_BIN_BOR:  return _wrap(ua | ub, W, S);
            case DVS_BIN_BXOR: return _wrap(ua ^ ub, W, S);
            case DVS_BIN_DIV:
                if (ub == 0) { *skip = 1; return 0; }
                if (S) {
                    /* truncating; MIN / -1 traps in C and wraps here */
                    if (b == -1) return _wrap((VU)0 - (VU)a, W, S);
                    return _wrap((VU)(a / b), W, S);
                }
                return _wrap(ua / ub, W, S);
            case DVS_BIN_MOD:
                if (ub == 0) { *skip = 1; return 0; }
                if (S) {
                    if (b == -1) return 0;
                    return _wrap((VU)(a % b), W, S);   /* sign of dividend */
                }
                return _wrap(ua % ub, W, S);
            default: break;
            }
            *skip = 1; return 0;
        }
        if (op == DVS_BIN_LSHIFT || op == DVS_BIN_RSHIFT || op == DVS_BIN_ASHR) {
            VI a = _ev(ctx, sp, eb->lhs, W, S, skip);
            VTy rt = _vtype(ctx, sp, eb->rhs, skip);
            if (*skip) return 0;
            if (rt.w > V_MAXW) { *skip = 1; return 0; }
            /* The amount is self-determined and read unsigned. */
            VU sh = (VU)_ev(ctx, sp, eb->rhs, rt.w, rt.s, skip) & _mask_for(rt.w);
            if (*skip) return 0;
            if (op == DVS_BIN_ASHR && S) {
                /* `>>>` in a signed context: arithmetic shift of the
                 * context-width value, sign replicated; a is already the
                 * signed W-bit value. >= W bits leaves only the sign. */
                if (sh >= W) return a < 0 ? -1 : 0;
                return a >> (int)sh;       /* arithmetic on the signed VI */
            }
            if (sh >= W) return 0;
            VU ua = (VU)a & M;
            /* `>>` (and `>>>` unsigned) is LOGICAL on the context-width pattern. */
            return _wrap(op == DVS_BIN_LSHIFT ? (ua << (int)sh) : (ua >> (int)sh), W, S);
        }
        switch (op) {
        case DVS_BIN_EQ: case DVS_BIN_NEQ: case DVS_BIN_LT:
        case DVS_BIN_LTE: case DVS_BIN_GT: case DVS_BIN_GTE:
            return _cmp(ctx, sp, op, eb->lhs, eb->rhs, skip);
        /* Short-circuit: the first operand decides when it can, whatever
         * the second would give (an enum's validity is a 509-leaf || chain,
         * checked every call). */
        case DVS_BIN_AND:
            return _truth(ctx, sp, eb->lhs, skip) && _truth(ctx, sp, eb->rhs, skip);
        case DVS_BIN_OR:
            return _truth(ctx, sp, eb->lhs, skip) || _truth(ctx, sp, eb->rhs, skip);
        default:
            *skip = 1; return 0;
        }
    }
    case EXPR_UNARY: {
        ExprUnary *eu = (ExprUnary *)dvs_pool_ptr(&sp->pool, ref);
        if (eu->op == DVS_UN_NOT) return !_truth(ctx, sp, eu->operand, skip);
        VI a = _ev(ctx, sp, eu->operand, W, S, skip);
        if (*skip) return 0;
        if (eu->op == DVS_UN_NEG)    return _wrap((VU)0 - (VU)a, W, S);
        if (eu->op == DVS_UN_INVERT) return _wrap(~(VU)a, W, S);
        *skip = 1; return 0;
    }
    case EXPR_ITE: {
        ExprITE *ei = (ExprITE *)dvs_pool_ptr(&sp->pool, ref);
        int c = _truth(ctx, sp, ei->cond, skip);
        if (*skip) return 0;
        return _ev(ctx, sp, c ? ei->then_e : ei->else_e, W, S, skip);
    }
    case EXPR_EXTEND:
    case EXPR_SV_CAST: {
        /* Same layout: the operand's low from_bits bits, extended to to_bits,
         * typed (to_bits, operand signedness) for an extend and (to_bits,
         * dst_signed) for a cast. */
        ExprExtend *ee = (ExprExtend *)dvs_pool_ptr(&sp->pool, ref);
        VTy ot = _vtype(ctx, sp, ee->operand, skip);
        if (*skip) return 0;
        if (ot.w > V_MAXW || ee->to_bits > V_MAXW || ee->from_bits == 0) {
            *skip = 1; return 0;
        }
        uint8_t own_s = (k == EXPR_EXTEND) ? ot.s
                      : (((ExprSvCast *)(void *)ee)->dst_signed ? 1 : 0);
        VI o = _ev(ctx, sp, ee->operand, ot.w, ot.s, skip);
        if (*skip) return 0;
        VU bits = (VU)_wrap((VU)o, ee->from_bits, ee->sign_extend ? 1 : 0);
        if (!ee->sign_extend) bits &= _mask_for(ee->from_bits);
        return _wrap((VU)_wrap(bits, ee->to_bits, own_s), W, S);
    }
    case EXPR_CAST: {
        /* The operand at the wider of its own width and the cast's, at its
         * own signedness (an assignment-like context); its low to_bits bits
         * read at the cast's signedness. */
        ExprCast *ec = (ExprCast *)dvs_pool_ptr(&sp->pool, ref);
        VTy ot = _vtype(ctx, sp, ec->operand, skip);
        if (*skip) return 0;
        uint32_t ow = ot.w > ec->to_bits ? ot.w : ec->to_bits;
        if (ow > V_MAXW) { *skip = 1; return 0; }
        VI o = _ev(ctx, sp, ec->operand, ow, ot.s, skip);
        if (*skip) return 0;
        return _wrap((VU)_wrap((VU)o, ec->to_bits, ec->to_signed ? 1 : 0), W, S);
    }
    case EXPR_EXTRACT: {
        ExprExtract *ex = (ExprExtract *)dvs_pool_ptr(&sp->pool, ref);
        VTy ot = _vtype(ctx, sp, ex->operand, skip);
        if (*skip) return 0;
        if (ot.w > V_MAXW) { *skip = 1; return 0; }
        VI o = _ev(ctx, sp, ex->operand, ot.w, ot.s, skip);
        if (*skip) return 0;
        uint32_t w = (uint32_t)(ex->hi_bit - ex->lo_bit + 1);
        VI sh = ex->lo_bit < V_MAXW ? (o >> ex->lo_bit) : (o < 0 ? -1 : 0);
        return _wrap((VU)_wrap((VU)sh, w, 0), W, S);
    }
    case EXPR_CONCAT: {
        ExprConcat *ec = (ExprConcat *)dvs_pool_ptr(&sp->pool, ref);
        VTy ht = _vtype(ctx, sp, ec->hi, skip);
        VTy lt = _vtype(ctx, sp, ec->lo, skip);
        if (*skip) return 0;
        if (ht.w + ec->lo_width > V_MAXW || lt.w > V_MAXW) { *skip = 1; return 0; }
        VI h = _ev(ctx, sp, ec->hi, ht.w, ht.s, skip);
        VI l = _ev(ctx, sp, ec->lo, lt.w, lt.s, skip);
        if (*skip) return 0;
        VU own = (((VU)h & _mask_for(ht.w)) << ec->lo_width)
               | ((VU)l & _mask_for(ec->lo_width));
        return _wrap((VU)_wrap(own, (uint32_t)(ht.w + ec->lo_width), 0), W, S);
    }
    case EXPR_IN_RANGE: {
        /* Each comparison is its own SV context. */
        ExprInRange *ir = (ExprInRange *)dvs_pool_ptr(&sp->pool, ref);
        int a = _cmp(ctx, sp, DVS_BIN_GTE, ir->value, ir->lo, skip);
        int b = _cmp(ctx, sp, DVS_BIN_LTE, ir->value, ir->hi, skip);
        return a && b;
    }
    case EXPR_IN_SET: {
        ExprInSet *is = (ExprInSet *)dvs_pool_ptr(&sp->pool, ref);
        const dvs_expr_t *el = (const dvs_expr_t *)(is + 1);
        for (uint32_t i = 0; i < is->n_elems; i++) {
            if (_cmp(ctx, sp, DVS_BIN_EQ, is->value, el[i], skip)) return 1;
            if (*skip) return 0;
        }
        return 0;
    }
    case EXPR_IN_RANGES: {
        ExprInRanges *ir = (ExprInRanges *)dvs_pool_ptr(&sp->pool, ref);
        const dvs_expr_t *los = (const dvs_expr_t *)(ir + 1);
        const dvs_expr_t *his = los + ir->n_ranges;
        for (uint32_t i = 0; i < ir->n_ranges; i++) {
            if (_cmp(ctx, sp, DVS_BIN_GTE, ir->value, los[i], skip) &&
                _cmp(ctx, sp, DVS_BIN_LTE, ir->value, his[i], skip)) return 1;
            if (*skip) return 0;
        }
        return 0;
    }
    case EXPR_REACH: {
        /* Every step k is some edge: layer k is its source state, label k its
         * label, layer k+1 its target; values compare as int64 (as bb_reach). */
        const ExprReach *er = (const ExprReach *)dvs_pool_ptr(&sp->pool, ref);
        const uint32_t L = er->n_layers, F = er->n_fields, E = er->n_edges;
        const uint64_t nr = dvs_reach_n_refs(er);
        const dvs_expr_t *refs = dvs_reach_refs(er);
        const int64_t *st = dvs_reach_states(er), *lab = dvs_reach_labels(er);
        const uint32_t *from = dvs_reach_from(er), *to = dvs_reach_to(er);
        if (nr > (1u << 22)) { *skip = 1; return 0; }
        int64_t *x = (int64_t *)malloc((size_t)nr * sizeof *x);
        if (!x) { *skip = 1; return 0; }
        for (uint64_t i = 0; i < nr && !*skip; i++) {
            VTy t = _vtype(ctx, sp, refs[i], skip);
            if (*skip) break;
            if (t.w > 64) { *skip = 1; break; }
            x[i] = (int64_t)(uint64_t)(VU)_ev(ctx, sp, refs[i], t.w, t.s, skip);
        }
        int ok = !*skip;
        for (uint32_t k = 0; ok && k + 1 < L; k++) {
            const int64_t *a = x + (uint64_t)k * F, *b = a + F;
            int64_t lk = x[(uint64_t)L * F + k];
            int found = 0;
            for (uint32_t e = 0; e < E && !found; e++) {
                if (lab[e] != lk) continue;
                const int64_t *sf = st + (uint64_t)from[e] * F, *stt = st + (uint64_t)to[e] * F;
                found = !memcmp(a, sf, (size_t)F * 8u) && !memcmp(b, stt, (size_t)F * 8u);
            }
            ok = found;
        }
        free(x);
        return *skip ? 0 : ok;
    }
    case EXPR_ARRAY_SELECT: {
        /* r == base[idx]. An out-of-range index, or a result and element of
         * different signedness that differ, is not judged (skip). */
        const ExprArraySelect *as =
            (const ExprArraySelect *)dvs_pool_ptr(&sp->pool, ref);
        VTy it = _vtype(ctx, sp, as->index, skip);
        if (*skip || it.w > V_MAXW) { *skip = 1; return 0; }
        VI idx = _ev(ctx, sp, as->index, it.w, it.s, skip);
        if (*skip) return 0;
        if (idx < 0 || idx >= (VI)as->n_elems) { *skip = 1; return 0; }
        const ExprVar *rv = (const ExprVar *)dvs_pool_ptr(&sp->pool, as->result);
        if (rv->kind != EXPR_VAR) { *skip = 1; return 0; }
        uint32_t eid = as->base_var_id + (uint32_t)idx;
        VI r = _var_own(ctx, rv->var_id, skip);
        VI e = _var_own(ctx, eid, skip);
        if (*skip) return 0;
        if (r == e) return 1;
        if (_vtype_var_signed(ctx, rv->var_id) != _vtype_var_signed(ctx, eid)) {
            *skip = 1; return 0;
        }
        return 0;
    }
    /* Constructs we don't evaluate: skip rather than misreport. */
    case EXPR_SUM:
    case EXPR_COUNTONES:
    case EXPR_CLOG2:
    default:
        *skip = 1;
        return 0;
    }
}

int dvs_expr_value(const dvs_ctx_t *ctx, const dvs_problem_t *sp, dvs_expr_t ref,
                   int64_t *v) {
    int skip = 0;
    VTy t = _vtype(ctx, sp, ref, &skip);
    if (skip || t.w > V_MAXW) return -1;
    VI x = _ev(ctx, sp, ref, t.w, t.s, &skip);
    if (skip) return -1;
    *v = (int64_t)(uint64_t)(VU)x;
    return 0;
}

int dvs_expr_bound(const dvs_ctx_t *ctx, const dvs_problem_t *sp, dvs_expr_t ref,
                   int64_t *v) {
    int skip = 0;
    VTy t = _vtype(ctx, sp, ref, &skip);
    if (skip || t.w > V_MAXW) return -1;
    VI x = _ev(ctx, sp, ref, t.w, t.s, &skip);
    *v = (int64_t)(uint64_t)(VU)x;
    return skip || (t.w > 64 && (x < 0 || x > INT64_MAX)) ? -1 : 0;
}

int dvs_expr_weight(const dvs_ctx_t *ctx, const dvs_problem_t *sp, dvs_expr_t ref,
                    uint32_t *v) {
    int skip = 0;
    VTy t = _vtype(ctx, sp, ref, &skip);
    if (skip || t.w > V_MAXW) return -1;
    VI x = _ev(ctx, sp, ref, t.w, t.s, &skip);
    if (skip) return -1;
    *v = t.s && x < 0 ? 0 : (VU)x > UINT32_MAX ? UINT32_MAX : (uint32_t)(VU)x;
    return 0;
}

int dvs_expr_truth(const dvs_ctx_t *ctx, const dvs_problem_t *sp, dvs_expr_t ref,
                   int *v) {
    int skip = 0;
    *v = _truth(ctx, sp, ref, &skip);
    return skip ? -1 : 0;
}

int dvs_expr_truth_at(dvs_ctx_t *ctx, const dvs_problem_t *sp, dvs_expr_t ref,
                      const uint32_t *vids, const int64_t *vals, uint32_t n) {
    const uint32_t *ov = ctx->ev_vids;
    const int64_t  *oa = ctx->ev_vals;
    uint32_t        on = ctx->ev_n;
    static const uint32_t none = 0;
    ctx->ev_vids = vids ? vids : &none;     /* n == 0: every var skips */
    ctx->ev_vals = vals;
    ctx->ev_n    = vids ? n : 0;
    int skip = 0;
    int t = _truth(ctx, sp, ref, &skip);
    ctx->ev_vids = ov; ctx->ev_vals = oa; ctx->ev_n = on;
    return skip ? -1 : t;
}

/* Kleene truth under a partial assignment: 0, 1, or 2 (unknown: it reads a
 * var without a value, or a node the evaluator skips). Connectives and a
 * boolean ITE decide when the known parts do; anything else is _truth. */
static int _t3(const dvs_ctx_t *ctx, const dvs_problem_t *sp, dvs_expr_t ref,
               dvs_expr_t *res) {
    /* *res: when 2, the smallest sub-tree with the same value under any
     * extension of the assignment (a decided ITE's branch, the undecided
     * side of a connective whose other side does not decide it) */
    *res = ref;
    ((dvs_ctx_t *)ctx)->ev_steps++;
    if (ref == EXPR_NULL || _deep(ctx)) return 2;
    ExprKind k = *(ExprKind *)dvs_pool_ptr(&sp->pool, ref);
    if (k == EXPR_BINARY) {
        const ExprBinary *eb = (const ExprBinary *)dvs_pool_ptr(&sp->pool, ref);
        if (eb->op == DVS_BIN_AND || eb->op == DVS_BIN_OR) {
            int dec = eb->op == DVS_BIN_OR;          /* the value that decides */
            dvs_expr_t ra, rb;
            int a = _t3(ctx, sp, eb->lhs, &ra);
            if (a == dec) return dec;
            int b = _t3(ctx, sp, eb->rhs, &rb);
            if (b == dec) return dec;
            if (a == 2 && b != 2) *res = ra;
            else if (b == 2 && a != 2) *res = rb;
            return (a == 2 || b == 2) ? 2 : !dec;
        }
    } else if (k == EXPR_UNARY) {
        const ExprUnary *eu = (const ExprUnary *)dvs_pool_ptr(&sp->pool, ref);
        if (eu->op == DVS_UN_NOT) {
            dvs_expr_t ra;
            int a = _t3(ctx, sp, eu->operand, &ra);
            return a == 2 ? 2 : !a;
        }
    } else if (k == EXPR_ITE) {
        const ExprITE *ei = (const ExprITE *)dvs_pool_ptr(&sp->pool, ref);
        dvs_expr_t rc, ra;
        int c = _t3(ctx, sp, ei->cond, &rc);
        if (c != 2) return _t3(ctx, sp, c ? ei->then_e : ei->else_e, res);
        int a = _t3(ctx, sp, ei->then_e, &ra);
        if (a == 2) return 2;
        return _t3(ctx, sp, ei->else_e, &ra) == a ? a : 2;
    }
    int skip = 0;
    int t = _truth(ctx, sp, ref, &skip);
    return skip ? 2 : t;
}

int dvs_expr_truth3_at(dvs_ctx_t *ctx, const dvs_problem_t *sp, dvs_expr_t ref,
                       const uint32_t *vids, const int64_t *vals, uint32_t n) {
    return dvs_expr_truth3r_at(ctx, sp, ref, vids, vals, n, NULL);
}

int dvs_expr_truth3r_at(dvs_ctx_t *ctx, const dvs_problem_t *sp, dvs_expr_t ref,
                        const uint32_t *vids, const int64_t *vals, uint32_t n,
                        dvs_expr_t *res) {
    const uint32_t *ov = ctx->ev_vids;
    const int64_t  *oa = ctx->ev_vals;
    uint32_t        on = ctx->ev_n;
    static const uint32_t none = 0;
    ctx->ev_vids = vids ? vids : &none;
    ctx->ev_vals = vals;
    ctx->ev_n    = vids ? n : 0;
    dvs_expr_t r;
    int t = _t3(ctx, sp, ref, &r);
    if (res) *res = t == 2 ? r : ref;
    ctx->ev_vids = ov; ctx->ev_vals = oa; ctx->ev_n = on;
    return t;
}

int dvs_expr_value_at(dvs_ctx_t *ctx, const dvs_problem_t *sp, dvs_expr_t ref,
                      const uint32_t *vids, const int64_t *vals, uint32_t n,
                      int64_t *v) {
    const uint32_t *ov = ctx->ev_vids;
    const int64_t  *oa = ctx->ev_vals;
    uint32_t        on = ctx->ev_n;
    static const uint32_t none = 0;
    ctx->ev_vids = vids ? vids : &none;
    ctx->ev_vals = vals;
    ctx->ev_n    = vids ? n : 0;
    int rc = dvs_expr_value(ctx, sp, ref, v);
    ctx->ev_vids = ov; ctx->ev_vals = oa; ctx->ev_n = on;
    return rc;
}

/* Compact expression-tree dumper for diagnostics: a single-line
 * s-expression, truncated at depth 16 and at the buffer size. It builds the
 * whole line in memory so a caller can emit it with one write (parallel
 * solver processes then do not interleave their lines). With `show_vals`
 * each variable prints its current value (`v3[w8]=5`); without, it prints
 * its id and width only (`v3[w8]`). */
typedef struct { char *buf; size_t n, len; } DumpBuf;

static void _dput(DumpBuf *d, const char *fmt, ...) {
    if (d->len + 1 >= d->n) return;
    va_list ap;
    va_start(ap, fmt);
    int w = vsnprintf(d->buf + d->len, d->n - d->len, fmt, ap);
    va_end(ap);
    if (w < 0) return;
    d->len += (size_t)w;
    if (d->len >= d->n) d->len = d->n - 1;
}

static void _dump_expr(const dvs_ctx_t *ctx, const dvs_problem_t *sp,
                        dvs_expr_t ref, DumpBuf *d, int show_vals, int depth) {
    if (depth > 16) { _dput(d, "..."); return; }
    if (ref == EXPR_NULL) { _dput(d, "<null>"); return; }
    ExprKind k = *(ExprKind *)dvs_pool_ptr(&sp->pool, ref);
    switch (k) {
    case EXPR_CONST: {
        ExprConst *ec = (ExprConst *)dvs_pool_ptr(&sp->pool, ref);
        _dput(d, "%lld", (long long)ec->value);
        return;
    }
    case EXPR_CONST_WIDE: {
        const ExprConstWide *ec = (const ExprConstWide *)dvs_pool_ptr(&sp->pool, ref);
        _dput(d, "%u'h", ec->width);
        for (uint32_t i = ec->n_limbs; i-- > 0; )
            _dput(d, i + 1 == ec->n_limbs ? "%llx" : "%016llx",
                  (unsigned long long)ec->limbs[i]);
        return;
    }
    case EXPR_VAR: {
        ExprVar *ev = (ExprVar *)dvs_pool_ptr(&sp->pool, ref);
        if (ev->var_id < ctx->n_vars) {
            uint32_t resolved = ev->var_id;
            if (ctx->var_alias) {
                while (ctx->var_alias[resolved] != resolved)
                    resolved = ctx->var_alias[resolved];
            }
            const Variable *v = &ctx->vars[resolved];
            _dput(d, "v%u%s[w%u]", ev->var_id,
                  resolved != ev->var_id ? "*" : "",
                  ctx->vars[ev->var_id].width);
            if (show_vals) _dput(d, "=%lld", (long long)var_lo64(ctx, v));
        } else {
            _dput(d, "v%u<oob>", ev->var_id);
        }
        return;
    }
    case EXPR_BINARY: {
        ExprBinary *eb = (ExprBinary *)dvs_pool_ptr(&sp->pool, ref);
        static const char *names[] = {
            "+","-","*","/","%","&","|","^","<<",">>",
            "==","!=","<","<=",">",">=","and","or",">>>",
            "bvult","bvule","bvugt","bvuge","bvslt","bvsle","bvsgt","bvsge",
            "bvudiv","bvurem","bvsdiv","bvsrem","bvsmod","bvlshr",
        };
        const char *n = (eb->op < (int)(sizeof(names)/sizeof(names[0])))
                        ? names[eb->op] : "?";
        _dput(d, "(%s ", n);
        _dump_expr(ctx, sp, eb->lhs, d, show_vals, depth+1);
        _dput(d, " ");
        _dump_expr(ctx, sp, eb->rhs, d, show_vals, depth+1);
        _dput(d, ")");
        return;
    }
    case EXPR_UNARY: {
        ExprUnary *eu = (ExprUnary *)dvs_pool_ptr(&sp->pool, ref);
        static const char *names[] = { "neg", "not", "~" };
        const char *n = (eu->op < 3) ? names[eu->op] : "?";
        _dput(d, "(%s ", n);
        _dump_expr(ctx, sp, eu->operand, d, show_vals, depth+1);
        _dput(d, ")");
        return;
    }
    case EXPR_ITE: {
        ExprITE *ei = (ExprITE *)dvs_pool_ptr(&sp->pool, ref);
        _dput(d, "(ite ");
        _dump_expr(ctx, sp, ei->cond, d, show_vals, depth+1);
        _dput(d, " ");
        _dump_expr(ctx, sp, ei->then_e, d, show_vals, depth+1);
        _dput(d, " ");
        _dump_expr(ctx, sp, ei->else_e, d, show_vals, depth+1);
        _dput(d, ")");
        return;
    }
    case EXPR_IN_RANGE: {
        ExprInRange *er = (ExprInRange *)dvs_pool_ptr(&sp->pool, ref);
        _dput(d, "(inside ");
        _dump_expr(ctx, sp, er->value, d, show_vals, depth+1);
        _dput(d, " [");
        _dump_expr(ctx, sp, er->lo, d, show_vals, depth+1);
        _dput(d, ":");
        _dump_expr(ctx, sp, er->hi, d, show_vals, depth+1);
        _dput(d, "])");
        return;
    }
    case EXPR_IN_SET: {
        ExprInSet *es = (ExprInSet *)dvs_pool_ptr(&sp->pool, ref);
        const dvs_expr_t *el = (const dvs_expr_t *)(es + 1);
        _dput(d, "(inside ");
        _dump_expr(ctx, sp, es->value, d, show_vals, depth+1);
        _dput(d, " {");
        for (uint32_t i = 0; i < es->n_elems; i++) {
            if (i) _dput(d, " ");
            if (i == 8) { _dput(d, "...+%u", es->n_elems - 8); break; }
            _dump_expr(ctx, sp, el[i], d, show_vals, depth+1);
        }
        _dput(d, "})");
        return;
    }
    case EXPR_IN_RANGES: {
        ExprInRanges *er = (ExprInRanges *)dvs_pool_ptr(&sp->pool, ref);
        _dput(d, "(inside ");
        _dump_expr(ctx, sp, er->value, d, show_vals, depth+1);
        _dput(d, " ranges%u)", er->n_ranges);
        return;
    }
    case EXPR_EXTEND: {
        ExprExtend *ee = (ExprExtend *)dvs_pool_ptr(&sp->pool, ref);
        _dput(d, "(%sext[%u->%u] ", ee->sign_extend ? "s" : "z",
              ee->from_bits, ee->to_bits);
        _dump_expr(ctx, sp, ee->operand, d, show_vals, depth+1);
        _dput(d, ")");
        return;
    }
    case EXPR_CAST: {
        ExprCast *ec = (ExprCast *)dvs_pool_ptr(&sp->pool, ref);
        _dput(d, "(cast[%s%u] ", ec->to_signed ? "s" : "u", ec->to_bits);
        _dump_expr(ctx, sp, ec->operand, d, show_vals, depth+1);
        _dput(d, ")");
        return;
    }
    case EXPR_EXTRACT: {
        ExprExtract *ex = (ExprExtract *)dvs_pool_ptr(&sp->pool, ref);
        _dput(d, "(extract[%u:%u] ", ex->hi_bit, ex->lo_bit);
        _dump_expr(ctx, sp, ex->operand, d, show_vals, depth+1);
        _dput(d, ")");
        return;
    }
    case EXPR_CONCAT: {
        ExprConcat *ec = (ExprConcat *)dvs_pool_ptr(&sp->pool, ref);
        _dput(d, "(concat[lo%u] ", ec->lo_width);
        _dump_expr(ctx, sp, ec->hi, d, show_vals, depth+1);
        _dput(d, " ");
        _dump_expr(ctx, sp, ec->lo, d, show_vals, depth+1);
        _dput(d, ")");
        return;
    }
    default:
        _dput(d, "<kind=%d>", k);
        return;
    }
}

void dvs_expr_dump(const dvs_ctx_t *ctx, const dvs_problem_t *sp,
                   dvs_expr_t ref, int show_vals, char *buf, size_t n) {
    if (!buf || n == 0) return;
    DumpBuf d = { buf, n, 0 };
    buf[0] = 0;
    _dump_expr(ctx, sp, ref, &d, show_vals, 0);
}

int dvs_solver_validate_model(dvs_ctx_t *ctx, dvs_problem_t *sp, FILE *err) {
    if (!ctx || !sp) return 0;
    int violations = 0;
    dvs_expr_t cref = sp->constraints_head;
    uint32_t idx = 0;
    while (cref != EXPR_NULL) {
        ConstraintSpec *cs = (ConstraintSpec *)dvs_pool_ptr(&sp->pool, cref);
        int skip = 0;
        int holds = _truth(ctx, sp, cs->root, &skip);
        if (skip) ctx->validate_skipped++;
        if (!skip && !holds) {
            violations++;
            if (err) {
                ExprKind rk = *(ExprKind *)dvs_pool_ptr(&sp->pool, cs->root);
                int op = -1;
                if (rk == EXPR_BINARY) op = ((ExprBinary *)dvs_pool_ptr(&sp->pool, cs->root))->op;
                else if (rk == EXPR_UNARY) op = ((ExprUnary *)dvs_pool_ptr(&sp->pool, cs->root))->op;
                char line[1024];
                dvs_expr_dump(ctx, sp, cs->root, 1, line, sizeof line);
                fprintf(err,
                    "model-validation: constraint #%u (id=%u, kind=%d op=%d) violated: %s\n",
                    idx, cs->constraint_id, rk, op, line);
            }
        }
        cref = cs->next;
        idx++;
    }
    return violations;
}
