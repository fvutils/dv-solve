"""Conflicts between constraints that relate variables (src/c/dvs_relate.c).

`y == z` with `y != z` leaves every bound where it was, so the search refuted
the pair one value at a time, or a bounds crawl climbed one value a round:
10 s, then the bit-blaster. The pair is refuted by relating y to z. These run
with the bit-blaster off (DV_NO_BITBLAST), so nothing else can answer.
"""
from __future__ import annotations

import itertools
import os
import random
import re
import subprocess
from pathlib import Path

import pytest

_EXE = Path(__file__).resolve().parents[2] / "build" / "dv-solve-smt2"
pytestmark = pytest.mark.skipif(not _EXE.is_file(), reason="dv-solve-smt2 not built")

_NAMES = "xyzt"


def _run(script, bitblast=False):
    env = {k: v for k, v in os.environ.items() if not k.startswith("DV_")}
    env["DV_LOG"] = "1"
    if not bitblast:
        env["DV_NO_BITBLAST"] = "1"
    r = subprocess.run([str(_EXE), "--interactive"], input=script, env=env,
                       capture_output=True, text=True, timeout=60)
    conflicts = [int(n) for n in re.findall(r"conflicts=(\d+)", r.stderr)]
    return [l for l in r.stdout.split() if l in ("sat", "unsat", "unknown")], conflicts


def _decl(w):
    return "(set-logic QF_BV)" + "".join(f"(declare-const {v} (_ BitVec {w}))" for v in _NAMES)


def _a(*terms):
    return "".join(f"(assert {t})" for t in terms)


_CASES = {
    "ne_then_eq": (["(not (= z y))"], ["(= z y)"]),
    "eq_then_ne": (["(= z y)"], ["(distinct z y)"]),
    "lt_then_eq": (["(bvult y x)"], ["(= x y)"]),
    "lt_both_ways": (["(bvult y x)"], ["(bvult x y)"]),
    "through_a_chain": (["(= x y)", "(= z t)", "(not (= x t))"], ["(= y z)"]),
    "le_cycle_is_equality": (["(bvule x y)", "(bvule y z)", "(not (= x z))"], ["(bvule z x)"]),
}
_NARROW = {
    "signed_cycle": (["(bvslt x y)", "(bvsle y z)"], ["(bvsle z x)"]),
    "signed_cycle_gives_unsigned": (["(bvsle x y)", "(bvsle y x)"], ["(bvult x y)"]),
    "two_distances": (["(= y (bvadd z {1}))"], ["(= y (bvadd z {2}))"]),
    "distances_round_a_loop": (["(= y (bvadd z {1}))", "(= x (bvadd y {1}))"], ["(= x (bvadd z {3}))"]),
}


def _k(term, w):
    return re.sub(r"\{(\d+)\}", lambda m: f"(_ bv{m[1]} {w})", term)


@pytest.mark.parametrize("w,name", [(w, n) for n in _CASES for w in (16, 33, 64, 128, 300)]
                         + [(w, n) for n in _NARROW for w in (16, 33, 64)])
def test_found_without_search_and_popped(w, name):
    base, more = {**_CASES, **_NARROW}[name]
    base, more = [_k(t, w) for t in base], [_k(t, w) for t in more]
    out, conflicts = _run(_decl(w) + _a(*base) + "(check-sat)(push 1)" + _a(*more)
                          + "(check-sat)(check-sat)(pop 1)(check-sat)")
    assert out == ["sat", "unsat", "unsat", "sat"]
    assert not conflicts, "a search gave up"
    # All in one go.
    assert _run(_decl(w) + _a(*base, *more) + "(check-sat)")[0] == ["unsat"]


def test_what_looks_like_a_conflict_but_wraps():
    # y == z + 1 with y < z: z is the top value.
    out, _ = _run(_decl(33) + _a("(= y (bvadd z (_ bv1 33)))", "(bvult y z)") + "(check-sat)")
    assert out == ["sat"]
    # Distances agree modulo 2^3: 5 + 5 == 2.
    out, _ = _run(_decl(3) + _a("(= y (bvadd z #b101))", "(= x (bvadd y #b101))")
                  + "(check-sat)" + _a("(= x (bvadd z #b010))") + "(check-sat)")
    assert out == ["sat", "sat"]


_BOOLS = "(declare-const p Bool)(declare-const q Bool)(declare-const r Bool)"
_COND = {
    "assumed": ("(assert (=> p (= y z)))(assert (not (= y z)))(check-sat)(check-sat-assuming (p))(check-sat)",
                ["sat", "unsat", "sat"]),
    "asserted_and_popped": ("(assert (=> p (= y z)))(assert (not (= y z)))(check-sat)"
                            "(push 1)(assert p)(check-sat)(pop 1)(check-sat)", ["sat", "unsat", "sat"]),
    "both_arms": ("(assert (=> p (= y z)))(assert (=> (not p) (= z y)))(assert (not (= y z)))(check-sat)", ["unsat"]),
    "every_arm_of_an_or": ("(assert (or (= y z) (= y x)))(assert (= x z))(check-sat)"
                           "(assert (distinct y z))(check-sat)", ["sat", "unsat"]),
    "order_cycle": ("(assert (=> p (bvult x y)))(assert (=> q (bvult y z)))(assert (=> r (bvult z x)))"
                    "(assert p)(check-sat)(assert (and q r))(check-sat)", ["sat", "unsat"]),
    # No arm is forced: only a split on which one holds refutes it.
    "needs_a_case_split": ("(assert (or (= x y) (= x z)))(assert (or (= t y) (= t z)))(assert (= y z))"
                           "(assert (not (= x t)))(check-sat)", ["unsat"]),
    "lifted_to_a_bit": ("(assert (= #b1 (ite (or (not p) (= y z)) #b1 #b0)))"
                        "(assert (= #b1 (ite (= y z) #b0 #b1)))(check-sat)(assert p)(check-sat)", ["sat", "unsat"]),
}
_COND_NARROW = {
    "ite_value": ("(assert (= x (ite p y z)))(assert (not (= x y)))(assert (not (= x z)))(check-sat)", ["unsat"]),
    "signed": ("(assert (=> p (bvslt x y)))(assert (=> q (bvsle y z)))(assert (bvsle z x))(assert p)(check-sat)"
               "(assert q)(check-sat)", ["sat", "unsat"]),
    "distances": ("(assert (=> p (= y (bvadd z {1}))))(assert (=> q (= y (bvadd z {2}))))(assert p)(check-sat)"
                  "(assert q)(check-sat)", ["sat", "unsat"]),
}


@pytest.mark.parametrize("w,name", [(w, n) for n in _COND for w in (16, 33, 64, 128, 300)]
                         + [(w, n) for n in _COND_NARROW for w in (16, 33, 64)])
def test_under_a_condition(w, name):
    body, want = {**_COND, **_COND_NARROW}[name]
    # A model over several limbs can need the bit-blaster (a bounds crawl).
    assert _run(_decl(w) + _BOOLS + _k(body, w), bitblast=w > 128)[0] == want


def test_a_conditional_relation_is_not_a_fact():
    s = _decl(33) + "(declare-const p Bool)" + _a("(=> p (= y z))", "(not (= y z))")
    assert _run(s + "(check-sat)(check-sat-assuming (p))(check-sat)", True)[0] == ["sat", "unsat", "sat"]
    s = _decl(33) + _a("(or (= y z) (bvult x y))", "(not (= y z))") + "(check-sat)"
    assert _run(s, True)[0] == ["sat"]


_OPS = {"=": lambda a, b, s: a == b, "bvult": lambda a, b, s: a < b, "bvule": lambda a, b, s: a <= b,
        "bvslt": lambda a, b, s: s(a) < s(b), "bvsle": lambda a, b, s: s(a) <= s(b)}


@pytest.mark.parametrize("seed", range(60))
def test_against_enumeration(seed):
    """Random 2-bit relation sets, with scopes, against every assignment."""
    r, w = random.Random(seed), 2
    sgn = lambda v: v - 4 if v >= 2 else v
    stack, script, want = [[]], _decl(w), []
    for _ in range(25):
        k = r.random()
        if k < 0.6:
            i, j, c = r.randrange(4), r.randrange(4), r.randrange(4)
            op, neg = r.choice(list(_OPS)), r.random() < 0.3
            if op != "=":
                c = 0
            t = f"({op} {_NAMES[i]} " + (f"(bvadd {_NAMES[j]} #b{c:02b}))" if c else f"{_NAMES[j]})")
            script += _a(f"(not {t})" if neg else t)
            stack[-1].append(lambda v, i=i, j=j, c=c, f=_OPS[op], n=neg:
                             f(v[i], (v[j] + c) % 4, sgn) != n)
        elif k < 0.7:
            script += "(push 1)"
            stack.append([])
        elif k < 0.8 and len(stack) > 1:
            script += "(pop 1)"
            stack.pop()
        else:
            script += "(check-sat)"
            fs = [f for lvl in stack for f in lvl]
            want.append("sat" if any(all(f(v) for f in fs)
                                     for v in itertools.product(range(4), repeat=4)) else "unsat")
    assert _run(script, True)[0] == want


@pytest.mark.parametrize("seed", range(80))
def test_conditions_against_enumeration(seed):
    """Relations as bare facts, under conditions, in ors and in ites, with
    scopes and repeated checks (guards must survive a reset)."""
    r, w = random.Random(1000 + seed), 2
    sgn = lambda v: v - 4 if v >= 2 else v

    def rel():
        i, j = r.sample(range(4), 2)
        op = r.choice(list(_OPS))
        c = r.randrange(4) if op == "=" and r.random() < 0.4 else 0
        t = f"({op} {_NAMES[i]} " + (f"(bvadd {_NAMES[j]} #b{c:02b}))" if c else f"{_NAMES[j]})")
        f = lambda v, i=i, j=j, c=c, g=_OPS[op]: g(v[i], (v[j] + c) % 4, sgn)
        return (f"(not {t})", lambda v: not f(v)) if r.random() < 0.25 else (t, f)

    def cond():
        k = r.randrange(2)
        return ("pq"[k], lambda v: bool(v[4 + k])) if r.random() < 0.6 else \
               (f"(not {'pq'[k]})", lambda v: not v[4 + k])

    def term():
        k, (a, fa), (b, fb), (c, fc) = r.random(), rel(), rel(), cond()
        if k < 0.35:
            return f"(=> {c} {a})", lambda v: not fc(v) or fa(v)
        if k < 0.6:
            return f"(or {a} {b})", lambda v: fa(v) or fb(v)
        if k < 0.7:
            return f"(ite {c} {a} {b})", lambda v: fa(v) if fc(v) else fb(v)
        if k < 0.78:
            return f"(= {c} {a})", lambda v: fc(v) == fa(v)
        if k < 0.86:
            i, j, m = r.sample(range(4), 3)
            return (f"(= {_NAMES[i]} (ite {c} {_NAMES[j]} {_NAMES[m]}))",
                    lambda v: v[i] == (v[j] if fc(v) else v[m]))
        return a, fa

    stack, script, want = [[]], _decl(w) + _BOOLS, []
    for _ in range(25):
        k = r.random()
        if k < 0.6:
            t, f = term()
            script += _a(t)
            stack[-1].append(f)
        elif k < 0.7:
            script += "(push 1)"
            stack.append([])
        elif k < 0.8 and len(stack) > 1:
            script += "(pop 1)"
            stack.pop()
        else:
            script += "(check-sat)"
            fs = [f for lvl in stack for f in lvl]
            want.append("sat" if any(all(f(v) for f in fs) for v in itertools.product(
                range(4), range(4), range(4), range(4), range(2), range(2))) else "unsat")
    assert _run(script, True)[0] == want
