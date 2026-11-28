# SolveProblemBuilder API

## Motivation

The original `SolveProblem` API requires a fixed-size buffer allocated up
front.  On overflow, `dvs_pool_alloc` returns `EXPR_NULL` silently.
`SolveProblemBuilder` replaces this with a growable linked-list allocator
that never overflows and produces exact-sized buffers on `finalize()`.

The builder is the write-side API; `SolveProblem` remains the read-only
wire format consumed by `dvs_solver_compile`.

```
Builder (write)  -->  finalize()  -->  SolveProblem bytes (read)  -->  dvs_solver_compile
```

## C API

### Lifecycle

```c
// Create a builder.  block_size=0 uses the default (4096 bytes).
// alloc=NULL uses malloc.
SolveProblemBuilder *dvs_builder_create(uint32_t block_size, dvs_alloc_t *alloc);

// Reset to empty state, reusing allocated blocks.
void dvs_builder_reset(SolveProblemBuilder *b);

// Free all resources.
void dvs_builder_destroy(SolveProblemBuilder *b);

// Current bytes allocated in the virtual address space.
uint32_t dvs_builder_virtual_used(SolveProblemBuilder *b);
```

### Building Expressions

All functions mirror the existing `SolveProblem` API but never return
`EXPR_NULL` due to overflow.

```c
ExprRef dvs_builder_add_var(SolveProblemBuilder *b, uint32_t var_id,
                        uint8_t width, uint8_t is_signed,
                        int64_t lo, int64_t hi);

ExprRef dvs_builder_expr_const(SolveProblemBuilder *b, int64_t value, uint8_t is_signed);
ExprRef dvs_builder_expr_const_wide(SolveProblemBuilder *b, uint32_t n_limbs,
                                const uint64_t *limbs, uint32_t width,
                                uint8_t is_signed);   /* > 64-bit constant */
ExprRef dvs_builder_expr_var(SolveProblemBuilder *b, uint32_t var_id);
ExprRef dvs_builder_expr_binary(SolveProblemBuilder *b, uint32_t op,
                            ExprRef lhs, ExprRef rhs);
ExprRef dvs_builder_expr_unary(SolveProblemBuilder *b, uint32_t op, ExprRef operand);
ExprRef dvs_builder_expr_ite(SolveProblemBuilder *b,
                         ExprRef cond, ExprRef then_e, ExprRef else_e);
ExprRef dvs_builder_expr_in_range(SolveProblemBuilder *b,
                              ExprRef value, ExprRef lo, ExprRef hi);
ExprRef dvs_builder_expr_in_set(SolveProblemBuilder *b, ExprRef value,
                            uint32_t n_elems, ExprRef *elems);
ExprRef dvs_builder_expr_extend(SolveProblemBuilder *b, ExprRef operand,
                            uint8_t from, uint8_t to, uint8_t sign);
ExprRef dvs_builder_expr_extract(SolveProblemBuilder *b, ExprRef operand,
                             uint8_t hi, uint8_t lo);
ExprRef dvs_builder_expr_cast(SolveProblemBuilder *b, ExprRef operand,
                          uint8_t to_bits, uint8_t to_signed);   /* T'(x) */
ExprRef dvs_builder_add_constraint(SolveProblemBuilder *b, ExprRef root);
ExprRef dvs_builder_add_source(SolveProblemBuilder *b, uint32_t n_vars,
                           uint32_t *var_ids);
```

### Concat, Soft Constraints, Distribution



### Parts: exports and imports

A part (one class's problem, solved with others by `dvs_randomize_parts`)
reads another object's variables and dynamic arrays through imports, bound to
the exports of the object at a slot path. These calls are in `dvs_writer.h`
and use its type names (`dvs_builder_t`). See
`docs/site/reference/c-api.md` ("Parts") and `docs/verilator_problem_buffer.md`
("Parts") for the semantics.

```c
// Export a variable at the next export index (call order).  A derived
// class's part declares its base class's exports first.
// Returns the index, or -1 if the variable is not declared or is an import.
int dvs_builder_add_export(dvs_builder_t *b, uint32_t var_id);

// Make a declared variable an import of export `export_index` of the object
// at slot path `path` (n_path slot indices, or DVS_PATH_LOOP(level) after a
// slot array).  Returns 0, or -1.
int dvs_builder_add_import(dvs_builder_t *b, uint32_t var_id, uint32_t n_path,
                           const uint32_t *path, uint32_t export_index);

// DVS_HAS_ARRAY_IMPORTS is defined when the next two calls exist.

// Export a RAND array (not a slot array or an import) at the next array
// export index: the call order, apart from variable exports.  A derived
// class's part declares its base class's array exports first.
// Returns the index, or -1 if the array is not declared, is not RAND, or is
// a slot array or an import.
int dvs_builder_add_array_export(dvs_builder_t *b, uint32_t array_id);

// Make an array declared with dvs_builder_add_array (its kind ignored) an
// import of array export `export_index` of the object at slot path `path`,
// as dvs_builder_add_import but with no DVS_PATH_LOOP word.  Declare it with
// the export's element width and signedness.  set_array_size_random on it
// makes the exported array's size random.  In the call, its
// dvs_part_t.arrays entry is not read: pass {NULL, 0}.
// Returns 0, or -1 if the array is not declared, is already an import, is a
// slot array or an array export, n_path is 0, or the path has a
// DVS_PATH_LOOP word.
int dvs_builder_add_array_import(dvs_builder_t *b, uint32_t array_id,
                                 uint32_t n_path, const uint32_t *path,
                                 uint32_t export_index);
```

Python has no bindings for these calls.

### Finalize

```c
// Produce a contiguous SolveProblem buffer.
// Returns a malloc'd buffer; caller frees with dvs_builder_free_problem().
// *out_size receives the buffer size in bytes.
SolveProblem *dvs_builder_finalize(SolveProblemBuilder *b, size_t *out_size);

// Free a buffer returned by dvs_builder_finalize.
void dvs_builder_free_problem(SolveProblemBuilder *b, void *buf, size_t size);
```

## Python API

```python
from dv_solve.builder import SolveProblemBuilder

b = SolveProblemBuilder(block_size=4096)
b.add_var(0, width=8, is_signed=False, lo=0, hi=255)
b.add_var(1, width=8, is_signed=False, lo=0, hi=255)

v0 = b.expr_var(0)
v1 = b.expr_var(1)
b.add_constraint(b.expr_binary(BIN_LTE, v0, v1))

# Finalize to ctypes buffer
buf, size = b.finalize()

# Or finalize to Python bytes
data = b.finalize_bytes()

# Reset and reuse
b.reset()
```

### Soft Constraints, Distribution, AllDifferent (Python)



## Migration Guide

### Before (fixed-size SolveProblem)

```python
sp = SolveProblem(buf_size=65536)
sp.add_var(0, width=8, ...)
# ... EXPR_NULL on overflow
```

### After (SolveProblemBuilder)

```python
b = SolveProblemBuilder()
b.add_var(0, width=8, ...)
# ... never overflows
buf, size = b.finalize()
```

The `IRTranslator` and `NativeSolverBackend` have been migrated to use
the builder.  The old `SolveProblem` Python class remains available for
backward compatibility but is considered legacy for problem construction.
