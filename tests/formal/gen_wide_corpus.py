#!/usr/bin/env python3
"""Writes smt2/wide_corpus/: the survey shapes (docs/design/wide_vars_corpus.md,
section 2) as sat/unsat pairs, and optionally the fuzz problems CDCL answered
"unknown" on.

  python3 tests/formal/gen_wide_corpus.py [FUZZ_LOG]

FUZZ_LOG is the output of tests/formal/fuzz_wide_cdcl.py (its "UNKNOWN seed=N
... bitblast <status>" lines); each such seed is written as
fuzz_wNNN_<status>.smt2. cdcl_unknown.txt is kept by hand.
"""
import sys, os, re
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", ".."))
from tests.formal.fuzz_wide_cdcl import generate
out = os.path.join(os.path.dirname(os.path.abspath(__file__)), "smt2", "wide_corpus")
os.makedirs(out, exist_ok=True)
def h(v, w): return ("#x" + format(v % (1 << w), f"0{w//4}x")) if w % 4 == 0 else ("#b" + format(v % (1 << w), f"0{w}b"))
O128 = (1 << 128) - 1; O256 = (1 << 256) - 1
def popc(v, w, sw=9):
    return "(bvadd " + " ".join(f"((_ zero_extend {sw-1}) ((_ extract {i} {i}) {v}))" for i in range(w)) + ")"
C = {}
def case(name, decls, asserts, gv):
    s = "(set-logic QF_BV)\n" + "".join(f"(declare-const {n} (_ BitVec {w}))\n" for n, w in decls)
    s += "".join(f"(assert {a})\n" for a in asserts) + "(check-sat)\n"
    if name.endswith("_sat"): s += f"(get-value ({' '.join(gv or [n for n,_ in decls])}))\n"
    C[name] = s
K = 1 << 200
case("s01_free_key_sat", [("key", 256)], [], None)
case("s02_not_const_sat", [("key", 256)], [f"(distinct key {h(0,256)})", f"(distinct key {h(O256,256)})"], None)
case("s02_not_const_unsat", [("key", 256)], [f"(distinct key {h(0,256)})", f"(bvule key {h(0,256)})"], None)
s3 = [f"(=> (= mode #b00) (= key {h(0,256)}))", f"(=> (= mode #b01) (= key {h(O256,256)}))"]
case("s03_knob_fixed_sat", [("mode", 2), ("key", 256)], s3 + ["(= mode #b01)"], None)
case("s03_knob_fixed_unsat", [("mode", 2), ("key", 256)], s3 + ["(= mode #b00)", f"(distinct key {h(0,256)})"], None)
K1, K2 = (1 << 64) + 5, (1 << 100) + 7
case("s05_range_sat", [("x", 128)], [f"(bvuge x {h(K1,128)})", f"(bvule x {h(K2,128)})", f"(bvult x {h(K1+3,128)})"], None)
case("s05_range_unsat", [("x", 128)], [f"(bvuge x {h(K1,128)})", f"(bvule x {h(K2,128)})", f"(bvugt x {h(K2,128)})"], None)
s6 = ["(= ((_ extract 255 255) m) #b1)", "(= ((_ extract 0 0) m) #b1)", "(bvult a m)", "(bvult b m)"]
case("s06_below_modulus_sat", [("m", 256), ("a", 256), ("b", 256)], s6 + ["(bvugt a b)", f"(bvugt b {h(1<<254,256)})"], None)
case("s06_below_modulus_unsat", [("m", 256), ("a", 256), ("b", 256)], s6 + [f"(bvult m {h(1<<255,256)})"], None)
s7 = ["(= ((_ extract 127 118) addr) #b1111111010)", f"(distinct ((_ extract 63 0) addr) {h(0,64)})"]
case("s07_prefix_sat", [("addr", 128)], s7, None)
case("s07_prefix_unsat", [("addr", 128)], s7 + [f"(bvult addr {h(0x3fa << 118,128)})"], None)
A = (1 << 90) + 0x1000
s8 = ["(= ((_ extract 5 0) addr) #b000000)", f"(= (bvand x {h(0x3f,128)}) {h(0,128)})"]
case("s08_align_sat", [("addr", 128), ("x", 128)], s8 + [f"(bvugt addr {h(A,128)})", f"(bvult addr {h(A+100,128)})", f"(bvuge x {h(A+1,128)})"], None)
case("s08_align_unsat", [("addr", 128), ("x", 128)], s8 + [f"(bvugt x {h(A,128)})", f"(bvult x {h(A+64,128)})"], None)
s9 = ["(= reg (concat f3 f2 f1 f0))", "(bvult f1 #x0000000a)"]
d9 = [("reg", 128), ("f0", 32), ("f1", 32), ("f2", 32), ("f3", 32)]
case("s09_fields_sat", d9, s9 + ["(= ((_ extract 63 32) reg) #x00000005)", "(= ((_ extract 127 96) reg) #xdeadbeef)"], None)
case("s09_fields_unsat", d9, s9 + ["(bvugt ((_ extract 63 32) reg) #x00000014)"], None)
pc = popc("err", 128)
s10 = [f"(bvuge {pc} (_ bv1 9))", f"(bvule {pc} (_ bv2 9))"]
case("s10_popcount_sat", [("err", 128)], s10 + ["(= ((_ extract 127 127) err) #b1)"], None)
case("s10_popcount_unsat", [("err", 128)], s10 + ["(= ((_ extract 3 0) err) #b0111)"], None)
s13 = [f"(= (bvand data (bvnot strb)) {h(0,128)})"]
case("s13_strobe_sat", [("data", 128), ("strb", 128)], s13 + [f"(= strb {h(0xff << 64,128)})", f"(distinct data {h(0,128)})"], None)
case("s13_strobe_unsat", [("data", 128), ("strb", 128)], s13 + [f"(= strb {h(0xff << 64,128)})", "(= ((_ extract 0 0) data) #b1)"], None)
L4 = 1 << 127
s14 = ["(bvuge len #x0014)", f"(bvuge base {h(L4-10,128)})",
       f"(bvule (bvadd ((_ zero_extend 1) base) ((_ zero_extend 113) len)) {h(L4,129)})"]
case("s14_no_wrap_unsat", [("base", 128), ("len", 16)], s14, None)
case("s14_no_wrap_sat", [("base", 128), ("len", 16)], ["(bvuge len #x0014)", f"(bvuge base {h(L4-100,128)})",
       f"(bvule (bvadd ((_ zero_extend 1) base) ((_ zero_extend 113) len)) {h(L4,129)})"], None)
case("s14_wrap_sat", [("base", 128), ("len", 16)], ["(bvuge len #x0014)", f"(bvuge base {h(O128-10,128)})",
       f"(bvule (bvadd base ((_ zero_extend 112) len)) {h(L4,128)})"], None)
ks = [f"k{i}" for i in range(4)]
case("s17_unique_sat", [(k, 128) for k in ks], [f"(distinct {' '.join(ks)})"] + [f"(bvuge {k} {h(K1,128)})" for k in ks] + [f"(bvule {k} {h(K1+3,128)})" for k in ks], None)
ks5 = [f"k{i}" for i in range(5)]
case("s17_unique_unsat", [(k, 128) for k in ks5], [f"(distinct {' '.join(ks5)})"] + [f"(bvuge {k} {h(K1,128)})" for k in ks5] + [f"(bvule {k} {h(K1+3,128)})" for k in ks5], None)
for n, s in C.items():
    open(f"{out}/{n}.smt2", "w").write(s)
st = {}
for line in (open(sys.argv[1]) if len(sys.argv) > 1 else []):
    m = re.match(r"UNKNOWN seed=(\d+) .*bitblast (\w+)", line)
    if m: st[int(m.group(1))] = m.group(2)
for s, r in st.items():
    text = generate(s)[0]
    open(f"{out}/fuzz_w{s:03d}_{r}.smt2", "w").write(text)
print(len(C), len(st))
