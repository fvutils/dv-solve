# Wide-variable constraint corpus (milestone 3, items A1-A2)

Where real SystemVerilog code puts constraints on random variables wider than
64 bits, and which constraint shapes that produces. The shapes drive the
corpus tests (A3), the perf suite (A4) and the order in which wide operators
get CDCL support.

**Provenance.** First drafted from memory, then checked online on
2026-12-13 (GitHub API on the repos named below, `master` branch; web search
for forums). Sections marked *checked* were read in the source; anything
still unconfirmed says so. No code is quoted beyond single short constraint
lines restated as shapes; the pseudo-SV examples are written fresh.

**Main finding of the check.** In the open-source testbenches read, wide
random values are almost always either unconstrained, set to a fixed value
by a knob, or declared as packed arrays of 32-bit words that the constraints
never touch as a whole. Constraints that really work on more than 64 bits at
once (ranges, popcount, arithmetic) were not found in OpenTitan or the PULP
AXI VIP; where such patterns exist (flip masks, address bounds) the variable
is narrow (39 bits, `AW` bits). The wide-arithmetic shapes (S5, S6, S10-S12,
S15, S18, S19) are therefore from forums, tool tests and our own fuzzing, not
from production testbenches.

## 1. Sources

### 1.1 OpenTitan DV (lowRISC, Apache-2.0) — checked
URL: https://github.com/lowRISC/opentitan
- **AES** `hw/ip/aes/dv/env/aes_message_item.sv`: the key is
  `rand bit [7:0][31:0] aes_key[2]` (two 256-bit shares), IV is a packed
  128-bit `[3:0][31:0]`. Only constraint on them: when a knob bit is set,
  each equals a fixed (non-rand) value of the same width (S3). Shares are not
  tied by an XOR constraint. `aes_seq_item.sv` has 128-bit `data_in`,
  unconstrained.
- **KMAC** `hw/ip/kmac/dv/env/seq_lib/kmac_base_vseq.sv`: key shares are one
  packed `rand bit [1:0][15:0][31:0]` (1024 bits), unconstrained (S1), written
  to CSRs word by word. Same file: a narrow data mask made contiguous with
  `$countones(m ^ {m[N-2:0],1'b0}) <= 2` and biased with
  `$countones(m) dist {...}` (new shape S20; narrow here).
- **HMAC** `hw/ip/hmac/dv/env/seq_lib/hmac_base_vseq.sv`: key is an unpacked
  array of 32-bit words: narrow for us. (Draft said a wide key: wrong.)
- **OTBN** `hw/ip/otbn/dv/uvm/env/seq_lib/otbn_dmem_err_vseq.sv`,
  `otbn_intg_err_vseq.sv`: error injection randomizes a 39-bit flip mask with
  `$countones(mask) inside {[1:2]}` per 32-bit word plus 7 ECC bits; the
  312-bit wide word is corrupted word by word (S10, but split to narrow by
  the author). Bignum operands come from the Python random instruction
  generator (`hw/ip/otbn/dv/rig`), not SV constraints, so the draft's S6
  source "OTBN modulus constraints" is wrong; S6 stays as a plausible shape
  without a checked source.
- **Common agents** `hw/dv/sv/key_sideload_agent/key_sideload_item.sv`
  (`rand bit [KeyWidth-1:0] key0, key1`), `push_pull_agent/push_pull_item.sv`
  (parameter-width data): wide and unconstrained. CSRNG command data is a
  queue of 32-bit words (`csrng_agent/csrng_item.sv`).
- Not found: "key != 0 / != '1" constraints on wide seeds (draft guess for
  keymgr/CSRNG). The keymgr_dpe base vseq uses narrow knobs
  (`do_invalid_otp_key`, `const_decoy_ones`) and builds the bad keys in
  procedural code. S2 keeps only a forum/plausibility basis.
- `prim_secded` widths up to 137/128 exist (FPV assertion files
  `hw/ip/prim/fpv/vip/prim_secded_137_128_assert_fpv.sv`), but their DV
  injects errors in narrow words as above.

### 1.2 UVM RAL (Accellera uvm-core, Apache-2.0) — checked
URL: https://github.com/accellera-official/uvm-core,
`src/macros/uvm_reg_defines.svh`: `UVM_REG_DATA_WIDTH` and
`UVM_REG_ADDR_WIDTH` default to 64 and may be overridden; wider designs
redefine them, which makes every `uvm_reg_data_t` wide. Register values are
built from narrow `rand` fields (S9). Usage of wider overrides in real
projects: not checked.

### 1.3 Bus VIPs — PULP `axi` checked; commercial not checkable
- pulp-platform `axi` (https://github.com/pulp-platform/axi, SolderPad
  Hardware License 0.51), `src/axi_test.sv`: `w_data`/`r_data` are
  `rand logic [DW-1:0]`, randomized with no constraint (S1; DW up to 1024).
  Random master picks an address with `addr >= begin; addr <= end;
  addr + len <= end` (and a variant `addr + ((len+1) << size) <= end`): S14,
  with SV wrap-around semantics of `AW` bits. The 4 KB rule is enforced by a
  retry loop in procedural code, not a constraint. AW is normally 32/64, so
  this is narrow in practice, but it is exactly the wrap-around add/sub shape
  of phase C.
- Commercial VIPs (proprietary): only general shapes (128-512-bit data with
  strobes) from user forums; nothing checkable.

### 1.4 Networking testbenches — not found
No open SV IPv6 generator with 128-bit address constraints was found by web
search; S7/S8 address-prefix shapes stay as plausible examples written from
the IPv6 address plan (RFC 4291 prefixes), not from code.

### 1.5 Forums (Verification Academy, Cadence community; shapes only) — partly checked
Checked threads use `$countones` in constraints on generic vectors (e.g.
"Issue with using $countones in constraint",
https://verificationacademy.com/forums/t/issue-with-using-countones-in-constraint/33981;
"hot bit randomization",
https://verificationacademy.com/forums/t/hot-bit-randomization/28522;
Cadence "constraints randomize bits in a vector",
https://community.cadence.com/cadence_technology_forums/f/functional-verification/8702).
Threads specifically about >64-bit ranges, byte-distinct 128-bit words or
unique wide arrays were not found by search; those shapes (S5, S12, S17)
remain unverified.

### 1.6 Tool tests and vendor docs — checked
- Verilator `test_regress/t/` (CC0-1.0 test files):
  `t_constraint_assoc_arr_wide.v` (65- and 129-bit associative-array keys,
  element `==` const), `t_randomize_queue_wide.v` /
  `t_randomize_unpacked_wide.v` (66-bit elements `==` const: S3 shape in
  arrays), `t_constraint_countones.v` (`$countones(x) == 1` on 33 bits).
- Metrics DSim solver options guide
  (https://metrics-help.freshdesk.com/support/solutions/articles/154000141191):
  its SAT solver bit-blasts to CNF and uses range analysis to avoid treating
  values at full width — the same idea as our B1.
- CRV papers advising field splitting (draft 1.6): not re-found; unverified.

## 2. Shapes

Width is the typical width of the wide var. `K` is a constant.

| Id | Shape | Example (pseudo-SV) | Width | Operators | Sources |
|----|-------|---------------------|-------|-----------|---------|
| S1 | Unconstrained wide value | `rand bit [255:0] key;` | 128-1024 | none | 1.1, 1.3 (checked) |
| S2 | Not a forbidden constant | `key != 0; key != '1;` | 128-384 | `!=` const | plausible; not found in 1.1 |
| S3 | Knob selects fixed value | `(mode == ZERO) -> key == 0;` | 66-256 | `->`, `==` const | 1.1 AES, 1.6 (checked) |
| S4 | Masked shares | `share1 == key ^ share0;` | 128-512 | `^` var-var | not found (1.1 AES shares are free) |
| S5 | Range bound | `x inside {[K1:K2]};` / `x < lim;` | 128 | `<= >=` const | 1.5 |
| S6 | Bignum operand below modulus | `m[255]==1; m[0]==1; a < m; b < m;` | 256 | bit extract, `<` var-var | plausible (OTBN uses Python RIG) |
| S7 | Prefix / field equals constant | `addr[127:118] == 10'h3fa; addr[63:0] != 0;` | 128 | extract `==`/`!=` const | plausible (1.4) |
| S8 | Alignment | `addr[5:0] == 0;` or `(x & 'h3f) == 0;` | 128 | extract or `&` const | 1.3, 1.5 |
| S9 | Value built from narrow fields | `reg_val == {f3, f2, f1, f0}; f1 < 10;` | 128-256 | concat | 1.2 (checked) |
| S10 | Error/flip mask with few bits | `$countones(err) inside {[1:2]};` | 39-256 | popcount | 1.1 OTBN (39 bits), 1.5, 1.6 |
| S11 | One-hot / N-hot | `$onehot(m);` / `m == (1 << i);` | 128-256 | popcount, shift by var | 1.5 |
| S12 | Byte slices distinct | `foreach (b[i]) x[8*i+:8] != x[8*i+8+:8];` | 128 | extract var-var `!=` | 1.5 |
| S13 | Strobe masking | `(data & ~strb_mask) == 0;` | 128-1024 | `& ~` var-var | 1.3 |
| S14 | No wrap past the end | `base + len <= K;` (len narrow) | 128 | add, `<=` | 1.3 PULP axi (AW bits; checked) |
| S15 | 4 KB / page boundary | `x[127:12] == (x + len - 1) >> 12;` | 128 | add, shift const, extract | 1.3 (procedural retry, not a constraint) |
| S16 | Corner-value weighting | `x dist {0:=1, '1:=1, [1:'1-1]:/8};` | 128 | dist | 1.5 |
| S17 | Unique wide array | `unique {keys};` (keys: `bit [127:0] [N]`) | 128 | pairwise `!=` | 1.5 |
| S18 | Run of ones | `m == ((1 << n) - 1) << s;` | 128 | shift by var, sub | 1.5 |
| S19 | Modular / divisibility | `x % K == 0;` | 128-256 | mod (rare) | plausible |
| S20 | Contiguous mask | `$countones(m ^ (m << 1)) <= 2;` | 4-256 | xor, shift const, popcount | 1.1 KMAC (narrow) |

## 3. Operators by shape (A2)

| Operator class | Shapes | Count | Supported on CDCL now (milestone 2) |
|----------------|--------|-------|-------------------------------------|
| compare with const (`== != < <=`) | S2 S3 S5 S7* S8* | 5 | yes |
| compare var-var | S6 S12* S17 | 3 | yes (same width/sign) |
| extract / bit-slice | S6 S7 S8 S12 S15 | 5 | no |
| bitwise with const mask (`& \| ^`) | S8 S13 | 2 | no |
| bitwise var-var | S4 S13 S20 | 3 | no |
| inside ranges / dist | S5 S16 | 2 | ranges via compares; dist no |
| concat | S9 | 1 | no |
| popcount (`$countones`, `$onehot`) | S10 S11 S20 | 3 | no |
| add/sub | S14 S15 S18 | 3 | yes, but wrap-around cases can stall (C1/C2) |
| shift by const | S15 S20 | 2 | no |
| shift by var | S11 S18 | 2 | no |
| mul/div/mod | S19 | 1 | no (rare) |

(* after extraction to a narrow slice.)

### Priority for adding operators

1. **Extract / slice** (S6-S8, S12, S15). Most common gap; a slice of a wide
   var compared with a constant is a narrow constraint. Item B2 (split wide
   vars used only through fields) covers most of it without new propagators.
2. **Concat** (S9). The mirror of slicing; also handled by field splitting.
3. **Bitwise with constant masks** (S8, S13). Equivalent to per-bit fixing;
   cheap to propagate on wide bounds/bits.
4. **Bitwise var-var XOR** (S4). Masked shares: one share free, other
   determined; trivial if solved in order (key, share0 free; share1 derived).
5. **Wrap-safe add/sub** (S14, S15, S18): fix the stall first (C1, C2).
6. **Popcount / one-hot** (S10, S11). Common in forums; route to the
   bit-blaster until there is a propagator.
7. **dist on wide** (S16), shifts, mul/div/mod: leave on the bit-blaster.

Most real wide vars (S1-S3, S5, S17) are already covered. The common
uncovered ones are field-shaped (slices, concat, masks), which supports doing
B2 before new wide propagators.

The online check (section 1) strengthens this: real testbenches mostly leave
wide values free or fixed (S1, S3), which CDCL already handles, and split
anything harder into 32/39-bit words by hand. The order above stands; the
main value of wide support is not making users split by hand, and the
wrap-around add/sub fix (S14, checked in PULP axi) stays a correctness item.
