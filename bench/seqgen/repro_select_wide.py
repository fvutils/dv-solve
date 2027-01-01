"""Minimal repro: EXPR_ARRAY_SELECT over unsigned 32-bit (tier-1) vars gave
r unconstrained (r != a[idx]). Run with DVS_TABLE_REACH=0 for the pinned case
(otherwise _select_table takes it); the unpinned case needs no env."""
from dv_solve.builder import SolveProblemBuilder
from dv_solve.ctx import SolveCtx
from dv_solve.problem import BIN_EQ

def case(width, pin):
    b = SolveProblemBuilder(); V, C = b.expr_var, b.expr_const
    b.add_var(0, width, False, 0, 99)          # a[0]
    b.add_var(1, width, False, 0, 99)          # a[1]
    b.add_var(2, width, False, 0, 1)           # idx
    b.add_var(3, width, False, 0, 99)          # r
    b.add_constraint(b.expr_array_select(0, 2, V(3), V(2)))   # r == a[idx]
    if pin:
        b.add_constraint(b.expr_binary(BIN_EQ, V(0), C(10)))
        b.add_constraint(b.expr_binary(BIN_EQ, V(1), C(11)))
    c = SolveCtx(b.finalize()[0])
    bad = 0
    for s in range(50):
        c.reset()
        assert c.solve(seed=s, fair_pick=True) == 0
        a, i, r = [c.get_value(0), c.get_value(1)], c.get_value(2), c.get_value(3)
        bad += r != a[i]
    return bad

ok = True
for w in (8, 32, 64):
    for pin in (False, True):
        n = case(w, pin)
        print("width=%d pinned=%s: %d/50 models with r != a[idx]" % (w, pin, n))
        ok &= n == 0
print("PASS" if ok else "FAIL")
