/*
 * dvs_writer.h -- building a dv-solve problem.
 *
 * The problem-building half of the public API: a dvs_builder_t is filled in
 * and finalized into a dvs_problem_t, a self-contained byte image that the
 * runtime solves (dvs_solver_compile(), dvs_handle_new()). It is installed as
 * <dv_solve/dvs_writer.h> and included by dv_solve.h.
 *
 * Used alone, it is the API of the writer library (dv-solve-writer), which
 * needs nothing but libc: a program that only writes problems, such as a
 * compiler embedding them in generated code, links that and no solver.
 */
#ifndef DVS_WRITER_H
#define DVS_WRITER_H

#include <stddef.h>
#include <stdint.h>

#include "dvs_api.h"

#ifdef __cplusplus
extern "C" {
#endif

/** The version of the problem image format. A runtime solves only images of
 *  its own version: dvs_handle_new() refuses any other. 8 added the header
 *  flag DVS_PROBLEM_F_SOFT_ITER (dvs_builder_set_soft_iter()); 9 the node
 *  EXPR_REACH (dvs_builder_expr_reach()). */
#define DVS_PROBLEM_FORMAT_VERSION 9u

/** DVS_PROBLEM_FORMAT_VERSION of the linked library. */
DVS_API uint32_t dvs_problem_format_version(void);

/** Builds a problem; see dvs_builder_create(). */
typedef struct dvs_builder_s dvs_builder_t;

/** A finalized problem, ready to compile; see dvs_builder_finalize(). */
typedef struct dvs_problem_s dvs_problem_t;

/** A memory allocator. Every function that takes one accepts NULL, meaning
 *  malloc and free. Its members are in dvs_alloc.h: alloc, release, and an
 *  optional resize (leave it NULL and the solver copies to grow a block). */
typedef struct dvs_alloc_s dvs_alloc_t;
/** A reference to an expression or a constraint inside a builder. */
typedef uint32_t dvs_expr_t;

/** The dvs_expr_t a builder function returns when it cannot allocate memory. */
#define DVS_EXPR_NULL ((dvs_expr_t)0xFFFFFFFFu)

/** The widest variable, constant or expression the engine solves, in bits.
 *  Widths are 32-bit in the API; this is the engine's own ceiling, set so
 *  bit-blasting stays within 32-bit node and buffer arithmetic. A wider
 *  variable or constant is refused when it is built (DVS_EXPR_NULL), and a
 *  wider intermediate expression fails the solve. Variables of 1 to 64 bits
 *  go to the CDCL engine; wider ones are bit-blasted (BV-SAT). */
#define DVS_MAX_WIDTH (1u << 24)

/** Binary operators, for dvs_builder_expr_binary(). */
typedef enum {
    DVS_BIN_ADD = 0,    /* +   */
    DVS_BIN_SUB,        /* -   */
    DVS_BIN_MUL,        /* *   */
    DVS_BIN_DIV,        /* /   */
    DVS_BIN_MOD,        /* %   */
    DVS_BIN_BAND,       /* &   */
    DVS_BIN_BOR,        /* |   */
    DVS_BIN_BXOR,       /* ^   */
    DVS_BIN_LSHIFT,     /* <<  */
    DVS_BIN_RSHIFT,     /* >>  (logical)                                  */
    DVS_BIN_EQ,         /* ==  */
    DVS_BIN_NEQ,        /* !=  */
    DVS_BIN_LT,         /* <   */
    DVS_BIN_LTE,        /* <=  */
    DVS_BIN_GT,         /* >   */
    DVS_BIN_GTE,        /* >=  */
    DVS_BIN_AND,        /* &&  */
    DVS_BIN_OR,         /* ||  */
    DVS_BIN_ASHR,       /* >>> (arithmetic in a signed expression, else >>) */
    /* Typed operators: the operator, not the operand types, says how the
     * operands are read. Each operand is extended to the wider operand's
     * width by the operator's signedness (sign for S*, zero for U* and
     * LSHR), and the operator works at that width: the node is
     * self-determined, as an SMT-LIB term is. Division by zero is defined as
     * in SMT-LIB (no SV x): x UDIV 0 is all ones, x UREM 0 is x, x SDIV 0 is
     * -1 for x >= 0 and 1 for x < 0, x SREM 0 and x SMOD 0 are x. */
    DVS_BIN_ULT,        /* <  unsigned (bvult)                            */
    DVS_BIN_ULE,        /* <= unsigned (bvule)                            */
    DVS_BIN_UGT,        /* >  unsigned (bvugt)                            */
    DVS_BIN_UGE,        /* >= unsigned (bvuge)                            */
    DVS_BIN_SLT,        /* <  signed (bvslt)                              */
    DVS_BIN_SLE,        /* <= signed (bvsle)                              */
    DVS_BIN_SGT,        /* >  signed (bvsgt)                              */
    DVS_BIN_SGE,        /* >= signed (bvsge)                              */
    DVS_BIN_UDIV,       /* /  unsigned (bvudiv)                           */
    DVS_BIN_UREM,       /* %  unsigned (bvurem)                           */
    DVS_BIN_SDIV,       /* /  signed, truncating (bvsdiv)                 */
    DVS_BIN_SREM,       /* %  signed, the dividend's sign (bvsrem)        */
    DVS_BIN_SMOD,       /* signed modulo, the divisor's sign (bvsmod)     */
    DVS_BIN_LSHR,       /* >> logical, whatever the operand (bvlshr)      */
} dvs_binop_t;

/** Unary operators, for dvs_builder_expr_unary(). */
typedef enum {
    DVS_UN_NEG    = 0,  /* -  */
    DVS_UN_NOT    = 1,  /* !  */
    DVS_UN_INVERT = 2,  /* ~  */
} dvs_unop_t;

/** One entry of a weighted distribution; see dvs_builder_add_dist(). */
typedef struct {
    int64_t  lo;           /* lowest value of the range                     */
    int64_t  hi;           /* highest value of the range (== lo for a value) */
    uint32_t weight;
    uint8_t  is_per_value; /* 1: each value gets `weight` (SV :=);
                            * 0: the range shares `weight` (SV :/)          */
    uint8_t  _dpad[3];
} dvs_dist_entry_t;

/** One entry of a distribution read on each call; see
 *  dvs_builder_add_dist_ex(). Each field is an expression over STATE
 *  variables and constants. */
typedef struct {
    dvs_expr_t lo;           /* lowest value of the range                     */
    dvs_expr_t hi;           /* highest value of the range                    */
    dvs_expr_t weight;       /* a negative weight counts as 0                 */
    uint8_t    is_per_value; /* as in dvs_dist_entry_t                        */
    uint8_t    _dpad[3];
} dvs_dist_entry_ex_t;

/* ------------------------------------------------------------------ */
/* Building a problem                                                  */
/* ------------------------------------------------------------------ */

/**
 * Create a builder.
 *
 * @param block_size  Size of each memory block the builder grows by; 0 for
 *                    the default (4096 bytes).
 * @param alloc       Allocator, or NULL for malloc.
 * @return  The builder, or NULL if memory could not be allocated.
 */
DVS_API dvs_builder_t *dvs_builder_create(uint32_t block_size, dvs_alloc_t *alloc);

/** Free the builder. Problems it finalized are not freed. */
DVS_API void dvs_builder_destroy(dvs_builder_t *b);

/** Empty the builder so it can build another problem, keeping its memory. */
DVS_API void dvs_builder_reset(dvs_builder_t *b);

/**
 * Declare variable `var_id`.
 *
 * @param var_id     The variable's id, used in dvs_builder_expr_var() and
 *                   dvs_solver_get_value(). A problem with n variables uses
 *                   the ids 0 to n-1, each declared once.
 * @param width      Width in bits, 1 to DVS_MAX_WIDTH. Over 64 bits the
 *                   variable is solved by bit-blasting (BV-SAT), and lo/hi
 *                   do not bound it. DVS_EXPR_NULL for a width of 0 or over
 *                   DVS_MAX_WIDTH.
 * @param is_signed  1 if the variable is signed.
 * @param lo, hi     The variable's value must lie in [lo, hi].
 */
DVS_API dvs_expr_t dvs_builder_add_var(dvs_builder_t *b, uint32_t var_id,
                                       uint32_t width, uint8_t is_signed,
                                       int64_t lo, int64_t hi);

/** Require the Boolean expression `root` to hold. */
DVS_API dvs_expr_t dvs_builder_add_constraint(dvs_builder_t *b, dvs_expr_t root);

/** Require the variables to take pairwise different values (SV `unique`).
 *  A member may be a whole array: DVS_ARRAY_MEMBER(array_id). Not in a
 *  foreach body (EXPR_NULL). */
DVS_API dvs_expr_t dvs_builder_add_all_different(dvs_builder_t *b, uint32_t n_vars,
                                                 const uint32_t *var_ids);

/**
 * Ask for `root` to hold where possible. Priority 0 is the most important:
 * when soft constraints conflict, those with the highest priority number are
 * dropped first.
 */
DVS_API dvs_expr_t dvs_builder_add_soft_constraint(dvs_builder_t *b, dvs_expr_t root,
                                                   uint32_t priority);

/**
 * Put variable `var_id` in solve-order stage `stage` (SV `solve ... before`):
 * the variables of stage 1 are chosen first, then those of stage 2, and so
 * on; variables in stage 0 (the default) come last. Each stage is chosen
 * among the values that leave the constraints satisfiable, and in a seeded
 * fair_pick solve the last stage is uniform over the solutions that remain.
 * Declare the variable first. `stage` is 1 to 65535 (it was a uint8_t before
 * image format 7). With dvs_builder_add_before() edges, it is a lower bound.
 *
 * @return 0, or -1 if no variable `var_id` has been declared.
 */
DVS_API int dvs_builder_set_var_order(dvs_builder_t *b, uint32_t var_id,
                                      uint16_t stage);

/**
 * `solve lhs before rhs` (IEEE 1800-2023 18.5.10), as an edge of the
 * problem: at top level, or in the body of the open foreach, where it holds
 * for each element. Each end is
 *  - an EXPR_VAR expression (dvs_builder_expr_var) of a declared variable;
 *  - an EXPR_ELEM expression (dvs_builder_expr_elem) whose index reads loop
 *    indices, array sizes and constants: the element it names in each
 *    instance; an index out of range drops the edge, and one that reads any
 *    other value stands for every element of the array;
 *  - DVS_ARRAY_MEMBER(array_id): every element of the array.
 * When the problem is expanded for the call's sizes, the stages are the
 * longest paths over the variables the edges reach, from stage 1 (or the
 * stage set by dvs_builder_set_var_order/set_array_order, a lower bound).
 * A cycle among the actual variables fails that call with
 * DVS_RANDOMIZE_ORDER_CYCLE, and more than 65535 stages with
 * DVS_RANDOMIZE_TOO_LARGE. In a problem without arrays, a cycle makes
 * dvs_handle_new() fail. An array an edge names is solved with the problem,
 * not element by element.
 *
 * @return 0, or -1 if an end is not one of these.
 */
DVS_API int dvs_builder_add_before(dvs_builder_t *b, uint32_t lhs, uint32_t rhs);

/**
 * What a variable is to the solve (SV terms). The value is stored in the
 * problem, so the numbers are fixed.
 */
typedef enum {
    DVS_VAR_RAND  = 0,  /* rand: a search decision (the default)          */
    DVS_VAR_AUX   = 1,  /* compiler-generated: never a search decision; its
                         * value follows from the constraints that define it */
    DVS_VAR_RANDC = 2,  /* randc: solved as RAND; dvs_randomize() keeps the
                         * per-var history                                */
    DVS_VAR_STATE = 3,  /* state: read per call and pinned, never sampled;
                         * solved as RAND when nothing pins it            */
    DVS_VAR_IMPORT = 4  /* another object's variable: set by
                         * dvs_builder_add_import(), not by
                         * dvs_builder_set_var_kind()                     */
} dvs_var_kind_t;

/**
 * Set the kind of variable `var_id`. Declare the variable first.
 *
 * @return 0, or -1 if no variable `var_id` has been declared or `kind` is
 *         not a dvs_var_kind_t.
 */
DVS_API int dvs_builder_set_var_kind(dvs_builder_t *b, uint32_t var_id,
                                     dvs_var_kind_t kind);

/** Give variable `var_id` a weighted distribution (SV `dist`). Not in a
 *  foreach body (EXPR_NULL): see dvs_builder_add_dist_elem(). */
DVS_API dvs_expr_t dvs_builder_add_dist(dvs_builder_t *b, uint32_t var_id,
                                        uint32_t n_entries,
                                        const dvs_dist_entry_t *entries);

/**
 * A distribution evaluated on each call (SV `dist` under a condition, or
 * with weights or bounds that are not constants), from the STATE values
 * pinned for the call: it holds when `guard` is nonzero (EXPR_NULL: always).
 * When more than one distribution on a variable holds, the first added is
 * used; when none does, or its weights add up to 0, the variable is drawn
 * as if it had none. It only weights the draw: the caller adds the
 * membership (`x inside` the entries) as a constraint.
 *
 * The guard and the entries read constants, STATE variables, and RAND or
 * RANDC variables other than `var_id`. A RAND one is solved before
 * `var_id`, and the distribution is evaluated with its value once it is
 * decided: one with a solve-order stage (dvs_builder_set_var_order) must be
 * in an earlier stage than `var_id`'s; one without is put in a stage of its
 * own before `var_id` (as `solve r before var_id`: a solve order changes
 * which solutions are drawn, never which exist). Distributions that read
 * each other's variables in a cycle, or a variable solved in `var_id`'s
 * stage or after it, are DVS_COMPILE_DIST_RAND. Not in a foreach body: see
 * dvs_builder_add_dist_elem_ex(). @return EXPR_NULL if an entry expression
 * is EXPR_NULL, or on overflow.
 */
DVS_API dvs_expr_t dvs_builder_add_dist_ex(dvs_builder_t *b, uint32_t var_id,
                                           dvs_expr_t guard, uint32_t n_entries,
                                           const dvs_dist_entry_ex_t *entries);

/** A constant. Like an unsized SystemVerilog literal it is 32 bits wide,
 *  unless the value doesn't fit in 32 bits. */
DVS_API dvs_expr_t dvs_builder_expr_const(dvs_builder_t *b, int64_t value,
                                          uint8_t is_signed);

/** A sized constant: the low `width` bits (1..64) of `value`, signed when
 *  `is_signed`, like the SystemVerilog literal 8'd3. A width of 0 is an
 *  unsized constant (dvs_builder_expr_const()). Wider constants are spelled
 *  with dvs_builder_expr_const_wide(). */
DVS_API dvs_expr_t dvs_builder_expr_const_sized(dvs_builder_t *b, int64_t value,
                                                uint8_t is_signed, uint32_t width);

/** A sized constant of `width` bits (1..DVS_MAX_WIDTH), signed when `is_signed`,
 *  given as `n_limbs` = ceil(width / 64) 64-bit limbs, least significant
 *  first: limbs[0] holds bits 63:0. Bits at and above `width` are ignored.
 *  It is one node whatever its width, so it is how to spell a constant wider
 *  than 64 bits. Returns EXPR_NULL for a bad width or limb count. */
DVS_API dvs_expr_t dvs_builder_expr_const_wide(dvs_builder_t *b, uint32_t n_limbs,
                                               const uint64_t *limbs, uint32_t width,
                                               uint8_t is_signed);

/** A reference to variable `var_id`. */
DVS_API dvs_expr_t dvs_builder_expr_var(dvs_builder_t *b, uint32_t var_id);

/** `lhs op rhs`. */
DVS_API dvs_expr_t dvs_builder_expr_binary(dvs_builder_t *b, dvs_binop_t op,
                                           dvs_expr_t lhs, dvs_expr_t rhs);

/** `op operand`. */
DVS_API dvs_expr_t dvs_builder_expr_unary(dvs_builder_t *b, dvs_unop_t op,
                                          dvs_expr_t operand);

/** `cond ? then_e : else_e`. With Boolean arms, an if/else constraint. */
DVS_API dvs_expr_t dvs_builder_expr_ite(dvs_builder_t *b, dvs_expr_t cond,
                                        dvs_expr_t then_e, dvs_expr_t else_e);

/** `value inside {[lo:hi]}`. */
DVS_API dvs_expr_t dvs_builder_expr_in_range(dvs_builder_t *b, dvs_expr_t value,
                                             dvs_expr_t lo, dvs_expr_t hi);

/** `value inside {elems[0], elems[1], ...}`. */
DVS_API dvs_expr_t dvs_builder_expr_in_set(dvs_builder_t *b, dvs_expr_t value,
                                           uint32_t n_elems, const dvs_expr_t *elems);

/** `value inside {[los[0]:his[0]], [los[1]:his[1]], ...}`. */
DVS_API dvs_expr_t dvs_builder_expr_in_ranges(dvs_builder_t *b, dvs_expr_t value,
                                              uint32_t n_ranges, const dvs_expr_t *los,
                                              const dvs_expr_t *his);

/** Zero-extend (sign_extend 0) or sign-extend `operand` from `from_bits`
 *  to `to_bits`. */
DVS_API dvs_expr_t dvs_builder_expr_extend(dvs_builder_t *b, dvs_expr_t operand,
                                           uint32_t from_bits, uint32_t to_bits,
                                           uint8_t sign_extend);

/** A cast of `operand` to a `to_bits`-bit integer, signed when `to_signed`:
 *  SystemVerilog's `T'(operand)`. When `to_bits` is wider than the operand,
 *  the operand is evaluated at `to_bits` (an assignment-like context), so
 *  `cast(a * b, 64, 0)` of two 32-bit variables does not wrap at 32 bits.
 *  The value is truncated to `to_bits`, or extended by the operand's own
 *  signedness, and then read as signed or unsigned. Not for an EXPLICIT
 *  problem: see dvs_builder_expr_sv_cast(). */
DVS_API dvs_expr_t dvs_builder_expr_cast(dvs_builder_t *b, dvs_expr_t operand,
                                         uint32_t to_bits, uint8_t to_signed);

/** The conversion of an EXPLICIT problem (dvs_builder_set_explicit()), in
 *  which no operator converts its operands, so dvs_builder_expr_cast() does
 *  not apply: the low `from_bits` bits of `operand`, zero-extended
 *  (sign_extend 0) or sign-extended (1) to `to_bits`, read as signed when
 *  `dst_signed`, else unsigned. With `from_bits` equal to `to_bits` it only
 *  changes how the value reads, e.g. an unsigned bit pattern as signed. */
DVS_API dvs_expr_t dvs_builder_expr_sv_cast(dvs_builder_t *b, dvs_expr_t operand,
                                            uint32_t from_bits, uint32_t to_bits,
                                            uint8_t sign_extend, uint8_t dst_signed);

/** `operand[hi_bit:lo_bit]`. */
DVS_API dvs_expr_t dvs_builder_expr_extract(dvs_builder_t *b, dvs_expr_t operand,
                                            uint32_t hi_bit, uint32_t lo_bit);

/** `{hi, lo}`, where `lo` is `lo_width` bits wide. */
DVS_API dvs_expr_t dvs_builder_expr_concat(dvs_builder_t *b, dvs_expr_t hi,
                                           dvs_expr_t lo, uint32_t lo_width);

/** The constraint `result == var_refs[0] + var_refs[1] + ...`. Pass it to
 *  dvs_builder_add_constraint(). */
DVS_API dvs_expr_t dvs_builder_expr_sum(dvs_builder_t *b, dvs_expr_t result,
                                        uint32_t n_vars, const dvs_expr_t *var_refs);

/** The constraint that layers 0..n_layers-1 are a walk over a labelled
 *  graph: each layer is `n_fields` variables (layer_refs, row-major), each
 *  step k has a label variable (label_refs[k], n_layers-1 of them) and takes
 *  an edge e: layer k equals state from[e], label k equals labels[e] and
 *  layer k+1 equals state to[e]. A state is n_fields values (states,
 *  row-major, n_states of them). Every ref is a variable (EXPR_VAR). Pass it
 *  to dvs_builder_add_constraint(). EXPR_NULL if the
 *  sizes are 0 (n_layers < 2) or the pool is full. */
DVS_API dvs_expr_t dvs_builder_expr_reach(dvs_builder_t *b, uint32_t n_layers,
                                          uint32_t n_fields, const dvs_expr_t *layer_refs,
                                          const dvs_expr_t *label_refs, uint32_t n_states,
                                          const int64_t *states, uint32_t n_edges,
                                          const uint32_t *from, const int64_t *labels,
                                          const uint32_t *to);

/** The constraint `result == $countones(operand)`. */
DVS_API dvs_expr_t dvs_builder_expr_countones(dvs_builder_t *b, dvs_expr_t result,
                                              dvs_expr_t operand);

/** The constraint `result == $clog2(operand)`. */
DVS_API dvs_expr_t dvs_builder_expr_clog2(dvs_builder_t *b, dvs_expr_t result,
                                          dvs_expr_t operand);

/* ------------------------------------------------------------------ */
/* Arrays whose size is given on each call (SV dynamic arrays, queues) */
/*                                                                     */
/* A problem with arrays is a template: dvs_randomize_arrays() takes   */
/* each array's size and elements, and dv-solve instantiates the       */
/* constraints for those sizes. Array ids are their own space, 0..n-1, */
/* apart from variable ids. Only a handle solves such a problem        */
/* (dvs_solver_compile() refuses it).                                  */
/* ------------------------------------------------------------------ */

/** Most nested foreach and reduction levels one expression may bind. */
#define DVS_MAX_LOOP_LEVELS 8u

/**
 * Declare array `array_id` with elements of `elem_width` bits (1 to
 * DVS_MAX_WIDTH; over 64, an element is held as DVS_REF_WORDS holds a value,
 * see dvs_array_ref_t). `kind` is DVS_VAR_RAND (the elements are solved) or
 * DVS_VAR_STATE (they are read).
 *
 * @return 0, or -1 if the width or kind is not one of these.
 */
DVS_API int dvs_builder_add_array(dvs_builder_t *b, uint32_t array_id,
                                  uint32_t elem_width, uint8_t elem_signed,
                                  dvs_var_kind_t kind);

/** Put every element of array `array_id` in solve-order stage `stage`
 *  (dvs_builder_set_var_order). @return 0, or -1 if it is not declared. */
DVS_API int dvs_builder_set_array_order(dvs_builder_t *b, uint32_t array_id,
                                        uint16_t stage);

/** Make the size of RAND array (or slot array) `array_id` random:
 *  dvs_randomize_sizes() solves it, with the constraints that read no
 *  element, before the elements are solved at that size (IEEE 1800-2023
 *  18.5.8.1). A random size solved above 65535 fails the call
 *  (DVS_RANDOMIZE_TOO_LARGE). @return 0, or -1 if the array is not declared,
 *  or neither RAND nor a slot array. */
DVS_API int dvs_builder_set_array_size_random(dvs_builder_t *b, uint32_t array_id);

/** The size of array `array_id`: a 32-bit signed int. */
DVS_API dvs_expr_t dvs_builder_expr_array_size(dvs_builder_t *b, uint32_t array_id);

/** The index bound at `level` by the enclosing dvs_builder_foreach_begin()
 *  or dvs_builder_expr_reduce(): a 32-bit signed int. */
DVS_API dvs_expr_t dvs_builder_expr_loop_index(dvs_builder_t *b, uint32_t level);

/** Element `index` of array `array_id`, of its element type; 0 when the
 *  index is out of range. A random index selects among the elements. */
DVS_API dvs_expr_t dvs_builder_expr_elem(dvs_builder_t *b, uint32_t array_id,
                                         dvs_expr_t index);

/**
 * A reduction over array `array_id` (SV `sum()`, `product()`, `and()`,
 * `or()`, `xor()`, with or without `with`): `body`, built with
 * dvs_builder_expr_loop_index(level) as the element's index, folded with
 * `op` (DVS_BIN_ADD, MUL, BAND, BOR or BXOR). Of the type of `body`; over an
 * empty array, the identity of `op`.
 */
DVS_API dvs_expr_t dvs_builder_expr_reduce(dvs_builder_t *b, dvs_binop_t op,
                                           uint32_t array_id, uint32_t level,
                                           dvs_expr_t body);

/**
 * Open a foreach over array `array_id` (SV `foreach (a[i])`): until the
 * matching dvs_builder_foreach_end(), dvs_builder_add_constraint(),
 * dvs_builder_add_soft_constraint() and dvs_builder_add_dist_elem() add to
 * its body, which holds once per element with
 * dvs_builder_expr_loop_index(level) its index. Foreachs nest; `level`
 * must differ from those of the enclosing ones.
 *
 * @return 0, or -1 if `level` is DVS_MAX_LOOP_LEVELS or more, or is bound.
 */
DVS_API int dvs_builder_foreach_begin(dvs_builder_t *b, uint32_t array_id,
                                      uint32_t level);

/** Close the innermost open foreach. @return 0, or -1 if none is open. */
DVS_API int dvs_builder_foreach_end(dvs_builder_t *b);

/** Give element `index` of array `array_id` a weighted distribution, in the
 *  body of an open foreach. @return EXPR_NULL if no foreach is open. */
DVS_API dvs_expr_t dvs_builder_add_dist_elem(dvs_builder_t *b, uint32_t array_id,
                                             dvs_expr_t index, uint32_t n_entries,
                                             const dvs_dist_entry_t *entries);

/** dvs_builder_add_dist_ex() on element `index` of array `array_id`, in the
 *  body of an open foreach; the guard and entries may also read the loop
 *  index and elements of STATE arrays. */
DVS_API dvs_expr_t dvs_builder_add_dist_elem_ex(dvs_builder_t *b, uint32_t array_id,
                                                dvs_expr_t index, dvs_expr_t guard,
                                                uint32_t n_entries,
                                                const dvs_dist_entry_ex_t *entries);

/* ------------------------------------------------------------------ */
/* Parts: constraints across objects (IEEE 1800-2023 18.5.8)          */
/*                                                                     */
/* A part is the problem of one class: its own constraints, its        */
/* exports (the variables other objects' constraints may name), and    */
/* its slots (its handles to other objects, whose parts are given on   */
/* each call). A constraint that names a variable of another object    */
/* reads an import: a variable bound to an export of the object at a   */
/* slot path. dvs_randomize_parts() solves the parts of the objects    */
/* reached from one object together.                                   */
/* ------------------------------------------------------------------ */

/** Give the part `n_slots` slots, numbered 0 to n_slots-1. */
DVS_API void dvs_builder_set_n_slots(dvs_builder_t *b, uint32_t n_slots);

/**
 * Export variable `var_id`: the next export index, in the order of the
 * calls. A derived class's part declares its base class's exports first, in
 * the same order, so that a part imports through a slot without knowing the
 * class of the object in it.
 *
 * @return  the export index, or -1 if `var_id` is not declared or is an
 *          import.
 */
DVS_API int dvs_builder_add_export(dvs_builder_t *b, uint32_t var_id);

/**
 * Declare array `array_id` as a slot array taking slot `slot`: the handles
 * of an SV dynamic array or queue of class handles. Its size is the number
 * of handles (random with dvs_builder_set_array_size_random), a foreach over
 * it iterates them, and its element `i` is 1 if handle `i` is not null.
 * dvs_randomize_parts() instantiates a foreach over it once per element.
 *
 * @return 0, or -1 if the array could not be added.
 */
DVS_API int dvs_builder_add_slot_array(dvs_builder_t *b, uint32_t array_id, uint32_t slot);

/** ArraySpec.slot of an array that is not a slot array. */
#define DVS_NO_SLOT  0xFFFFFFFFu
/** In an import path, after a slot that is a slot array: the element at
 *  the index bound to loop `level` (a foreach over a slot array). Any other
 *  word there is a constant index. */
#define DVS_PATH_LOOP(level)  (0x80000000u | (uint32_t)(level))

/**
 * Make variable `var_id` an import (DVS_VAR_IMPORT): it stands for export
 * `export_index` of the object reached through slot path[0] of this part,
 * then slot path[1] of that object's part, and so on. A slot that is a
 * slot array is followed by the word selecting its element (a constant
 * index or DVS_PATH_LOOP); at most one DVS_PATH_LOOP per path. Declare the
 * variable first, with the export's width and signedness.
 *
 * @return  0, or -1 if `var_id` is not declared or already an import, or
 *          `n_path` is 0.
 */
DVS_API int dvs_builder_add_import(dvs_builder_t *b, uint32_t var_id, uint32_t n_path,
                                   const uint32_t *path, uint32_t export_index);

/** This library takes array exports and imports: a dynamic array or queue
 *  of another object named by a constraint (dvs_builder_add_array_export,
 *  dvs_builder_add_array_import, dvs_handle_array_import). */
#define DVS_HAS_ARRAY_IMPORTS 1

/**
 * Export array `array_id`: the next array export index, in the order of the
 * calls (its own index space, apart from variable exports). The array is a
 * RAND array declared with dvs_builder_add_array, not a slot array or an
 * import. A derived class's part declares its base class's array exports
 * first, in the same order.
 *
 * @return  the index, or -1 if the array is not declared, is not RAND, or is
 *          a slot array or an import.
 */
DVS_API int dvs_builder_add_array_export(dvs_builder_t *b, uint32_t array_id);

/**
 * Make array `array_id` (declared first with dvs_builder_add_array, its kind
 * ignored) an import: it stands for array export `export_index` of the
 * object reached through slot path `path`, as dvs_builder_add_import (no
 * DVS_PATH_LOOP word: the path cannot go through a slot-array element).
 * Declare it with the export's element width and signedness; assembly
 * refuses a mismatch. A dvs_builder_set_array_size_random() on the import
 * makes the exported array's size random (the assembled array's size is
 * random if the exporter's or any importer's is).
 *
 * In dvs_randomize_parts(): through active slots all the way, the import is
 * the exported array itself; through an inactive slot, a STATE array of the
 * export's current size and elements; through a null slot, an empty STATE
 * array, whose size or elements a constraint may read only under a STATE
 * guard that rules the read out (else DVS_RANDOMIZE_NULL); a foreach or a
 * reduction over it is vacuous. Its order is the exporter's: an import
 * array's own dvs_builder_set_array_order is not read. A problem with an
 * import array is solved by dvs_randomize_parts() alone.
 *
 * @return  0, or -1 if the array is not declared, is already an import, is a
 *          slot array or an array export, `n_path` is 0, or the path has a
 *          DVS_PATH_LOOP word.
 */
DVS_API int dvs_builder_add_array_import(dvs_builder_t *b, uint32_t array_id,
                                         uint32_t n_path, const uint32_t *path,
                                         uint32_t export_index);

/** In dvs_builder_add_all_different() and dvs_builder_add_before(): all the
 *  elements of array `id`. */
#define DVS_ARRAY_MEMBER(id)  (0x80000000u | (uint32_t)(id))

/**
 * Produce the finished problem. The builder is unchanged and can go on to be
 * reset or destroyed.
 *
 * @param size  If not NULL, receives the problem's size in bytes, which
 *              dvs_builder_free_problem() needs.
 * @return  The problem, or NULL if memory could not be allocated. Free it
 *          with dvs_builder_free_problem(), and not before every context
 *          compiled from it is destroyed.
 */
DVS_API dvs_problem_t *dvs_builder_finalize(dvs_builder_t *b, size_t *size);

/** Free a problem returned by dvs_builder_finalize(). */
DVS_API void dvs_builder_free_problem(dvs_builder_t *b, dvs_problem_t *p, size_t size);

/**
 * Mark the problem EXPLICIT: every constant is sized, and every operator's
 * operands already have the width and signedness it works at (SMT-LIB
 * bit-vector semantics), so the runtime skips SystemVerilog width
 * elaboration. Applies to the problems finalized after the call.
 */
DVS_API void dvs_builder_set_explicit(dvs_builder_t *b);

/** dvs_builder_set_soft_iter() and DVS_PROBLEM_F_SOFT_ITER (image format 8,
 *  text flag `soft-iter`). */
#define DVS_HAS_SOFT_ITER 1

/**
 * Give each instance of a soft constraint in a foreach a priority of its own,
 * in iteration order, as SystemVerilog does (IEEE 1800-2023 18.5.13.1). When a
 * problem is expanded for the sizes of a call, its soft instances are ordered
 * as the loops unrolled would list them: in a body (the top level, or one
 * iteration of a foreach), its soft constraints and the foreachs nested in it
 * by their priorities, a foreach at the place of its least preferred soft
 * constraint (nested ones included), ties to the one added first; a foreach's
 * iterations in index order, a later one preferred to every earlier one, each
 * holding its body's instances. A producer that numbers its soft constraints in
 * the order it adds them, foreach bodies included, so gets the order of the
 * loops unrolled. Without the flag every instance of a soft constraint has its
 * priority, and on a tie the earlier instance (a lower index) is preferred.
 * Applies to the problems finalized after the call.
 */
DVS_API void dvs_builder_set_soft_iter(dvs_builder_t *b);

/**
 * Check a finalized problem against what the runtime solves, so that a
 * program writing problems can refuse one when it writes it rather than have
 * it fail at run time. It checks that the image is well formed, and makes
 * the checks dvs_solver_compile() makes: variable ids 0..n-1, each declared
 * once, at most DVS_MAX_WIDTH bits wide; every variable named is declared;
 * no width over DVS_MAX_WIDTH, no reversed slice, no expression nested over
 * 20000 deep; a distribution's guard and entries read only STATE variables
 * and variables that can be solved before the distribution's variable
 * (dvs_builder_add_dist_ex); a randc variable or array element is at most 64
 * bits wide. It answers for a handle, which solves on bit-blast what the
 * CDCL engine does not take (dvs_randomize()); dvs_solver_compile() still
 * refuses some variables over 64 bits.
 *
 * @param why     If not NULL, receives the reason for a refusal, starting
 *                with the dvs_solver_compile() code it stands for
 *                ("BAD_VAR: ...", "UNSUPPORTED_WIDTH: ...").
 * @param whylen  Size of `why`.
 * @return 0 if the problem passes, -1 if not.
 */
DVS_API int dvs_problem_validate(const dvs_problem_t *p, char *why, size_t whylen);

/* ------------------------------------------------------------------ */
/* The text form of a problem (docs/text_form.md)                      */
/*                                                                     */
/* A problem image printed as S-expressions, and parsed back into an   */
/* image through the builder. A compiler can embed the text in the     */
/* code it generates instead of the image's bytes; the runtime parses  */
/* it once. The text also carries what the image does not hold: the    */
/* names of the variables and arrays, a file table, and a location and */
/* source string per constraint.                                       */
/*                                                                     */
/* For an image p that passes dvs_problem_validate():                  */
/* print(parse(print(p))) == print(p), and the parsed image passes it  */
/* too. The parsed image holds the same records and expressions,       */
/* sharing included; it is byte for byte p when p was built in the     */
/* order the text lists it and has no node that nothing reaches        */
/* (docs/text_form.md).                                                */
/* ------------------------------------------------------------------ */

/** The version of the text grammar: the N of the leading "(dvs N". */
#define DVS_TEXT_VERSION 1u

/** What the text says about one hard or soft constraint. */
typedef struct {
    dvs_expr_t  spec;          /* the constraint, as dvs_builder_add_constraint()
                                * or dvs_builder_add_soft_constraint() returned
                                * it (its offset in the image)                 */
    uint32_t    constraint_id; /* parsed: the image's constraint id; printing
                                * reads it from the image, not from here       */
    uint8_t     soft;          /* parsed: 1 for a soft constraint; printing
                                * ignores it                                   */
    uint8_t     _pad[3];
    uint32_t    file;          /* its file, an index into dvs_text_meta_t.files:
                                * 0 is the site's own                          */
    uint32_t    line;          /* its line; 0: no location                     */
    const char *source;        /* its source text; NULL: none                  */
} dvs_text_cons_t;

/** What the text holds besides the image. Any member may be empty (count
 *  0, pointer NULL). */
typedef struct {
    const char *const     *var_names;   /* by variable id; a NULL or empty name,
                                         * or an id past n_var_names, prints as
                                         * v<id>                                */
    uint32_t               n_var_names;
    uint32_t               n_array_names;
    const char *const     *array_names; /* by array id; a missing one is a<id>  */
    const char *const     *files;       /* the site's files, its own first      */
    uint32_t               n_files;
    uint32_t               line;        /* the site's line; 0: none             */
    const dvs_text_cons_t *cons;        /* printing: any order, looked up by
                                         * spec. Parsed: in text order, which
                                         * is the order they were added        */
    uint32_t               n_cons;
    uint32_t               _pad;
} dvs_text_meta_t;

/**
 * Print problem `p` (`size` bytes, as dvs_builder_finalize() returned it; it
 * need not be aligned) as text, with the names, files and locations of
 * `meta` (NULL: none).
 *
 * A name is printed as given when it is a simple SystemVerilog identifier;
 * any other (an escaped identifier, a hierarchical name) is printed between
 * bars, |a.b[0]|. A name that repeats an earlier variable's or array's is
 * printed with a suffix that makes it unique.
 *
 * @param buf, cap  Where to write the text and a terminating NUL, at most
 *                  `cap` bytes. With `cap` 0 (`buf` may then be NULL)
 *                  nothing is written. The text is whole when *len < cap.
 * @param len       If not NULL, receives the length of the whole text (not
 *                  counting the NUL), whatever `cap` is: call with `cap` 0
 *                  to size the buffer.
 * @param why       If not NULL, receives the reason for a failure.
 * @return 0, or -1 if the image is not well formed (the checks of
 *         dvs_problem_validate() that make it safe to read), a location
 *         names a file past meta->n_files, or memory runs out.
 */
DVS_API int dvs_problem_write_text(const dvs_problem_t *p, size_t size,
                                   const dvs_text_meta_t *meta, char *buf, size_t cap,
                                   size_t *len, char *why, size_t whylen);

/**
 * Parse the text form into a problem, built with builder `b`: the builder is
 * reset first. The problem is not validated: call dvs_problem_validate().
 *
 * @param text, len  The text; it need not be NUL-terminated.
 * @param size       If not NULL, receives the problem's size in bytes.
 * @param meta       If not NULL, receives the names, files and locations of
 *                   the text in one allocation, which dvs_text_meta_free()
 *                   frees (it does not depend on the builder or the problem):
 *                   var_names by variable id, array_names by array id, and
 *                   cons for every hard and soft constraint, in text order.
 *                   Set to NULL on failure.
 * @param why        If not NULL, receives the reason for a failure, as
 *                   "LINE:COL: message".
 * @return  The problem, freed with dvs_builder_free_problem(b, p, size); or
 *          NULL if the text does not parse, the builder refuses part of it,
 *          or memory runs out.
 */
DVS_API dvs_problem_t *dvs_problem_parse_text(dvs_builder_t *b, const char *text, size_t len,
                                              size_t *size, dvs_text_meta_t **meta,
                                              char *why, size_t whylen);

/** Free metadata returned by dvs_problem_parse_text(). NULL is a no-op. */
DVS_API void dvs_text_meta_free(dvs_text_meta_t *meta);

#ifdef __cplusplus
}
#endif

#endif /* DVS_WRITER_H */
