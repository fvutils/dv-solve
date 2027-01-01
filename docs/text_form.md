# The text form of a problem (grammar version 1)

A problem image printed as S-expressions, and parsed back into an image
through the builder. The printer is `dvs_problem_write_text()` and the parser
`dvs_problem_parse_text()` (`src/c/dvs_text.c`, declared in `dvs_writer.h`).
Both are in the writer library and in the runtime.

The text carries what the image does not hold: the names of the variables and
arrays, a file table for the site, and a location and source string for each
constraint (`dvs_text_meta_t`).

```
(dvs 1 (flags explicit)
  (file "test_regress/t/t_dvs_class_basic.v" 14)
  (var x u8)
  (hard (> (zext 32 x) 32'd10) @15 "x > 10;")
  (hard (< (zext 32 x) 32'd20) @16 "x < 20;"))
```

## What a round trip keeps

The printer prints any well-formed image (one `dvs_problem_check_image`
accepts). For an image `p` that passes `dvs_problem_validate()`:

- `print(parse(print(p))) == print(p)`;
- the parsed image passes `dvs_problem_validate()` too;
- the parsed image holds the same records and expressions as `p`, with the
  same sharing: each live allocation of one equals its partner in the other
  once references are mapped.

The parsed image is byte for byte `p` only when `p` was built in the order
its text lists it, and holds no node that nothing reaches. Two things in the
image are not in the text:

- **Pool order.** The parser makes the builder calls in text order: records
  in pool order, and each expression's operands left to right, children
  before parents. A producer that builds operands in another order (for
  example C++ evaluating call arguments right to left) gets the same
  structure at other offsets.
- **Dead nodes.** A node no record reaches is not printed.

Also not printed: the header's `next_constraint_id` (the builder leaves it 0)
and flag bits other than `explicit` and `soft-iter` (the builder sets no
other).

## Lexical rules

- Blanks separate tokens; `;` starts a comment that runs to the end of the
  line.
- `(` `)` delimit forms. The token right after `(` is the form's head: it runs
  to the next blank or parenthesis, so heads such as `|`, `||`, `[]`, `[:]`
  and `{}` need no escaping.
- `[` `]` bracket a range inside a form.
- `"..."` is a string: `\"`, `\\`, `\n`, `\t`, `\r` and `\xHH` escapes.
- `|...|` is a name that is not a simple identifier, with `\|`, `\\` and
  `\xHH` escapes.
- `%N=` defines label `N` as the expression that follows; `%N` refers to it.
- Any other run of characters is an atom: a number, a literal, a type, a
  keyword or a plain name.

## Names

A name in the text is a variable's or an array's (one namespace). The printer
writes a name as given when it is a simple SystemVerilog identifier
(`[A-Za-z_][A-Za-z0-9_$]*`) that does not read as a type (`u8`, `s32`), and
between bars otherwise: `|obj.f|`, `|u8|`. An SV escaped identifier given as
`\a+b ` (backslash ... space) prints as `|a+b|`. A missing name prints as
`v<id>` or `a<id>`. A name that repeats an earlier one (a variable's or an
array's) gets the suffix `_1`, `_2`, ... that makes it unique. The parser
returns the names as the text spells them (bars and escapes removed).

The parser reads the declarations first, so a name may be used before the
form that declares it (the printer lists records in pool order, and a
producer may declare a variable after a constraint).

## Grammar

```
problem  := "(dvs" VERSION item* ")"            ; VERSION = 1 (DVS_TEXT_VERSION)

item     := "(flags" flag* ")"                  ; header flags
flag     := "explicit"                          ; DVS_PROBLEM_F_EXPLICIT
          | "soft-iter"                         ; DVS_PROBLEM_F_SOFT_ITER
          | "(slots" N ")"                      ; n_slots (a part with slots)
          | "(file" STRING* [LINE] ")"          ; the site's files, its own first; its line
          | var | array
          | "(hard" expr cattr* ")"             ; ConstraintSpec
          | "(soft" expr ["(pri" N ")"] cattr* ")" ; SoftSpec; priority 0 is left out
          | "(dist" target dentry* ")"          ; DistSpec, constant entries
          | "(dist_ex" target ["(if" expr ")"] xentry* ")" ; DistSpec with has_exprs, guard
          | "(source" NAME* ")"                 ; SourceSpec
          | "(unique" member* ")"               ; AllDiffSpec
          | "(before" end end ")"               ; BeforeSpec
          | "(export" NAME ")"                  ; ExportSpec, index = order of exports
          | "(import" NAME N path ")"           ; ImportSpec: export N through path
          | "(export_array" ARRAY ")"           ; ArrayExportSpec
          | "(import_array" ARRAY N path ")"    ; ArraySpec.import_spec (ArrayImportSpec)
          | "(foreach" ARRAY LEVEL item* ")"    ; ForeachSpec; nests (its parent)

var      := "(var" NAME TYPE vattr* ")"         ; VarSpec
vattr    := "aux" | "randc" | "state"           ; kind; rand is the default, left out
          | "(order" N ")"                      ; solve-order stage, 0 left out
          | "(bounds" INT INT ")"               ; only when not the type's range
          | "(id" N ")"                         ; only when not its declaration position
array    := "(array" NAME (TYPE | "(slot" N ")") aattr* ")"   ; ArraySpec; (slot N): a slot array
aattr    := "state" | "(order" N ")" | "size_random" | "(id" N ")"

cattr    := "@" LINE | "@" FILE ":" LINE        ; location: @15 is file 0
          | STRING                              ; source text
          | "(id" N ")"                         ; constraint_id, when not 0
target   := NAME | "([]" ARRAY expr ")"         ; a variable, or an element (in a foreach)
dentry   := "(" (":=" | ":/") (INT | "[" INT INT "]") N ")"     ; value or range, weight
xentry   := "(" (":=" | ":/") (expr | "[" expr expr "]") expr ")"
member   := NAME | "(elems" ARRAY ")"           ; a variable, or every element of an array
end      := expr | "(elems" ARRAY ")"           ; an EXPR_VAR or EXPR_ELEM, or a whole array
path     := "(" (N | "(idx" LEVEL ")")* ")"     ; slot words; (idx L) is DVS_PATH_LOOP(L)

TYPE     := "u" W | "s" W                       ; u8 = bit [7:0], s32 = int

expr     := NAME                                ; EXPR_VAR
          | LIT                                 ; EXPR_CONST, EXPR_CONST_WIDE
          | "%" N "=" expr | "%" N              ; a shared node: defined once, then named
          | "(" BINOP expr expr ")"             ; EXPR_BINARY
          | "(" UNOP expr ")"                   ; EXPR_UNARY
          | "(?" expr expr expr ")"             ; EXPR_ITE
          | "(range" expr expr expr ")"         ; EXPR_IN_RANGE: value lo hi
          | "(inside" expr expr* ")"            ; EXPR_IN_SET: value elems...
          | "(ranges" expr ("[" expr expr "]")* ")" ; EXPR_IN_RANGES
          | "(zext" [FROM] TO expr ")"          ; EXPR_EXTEND, zero
          | "(sext" [FROM] TO expr ")"          ; EXPR_EXTEND, sign
          | "(zext" [FROM] TYPE expr ")"        ; EXPR_SV_CAST: extend to W, read as TYPE
          | "(sext" [FROM] TYPE expr ")"
          | "(cast" TYPE expr ")"               ; EXPR_CAST: SV T'(x)
          | "([:]" expr HI LO ")"               ; EXPR_EXTRACT
          | "({}" [LOW] expr expr ")"           ; EXPR_CONCAT: {hi, lo}
          | "(sum" expr expr* ")"               ; EXPR_SUM: result == the sum of the rest
          | "($countones" expr expr ")"         ; EXPR_COUNTONES: result, operand
          | "($clog2" expr expr ")"             ; EXPR_CLOG2: result, operand
          | "(reach" L F "[" expr* "]" "[" INT* "]" "[" redge* "]" ")"
                                                ; EXPR_REACH: L layers of F fields; the layers' variables,
                                                ;   then the L-1 labels; the states, F values each; the edges
          | "(select" NAME N expr expr ")"      ; EXPR_ARRAY_SELECT: base var, n, result, index
          | "(.size" ARRAY ")"                  ; EXPR_ARRAY_SIZE
          | "(idx" LEVEL ")"                    ; EXPR_LOOP_INDEX
          | "([]" ARRAY expr ")"                ; EXPR_ELEM
          | "(" REDUCE ARRAY LEVEL expr ")"     ; EXPR_REDUCE

redge    := FROM INT TO                         ; state index, label, state index

BINOP    := + - * / % & | ^ << >> == != < <= > >= && || >>>
          | <u <=u >u >=u <s <=s >s >=s /u %u /s %s mods >>l    ; typed (DVS_BIN_ULT..LSHR)
UNOP     := - ! ~                               ; (- a) is unary, (- a b) binary
REDUCE   := .sum | .product | .and | .or | .xor ; DVS_BIN_ADD, MUL, BAND, BOR, BXOR

LIT      := W "'" ["s"] ("d" ["-"] DEC | "h" HEX | "b" BIN | "o" OCT)   ; sized
          | INT                                 ; unsized, signed (width 0)
          | "'d" DEC                            ; unsized, unsigned
```

### Literals

A sized constant of up to 64 bits prints in decimal: `8'd10`, `32'sd-3`,
`64'd18446744073709551615`. One over 64 bits (EXPR_CONST_WIDE) prints in hex,
`100'hfedcba9870123456789abcdef`. The parser also reads `'h`, `'b` and `'o`
up to 64 bits, and `'h` and `'b` above. The value is the constant's own
`W`-bit pattern; a signed one is read back by its sign (`8'sd-1` and
`8'shff` are the same constant).

Unsized constants appear only in problems that are not EXPLICIT: `5` and `-5`
are signed, `'d200` unsigned.

### Widths that are left out

The image stores the width an extend or a conversion starts from, and the
width of a concatenation's low part. The text leaves it out when the operand
node itself says it: a variable, a sized constant, an extend or a conversion
(its result), a slice, an array element, an array size or a loop index (32).
Otherwise it is written: `(zext 8 16 (+ a b))` extends from 8 bits,
`({} 8 hi (+ a b))` has an 8-bit low part. The parser reads the width back
the same way, from the node it has just built, and refuses the form when the
width is neither written nor evident.

### Shared nodes

An image is a DAG: Verilator reuses nodes (a variable reference, a constant,
a whole subexpression) under several parents, in 221 of the 936 images of the
corpus. A node reached more than once is printed once, where the text first
reaches it, as `%N=expr`, and as `%N` after that. Labels are numbered from 0
in text order. Labels are global to the text, so a node may be shared across
constraints:

```
(dvs 1 (flags explicit)
  (var v0 u4)
  (var v1 u4 state)
  (hard (|| (! (|| 1'd0 %0=(> %1=32'sd1 32'sd0)))
            (|| 1'd0 (&& %0 (&& (>= %2=v0 %3=4'd1) (<= %2 %4=v1))))))
  (dist_ex v0 (:= [%3 %4] %1)))
```

(`t_constraint_dist_range`, line broken here for the page.)

### Records and their order

Records are printed in pool order, the order the builder calls made them.
Lists in the image link newest first; the text lists them oldest first. A
foreach's body lists its constraints, soft constraints, distributions,
solve-befores and nested foreachs, again in pool order:

```
(dvs 1 (flags explicit)
  (array a0 u2 size_random)
  (hard (== (.size a0) 32'sd8))
  (foreach a0 0
    (hard (|| (|| (|| 1'd0 (== %0=([] a0 (idx 0)) 2'd0)) (== %0 2'd1)) (== %0 2'd2))))
  (var v0 u1 state))
```

The parser rebuilds each record with the builder call that made it:

| text | builder |
|---|---|
| `(var ...)` | `add_var`, then `set_var_kind`, `set_var_order` |
| `(array ...)` | `add_array` or `add_slot_array`, then `set_array_order`, `set_array_size_random` |
| `(hard e)` / `(soft e)` | `add_constraint` / `add_soft_constraint` (and the constraint id) |
| `(dist x ...)` / `(dist ([] a i) ...)` | `add_dist` / `add_dist_elem` |
| `(dist_ex ...)` | `add_dist_ex` / `add_dist_elem_ex` |
| `(source ...)`, `(unique ...)`, `(before ...)` | `add_source`, `add_all_different`, `add_before` |
| `(export x)`, `(import x N path)` | `add_export`, `add_import` |
| `(export_array a)`, `(import_array a N path)` | `add_array_export`, `add_array_import` |
| `(foreach a L ...)` | `foreach_begin`, the body, `foreach_end` |
| `(flags explicit soft-iter)`, `(slots N)` | `set_explicit`, `set_soft_iter`, `set_n_slots` |

A variable's kind `import` is not written: `(import x ...)` sets it.

## Metadata

| text | `dvs_text_meta_t` |
|---|---|
| `(var NAME ...)`, `(array NAME ...)` | `var_names[id]`, `array_names[id]` |
| `(file "a.sv" "b.svh" 14)` | `files`, `line` |
| `@15`, `@1:30` after a constraint | `cons[i].file`, `cons[i].line` |
| `"x > 10;"` after a constraint | `cons[i].source` |
| `(id 5)` after a constraint | `cons[i].constraint_id` |

A constraint's metadata is keyed by its spec, the `dvs_expr_t` that
`dvs_builder_add_constraint()` or `dvs_builder_add_soft_constraint()`
returned. A parse returns an entry for every hard and soft constraint, in text
order, with `spec` its offset in the parsed image and `soft` set for a soft
one.

## Errors

The parser reports the first error as `LINE:COL: message`: a token out of
place, an undeclared name, a name declared twice, an undefined or redefined
label, a bad literal, a location in a file the table lacks, or a builder call
that refuses its arguments. The builder is left reset.

## Limits

- Expressions nest at most 20000 deep (`DVS_SV_MAX_DEPTH`, the depth
  `dvs_problem_validate()` allows) in the printer and the parser, which
  recurse; foreachs at most `DVS_MAX_LOOP_LEVELS`.
- Typed operators (`<u` ... `>>l`) parse, but an image cannot hold them
  (`dvs_problem_check_image` refuses an operator above `>>>`).

## Soft constraints in a foreach (`soft-iter`)

With the flag `soft-iter` (`dvs_builder_set_soft_iter()`, image format 8),
each instance of a soft constraint in a foreach gets a priority of its own
when the problem is expanded for a call's sizes, in the order the loops
unrolled list them (IEEE 1800-2023 18.5.13.1: a later iteration is preferred).
A body, the top level or one iteration of a foreach, holds its soft
constraints and its nested foreachs in the order of their `(pri N)`, a foreach
at the place of its least preferred soft constraint; the foreach's iterations
follow in index order, each holding its body. The `(pri N)` written are the
producer's, unchanged. A producer that numbers its soft constraints in the
order it adds them, foreach bodies included, as Verilator does, gets the order
of the unrolled loops:

```
(dvs 1 (flags explicit soft-iter)
  (array a u8)
  (var x u8)
  (foreach a 0
    (soft (== x ([:] (idx 0) 7 0)) (pri 4294967295) @9 "soft x == i;")
    (soft (== x ([:] (+ (idx 0) 32'sd10) 7 0)) (pri 4294967294) @10 "soft x == i + 10;"))
  (soft (< x 8'd5) (pri 4294967293) @12 "soft x < 5;"))
```

Expanded for 2 elements, from the least preferred: `x == 0`, `x == 10`,
`x == 1`, `x == 11`, `x < 5`. Without the flag each instance has the `(pri N)`
of its soft constraint, so all of `x == 0` and `x == 1` tie (and are less
preferred than both of `x == 10` and `x == 11`); the order of a tie is not
defined.

A parser that does not know the flag refuses the text (`unknown flag`).

## Version

The text is versioned apart from the image format. The parser drives the
builder API, so a change to the image layout needs no change to the text, and
text written by an older printer stays readable as long as the grammar
version is the same. A new flag (such as `soft-iter`) is new grammar that
leaves the version as it is: text without it reads as before, and an older
parser refuses text with it.
