# The problem model

This page describes how a constraint problem is expressed through the Python
and C APIs. (SMT-LIB2 input has its own rules; see {doc}`../guides/smt2-solver`.)

## Variables

A variable has:

- an **id**, which expressions use to refer to it. A problem with *n*
  variables uses the ids 0 to *n*−1, each declared once;
- a **width** in bits, from 1 to 64;
- a **signedness**;
- a **range**, `lo` to `hi` inclusive, that its value must stay within.

```{literalinclude} ../../examples/concepts.py
:language: python
:start-after: "# [var]"
:end-before: "# [/var]"
```

The range is itself a constraint. A narrower range than the width allows is a
cheap way to restrict a variable.

## Expressions

Expressions are built bottom-up. Each builder method returns a reference (an
integer) that you pass to other methods:

```{literalinclude} ../../examples/concepts.py
:language: python
:start-after: "# [expr]"
:end-before: "# [/expr]"
```

## Expression width and signedness

Expressions follow SystemVerilog's rules for expression size and sign
(IEEE 1800, "Expression bit lengths" and "Signed expressions"):

- **Constants are 32-bit signed integers**, like an unsized literal such as
  `10` or `-3`. A value that doesn't fit in 32 bits is 64 bits wide.
- **A comparison sets the width** of everything beneath it: both sides are
  evaluated at the width of the wider side. Arithmetic and bitwise operators,
  unary `-` and `~`, the left operand of a shift and both arms of `?:` take
  that width. A shift amount, a condition, and the operands of `&&`, `||`
  and `!` are sized on their own.
- **An expression is signed only if all its operands are signed.** One
  unsigned operand makes the comparison unsigned, as in SystemVerilog.
- **Arithmetic wraps** at the expression's width. Each operand is first
  extended to that width according to its own signedness.

Because constants are 32 bits wide, arithmetic on narrow variables doesn't
wrap at the variables' width. For 8-bit unsigned `x`:

| Constraint | Evaluated as | Satisfied by |
|---|---|---|
| `x + 200 == 300` | 32-bit unsigned | `x == 100` |
| `x + 3 < 10` | 32-bit unsigned | `x` from 0 to 6 |
| `x < -1` | 32-bit unsigned (`-1` is `0xFFFFFFFF`) | every `x` |

64-bit variables make a 64-bit expression, which wraps at 64 bits.

Division and `%` truncate toward zero; the remainder takes the sign of the
dividend. `>>` is a logical shift of the expression's bit pattern, as in
SystemVerilog: for a negative signed operand it does not preserve the sign.
`>>>` (`BIN_ASHR`) is an arithmetic shift in a signed expression, copying the
sign bit in, and the same as `>>` in an unsigned one. Python's `>>` on a
signed value corresponds to `>>>`.

## Operators

Binary operators, used with `expr_binary(op, lhs, rhs)`:

| Constant | Meaning |
|---|---|
| `BIN_ADD`, `BIN_SUB`, `BIN_MUL` | `+`, `-`, `*` |
| `BIN_DIV`, `BIN_MOD` | `/`, `%` |
| `BIN_BAND`, `BIN_BOR`, `BIN_BXOR` | bitwise `&`, `\|`, `^` |
| `BIN_LSHIFT`, `BIN_RSHIFT`, `BIN_ASHR` | `<<`, `>>`, `>>>` |
| `BIN_EQ`, `BIN_NEQ` | `==`, `!=` |
| `BIN_LT`, `BIN_LTE`, `BIN_GT`, `BIN_GTE` | `<`, `<=`, `>`, `>=` |
| `BIN_AND`, `BIN_OR` | logical `&&`, `\|\|` |

Unary operators, used with `expr_unary(op, operand)`:

| Constant | Meaning |
|---|---|
| `UN_NOT` | logical `!` |
| `UN_INVERT` | bitwise `~` |
| `UN_NEG` | arithmetic `-` |

All of these are in `dv_solve.problem`.

Other expression forms:

| Method | Meaning |
|---|---|
| `expr_ite(cond, a, b)` | `cond ? a : b`; with Boolean `a` and `b`, an if/else constraint |
| `expr_in_set(v, [e1, e2, ...])` | `v inside {e1, e2, ...}` |
| `expr_in_range(v, lo, hi)` | `v inside {[lo:hi]}` |
| `expr_in_ranges(v, [(lo, hi), ...])` | `v inside {[lo1:hi1], [lo2:hi2], ...}` |
| `expr_extract(v, hi, lo)` | `v[hi:lo]` |
| `expr_concat(hi, lo, lo_width)` | `{hi, lo}` |
| `expr_extend(v, from_bits, to_bits, sign_extend)` | zero- or sign-extension |
| `expr_cast(v, to_bits, to_signed)` | `T'(v)`: `v` evaluated at least `to_bits` wide, then truncated or extended and read at the new signedness |

A value used where a condition is expected (as a constraint of its own, or as
an operand of `&&`, `||` or `!`) holds when it is nonzero.

Some relations are constraints in their own right. Pass what they return to
`add_constraint`:

| Method | Constraint |
|---|---|
| `expr_sum(total, [e1, e2, ...])` | `total == e1 + e2 + ...` |
| `expr_countones(n, v)` | `n == $countones(v)` |
| `expr_clog2(n, v)` | `n == $clog2(v)` |
| `expr_reach(layers, labels, states, edges)` | the layers are a walk over a labelled graph |

`expr_reach` describes a sequence of dependent steps, such as the hops of a
route or the commands sent to a state machine. Each layer is a list of
variables that together hold one state, and each step has one label variable.
`states` lists the values of each state, and each edge is
`(from_state, label, to_state)`, with states given by position. Step `k` takes
one edge: layer `k` holds its `from_state`, `labels[k]` its label, and layer
`k+1` its `to_state`. The solver then sees the whole walk at once, instead of
searching step by step.

The variables may be up to 64 bits wide. A soft `expr_reach` takes variables of
up to 63 bits; `SolveCtx` refuses a wider one with `CompileIncompleteError`.

## Constraints

- `add_constraint(e)` requires `e` to hold.
- `add_all_different([id1, id2, ...])` requires the variables to take
  pairwise different values (SystemVerilog `unique`): any number of
  variables, each at most 32 bits wide.
- `add_soft_constraint(e, priority)` asks for `e` to hold where possible.
  See {doc}`soft-constraints`.
- `add_dist(id, entries)` gives a variable a weighted distribution
  (SystemVerilog `dist`). See {doc}`randomization-seeds`.

## Example

Each part of this example builds and solves one small problem:

```{literalinclude} ../../examples/features.py
:language: python
:lines: 2-
```

## Limits

- A variable wider than 64 bits is declared with no range (`lo=0`, or
  `-2**63` when signed, and `hi=2**63 - 1`) and read with
  `SolveCtx.get_value_wide`. The CDCL engine solves it when it is only
  compared with a constant or with a variable of its width, added or
  subtracted, or sliced and concatenated within 64-bit words, up to 4096
  bits. Any other use, such as a product or a bitwise operator, raises
  `CompileUnsupportedError`; the SMT-LIB2 front end solves those on the
  bit-blaster (see {ref}`wide bit-vectors <smt2-wide>`).
- Some constraint shapes can't be compiled yet and raise
  `CompileIncompleteError` instead of being ignored. These are mostly
  64-bit expressions, such as `>>` of a signed 64-bit variable.
