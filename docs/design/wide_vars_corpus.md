# Wide-variable constraint corpus (milestone 3, items A1-A2)

Where real SystemVerilog code puts constraints on random variables wider than
64 bits, and which constraint shapes that produces. The shapes drive the
corpus tests (A3), the perf suite (A4) and the order in which wide operators
get CDCL support.

**Provenance.** No web tools were available when this was written
(2026-12-13). Every source below is from memory of the public projects and is
marked *unverified*: file paths and details are guesses until checked online.
No code is quoted; each constraint is restated in our own words, and the
pseudo-SV examples are written fresh for this document.

## 1. Sources

### 1.1 OpenTitan crypto IP DV (lowRISC, Apache-2.0) — unverified
URL: https://github.com/lowRISC/opentitan (DV under `hw/ip/<ip>/dv/`).
- **AES** (`hw/ip/aes/dv/`, guess): sequence items randomize a 256-bit key
  (used as 128/192/256 by key length), a 128-bit IV and 128-bit data blocks.
  Keys are mostly unconstrained; some modes pick fixed or all-zero keys by a
  knob (implication from a narrow mode var to `key == 0`). Keys are sent as
  two masked shares, where one share is random and the other is key XOR share.
- **KMAC / SHA3** (`hw/ip/kmac/dv/`, guess): key up to 512 bits held as
  arrays of 32-bit words or as two shares; length knob picks how many bits are
  used; prefix / function-name strings are byte arrays (narrow).
- **HMAC** (`hw/ip/hmac/dv/`, guess): 256-bit (later 1024-bit) key, written as
  32-bit words; message as a byte queue. Wide value only as the key.
- **OTBN** (`hw/ip/otbn/dv/`, guess): 256-bit wide data registers; random
  instruction streams; bignum operands for modular arithmetic tests need the
  modulus odd, top bit set, and operands below the modulus.
- **Key manager / CSRNG / EDN** (guess): 256-384-bit seeds and additional
  data; constraints are "not all zero" / "not all ones" and knob-selected
  fixed values.
- **prim_secded / memory ECC tests** (guess): 72-bit and wider codewords
  (64 data + 8 ECC; 128+ variants with integrity); errors injected with a
  random flip mask constrained to have 1 or 2 bits set.

### 1.2 UVM library RAL (Accellera, Apache-2.0) — unverified
URL: https://www.accellera.org/downloads/standards/uvm.
`uvm_reg_data_t` is `bit [UVM_REG_DATA_WIDTH-1:0]`, 64 by default; designs
with 128/256-bit registers redefine the width. Register values are built from
narrow `rand` fields, each with its own small constraint, so a wide register
value is a concatenation of narrow fields.

### 1.3 Bus VIPs: AXI / CHI / PCIe — unverified
- pulp-platform `axi` (SolderPad 0.51), `axi_test` random master: addresses
  ≤ 64 bits, data 32..1024 bits; data is mostly random with byte strobes.
- Commercial VIPs (Synopsys/Cadence/Siemens, proprietary; only the general
  shape is known from user forums): AXI/CHI data buses of 128-512 bits; write
  data masked by strobes; 4 KB boundary rule on the address. CHI address
  ≤ 52 bits, PCIe address 64 bits: those are narrow for us.

### 1.4 Networking testbenches — unverified
IPv6 addresses (128 bits) in packet generators: link-local prefix
`fe80::/10`, multicast `ff00::/8`, global unicast `2000::/3`, not
`::` or `::1`, interface ID (low 64 bits) non-zero. Ethernet MACs are 48 bits
(narrow). Frames are byte arrays, not wide packed vars.

### 1.5 Verification Academy / forum questions (posters' copyright; shapes only) — unverified
URL: https://verificationacademy.com/forums. Recurring questions on wide
packed vars:
- exactly N bits set in a 128/256-bit vector (`$countones`), or one-hot;
- no two adjacent bytes equal / all bytes distinct in a 128-bit word
  (`foreach` over byte slices);
- runs of consecutive ones of random length (mask built by shifts);
- "randomize a 128-bit value in a range" (bounds wider than `int`);
- a wide value aligned to N bytes (low bits zero);
- arrays of wide values that must be unique.

### 1.6 CRV papers (DVCon etc.; copyright of authors; shapes only) — unverified
Papers on solver performance repeatedly note that wide (>64-bit) arithmetic
and `$countones` over wide vectors are slow in commercial solvers and advise
splitting wide vars into 32/64-bit fields and solving fields separately —
the same idea as our item B2.

## 2. Shapes

Width is the typical width of the wide var. `K` is a constant.

| Id | Shape | Example (pseudo-SV) | Width | Operators | Sources |
|----|-------|---------------------|-------|-----------|---------|
| S1 | Unconstrained wide value | `rand bit [255:0] key;` | 128-512 | none | 1.1, 1.3, 1.4 |
| S2 | Not a forbidden constant | `key != 0; key != '1;` | 128-384 | `!=` const | 1.1 |
| S3 | Knob selects fixed value | `(mode == ZERO) -> key == 0;` | 128-256 | `->`, `==` const | 1.1 |
| S4 | Masked shares | `share1 == key ^ share0;` | 128-512 | `^` var-var | 1.1 |
| S5 | Range bound | `x inside {[K1:K2]};` / `x < lim;` | 128 | `<= >=` const | 1.5 |
| S6 | Bignum operand below modulus | `m[255]==1; m[0]==1; a < m; b < m;` | 256 | bit extract, `<` var-var | 1.1 (OTBN) |
| S7 | Prefix / field equals constant | `addr[127:118] == 10'h3fa; addr[63:0] != 0;` | 128 | extract `==`/`!=` const | 1.4 |
| S8 | Alignment | `addr[5:0] == 0;` or `(x & 'h3f) == 0;` | 128 | extract or `&` const | 1.3, 1.5 |
| S9 | Value built from narrow fields | `reg_val == {f3, f2, f1, f0}; f1 < 10;` | 128-256 | concat | 1.2 |
| S10 | Error/flip mask with few bits | `$countones(err) inside {[1:2]};` | 72-256 | popcount | 1.1, 1.5 |
| S11 | One-hot / N-hot | `$onehot(m);` / `m == (1 << i);` | 128-256 | popcount, shift by var | 1.5 |
| S12 | Byte slices distinct | `foreach (b[i]) x[8*i+:8] != x[8*i+8+:8];` | 128 | extract var-var `!=` | 1.5 |
| S13 | Strobe masking | `(data & ~strb_mask) == 0;` | 128-1024 | `& ~` var-var | 1.3 |
| S14 | No wrap past the end | `base + len <= K;` (len narrow) | 128 | add, `<=` | 1.3, 1.5 |
| S15 | 4 KB / page boundary | `x[127:12] == (x + len - 1) >> 12;` | 128 | add, shift const, extract | 1.3 |
| S16 | Corner-value weighting | `x dist {0:=1, '1:=1, [1:'1-1]:/8};` | 128 | dist | 1.5 |
| S17 | Unique wide array | `unique {keys};` (keys: `bit [127:0] [N]`) | 128 | pairwise `!=` | 1.5 |
| S18 | Run of ones | `m == ((1 << n) - 1) << s;` | 128 | shift by var, sub | 1.5 |
| S19 | Modular / divisibility | `x % K == 0;` | 128-256 | mod (rare) | 1.1 |

## 3. Operators by shape (A2)

| Operator class | Shapes | Count | Supported on CDCL now (milestone 2) |
|----------------|--------|-------|-------------------------------------|
| compare with const (`== != < <=`) | S2 S3 S5 S7* S8* | 5 | yes |
| compare var-var | S6 S12* S17 | 3 | yes (same width/sign) |
| extract / bit-slice | S6 S7 S8 S12 S15 | 5 | no |
| bitwise with const mask (`& \| ^`) | S8 S13 | 2 | no |
| bitwise var-var | S4 S13 | 2 | no |
| inside ranges / dist | S5 S16 | 2 | ranges via compares; dist no |
| concat | S9 | 1 | no |
| popcount (`$countones`, `$onehot`) | S10 S11 | 2 | no |
| add/sub | S14 S15 S18 | 3 | yes, but wrap-around cases can stall (C1/C2) |
| shift by const | S15 | 1 | no |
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
