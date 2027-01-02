#ifndef DVS_PROBLEM_H
#define DVS_PROBLEM_H

#include <stddef.h>
#include <stdint.h>
#include "dv_solve.h"  /* public types: dvs_expr_t, dvs_binop_t, ... */
#include "dvs_pool.h"   /* dvs_pool_t, EXPR_NULL */

#ifdef __cplusplus
extern "C" {
#endif


/* ------------------------------------------------------------------ */
/* ExprKind — discriminates expression node types                      */
/* ------------------------------------------------------------------ */
typedef enum {
    EXPR_CONST    = 0,  /* integer constant          */
    EXPR_VAR      = 1,  /* variable reference by id  */
    EXPR_BINARY   = 2,  /* binary operation          */
    EXPR_UNARY    = 3,  /* unary operation           */
    EXPR_ITE      = 4,  /* if-then-else              */
    EXPR_IN_RANGE = 5,  /* value in [lo, hi]         */
    EXPR_IN_SET   = 6,  /* value in {v0, v1, ...}    */
    EXPR_EXTEND   = 7,  /* zero/sign extend          */
    EXPR_EXTRACT  = 8,  /* bit-slice extract         */
    EXPR_CONCAT   = 9,  /* bit concatenation         */
    EXPR_SUM      = 10, /* n-ary sum: r == v0+v1+...+vN */
    EXPR_COUNTONES = 11, /* popcount: r == countones(x)  */
    EXPR_CLOG2    = 12, /* r == ceil(log2(x))           */
    EXPR_ARRAY_SELECT = 13, /* r = base[index]              */
    EXPR_IN_RANGES = 14, /* value in [lo0,hi0] U [lo1,hi1] U ... */
    EXPR_SV_CAST  = 15, /* explicit width/signedness conversion, of an
                         * EXPLICIT problem (SV elaboration, dvs_sv.h) */
    EXPR_CAST     = 16, /* cast to a type: SV `T'(x)`  */
    EXPR_CONST_WIDE = 17, /* integer constant wider than 64 bits */
    /* Array templates (dvs_tmpl.h): only in a problem with arrays, which a
     * handle expands per size before anything compiles it. */
    EXPR_ARRAY_SIZE = 18, /* the size of an array: int              */
    EXPR_LOOP_INDEX = 19, /* the index of an enclosing foreach: int */
    EXPR_ELEM     = 20, /* array[index]: an element, 0 out of range */
    EXPR_REDUCE   = 21, /* body(item 0) op body(item 1) op ...     */
    EXPR_REACH    = 22, /* a walk over a labelled graph (ExprReach) */
} ExprKind;



/* ------------------------------------------------------------------ */
/* Expression node structs                                             */
/*                                                                     */
/* Every node begins with a 32-bit `kind` (an ExprKind) so any         */
/* dvs_expr_t can be cast to `ExprKind *` to read its type before      */
/* casting to the specific struct.                                     */
/*                                                                     */
/* These structs are the problem image format (DVS_PROBLEM_FORMAT_     */
/* VERSION, little-endian): fixed-width fields only, explicit padding, */
/* every 8-byte field 8-aligned, every node DVS_IMAGE_ALIGN-aligned in */
/* the pool. dvs_image.c pins their layout.                            */
/* ------------------------------------------------------------------ */

/** Integer literal
 *
 * `width` == 0 is an UNSIZED literal, typed like a SystemVerilog integer
 * literal: 32 bits, signed, when the value fits in int32; otherwise 32 bits
 * unsigned when `is_signed` is 0 and the value fits in uint32; otherwise 64
 * bits (signed if the value is negative or `is_signed` is set). See
 * dvs_sv_const_type().
 *
 * `width` > 0 is a SIZED literal of exactly that many bits; `is_signed`
 * selects its signedness and `value` supplies its low `width` bits (the
 * SMT-LIB front end emits these, e.g. #x03 is an 8-bit 3). */
typedef struct {
    uint32_t kind;       /* EXPR_CONST                           */
    uint8_t  is_signed;  /* non-zero for signed interpretation   */
    uint8_t  _p8;
    uint16_t _p16;
    uint32_t width;      /* 0 = unsized, else the literal's width */
    uint32_t _p32;       /* `value` at offset 16 on every host    */
    int64_t  value;      /* bit pattern / signed value           */
} ExprConst;

/** The value of `v` read as a `width`-bit (1..64) number of the given
 * signedness: its low `width` bits, sign-extended when signed. A sized
 * ExprConst holds its value in this form, which is what the CDCL compile
 * reads it as; width 0 or 64 returns `v`. */
static inline int64_t dvs_const_wrap(int64_t v, uint32_t width, uint8_t is_signed) {
    if (width == 0 || width >= 64) return v;
    uint64_t m = ((uint64_t)1 << width) - 1;
    uint64_t u = (uint64_t)v & m;
    if (is_signed && ((u >> (width - 1)) & 1u)) u |= ~m;
    return (int64_t)u;
}

/** A sized constant wider than an int64 can spell: `width` bits (65..DVS_MAX_WIDTH),
 * read as signed when `is_signed`. `n_limbs` = ceil(width / 64) 64-bit limbs
 * follow the node, least significant first; the bits of the top limb above
 * `width` are zero. A single node, so a constant of any width is one leaf
 * (a chain of 64-bit `concat`s nests one level a limb, and the bit-blaster
 * refused one 1024 limbs deep). The builder emits a plain ExprConst for a
 * width of 64 or less. */
typedef struct {
    uint32_t kind;       /* EXPR_CONST_WIDE                      */
    uint8_t  is_signed;
    uint8_t  _p8[3];
    uint32_t width;
    uint32_t n_limbs;
    uint64_t limbs[];
} ExprConstWide;

/* Fill a freshly allocated ExprConstWide (the caller checked the arguments),
 * clearing the bits above `width`. */
static inline void dvs_const_wide_init(ExprConstWide *n, uint32_t n_limbs,
                                       const uint64_t *limbs, uint32_t width,
                                       uint8_t is_signed) {
    n->kind = EXPR_CONST_WIDE;
    n->is_signed = is_signed ? 1 : 0;
    n->_p8[0] = n->_p8[1] = n->_p8[2] = 0;
    n->width = width;
    n->n_limbs = n_limbs;
    for (uint32_t i = 0; i < n_limbs; i++) n->limbs[i] = limbs[i];
    if (width % 64u)
        n->limbs[n_limbs - 1] &= ((uint64_t)1 << (width % 64u)) - 1;
}

/* Bit `i` of a wide constant's own `width`-bit pattern. */
static inline int dvs_const_wide_bit(const ExprConstWide *n, uint32_t i) {
    return (int)((n->limbs[i / 64u] >> (i % 64u)) & 1u);
}

/** Variable reference */
typedef struct {
    uint32_t kind;      /* EXPR_VAR   */
    uint32_t var_id;    /* 0-based variable index               */
} ExprVar;

/** Binary operation */
typedef struct {
    uint32_t kind;  /* EXPR_BINARY */
    uint32_t    op;     /* dvs_binop_t */
    dvs_expr_t  lhs;
    dvs_expr_t  rhs;
} ExprBinary;

/** Unary operation */
typedef struct {
    uint32_t kind;    /* EXPR_UNARY */
    uint32_t    op;   /* dvs_unop_t */
    dvs_expr_t  operand;
} ExprUnary;

/** If-then-else */
typedef struct {
    uint32_t kind;    /* EXPR_ITE */
    dvs_expr_t  cond;
    dvs_expr_t  then_e;
    dvs_expr_t  else_e;
} ExprITE;

/** Range membership: value in [lo, hi] */
typedef struct {
    uint32_t kind;    /* EXPR_IN_RANGE */
    dvs_expr_t  value;
    dvs_expr_t  lo;
    dvs_expr_t  hi;
} ExprInRange;

/**
 * Set membership: value in {elems[0], elems[1], ..., elems[n_elems-1]}.
 *
 * n_elems dvs_expr_t values are stored immediately after this struct in pool
 * memory.  Use expr_in_set_elems() to obtain the pointer.
 */
typedef struct {
    uint32_t kind;     /* EXPR_IN_SET */
    dvs_expr_t  value;
    uint32_t n_elems;
} ExprInSet;

/**
 * Multi-range membership: value in [lo0,hi0] U [lo1,hi1] U ... U [lo{n-1},hi{n-1}].
 *
 * 2*n_ranges dvs_expr_t values follow this struct in pool memory: the lo refs
 * (n_ranges of them) then the hi refs (n_ranges of them). Use
 * expr_in_ranges_los()/expr_in_ranges_his() to obtain the pointers.
 */
typedef struct {
    uint32_t kind;     /* EXPR_IN_RANGES */
    dvs_expr_t  value;
    uint32_t n_ranges;
} ExprInRanges;

/** Zero / sign extend operand from `from_bits` to `to_bits` bits */
typedef struct {
    uint32_t kind;        /* EXPR_EXTEND      */
    uint8_t  sign_extend; /* 0=zero, 1=sign   */
    uint8_t  _p8;
    uint16_t _p16;
    uint32_t from_bits;   /* source width     */
    uint32_t to_bits;     /* destination width */
    dvs_expr_t  operand;
} ExprExtend;

/** Explicit conversion (EXPR_SV_CAST), the cast of an EXPLICIT problem
 * (dvs_builder_expr_sv_cast()).
 *
 * Takes the low `from_bits` bits of `operand`, extends them to `to_bits`
 * (sign-extending when `sign_extend`), and reads the result as a signed value
 * when `dst_signed`, else unsigned. SV elaboration inserts it where a
 * SystemVerilog context changes a value's meaning -- a signed operand used in
 * an unsigned context -- so the engines downstream never have to infer that
 * conversion themselves. Same layout as ExprExtend. */
typedef struct {
    uint32_t kind;        /* EXPR_SV_CAST     */
    uint8_t  sign_extend; /* 0=zero, 1=sign   */
    uint8_t  dst_signed;  /* result signedness */
    uint16_t _p16;
    uint32_t from_bits;   /* source width     */
    uint32_t to_bits;     /* destination width */
    dvs_expr_t  operand;
} ExprSvCast;

/** A cast to the type (`to_bits`, `to_signed`): SystemVerilog's
 * `T'(operand)` for an integral T, and the cast of PSS and similar languages.
 *
 * The operand is an assignment-like context (IEEE 1800 6.24.1, 11.8.1): when
 * `to_bits` is wider than the operand's own width it is propagated into the
 * operand, so `cast(a * b, 64, 0)` multiplies 32-bit `a` and `b` at 64 bits;
 * the operand's signedness stays its own. The value is then truncated to
 * `to_bits`, or extended by the operand's signedness, and read as signed when
 * `to_signed`. The node's own type is (`to_bits`, `to_signed`). SV
 * elaboration rewrites it into extracts and EXPR_SV_CAST nodes, so no engine
 * sees it. */
typedef struct {
    uint32_t kind;        /* EXPR_CAST        */
    uint32_t to_bits;     /* result width     */
    uint8_t  to_signed;   /* result signedness */
    uint8_t  _p8;
    uint16_t _p16;
    dvs_expr_t  operand;
} ExprCast;

/** Bit-slice extract: result = operand[hi_bit:lo_bit] */
typedef struct {
    uint32_t kind;     /* EXPR_EXTRACT */
    uint32_t hi_bit;
    uint32_t lo_bit;
    dvs_expr_t  operand;
} ExprExtract;


/** Bit concatenation: result = {hi, lo}
 *  lo_width is the bit width of the lo operand. */
typedef struct {
    uint32_t kind;       /* EXPR_CONCAT  */
    uint32_t lo_width;   /* width of lo operand in bits */
    dvs_expr_t  hi;
    dvs_expr_t  lo;
} ExprConcat;

/** N-ary sum: result == var_ids[0] + var_ids[1] + ... + var_ids[n-1].
 *  n_vars uint32_t var_ids follow immediately after this struct in pool. */
typedef struct {
    uint32_t kind;       /* EXPR_SUM */
    dvs_expr_t  result;     /* result variable dvs_expr_t   */
    uint32_t n_vars;     /* number of summand variables */
    /* dvs_expr_t refs[n_vars] follow in pool (each an EXPR_VAR) */
} ExprSum;

/** Reachability over a labelled graph (EXPR_REACH): boolean, true when
 *  layers 0..L-1 are a walk of L states, step k taking edge e with
 *  layer[k] == states[from[e]], label[k] == label[e] and
 *  layer[k+1] == states[to[e]]. A state is F field values. Solved natively as a
 *  hard top-level constraint, else as its expansion. The fixed part is followed in the pool by
 *    dvs_expr_t refs[L*F + L-1]   layers row-major (layer k field f at
 *                                 k*F+f), then the L-1 labels; each EXPR_VAR
 *    (pad to 8)
 *    int64_t  states[N*F]         state s field f at s*F+f
 *    int64_t  labels[E]
 *    uint32_t from[E], to[E]      state indices, < N
 *  dvs_reach_*() below give the offsets. */
typedef struct {
    uint32_t kind;       /* EXPR_REACH */
    uint32_t n_layers;   /* L >= 2     */
    uint32_t n_fields;   /* F >= 1     */
    uint32_t n_states;   /* N >= 1     */
    uint32_t n_edges;    /* E >= 1     */
    uint32_t _pad;
} ExprReach;

static inline uint64_t dvs_reach_n_refs(const ExprReach *n) {
    return (uint64_t)n->n_layers * n->n_fields + (n->n_layers ? n->n_layers - 1 : 0);
}
/* Byte offset of the states, from the node's start. */
static inline uint64_t dvs_reach_states_at(const ExprReach *n) {
    return (sizeof(ExprReach) + dvs_reach_n_refs(n) * 4u + 7u) & ~(uint64_t)7u;
}
static inline uint64_t dvs_reach_size(const ExprReach *n) {
    return dvs_reach_states_at(n) + (uint64_t)n->n_states * n->n_fields * 8u
           + (uint64_t)n->n_edges * 16u;
}
static inline const dvs_expr_t *dvs_reach_refs(const ExprReach *n) {
    return (const dvs_expr_t *)(n + 1);
}
static inline const int64_t *dvs_reach_states(const ExprReach *n) {
    return (const int64_t *)((const char *)n + dvs_reach_states_at(n));
}
static inline const int64_t *dvs_reach_labels(const ExprReach *n) {
    return dvs_reach_states(n) + (uint64_t)n->n_states * n->n_fields;
}
static inline const uint32_t *dvs_reach_from(const ExprReach *n) {
    return (const uint32_t *)(dvs_reach_labels(n) + n->n_edges);
}
static inline const uint32_t *dvs_reach_to(const ExprReach *n) {
    return dvs_reach_from(n) + n->n_edges;
}

/** Popcount: result == number of 1-bits in operand. */
typedef struct {
    uint32_t kind;       /* EXPR_COUNTONES */
    dvs_expr_t  result;     /* result variable dvs_expr_t  */
    dvs_expr_t  operand;    /* input variable dvs_expr_t   */
} ExprCountones;

/** Ceil-log2: result == ceil(log2(operand)). operand must be > 0. */
typedef struct {
    uint32_t kind;       /* EXPR_CLOG2   */
    dvs_expr_t  result;     /* result variable dvs_expr_t  */
    dvs_expr_t  operand;    /* input variable dvs_expr_t   */
} ExprClog2;

/** Array element select: result = base_var[index].
 *  Elements are contiguous variables: base_var_id .. base_var_id+n_elems-1.
 *  The compiler lowers this into an ITE chain for small n_elems. */
typedef struct {
    uint32_t kind;          /* EXPR_ARRAY_SELECT         */
    uint32_t base_var_id;   /* first element variable ID */
    uint32_t n_elems;       /* number of elements        */
    dvs_expr_t  result;        /* result variable dvs_expr_t   */
    dvs_expr_t  index;         /* index expression dvs_expr_t  */
} ExprArraySelect;

/** The size of an array (EXPR_ARRAY_SIZE): a 32-bit signed int. */
typedef struct {
    uint32_t kind;          /* EXPR_ARRAY_SIZE */
    uint32_t array_id;
} ExprArraySize;

/** The index of the enclosing foreach or reduction that binds `level`
 *  (EXPR_LOOP_INDEX): a 32-bit signed int. */
typedef struct {
    uint32_t kind;          /* EXPR_LOOP_INDEX */
    uint32_t level;
} ExprLoopIndex;

/** An element of an array (EXPR_ELEM), of the array's element type; 0 when
 *  `index` is out of range. */
typedef struct {
    uint32_t   kind;        /* EXPR_ELEM */
    uint32_t   array_id;
    dvs_expr_t index;
    uint32_t   _pad;
} ExprElem;

/** A reduction over an array (EXPR_REDUCE): `body`, with LOOP_INDEX(level)
 *  bound to each index in turn, folded with `op` (DVS_BIN_ADD, MUL, BAND,
 *  BOR or BXOR). Of the type of `body`; over an empty array, the identity of
 *  `op`. */
typedef struct {
    uint32_t   kind;        /* EXPR_REDUCE */
    uint32_t   op;
    uint32_t   array_id;
    uint32_t   level;
    dvs_expr_t body;
} ExprReduce;

/* ------------------------------------------------------------------ */
/* Variable / Constraint / Source specifications                       */
/* ------------------------------------------------------------------ */

/**
 * VarSpec — declares one variable.
 * Lives in the problem pool; linked together via `next`.
 */
typedef struct {
    dvs_expr_t  next;       /* next VarSpec, or EXPR_NULL */
    uint32_t var_id;     /* 0-based index              */
    uint32_t width;      /* bit width (1-64 for the CDCL engine; wider
                          * ones are bit-blasted)       */
    uint8_t  is_signed;  /* non-zero = signed          */
    uint8_t  kind;       /* dvs_var_kind_t (DVS_VAR_RAND, ...)          */
    uint16_t order;      /* solve-order stage: 0 none, else 1.. earliest
                          * first (dvs_builder_set_var_order); with
                          * BeforeSpecs, a lower bound                 */
    int64_t  lo;         /* initial lower bound        */
    int64_t  hi;         /* initial upper bound        */
} VarSpec;

/**
 * ConstraintSpec — one constraint expression tree.
 * Lives in the problem pool; linked via `next`.
 */
typedef struct {
    dvs_expr_t  next;  /* next ConstraintSpec, or EXPR_NULL */
    dvs_expr_t  root;  /* root dvs_expr_t of the expression    */
    uint32_t constraint_id; /* user-visible constraint ID (contradiction analysis) */
} ConstraintSpec;

/**
 * SourceSpec — a group of variables to randomize together.
 *
 * `n_vars` uint32_t variable IDs are stored immediately after this
 * struct in pool memory.  Use source_spec_vars() to obtain the pointer.
 */
typedef struct {
    dvs_expr_t  next;    /* next SourceSpec, or EXPR_NULL */
    uint32_t n_vars;  /* number of variable IDs that follow */
} SourceSpec;

/**
 * AllDiffSpec -- declares an all-different constraint over a set of vars.
 * n_vars uint32_t variable IDs follow immediately in pool memory.
 */
typedef struct {
    dvs_expr_t  next;       /* next AllDiffSpec, or EXPR_NULL */
    uint32_t n_vars;     /* number of variable IDs that follow */
} AllDiffSpec;


/**
 * SoftSpec -- a soft (relaxable) constraint with a priority.
 * Higher priority value = lower priority (relaxed first on conflict).
 */
typedef struct {
    dvs_expr_t  next;       /* next SoftSpec, or EXPR_NULL */
    dvs_expr_t  root;       /* root dvs_expr_t of the constraint expression */
    uint32_t priority;   /* 0 = highest priority, larger = relaxed first */
    uint32_t constraint_id; /* original hard constraint ID (contradiction analysis) */
} SoftSpec;


/**
 * DistSpec -- declares a distribution constraint on a variable.
 * n_entries entries follow immediately in pool memory: dvs_dist_entry_t
 * values (use dist_spec_entries() to obtain the pointer), or with has_exprs
 * dvs_dist_entry_ex_t ones, evaluated on each call with the guard.
 */
typedef struct {
    dvs_expr_t  next;       /* next DistSpec, or EXPR_NULL */
    uint32_t var_id;     /* variable this distribution applies to   */
    uint32_t n_entries;  /* number of entries that follow             */
    dvs_expr_t index;    /* in a ForeachSpec body: var_id is an array id and
                          * this the element's index; else EXPR_NULL      */
    dvs_expr_t guard;    /* holds when nonzero; EXPR_NULL: always (only
                          * with has_exprs)                               */
    uint32_t has_exprs;  /* 1: dvs_dist_entry_ex_t entries                */
} DistSpec;

/** The size of one entry of `ds`. */
static inline uint32_t dist_spec_entry_size(const DistSpec *ds) {
    return ds->has_exprs ? (uint32_t)sizeof(dvs_dist_entry_ex_t)
                         : (uint32_t)sizeof(dvs_dist_entry_t);
}

/** The expressions of `ds`: dist_spec_expr(ds, i) for i below this, its
 *  guard (i == 0, maybe EXPR_NULL) and each entry's lo, hi and weight. */
static inline uint32_t dist_spec_n_exprs(const DistSpec *ds) {
    return ds->has_exprs ? 1 + 3 * ds->n_entries : 1;
}

static inline dvs_expr_t dist_spec_expr(const DistSpec *ds, uint32_t i) {
    if (i == 0) return ds->guard;
    const dvs_dist_entry_ex_t *e = (const dvs_dist_entry_ex_t *)(ds + 1) + (i - 1) / 3;
    return (i - 1) % 3 == 0 ? e->lo : (i - 1) % 3 == 1 ? e->hi : e->weight;
}

/**
 * ArraySpec -- declares one array of variables whose size is given on each
 * call (dvs_randomize_arrays). Array ids are their own space, 0..n-1.
 */
typedef struct {
    dvs_expr_t next;        /* next ArraySpec, or EXPR_NULL */
    uint32_t   array_id;
    uint32_t   elem_width;  /* 1..64 */
    uint8_t    elem_signed;
    uint8_t    kind;        /* dvs_var_kind_t: RAND or STATE */
    uint8_t    size_random; /* its size is solved before the call's elements
                             * (dvs_builder_set_array_size_random)         */
    uint8_t    _p8;
    uint32_t   slot;        /* a slot array: the slot it takes
                             * (dvs_builder_add_slot_array); else DVS_NO_SLOT */
    uint16_t   order;       /* solve-order stage of every element, as VarSpec */
    uint16_t   _p16;
    dvs_expr_t import_spec; /* an import array (dvs_builder_add_array_import):
                             * its ArrayImportSpec; else EXPR_NULL           */
    uint32_t   _p32;
} ArraySpec;

/**
 * ArrayImportSpec -- what an import array stands for: array export
 * `export_index` of the object reached through its slot path, as
 * ImportSpec (no DVS_PATH_LOOP word). `n_path` (at least 1) uint32_t slot
 * indices follow in pool memory. Named by ArraySpec.import_spec.
 */
typedef struct {
    uint32_t   export_index;
    uint32_t   n_path;
} ArrayImportSpec;

/**
 * ArrayExportSpec -- one array export of a part (dvs_builder_add_array_export):
 * a RAND array, not a slot array or an import, other parts may import. Its
 * index is its place in the order the array exports were declared; the list
 * links them newest first.
 */
typedef struct {
    dvs_expr_t next;        /* next ArrayExportSpec, or EXPR_NULL */
    uint32_t   array_id;
} ArrayExportSpec;

/**
 * ForeachSpec -- constraints instantiated once per element of an array,
 * with EXPR_LOOP_INDEX(level) bound to the element's index. Its body is its
 * own lists of constraints, soft constraints and distributions; a nested
 * foreach names this one as its `parent`. Every ForeachSpec, nested or not,
 * is in the problem's foreach list.
 */
typedef struct {
    dvs_expr_t next;            /* next ForeachSpec, or EXPR_NULL */
    dvs_expr_t parent;          /* the enclosing ForeachSpec, or EXPR_NULL */
    uint32_t   array_id;
    uint32_t   level;
    dvs_expr_t constraints_head;
    uint32_t   n_constraints;
    dvs_expr_t softs_head;
    uint32_t   n_softs;
    dvs_expr_t dists_head;
    uint32_t   n_dists;
    dvs_expr_t befores_head;    /* its BeforeSpecs, per element */
    uint32_t   n_befores;
} ForeachSpec;

/**
 * BeforeSpec -- `solve lhs before rhs` (dvs_builder_add_before), at top level
 * or in a ForeachSpec body. Each end is an EXPR_VAR or EXPR_ELEM node, or
 * DVS_ARRAY_MEMBER_BIT | array id for every element of an array. Expansion
 * folds the ends to variables per instance; the stages are the longest
 * paths over them (dvs_before_stages, dvs_tmpl.h).
 */
typedef struct {
    dvs_expr_t next;        /* next BeforeSpec, or EXPR_NULL */
    uint32_t   lhs;
    uint32_t   rhs;
    uint32_t   _p32;
} BeforeSpec;

/** An all-different member that is a whole array (its elements), not a
 *  variable. */
#define DVS_ARRAY_MEMBER_BIT  0x80000000u

/**
 * ExportSpec -- one export of a part (dvs_builder_add_export): a variable
 * other parts may import. Its export index is its place in the order the
 * exports were declared; the list links them newest first.
 */
typedef struct {
    dvs_expr_t next;        /* next ExportSpec, or EXPR_NULL */
    uint32_t   var_id;
} ExportSpec;

/**
 * ImportSpec -- binds variable `var_id` (of kind DVS_VAR_IMPORT) to export
 * `export_index` of the object reached through slot path[0] of this part,
 * then slot path[1] of that object's part, and so on. `n_path` (at least 1)
 * uint32_t slot indices follow in pool memory.
 */
typedef struct {
    dvs_expr_t next;        /* next ImportSpec, or EXPR_NULL */
    uint32_t   var_id;
    uint32_t   export_index;
    uint32_t   n_path;
} ImportSpec;


/* ------------------------------------------------------------------ */
/* dvs_problem_t                                                        */
/*                                                                     */
/* The caller supplies a buffer; solve_problem_init() places this      */
/* struct at the front and initialises a dvs_pool_t for all expression */
/* and spec data immediately after it.                                 */
/*                                                                     */
/* All dvs_expr_t values are offsets from &sp->pool (i.e. from the start  */
/* of the embedded pool, NOT from the start of the buffer).           */
/* ------------------------------------------------------------------ */

struct dvs_problem_s {
    uint32_t   magic;             /* DVS_PROBLEM_MAGIC                 */
    uint32_t   format_version;    /* DVS_PROBLEM_FORMAT_VERSION        */
    uint32_t   n_vars;            /* number of variables added         */
    uint32_t   n_constraints;     /* number of constraints added       */
    uint32_t   n_sources;         /* number of source groups added     */
    dvs_expr_t    vars_head;         /* head of VarSpec linked list       */
    dvs_expr_t    constraints_head;  /* head of ConstraintSpec linked list */
    dvs_expr_t    sources_head;      /* head of SourceSpec linked list    */
    uint32_t   n_alldiffs;         /* number of AllDifferent constraints */
    dvs_expr_t    allDiff_head;       /* head of AllDiffSpec linked list    */
    uint32_t   n_softs;            /* number of soft constraints         */
    dvs_expr_t    softs_head;         /* head of SoftSpec linked list       */
    uint32_t   n_dists;            /* number of distribution constraints */
    dvs_expr_t    dists_head;         /* head of DistSpec linked list       */
    uint32_t   next_constraint_id; /* auto-incrementing constraint ID counter */
    uint32_t   flags;             /* DVS_PROBLEM_F_* */
    uint32_t   n_arrays;          /* number of ArraySpecs (0: no template) */
    dvs_expr_t    arrays_head;       /* head of ArraySpec linked list    */
    uint32_t   n_foreachs;        /* number of ForeachSpecs            */
    dvs_expr_t    foreachs_head;     /* head of ForeachSpec linked list  */
    uint32_t   n_slots;           /* slots of a part (0: not a part with slots) */
    uint32_t   n_exports;         /* number of ExportSpecs             */
    dvs_expr_t    exports_head;      /* head of ExportSpec linked list   */
    uint32_t   n_imports;         /* number of ImportSpecs             */
    dvs_expr_t    imports_head;      /* head of ImportSpec linked list   */
    uint32_t   n_befores;         /* number of top-level BeforeSpecs   */
    dvs_expr_t    befores_head;      /* head of BeforeSpec linked list   */
    uint32_t   n_array_exports;   /* number of ArrayExportSpecs        */
    dvs_expr_t    array_exports_head; /* head of ArrayExportSpec linked list */
    uint32_t   _p32;              /* keeps `pool` 8-aligned            */
    dvs_pool_t pool;              /* MUST be last field                */
    /* pool data region follows immediately in the same buffer         */
};

/** The problem's expressions are already EXPLICIT: every constant is sized
 * and every operator's operands already share the width and signedness the
 * operator works at (SMT-LIB bit-vector semantics). SV elaboration (dvs_sv.h)
 * is skipped for such a problem. Set by the SMT-LIB2 front end. */
#define DVS_PROBLEM_F_EXPLICIT  0x1u

/** Each instance of a soft constraint in a foreach has a priority of its
 * own, in iteration order (dvs_builder_set_soft_iter, dvs_tmpl.c). Format 8. */
#define DVS_PROBLEM_F_SOFT_ITER 0x2u

/** The flag bits an image may have. */
#define DVS_PROBLEM_F_ALL       (DVS_PROBLEM_F_EXPLICIT | DVS_PROBLEM_F_SOFT_ITER)

/** Typed operators (DVS_BIN_ULT .. DVS_BIN_LSHR, dv_solve.h): the operator
 *  names its signedness; the node is self-determined. */
static inline int dvs_binop_is_typed(int op) {
    return op >= DVS_BIN_ULT && op <= DVS_BIN_LSHR;
}
static inline int dvs_binop_is_typed_cmp(int op) {
    return op >= DVS_BIN_ULT && op <= DVS_BIN_SGE;
}
/** A typed operator that reads its operands signed (SLT..SGE, SDIV..SMOD). */
static inline int dvs_binop_typed_signed(int op) {
    return (op >= DVS_BIN_SLT && op <= DVS_BIN_SGE)
        || (op >= DVS_BIN_SDIV && op <= DVS_BIN_SMOD);
}

/** dvs_problem_t.magic: the bytes "DVSP". The image is little-endian, so
 *  the word reads as this value only on a little-endian host: a big-endian
 *  runtime refuses every image. */
#define DVS_PROBLEM_MAGIC  0x50535644u

/** The alignment of every node in an image's pool, whatever the host. */
#define DVS_IMAGE_ALIGN  8u

/**
 * Check that `size` bytes at `img` (8-aligned) are a problem image this
 * runtime can read: magic, format version and byte order, the pool header
 * against `size`, and every offset reachable from the header -- the spec
 * lists and the expression trees under them -- in range and aligned, so a
 * walk of the image reads only inside it; node kinds, operators and variable
 * kinds are known values, and variable ids are below n_vars. Expression
 * children sit at lower offsets than their parent, as every builder
 * allocates them.
 *
 * @return 0 if it is, else -1 with the reason in `why` (if not NULL).
 */
int dvs_problem_check_image(const void *img, size_t size, char *why, size_t whylen);

/** What an expression node is made of: its size in bytes and the nodes it
 *  refers to, `n_kids` in kids[] and then `n_more` at `more` (the elements
 *  of an in-set, the bounds of an in-ranges, the terms of a sum). */
typedef struct {
    uint64_t          size;
    uint32_t          n_kids;
    dvs_expr_t        kids[3];
    const dvs_expr_t *more;
    uint64_t          n_more;
} image_node_t;

/** A distribution's guard and entries read only variables (STATE ones, or
 *  others that dvs_problem_dist_order() can order before the distribution's
 *  variable), elements of STATE arrays, loop indices and constants
 *  (dvs_image.c). The image check has passed. @return 0 if they do, else -1
 *  with the reason in `why` (if not NULL), starting "DIST_RAND: ". */
int dvs_problem_check_dists(const dvs_problem_t *p, char *why, size_t whylen);

/** The variables other than STATE ones that distribution `ds` (in `p`)
 *  reads in its guard and entries: their distinct ids into `out` (at most
 *  `cap`). `kind`: the dvs_var_kind_t of each variable id. @return how many
 *  there are (more than `cap` when they did not fit). */
uint32_t dvs_dist_rand_reads(const dvs_problem_t *p, const DistSpec *ds,
                             const uint8_t *kind, uint32_t *out, uint32_t cap);

/** The solve order that has every variable a distribution reads (other
 *  than STATE ones) decided before the distribution's variable (the dists
 *  of `p` itself, not those of foreach bodies). A variable read by a
 *  distribution that has no solve-order stage of its own is moved to a
 *  stage before the distribution's variable (an implicit `solve r before
 *  x`); one with an explicit stage must already be before it. When `order`
 *  is not NULL it is set to the stage of each variable id (VarSpec.order
 *  values, renumbered; 0 for the last). @return 1 when some distribution
 *  reads such a variable (and `order` is set), 0 when none does (`order`
 *  untouched), -1 with the reason in `why` (starting "DIST_RAND: ") when no
 *  order does: a distribution reads its own variable, one solved in its
 *  stage or after it, or distributions read each other in a cycle. */
int dvs_problem_dist_order(const dvs_problem_t *p, uint16_t *order, char *why, size_t whylen);

/** Describe the node at `node`, which has `avail` bytes of image after it
 *  (dvs_image.c). -1 if its kind or operator is unknown or it does not fit. */
int dvs_image_node(const void *node, uint64_t avail, image_node_t *out);

/** Convert a pool offset (dvs_expr_t) to a real pointer. */
#define POOL_PTR(sp, ref)  dvs_pool_ptr(&(sp)->pool, (ref))

/* ------------------------------------------------------------------ */
/* Lifecycle                                                           */
/* ------------------------------------------------------------------ */

/**
 * Initialise a dvs_problem_t in a caller-supplied buffer.
 *
 * @param buf       Suitably aligned buffer (e.g. from malloc / block_alloc).
 * @param buf_size  Total size of `buf`.
 * @return  Pointer to the initialised problem (== buf), or NULL on error.
 */
dvs_problem_t *solve_problem_init(void *buf, size_t buf_size);

/**
 * Initialise with sizing hints (n_vars/constraints/sources are ignored
 * in Phase 3 — the pool is flat; hints will be used in Phase 4 for
 * static-segment pre-allocation).
 */
dvs_problem_t *solve_problem_init_sized(void *buf, size_t buf_size,
                                       uint32_t n_vars,
                                       uint32_t n_constraints,
                                       uint32_t n_sources);

/**
 * Reset the problem for reuse.  Clears all counts, linked-list heads,
 * and resets the pool (all previous ExprRefs become invalid).
 */
void solve_problem_reset(dvs_problem_t *sp);

/**
 * No-op for caller-managed buffers.  Provided for symmetry with future
 * heap-managed variants; safe to call unconditionally.
 */
void solve_problem_destroy(dvs_problem_t *sp);

/* Write a one-line s-expression of `ref` into `buf` (always NUL-terminated,
 * truncated to `n`), for diagnostics. `show_vals` adds each variable's
 * current value. Defined in dvs_validate.c. */
void dvs_expr_dump(const dvs_ctx_t *ctx, const dvs_problem_t *sp,
                   dvs_expr_t ref, int show_vals, char *buf, size_t n);

/* The value of `ref` in its own type over the context's current values (a
 * pinned variable's pin), as the model check evaluates it: its low 64 bits
 * in *v, or for dvs_expr_truth() whether it is nonzero. -1 if it cannot be
 * evaluated. Defined in dvs_validate.c. */
int dvs_expr_value(const dvs_ctx_t *ctx, const dvs_problem_t *sp, dvs_expr_t ref,
                   int64_t *v);

/* A bound of a dist entry: dvs_expr_value(), but -1 also for one over 64 bits
 * that is negative or past INT64_MAX. */
int dvs_expr_bound(const dvs_ctx_t *ctx, const dvs_problem_t *sp, dvs_expr_t ref,
                   int64_t *v);

/* A weight: 0 when negative, at most UINT32_MAX; -1 if it cannot be evaluated. */
int dvs_expr_weight(const dvs_ctx_t *ctx, const dvs_problem_t *sp, dvs_expr_t ref,
                    uint32_t *v);
int dvs_expr_truth(const dvs_ctx_t *ctx, const dvs_problem_t *sp, dvs_expr_t ref,
                   int *v);

/* Whether `ref` holds when var vids[i] has value vals[i] (in the var's own
 * type; a wide var's low 64 bits) for i < n, regardless of the model: 1 or
 * 0, or -1 if it reads any other var or cannot be evaluated. For a compile
 * pass that tabulates a small constraint. Defined in dvs_validate.c. */
int dvs_expr_truth_at(dvs_ctx_t *ctx, const dvs_problem_t *sp, dvs_expr_t ref,
                      const uint32_t *vids, const int64_t *vals, uint32_t n);
/* The same over a partial assignment, in Kleene logic: 1 or 0 when the given
 * values decide `ref` (`x != 3 || y < 2` is 1 at x = 4 alone), else 2. */
int dvs_expr_truth3_at(dvs_ctx_t *ctx, const dvs_problem_t *sp, dvs_expr_t ref,
                       const uint32_t *vids, const int64_t *vals, uint32_t n);
/* dvs_expr_truth3_at(); when it gives 2 and res is not NULL, *res is a
 * sub-tree of `ref` with the same value under every extension of the given
 * values (a decided ITE's branch, the open side of a connective whose other
 * side does not decide it), else `ref`. */
int dvs_expr_truth3r_at(dvs_ctx_t *ctx, const dvs_problem_t *sp, dvs_expr_t ref,
                        const uint32_t *vids, const int64_t *vals, uint32_t n,
                        dvs_expr_t *res);
/* dvs_expr_value() at the given values: 0, or -1 if it cannot be evaluated
 * there. */
int dvs_expr_value_at(dvs_ctx_t *ctx, const dvs_problem_t *sp, dvs_expr_t ref,
                      const uint32_t *vids, const int64_t *vals, uint32_t n,
                      int64_t *v);

/* ------------------------------------------------------------------ */
/* Expression builders — return EXPR_NULL on pool overflow             */
/* ------------------------------------------------------------------ */

dvs_expr_t expr_const(dvs_problem_t *sp, int64_t value, uint8_t is_signed);
/** A sized constant of `width` bits (see ExprConst). width 0 == expr_const. */
dvs_expr_t expr_const_sized(dvs_problem_t *sp, int64_t value, uint8_t is_signed,
                         uint32_t width);
/** A constant of `width` bits from `n_limbs` 64-bit limbs, least significant
 *  first (see ExprConstWide; a plain sized ExprConst when width <= 64).
 *  Bits at and above `width` are ignored. EXPR_NULL when `width` is 0 or
 *  over DVS_MAX_WIDTH, or `n_limbs` is not ceil(width / 64). */
dvs_expr_t expr_const_wide(dvs_problem_t *sp, uint32_t n_limbs,
                           const uint64_t *limbs, uint32_t width,
                           uint8_t is_signed);
dvs_expr_t expr_var(dvs_problem_t *sp, uint32_t var_id);
dvs_expr_t expr_binary(dvs_problem_t *sp, dvs_binop_t op, dvs_expr_t lhs, dvs_expr_t rhs);
dvs_expr_t expr_unary(dvs_problem_t *sp, dvs_unop_t op, dvs_expr_t operand);
dvs_expr_t expr_ite(dvs_problem_t *sp, dvs_expr_t cond, dvs_expr_t then_e, dvs_expr_t else_e);
dvs_expr_t expr_in_range(dvs_problem_t *sp, dvs_expr_t value, dvs_expr_t lo, dvs_expr_t hi);

/**
 * Build an in-set node.
 *
 * @param n_elems  Number of elements in `elems`.
 * @param elems    Array of dvs_expr_t values (the allowed set members).
 */
dvs_expr_t expr_in_set(dvs_problem_t *sp, dvs_expr_t value,
                    uint32_t n_elems, const dvs_expr_t *elems);

dvs_expr_t expr_extend(dvs_problem_t *sp, dvs_expr_t operand,
                    uint32_t from_bits, uint32_t to_bits, uint8_t sign_extend);
dvs_expr_t expr_extract(dvs_problem_t *sp, dvs_expr_t operand,
                     uint32_t hi_bit, uint32_t lo_bit);
/** A cast of `operand` to (`to_bits`, `to_signed`); see ExprCast. */
dvs_expr_t expr_cast(dvs_problem_t *sp, dvs_expr_t operand,
                  uint32_t to_bits, uint8_t to_signed);

dvs_expr_t expr_concat(dvs_problem_t *sp, dvs_expr_t hi, dvs_expr_t lo,
                    uint32_t lo_width);

/** Build an N-ary sum expression: result == sum of var_ids[].
 *  @param result   dvs_expr_t of the result variable.
 *  @param n_vars   Number of summand variable ExprRefs.
 *  @param var_refs Array of dvs_expr_t values for summand variables. */
dvs_expr_t expr_sum(dvs_problem_t *sp, dvs_expr_t result,
                 uint32_t n_vars, const dvs_expr_t *var_refs);

/** Build a countones (popcount) expression: result == popcount(operand). */
dvs_expr_t expr_countones(dvs_problem_t *sp, dvs_expr_t result, dvs_expr_t operand);

/** Build a clog2 expression: result == ceil(log2(operand)). */
dvs_expr_t expr_clog2(dvs_problem_t *sp, dvs_expr_t result, dvs_expr_t operand);

/** Build an array-select expression: result = base[index].
 *  @param base_var_id  First element variable ID (elements are contiguous).
 *  @param n_elems      Number of array elements.
 *  @param result       dvs_expr_t for the result variable.
 *  @param index        dvs_expr_t for the index expression. */
dvs_expr_t expr_array_select(dvs_problem_t *sp, uint32_t base_var_id,
                          uint32_t n_elems, dvs_expr_t result, dvs_expr_t index);

/* ------------------------------------------------------------------ */
/* Problem builders                                                    */
/* ------------------------------------------------------------------ */

/** Add a variable; returns dvs_expr_t to its VarSpec, or EXPR_NULL. */
dvs_expr_t problem_add_var(dvs_problem_t *sp, uint32_t var_id,
                        uint32_t width, uint8_t is_signed,
                        int64_t lo, int64_t hi);

/** Add a constraint; returns dvs_expr_t to its ConstraintSpec, or EXPR_NULL. */
dvs_expr_t problem_add_constraint(dvs_problem_t *sp, dvs_expr_t root);

/**
 * Add a source group; returns dvs_expr_t to its SourceSpec, or EXPR_NULL.
 *
 * @param n_vars   Number of variable IDs.
 * @param var_ids  Array of variable IDs.
 */
dvs_expr_t problem_add_source(dvs_problem_t *sp,
                           uint32_t n_vars, const uint32_t *var_ids);


/**
 * Add an AllDifferent constraint over the given variable IDs.
 * @param n_vars   Number of variable IDs.
 * @param var_ids  Array of variable IDs.
 * @return dvs_expr_t to the AllDiffSpec, or EXPR_NULL on overflow.
 */
dvs_expr_t problem_add_all_different(dvs_problem_t *sp,
                                  uint32_t n_vars, const uint32_t *var_ids);

/**
 * Add a soft (relaxable) constraint.
 * @param root     dvs_expr_t of the constraint expression root.
 * @param priority Priority (0 = highest, larger = relaxed first on conflict).
 * @return dvs_expr_t to the SoftSpec, or EXPR_NULL on overflow.
 */
dvs_expr_t problem_add_soft_constraint(dvs_problem_t *sp, dvs_expr_t root,
                                    uint32_t priority);

/**
 * Add a distribution constraint on a variable.
 * @param var_id     Variable ID this distribution applies to.
 * @param n_entries  Number of dvs_dist_entry_t items.
 * @param entries    Array of dvs_dist_entry_t values (copied into the pool).
 * @return dvs_expr_t to the DistSpec, or EXPR_NULL on overflow.
 */
dvs_expr_t problem_add_dist(dvs_problem_t *sp, uint32_t var_id,
                         uint32_t n_entries, const dvs_dist_entry_t *entries);

/** Return a pointer to the entry array of a DistSpec node. */
dvs_dist_entry_t *dist_spec_entries(dvs_problem_t *sp, dvs_expr_t dist_ref);

/* ------------------------------------------------------------------ */
/* Access helpers for variable-length nodes                            */
/* ------------------------------------------------------------------ */

/**
 * Return a pointer to the element array of an EXPR_IN_SET node.
 * The returned pointer is valid until the problem is reset or destroyed.
 */
dvs_expr_t *expr_in_set_elems(dvs_problem_t *sp, dvs_expr_t set_ref);

/** Lo / hi dvs_expr_t arrays of an EXPR_IN_RANGES node (n_ranges each). */
dvs_expr_t *expr_in_ranges_los(dvs_problem_t *sp, dvs_expr_t ref);
dvs_expr_t *expr_in_ranges_his(dvs_problem_t *sp, dvs_expr_t ref);

/**
 * Return a pointer to the variable-ID array of a SourceSpec node.
 */
uint32_t *source_spec_vars(dvs_problem_t *sp, dvs_expr_t src_ref);

/**
 * Return a pointer to the embedded pool base (&sp->pool).
 * Useful for ctypes tests that need to compute POOL_PTR manually.
 */
void *solve_problem_pool_base(dvs_problem_t *sp);

/**
 * A 64-bit fingerprint of the problem's bytes (header and pool), never 0.
 * Two problems built by the same calls in the same order have the same one.
 */
uint64_t dvs_problem_fingerprint(const dvs_problem_t *p);

#ifdef __cplusplus
}
#endif

#endif /* DVS_PROBLEM_H */
