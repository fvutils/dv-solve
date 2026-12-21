#ifndef DVS_SV_H
#define DVS_SV_H
/*
 * SystemVerilog expression sizing and signedness for builder-API problems.
 *
 * The builder API (expr_const / expr_var / expr_binary ...) follows IEEE 1800
 * expression rules:
 *
 *   - Every node has a SELF-DETERMINED type (width, signed):
 *       variable      its declared width / signedness
 *       constant      sized: (width, is_signed); unsized: see dvs_sv_const_type
 *       + - * / % & | ^        (max operand width, both operands signed)
 *       << >> >>>              the left operand's type
 *       == != < <= > >= && ||  (1, unsigned)       ! likewise
 *       unary - ~              the operand's type
 *       c ? a : b              like a binary operator over a and b
 *       extend(x, from, to)    (to, x's signedness)
 *       extract / concat       unsigned, their own widths
 *   - A comparison evaluates both sides in the context (max width of the two
 *     sides, both sides signed). The context propagates down through the
 *     context-determined operators (arithmetic, bitwise, unary - ~, the left
 *     operand of a shift, both arms of ?:). Shift amounts, conditions, the
 *     operands of && || ! and of extend/extract/concat are self-determined.
 *   - Each operand is first extended to the context width by ITS OWN
 *     signedness, the operation is done at the context width (2's complement
 *     wrap), and the result is read per the context signedness.
 *   - / and % truncate toward zero when signed. >> (DVS_BIN_RSHIFT) is a LOGICAL
 *     shift of the context-width bit pattern; >>> (DVS_BIN_ASHR) is an
 *     ARITHMETIC shift of it in a signed context and the same as >> in an
 *     unsigned one. A shift amount is the unsigned value of its own pattern.
 *
 * The engines (CDCL compile, bit-blaster) do not interpret these rules
 * themselves. dvs_sv_elaborate() rewrites a problem into an EXPLICIT form in
 * which every constant is sized at the type it is used at, every operator's
 * operands already have the operator's width/signedness (or are narrower
 * operands whose value is unchanged by the implicit extension), and every
 * value-changing conversion is an explicit EXPR_SV_CAST node. The model
 * validator (dvs_validate.c) evaluates the ORIGINAL problem under the same
 * rules independently.
 */
#include <stdint.h>
#include "dvs_problem.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Self-determined type of a constant.
 *
 * Sized (width > 0): (width, is_signed).
 * Unsized: a SystemVerilog integer literal --
 *   value in [INT32_MIN, INT32_MAX]                    -> 32-bit signed
 *   else !is_signed and value in [2^31, 2^32 - 1]      -> 32-bit unsigned
 *   else value < 0 or is_signed                        -> 64-bit signed
 *   else                                               -> 64-bit unsigned
 * So an ordinary literal (`5`, `-3`) is a signed int whatever is_signed says;
 * is_signed only matters for a value that does not fit in int32. */
void dvs_sv_const_type(const ExprConst *c, uint32_t *width, uint8_t *is_signed);

/** The value of `v` read as a `width`-bit (<= 64) number of the given
 * signedness: its low `width` bits, sign-extended when signed. For width 64
 * an unsigned value >= 2^63 is returned as its (negative) int64 pattern. */
int64_t dvs_sv_wrap(int64_t v, uint32_t width, uint8_t is_signed);

/** Width / signedness of a variable that has no VarSpec in the problem being
 * elaborated (an incrementally added constraint over existing vars). Return 0
 * and fill the outputs, or -1 if unknown. */
typedef int (*dvs_sv_var_type_fn)(void *ud, uint32_t var_id,
                                  uint32_t *width, uint8_t *is_signed);

/** Rewrite every constraint and soft-constraint root of `sp` into explicit
 * form (see above).
 *
 * Returns `sp` itself when nothing needed rewriting (or `sp` is already flagged
 * DVS_PROBLEM_F_EXPLICIT), else a malloc'd copy -- the original pool plus the
 * new nodes, with the roots replaced -- that the caller releases with
 * dvs_sv_release(). Every dvs_expr_t of `sp` is valid in the copy.
 *
 * On failure returns `sp` unchanged and sets *err to a DVS_SV_ERR_* code. The
 * caller must then refuse the problem: `sp` itself is NOT in explicit form, and
 * an engine that used it would apply different sizing rules from the ones the
 * problem was written for. */
/* Nesting limit where the stack cannot be measured (dvs_stack_deep); where it
 * can, the stack itself is the limit. dvs_problem_validate() applies it. */
#define DVS_SV_MAX_DEPTH  20000
#define DVS_SV_ERR_UNSUPPORTED  1  /* a width over 255 bits, or nesting too deep */
#define DVS_SV_ERR_NOMEM        2
#define DVS_SV_ERR_UNKNOWN_VAR  3  /* an expression names an undeclared variable */
dvs_problem_t *dvs_sv_elaborate(dvs_problem_t *sp, dvs_sv_var_type_fn fn,
                               void *ud, int *err);

/** Lower the typed operators (DVS_BIN_ULT .. DVS_BIN_LSHR) of an EXPLICIT
 * problem, for the CDCL engine, which compiles only the SV operators. An
 * EXPLICIT problem skips dvs_sv_elaborate(); this elaborates it anyway when it
 * holds a typed operator, which lowers each one exactly as elaboration does
 * for an SV problem (cast operands, guarded division). The SV rules are the
 * validator's for an EXPLICIT problem too, so the rest keeps its meaning.
 * Returns `sp` itself when it is not EXPLICIT or holds no typed operator;
 * otherwise as dvs_sv_elaborate(). Bit-blast encodes typed operators natively
 * and does not call this. */
dvs_problem_t *dvs_sv_lower_typed(dvs_problem_t *sp, dvs_sv_var_type_fn fn,
                                 void *ud, int *err);

/** Incremental use of a private copy from dvs_sv_elaborate(): first sync into
 * `*elab` whatever the caller appended to `orig` in place since the copy was
 * taken (`*synced_used`, initially orig->pool.used at copy time, tracks that),
 * then elaborate the Boolean `root` of `orig` into the copy. `*elab` may move.
 * Returns 0 and the elaborated root, or -1. */
int dvs_sv_elaborate_more(dvs_problem_t **elab, const dvs_problem_t *orig,
                          uint32_t *synced_used, dvs_expr_t root,
                          dvs_expr_t *out_root);

/* Internal to libdv_solve: kept out of the shared library's exported symbols. */
#if defined(__GNUC__) && !defined(_WIN32)
#define DVS_HIDDEN __attribute__((visibility("hidden")))
#else
#define DVS_HIDDEN
#endif

/** Rewrite constant-mask comparisons of an EXPLICIT problem (the output of
 * dvs_sv_elaborate, or an SMT-LIB2 problem) into bit-field comparisons, which
 * the CDCL engine propagates in both directions:
 *
 *   (x & M) == V        ->  x[h:l] == V[h:l]  for each run [h:l] of M, ANDed
 *   (x & M) != V        ->  the same with !=, ORed
 *   (x | M) == V / !=   ->  the same over the runs of ~M
 *   (x & M) == (y & M)  ->  x[h:l] == y[h:l]  for each run
 *   (x & M) < <= > >= K ->  x[h:l] against K / 2^l, rounded, when M is one
 *                           run and both sides are unsigned
 *
 * where x, y are a variable, possibly zero-extended, truncated or shifted
 * right by a constant, at most 64 bits wide. Each rewrite is an equivalence.
 * Best effort: on any shape it does not recognise, or any error, the problem
 * is returned as it was. Return value and release as for dvs_sv_elaborate. */
DVS_HIDDEN dvs_problem_t *dvs_sv_rewrite_masks(dvs_problem_t *sp, dvs_sv_var_type_fn fn,
                                              void *ud);

/** The self-determined type of expression `ref` of `sp`. @return 0, or -1 when
 * it has none (an undeclared variable, nesting too deep, no memory). */
DVS_HIDDEN int dvs_sv_expr_type(dvs_problem_t *sp, dvs_expr_t ref, uint32_t *width,
                                uint8_t *is_signed);

/** Release a problem returned by dvs_sv_elaborate (no-op when it is `orig`). */
void dvs_sv_release(dvs_problem_t *orig, dvs_problem_t *elab);

#ifdef __cplusplus
}
#endif

#endif /* DVS_SV_H */
