#!/usr/bin/env python3
"""Soft constraint + use_lcg returns UNSAT on a satisfiable problem.

Reduced (ddmin) from mesh_route x2 in the `const` encoding. Eight hop
variables; the hard clauses walk a small routing graph and force v4 != 80;
one soft constraint asks v4 == 80. The soft must be relaxed:
  use_lcg=False -> OK, v4 relaxed (correct)
  use_lcg=True  -> UNSAT              (wrong: the hard part alone is SAT)
  use_lcg=True, fair_pick=True -> OK with v0=69, v1=0, which breaks
                 `v0 in {69,77} -> v1 in {73,74,75}` (wrong model)
Problem text: soft_lcg_unsat.dvs (same directory).
"""
import os, re
from dv_solve.builder import SolveProblemBuilder
from dv_solve.ctx import SolveCtx
from dv_solve.problem import BIN_EQ, BIN_OR

TXT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "soft_lcg_unsat.dvs")


def build(with_soft=True):
    b = SolveProblemBuilder()
    for i in range(8):
        b.add_var(i, 32, False, 0, 80)
    nums = lambda s: [int(x) for x in re.findall(r"'d(\d+)", s)]
    inside = lambda v, s: b.expr_in_set(b.expr_var(v), [b.expr_const(x) for x in nums(s)])
    for line in open(TXT):
        line = line.strip()
        m = re.match(r"\(hard \(inside v(\d) (.*)\)\)$", line)
        if m:
            b.add_constraint(inside(int(m[1]), m[2]))
            continue
        m = re.match(r"\(hard \(\|\| \(! \(inside v(\d) ([^)]*)\)\) (.*)\)\)$", line)
        if m:
            pre = b.expr_unary(1, inside(int(m[1]), m[2]))
            m2 = re.match(r"\(inside v(\d) (.*)\)$", m[3])
            post = inside(int(m2[1]), m2[2]) if m2 else b.expr_const(0)
            b.add_constraint(b.expr_binary(BIN_OR, pre, post))
            continue
        if line.startswith("(soft") and with_soft:
            b.add_soft_constraint(b.expr_binary(BIN_EQ, b.expr_var(4), b.expr_const(80)))
    return b.finalize()[0]


for soft in (False, True):
    for lcg in (False, True):
        for fair in (False, True):
            with SolveCtx(build(soft)) as c:
                st = c.solve(seed=1, use_lcg=lcg, fair_pick=fair)
                vals = [c.get_value(i) for i in range(8)] if st == 0 else None
            print(f"soft={soft!s:5} use_lcg={lcg!s:5} fair={fair!s:5} status={st} {vals}")
