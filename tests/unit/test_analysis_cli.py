"""dv_solve.analysis.analyze() and dvs-analyze, checked against the v1 schema."""
import json
import os

import pytest

from dv_solve import analysis
from dv_solve.lib import _load_lib

pytestmark = pytest.mark.skipif(
    _load_lib() is None or not hasattr(_load_lib(), "dvs_analysis_constraint"),
    reason="libdv_solve with the analysis API is not built")

_ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
_SCHEMA = os.path.join(_ROOT, "src", "dv_solve", "schemas",
                       "analysis-results-v1.schema.json")
_EXAMPLE = os.path.join(_ROOT, "docs", "analysis", "examples", "packet.dvs")


def _errors(doc):
    jsonschema = pytest.importorskip("jsonschema")
    with open(_SCHEMA) as f:
        v = jsonschema.Draft202012Validator(json.load(f))
    return list(v.iter_errors(doc))


def _text():
    with open(_EXAMPLE) as f:
        return f.read()


@pytest.fixture(scope="module")
def doc():
    return analysis.analyze(_text(), segments=64)


def test_validates(doc):
    assert _errors(doc) == []


def test_ranges_and_gaps(doc):
    v = {e["name"]: e for e in doc["vars"]}
    assert set(v) == {"len", "kind", "off"}          # state var st not listed
    assert (v["len"]["lo"], v["len"]["hi"], v["len"]["precision"]) == (1, 512, "exact")
    assert v["len"]["intervals"] == [[1, 16], [57, 512]]
    assert v["len"]["intervalsPrecision"] == "exact"
    # The impossible soft constraint on kind does not narrow the space.
    assert (v["kind"]["lo"], v["kind"]["hi"]) == (0, 2)
    assert (v["off"]["lo"], v["off"]["hi"]) == (-16, 15)


def test_groups_and_counts(doc):
    groups = {tuple(g["vars"]): g for g in doc["groups"]}
    assert groups[("len",)]["count"] == {"value": 464, "precision": "exact"}
    assert groups[("len",)]["constraints"] == ["c1", "c2", "#2"]
    assert groups[("kind",)]["count"] == {"value": 3, "precision": "exact"}
    assert groups[("off",)]["count"] == {"value": 32, "precision": "exact"}
    assert doc["count"] == {"value": 464 * 3 * 32, "precision": "exact"}


def test_constraints(doc):
    c = {e["id"]: e for e in doc["constraints"]}
    assert list(c) == ["c1", "c2", "#2", "#3", "#4", "#5"]
    assert c["c1"]["file"] == "pkt.sv" and c["c1"]["line"] == 14
    assert c["c1"]["source"] == "len inside {[1:512]};"
    assert (c["c2"]["canHold"], c["c2"]["canFail"]) == (True, False)  # redundant
    assert c["#5"]["soft"] and (c["#5"]["canHold"], c["#5"]["canFail"]) == (False, True)
    assert all(e["precision"] == "exact" for e in c.values())


def test_hash_is_canonical():
    t = _text()
    assert analysis.problem_hash(t) == analysis.problem_hash(
        "; a comment\n" + t.replace("\n  ", "\n      "))
    assert analysis.problem_hash(t) != analysis.problem_hash(t.replace("512", "511"))


def test_unsat():
    d = analysis.analyze("(dvs 1 (var x u4) (hard (> x 4'd9)) (hard (< x 4'd3)))")
    assert _errors(d) == []
    assert d["count"] == {"value": 0, "precision": "exact"}
    assert d["vars"][0]["precision"] == "unknown"


_PAIRS = ("(dvs 1 (var x u4) (var y u4) (var z u4) (hard (== (+ x y) 7))"
          " (hard (> x 2)) (hard (< z 9)) (soft (== x z)))")


def test_crosses_auto_finds_linked_pairs():
    d = analysis.analyze(_PAIRS, crosses="auto")
    assert _errors(d) == []
    assert [c["vars"] for c in d["crosses"]] == [["x", "y"]]   # not via the soft
    c = d["crosses"][0]
    assert c["coupled"] is True
    assert c["edges"] == {"x": [3, 8], "y": [0, 5]}
    s, df = c["derived"]
    assert s == {"expr": "x+y", "lo": 7, "hi": 7, "precision": "exact",
                 "impliedLo": 3, "impliedHi": 11, "on": [7, 7], "off": [6, 8]}
    assert (df["expr"], df["lo"], df["hi"], "off" in df) == ("y-x", -7, 1, False)


def test_crosses_explicit_pair_not_coupled():
    d = analysis.analyze(_PAIRS, crosses=[("x", "z")])
    assert _errors(d) == []
    c, = d["crosses"]
    assert c["coupled"] is False
    assert [(e["lo"], e["hi"]) for e in c["derived"]] == [(3, 15), (-7, 5)]
    assert "crosses" not in analysis.analyze(_PAIRS)


_STAIR = ("(dvs 1 (var x u4) (var y u4)"
          " (hard (|| (&& (< x 8) (<= y 3)) (&& (>= x 8) (>= y 10)))))")


def test_crosses_staircase_edges():
    d = analysis.analyze(_STAIR, crosses="auto")
    assert _errors(d) == []
    c, = d["crosses"]
    # x: its compare with 8; y: the y range over each x bin.
    assert c["edges"] == {"x": [0, 8, 16], "y": [0, 4, 10, 16]}
    st = {tuple(e["bins"]): e["status"][0] for e in c["cells"]}
    assert st == {(0, 0): "r", (0, 1): "u", (0, 2): "u",
                  (1, 0): "u", (1, 1): "u", (1, 2): "r"}


@pytest.mark.parametrize("text, pred", [
    (_STAIR, lambda x, y: (x < 8 and y <= 3) or (x >= 8 and y >= 10)),
    ("(dvs 1 (var x s4) (var y s4) (hard (> x -3)) (hard (< x 2)) (hard (>= y x)))",
     lambda x, y: -3 < x < 2 and y >= x),
    ("(dvs 1 (var x u4) (var y u4) (hard (== (% x 4) 1)) (hard (!= x y))"
     " (hard (<= y 3)))", lambda x, y: x % 4 == 1 and x != y and y <= 3),
    ("(dvs 1 (var x u4) (var y u4) (hard (< (+ x y) 9)) (hard (!= x 5)))",
     lambda x, y: x + y < 9 and x != 5),
    # A hole inside the y range of x in [4, 8): only a cell check finds it.
    ("(dvs 1 (var x u4) (var y u4) (hard (< x 8)) (hard (> y 3)) (hard (< y 12))"
     " (hard (|| (< x 4) (|| (< y 6) (> y 9)))))",
     lambda x, y: x < 8 and 3 < y < 12 and (x < 4 or y < 6 or y > 9)),
    # Inner cells no staircase end settles: cell checks, with witnesses.
    ("(dvs 1 (var x u4) (var y u4) (hard (|| (|| (< x 4) (> x 7)) (|| (< y 4) (> y 7))))"
     " (hard (|| (< x 12) (< y 12))))",
     lambda x, y: (not (4 <= x < 8 and 4 <= y < 8)) and (x < 12 or y < 12)),
    ("(dvs 1 (var x u4) (var y u4) (hard (< x y)))", lambda x, y: x < y),
    # addr + len <= LIMIT
    ("(dvs 1 (var x u4) (var y u4) (hard (<= (+ x y) 12)) (hard (> y 0)))",
     lambda x, y: x + y <= 12 and y > 0),
    # mode == 1 -> len inside {2, 4, 8}
    ("(dvs 1 (var x u4) (var y u4) (hard (< x 3))"
     " (hard (|| (!= x 1) (|| (== y 2) (|| (== y 4) (== y 8))))))",
     lambda x, y: x < 3 and (x != 1 or y in (2, 4, 8))),
    # Uncoupled: the cross is the product of the two ranges.
    ("(dvs 1 (var x u4) (var y u4) (hard (< x 9)) (hard (> y 12)))",
     lambda x, y: x < 9 and y > 12),
    # A third linked var z: a cell is reachable if some z completes it, and
    # its count is the number of (x, y, z) solutions in it.
    ("(dvs 1 (var x u4) (var y u4) (var z u2) (hard (< (+ x y) 9)) (hard (< z y))"
     " (hard (!= (+ x z) 4)))",
     lambda x, y: sum(z < y and x + z != 4 for z in range(4)) if x + y < 9 else 0),
])
def test_crosses_cells_brute_force(text, pred):
    signed = "s4" in text
    dom = range(-8, 8) if signed else range(16)
    sols = [(x, y) for x in dom for y in dom if pred(x, y)]
    d = analysis.analyze(text, crosses=[("x", "y")])
    assert _errors(d) == []
    c, = d["crosses"]
    ex, ey = c["edges"]["x"], c["edges"]["y"]
    assert ex == sorted(set(ex)) and ey == sorted(set(ey))
    assert (ex[0], ex[-1] - 1) == (min(s[0] for s in sols), max(s[0] for s in sols))
    assert (ey[0], ey[-1] - 1) == (min(s[1] for s in sols), max(s[1] for s in sols))
    assert len(c["cells"]) == (len(ex) - 1) * (len(ey) - 1)
    for cell in c["cells"]:
        i, j = cell["bins"]
        hit = any(ex[i] <= x < ex[i + 1] and ey[j] <= y < ey[j + 1] for x, y in sols)
        assert hit == (cell["status"] == "reachable"), cell
        n = sum(pred(x, y) for x, y in sols if ex[i] <= x < ex[i + 1] and ey[j] <= y < ey[j + 1])
        assert (cell["count"], cell["countPrecision"]) == (n, "exact"), cell
        w = cell.get("witness")
        if w is not None:
            assert pred(w["x"], w["y"]) and ex[i] <= w["x"] < ex[i + 1] \
                and ey[j] <= w["y"] < ey[j + 1], cell
    # forbidden covers exactly the unreachable cells, each box maximal.
    nx, ny = len(ex) - 1, len(ey) - 1
    bad = {tuple(cell["bins"]) for cell in c["cells"] if cell["status"] == "unreachable"}
    cover = set()
    for f in c.get("forbidden", []):
        (i0, i1), (j0, j1) = f["bins"].get("x", [0, nx - 1]), f["bins"].get("y", [0, ny - 1])
        box = {(i, j) for i in range(i0, i1 + 1) for j in range(j0, j1 + 1)}
        assert box <= bad, f
        cover |= box
        for grow in ({(i0 - 1, j) for j in range(j0, j1 + 1)}, {(i1 + 1, j) for j in range(j0, j1 + 1)},
                     {(i, j0 - 1) for i in range(i0, i1 + 1)}, {(i, j1 + 1) for i in range(i0, i1 + 1)}):
            assert not grow <= bad, f
    assert cover == bad
    # Sampler hits: every draw lands in one cell, never an unreachable one.
    assert c["nSamples"] == d["budget"]["samples"] == 256
    assert sum(cell["hits"] for cell in c["cells"]) == c["nSamples"]
    assert all(cell["hits"] == 0 for cell in c["cells"] if cell["status"] != "reachable")
    if "(> y 12)" in text:
        assert c["coupled"] is False and len(c["cells"]) == 1
    if "(< x 12)" in text:
        assert sum("witness" in cell for cell in c["cells"]) >= 3
        assert len(c["forbidden"]) == 2



def test_crosses_hits_repeatable():
    t = "(dvs 1 (var x u4) (var y u4) (hard (< (+ x y) 9)) (hard (!= x 5)))"
    d1 = analysis.analyze(t, crosses=[("x", "y")], samples=40)
    d2 = analysis.analyze(t, crosses=[("x", "y")], samples=40)
    assert d1["crosses"] == d2["crosses"] and d1["crosses"][0]["nSamples"] == 40
    # More than one cell is hit: draws are not all the same solution.
    assert sum(cell["hits"] > 0 for cell in d1["crosses"][0]["cells"]) > 1
    d0 = analysis.analyze(t, crosses=[("x", "y")], samples=0)
    c0 = d0["crosses"][0]
    assert "samples" not in d0["budget"] and "nSamples" not in c0
    assert all("hits" not in cell for cell in c0["cells"])


def test_crosses_counts_third_var_and_split_groups():
    # z shares a group with y: a cell counts every (x, y, z) solution.
    t = ("(dvs 1 (var x u4) (var y u4) (var z u2) (hard (< (+ x y) 9))"
         " (hard (!= x 5)) (hard (< z y)))")
    for text in (t, "(dvs 1 (var x u4) (var y u4) (hard (< x 9)) (hard (> y 12)))"):
        d = analysis.analyze(text, crosses=[("x", "y")])
        assert _errors(d) == []
        cells = d["crosses"][0]["cells"]
        assert sum(cell["count"] for cell in cells) == d["count"]["value"]
    # Over the enumeration limit: no counts.
    d = analysis.analyze(t, crosses=[("x", "y")], enum_limit=10)
    assert all("count" not in cell for cell in d["crosses"][0]["cells"])

def test_hull_mode_and_no_constraints():
    d = analysis.analyze(_text(), mode="hull", constraints=False)
    assert _errors(d) == []
    assert all(v["mode"] == "hull" for v in d["vars"])
    assert all(c["precision"] == "unknown" for c in d["constraints"])


def test_cli(tmp_path):
    out = tmp_path / "r.json"
    assert analysis.main([_EXAMPLE, "--segments", "8", "-o", str(out)]) == 0
    d = json.loads(out.read_text())
    assert _errors(d) == []
    assert d["budget"]["segments"] == 8


def test_cli_bad_text(tmp_path, capsys):
    bad = tmp_path / "bad.dvs"
    bad.write_text("(dvs 1 (var x u4) (hard (> y 4'd1)))")
    assert analysis.main([str(bad)]) == 1
    assert "dvs-analyze:" in capsys.readouterr().err


def test_cli_cross(tmp_path, capsys):
    src = tmp_path / "p.dvs"
    src.write_text(_PAIRS)
    out = tmp_path / "r.json"
    assert analysis.main([str(src), "--cross", "x,y", "--cross", "x,z",
                          "--samples", "32", "-o", str(out)]) == 0
    d = json.loads(out.read_text())
    assert _errors(d) == []
    assert [c["vars"] for c in d["crosses"]] == [["x", "y"], ["x", "z"]]
    assert d["budget"]["samples"] == 32
    assert d["crosses"] == analysis.analyze(_PAIRS, crosses=[("x", "y"), ("x", "z")],
                                            samples=32)["crosses"]
    assert analysis.main([str(src), "--cross", "auto", "-o", str(out)]) == 0
    assert json.loads(out.read_text())["crosses"] == \
        analysis.analyze(_PAIRS, crosses="auto")["crosses"]
    assert analysis.main([str(src), "-o", str(out)]) == 0
    assert "crosses" not in json.loads(out.read_text())
    assert analysis.main([str(src), "--cross", "x,nope"]) == 1
    assert "unknown variable" in capsys.readouterr().err
    with pytest.raises(SystemExit):
        analysis.main([str(src), "--cross", "x"])


def test_saved_example_is_current(tmp_path):
    # docs/analysis/examples/packet.json is `dvs-analyze packet.dvs --segments 64`
    out = tmp_path / "r.json"
    assert analysis.main([_EXAMPLE, "--segments", "64", "-o", str(out)]) == 0
    with open(_EXAMPLE[:-len(".dvs")] + ".json") as f:
        saved = json.load(f)
    assert _errors(saved) == []
    assert json.loads(out.read_text()) == saved


@pytest.mark.parametrize("name", ["vlt_sampler_lt", "vlt_sampler_le33"])
def test_saved_verilator_examples_are_current(tmp_path, name):
    # Problems from a Verilator --solver-dvs solver log, hand-translated to the
    # text form; the .json beside each is `dvs-analyze <name>.dvs`
    src = os.path.join(os.path.dirname(_EXAMPLE), name + ".dvs")
    out = tmp_path / "r.json"
    assert analysis.main([src, "-o", str(out)]) == 0
    with open(src[:-len(".dvs")] + ".json") as f:
        saved = json.load(f)
    assert _errors(saved) == []
    assert json.loads(out.read_text()) == saved
