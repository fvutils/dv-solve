"""validate_model evaluates EXPR_ARRAY_SELECT (B139: a mis-lowered select gave
r != a[idx] and validate_model, which skipped selects, did not notice)."""
import pytest
from dv_solve.builder import SolveProblemBuilder
from dv_solve.ctx import SolveCtx
from dv_solve.problem import BIN_EQ


@pytest.mark.parametrize("width,signed,pin", [(8, True, False), (32, False, False),
                                              (32, False, True), (64, False, True)])
def test_select_models_validate(width, signed, pin):
    b = SolveProblemBuilder(); V, C = b.expr_var, b.expr_const
    n = 4
    for i in range(n):
        b.add_var(i, width, signed, 0, 99)
    b.add_var(n, width, signed, 0, n - 1)          # idx
    b.add_var(n + 1, width, signed, 0, 99)         # r
    b.add_constraint(b.expr_array_select(0, n, V(n + 1), V(n)))
    if pin:
        for i in range(n):
            b.add_constraint(b.expr_binary(BIN_EQ, V(i), C(10 + i)))
    c = SolveCtx(b.finalize()[0])
    for s in range(10):
        assert c.solve(seed=s, fair_pick=True) == 0
        vals = [c.get_value(i) for i in range(n + 2)]
        assert vals[n + 1] == vals[vals[n]]
        assert c.validate_model() == 0
