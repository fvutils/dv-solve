"""The MRV heap (``dvs_search.c``, ``_select_unassigned``).

Above 64 variables a decision used to scan every variable for the smallest
domain, so a solve of N variables cost O(N^2) (pssc cut-points.md §8 step
6d). The heap keeps the scan's order, so it must pick the same variable at
every decision: ``DVS_MRV_HEAP=2`` makes the scan as well and reports each
disagreement, and ``DVS_MRV_HEAP=0`` scans alone. The mode is read once per
process, so each run is a subprocess.
"""
import os
import subprocess
import sys
import textwrap

_SCRIPT = textwrap.dedent("""
    import sys
    from dv_solve.builder import SolveProblemBuilder
    from dv_solve.ctx import SolveCtx
    from dv_solve.problem import BIN_ADD, BIN_EQ, BIN_GT, BIN_LT

    def star(b, n):
        # a hub and n members within 3 above it
        b.add_var(0, 16, False, 0, 999)
        for i in range(1, n + 1):
            b.add_var(i, 16, False, 0, 0xFFFF)
            m, h = b.expr_var(i), b.expr_var(0)
            b.add_constraint(b.expr_binary(BIN_GT, m, h))
            b.add_constraint(b.expr_binary(BIN_LT, m, b.expr_binary(
                BIN_ADD, h, b.expr_const(4, False, 17))))
        return n + 1

    def chain(b, n):
        # x[i+1] == x[i] + d[i], d in [0, 3], x[0] == 0, x[n] == n
        for i in range(n + 1):
            b.add_var(i, 16, False, 0, 0xFFFF)
        for i in range(n):
            b.add_var(n + 1 + i, 2, False, 0, 3)
            b.add_constraint(b.expr_binary(BIN_EQ, b.expr_var(i + 1), b.expr_binary(
                BIN_ADD, b.expr_var(i), b.expr_var(n + 1 + i))))
        b.add_constraint(b.expr_binary(BIN_EQ, b.expr_var(0), b.expr_const(0, False, 16)))
        b.add_constraint(b.expr_binary(BIN_EQ, b.expr_var(n), b.expr_const(n, False, 16)))
        return 2 * n + 1

    for make in (star, chain):
        for lcg in (False, True):
            b = SolveProblemBuilder()
            nv = make(b, 150)
            buf, _ = b.finalize()
            ctx = SolveCtx(buf)
            for seed in range(3):
                cp = ctx.checkpoint()
                assert ctx.solve(seed=seed, use_lcg=lcg) == 0
                print(make.__name__, lcg, seed, [ctx.get_value(i) for i in range(nv)])
                ctx.restore(cp)
            ctx.destroy()
            b.destroy()
""")


def _run(mode: str):
    # The child imports dv_solve from wherever this process found it (CI puts
    # src/ on sys.path through conftest, not through PYTHONPATH).
    env = dict(os.environ, DVS_MRV_HEAP=mode,
               PYTHONPATH=os.pathsep.join(p for p in sys.path if p))
    r = subprocess.run([sys.executable, "-c", _SCRIPT], env=env,
                       capture_output=True, text=True, timeout=300)
    assert r.returncode == 0, r.stderr
    return r.stdout, r.stderr


def test_the_heap_picks_what_the_scan_picks():
    _, err = _run("2")
    line = [ln for ln in err.splitlines() if ln.startswith("MRV validate:")]
    assert line, err
    checks, mismatches = (int(w) for w in line[0].replace(",", "").split()[2::2])
    assert checks > 0 and mismatches == 0, line[0]


def test_the_heap_gives_the_scans_solutions():
    heap, _ = _run("1")
    scan, _ = _run("0")
    assert heap == scan
