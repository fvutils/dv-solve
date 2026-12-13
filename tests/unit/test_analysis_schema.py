"""The analysis-results JSON Schema (v1) and its hand-written example."""
import copy
import json
import os

import pytest

_ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
_SCHEMA = os.path.join(_ROOT, "src", "dv_solve", "schemas",
                       "analysis-results-v1.schema.json")
_EXAMPLE = os.path.join(_ROOT, "docs", "analysis", "examples",
                        "hand_written.json")


def _load(path):
    with open(path) as f:
        return json.load(f)


def _errors(doc):
    # jsonschema is not a declared dependency; skip when it is absent.
    jsonschema = pytest.importorskip("jsonschema")
    v = jsonschema.Draft202012Validator(_load(_SCHEMA))
    return list(v.iter_errors(doc))


def test_schema_is_valid():
    jsonschema = pytest.importorskip("jsonschema")
    jsonschema.Draft202012Validator.check_schema(_load(_SCHEMA))


def test_example_validates():
    assert _errors(_load(_EXAMPLE)) == []


def test_unknown_keys_allowed():
    doc = _load(_EXAMPLE)
    doc["callsites"] = []
    doc["vars"][0]["cutPoints"] = [64]
    assert _errors(doc) == []


@pytest.mark.parametrize("mutate", [
    lambda d: d.update(format="verilator-constraint-bounds"),
    lambda d: d.update(version=2),
    lambda d: d.update(problemHash="md5:00"),
    lambda d: d["vars"][0].update(precision="heuristic"),
    lambda d: d["vars"][0].update(lo="0x10"),
    lambda d: d["vars"][0].pop("width"),
    lambda d: d["count"].pop("precision"),
    lambda d: d["crosses"][0].update(vars=["len"]),
    lambda d: d["crosses"][0].pop("edges"),
    lambda d: d["crosses"][0]["cells"][0].update(status="feasible"),
    lambda d: d["crosses"][0]["cells"][0].update(bins=[0]),
    lambda d: d["crosses"][0]["forbidden"][0]["bins"].update(len=[1]),
    lambda d: d["crosses"][0]["derived"].append({"expr": "len+kind"}),
    lambda d: d["count"].update(precision="heuristic"),
])
def test_bad_documents_rejected(mutate):
    doc = copy.deepcopy(_load(_EXAMPLE))
    mutate(doc)
    assert _errors(doc) != []


def test_reserved_precisions_accepted():
    doc = copy.deepcopy(_load(_EXAMPLE))
    doc["count"]["precision"] = "lower"
    doc["vars"][0]["precision"] = "approx"
    cell = doc["crosses"][0]["cells"][0]
    cell.update(count=3, countPrecision="lower", hits=5,
                blockingConstraints=["c1"])
    assert _errors(doc) == []
    doc["vars"][0]["precision"] = "lower"   # lower is for counts only
    assert _errors(doc) != []
