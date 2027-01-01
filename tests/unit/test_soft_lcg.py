"""Soft constraint + LCG soundness (bug B137).

A soft's assumption variable is pinned at the root and learnt clauses drop
root literals, so what LCG learnt with the soft active outlived its
relaxation: wrong UNSAT, or (fair_pick) a model breaking a hard constraint.
Reduced from the mesh_route benchmark (bench/mesh_route/repro_soft_lcg.py).
"""
import pytest

from dv_solve.builder import SolveProblemBuilder
from dv_solve.ctx import SolveCtx
from dv_solve.problem import BIN_EQ, BIN_OR

# (v, set): v in set.  (v, set, w, wset): v in set -> w in wset (w None: false)
CLAUSES = [
    (0, [68, 69, 70], None, None),
    (0, [68, 71, 76], None, None),
    (0, [69, 77], 1, [73, 74, 75]),
    (0, [70, 72], 1, [78, 79]),
    (1, [22, 25, 78], None, None),
    (1, [23, 79], 2, [27, 28, 29]),
    (1, [52, 56, 62, 73], None, None),
    (1, [53, 63, 74], 2, [59, 60, 61]),
    (1, [54, 57, 75], 2, [65, 66, 67]),
    (2, [12, 16, 27, 65], None, None),
    (2, [13, 28, 66], 3, [19, 20, 21]),
    (2, [14, 17, 67], 3, [25, 26]),
    (2, [37, 41, 46, 59], None, None),
    (2, [38, 47, 60], 3, [44, 45]),
    (2, [39, 42, 61], 3, [49, 50, 51]),
    (2, [15, 18, 29], 3, [62, 63, 64]),
    (3, [3, 7, 19, 49], None, None),
    (3, [4, 20, 50], 4, [10, 11]),
    (3, [5, 8, 51], 4, [16, 17, 18]),
    (3, [22, 25, 78], None, None),
    (3, [30, 33, 44], None, None),
    (3, [31, 45], 4, [35, 36]),
    (3, [6, 9, 21], 4, [46, 47, 48]),
    (3, [52, 56, 62, 73], None, None),
    (3, [53, 63, 74], 4, [59, 60, 61]),
    (3, [55, 58, 64], 4, [71, 72]),
    (3, [69, 77], 4, [73, 74, 75]),
    (3, [24, 26], 4, [76, 77]),
]


def _build(with_soft):
    b = SolveProblemBuilder()
    for i in range(8):
        b.add_var(i, 32, False, 0, 80)
    inside = lambda v, s: b.expr_in_set(b.expr_var(v), [b.expr_const(x) for x in s])
    v, s, _, _ = CLAUSES[0]
    b.add_constraint(inside(v, s))
    for v, s, w, ws in CLAUSES[1:]:
        pre = b.expr_unary(1, inside(v, s))
        post = inside(w, ws) if w is not None else b.expr_const(0)
        b.add_constraint(b.expr_binary(BIN_OR, pre, post))
    if with_soft:
        b.add_soft_constraint(b.expr_binary(BIN_EQ, b.expr_var(4), b.expr_const(80)))
    return b.finalize()[0]


def _holds(vals):
    v, s, _, _ = CLAUSES[0]
    if vals[v] not in s:
        return False
    for v, s, w, ws in CLAUSES[1:]:
        if vals[v] in s and (w is None or vals[w] not in ws):
            return False
    return True


@pytest.mark.parametrize("fair", [False, True])
@pytest.mark.parametrize("lcg", [False, True])
@pytest.mark.parametrize("soft", [False, True])
def test_soft_lcg_relax_sound(soft, lcg, fair):
    # The bug is LCG's; the non-LCG runs are the control (and soft + fair
    # without LCG is slow, ~7 s a solve), so they get fewer seeds.
    for seed in range(1, 21) if lcg else range(1, 3):
        with SolveCtx(_build(soft)) as c:
            st = c.solve(seed=seed, use_lcg=lcg, fair_pick=fair)
            assert st == 0, f"seed={seed}: status {st} on a satisfiable problem"
            vals = [c.get_value(i) for i in range(8)]
        assert _holds(vals), f"seed={seed}: model {vals} breaks a hard constraint"
