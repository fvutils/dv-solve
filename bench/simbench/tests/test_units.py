"""Unit tests for config loading and result parsing (no simulator needed)."""
import dataclasses as dc
import math
import os

import pytest

from dv_solve_simbench.config import expand, load_configs
from dv_solve_simbench.result import parse_result

LINE = ('SIMBENCH_RESULT {"bench":"construct.range","n":200,"n_req":200,"warmup":10,'
        '"failures":0,"check_errors":0,"elapsed_ns":89000000,"first_call_ns":10800000,'
        '"timed_out":0}')


def test_parse_result():
    out = "- V e r i l a t i o n\nsome log\n" + LINE + "\n- simbench_top.sv:10: Verilog $finish\n"
    r = parse_result(out)
    assert r.bench == "construct.range"
    assert r.n == 200 and r.elapsed_ns == 89000000
    assert r.timed_out is False and r.ok
    assert r.ns_per_call == pytest.approx(445000.0)


def test_parse_result_absent_and_bad():
    assert parse_result("no result here\n") is None
    with pytest.raises(ValueError):
        parse_result("SIMBENCH_RESULT {not json")
    with pytest.raises(ValueError):
        parse_result('SIMBENCH_RESULT {"bench":"x"}')


def test_parse_result_not_ok():
    r = parse_result(LINE.replace('"failures":0', '"failures":3').replace('"n":200', '"n":150'))
    assert r.failures == 3 and not r.ok


def test_expand():
    env = {"A": "/x", "HOME": os.environ.get("HOME", "/h")}
    assert expand("${A}/bin", env) == "/x/bin"
    assert expand("${B:-/d}/bin", env) == "/d/bin"
    assert expand("${A:-/d} --in", env) == "/x --in"
    assert expand("~/v", env) == os.path.expanduser("~/v")


def test_default_configs():
    cfgs = load_configs(environ={}, detect=False)
    assert list(cfgs) == ["vlt-z3-default", "vlt-dvs-solver", "dvs-standalone",
                          "z3-standalone", "dvs-smt2-standalone", "vlt-dvs-default", "vlt540-z3",
                          "vcs", "xcelium", "questa", "xezim"]
    assert cfgs["dvs-standalone"].replay.endswith("bench_vlt_replay")
    assert cfgs["vlt-dvs-solver"].replay is None
    assert cfgs["z3-standalone"].replay_cmd == "z3 -smt2"
    assert cfgs["dvs-smt2-standalone"].replay_cmd.endswith("dv-solve-smt2")
    assert cfgs["z3-standalone"].replay_reps == 1
    c = cfgs["vlt-dvs-solver"]
    assert c.run_env()["VERILATOR_SOLVER"].endswith("dv-solve-smt2")
    assert c.run_plusargs() == ["+verilator+rand+sampler+solver"]
    assert cfgs["vlt540-z3"].run_plusargs() == []
    assert cfgs["vlt-z3-default"].run_env() == {"VERILATOR_SOLVER": "z3 --in"}


def test_missing_tool_unavailable(tmp_path):
    f = tmp_path / "local.yaml"
    f.write_text("configs:\n"
                 "  - id: vlt-z3-default\n    tool: /nonexistent/verilator\n    solver: z3 --in\n"
                 "  - id: nosolver\n    tool: ${SH}\n    solver: /nonexistent/solver\n"
                 "  - id: ok\n    tool: ${SH}\n    solver: ${SH} -c x\n    sampler: solver\n")
    env = {"SIMBENCH_CONFIGS": str(f), "SH": "/bin/sh"}
    cfgs = load_configs(environ=env)
    assert not cfgs["vlt-z3-default"].available and "simulator not found" in cfgs["vlt-z3-default"].reason
    assert not cfgs["nosolver"].available and "solver not found" in cfgs["nosolver"].reason
    assert cfgs["ok"].available, cfgs["ok"].reason
    # Local file overrides by id but keeps the rest of the defaults
    assert "vlt-dvs-default" in cfgs


def test_detect_here():
    """Not an assertion on tools: every config gets a definite status."""
    for c in load_configs().values():
        assert c.available or c.reason


def _perf_schema():
    """dv-solve's tests/perf/schema.py when simbench runs from a dv-solve checkout."""
    import importlib.util
    path = os.path.join(os.path.dirname(__file__), "..", "..", "..", "tests", "perf", "schema.py")
    if not os.path.isfile(path):
        pytest.skip("tests/perf/schema.py not found")
    spec = importlib.util.spec_from_file_location("perf_schema", path)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def test_record_validates(tmp_path):
    from dv_solve_simbench import records
    from dv_solve_simbench.config import Config
    from dv_solve_simbench.runner import Bench
    schema = _perf_schema()
    cfg = Config(id="vlt-z3-default", simulator="verilator", tool="/nonexistent/verilator", solver="z3 --in")
    bench = Bench(id="construct.range", tier="smoke", path="bench.sv")
    ok = records.make_record(cfg, bench, parse_result(LINE), {"n": 200, "seed": 1}, 0.1)
    bad = records.make_record(cfg, bench, None, {"n": 200, "seed": 1}, 0.1, error="BuildError: x")
    assert ok["valid"] and not bad["valid"] and bad["reason"]
    out = str(tmp_path / "r.jsonl")
    records.append(out, ok)
    records.append(out, bad)
    for rec in records.load(out):
        assert schema.validate(rec) == []
    assert ok["simbench"]["result"]["ns_per_call"] == 445000.0


def test_sampler_configs_need_sampler_control(tmp_path):
    from dv_solve_simbench import config as C
    cfgs = load_configs(environ={}, detect=False)
    for cid in ("vlt-z3-default", "vlt-dvs-solver", "vlt-dvs-default", "dvs-standalone"):
        assert cfgs[cid].sampler in ("default", "solver") and cfgs[cid].version is None
    assert cfgs["vlt540-z3"].sampler is None
    # A fake Verilator whose --help does / does not list the sampler option.
    for name, lists in (("with", True), ("without", False)):
        tool = tmp_path / name
        tool.write_text("#!/bin/sh\necho 'usage: verilator'\n%s\n"
                        % ("echo '  +verilator+rand+sampler+<name>  Choose'" if lists else ""))
        tool.chmod(0o755)
        c = dc.replace(cfgs["vlt-dvs-solver"], tool=str(tool))
        if lists:
            c.check_sampler_control()
        else:
            with pytest.raises(RuntimeError, match="no sampler control"):
                c.check_sampler_control()
    # No sampler asked for: no check.
    dc.replace(cfgs["vlt540-z3"], tool=str(tmp_path / "without")).check_sampler_control()


def test_dvs_defaults_point_at_this_checkout():
    from dv_solve_simbench.config import dvs_defaults
    d = dvs_defaults()
    assert d["SIMBENCH_DVS_SMT2"].endswith("build/dv-solve-smt2")
    assert d["SIMBENCH_DVS_REPLAY"].endswith("build/bench_vlt_replay")
    cfgs = load_configs(environ={"SIMBENCH_VERILATOR_ARGS": "-CFLAGS -std=gnu++20"}, detect=False)
    assert cfgs["dvs-standalone"].replay == d["SIMBENCH_DVS_REPLAY"]
    assert cfgs["vlt-dvs-solver"].build_args[-2:] == ["-CFLAGS", "-std=gnu++20"]
    assert cfgs["vcs"].build_args == []


def test_parse_replay():
    from dv_solve_simbench.standalone import parse_replay
    text = ("api-cache  wall   0.000 s     14.7 us/check-sat   (CPU 0.000 s; 2 distinct, "
            "29 reused; 0 CDCL answers escalated to bitblast, 0 bitblast failures, 1 unsolved)\n"
            "api-cache  per call      29.4 us   (20 timed calls)\n"
            "             solve+read         0.000 s     13.0 us\n"
            "               on a reused context: 12.1 us per call; on a new one: 25.9 us\n")
    assert parse_replay(text, "api-cache") == {"us_per_check": 14.7, "failures": 1, "us_new": 25.9,
                                               "us_per_call": 29.4, "timed_calls": 20}
    assert parse_replay(text, "api") is None
    # An invalid replayed model (--quality) counts as a failure.
    text += ("api-cache  quality 30 models: 28 checked, 2 invalid, 0 unchecked; 1 fields: "
             "0 forced, 0 stuck, 0 undecided; min distinct 0.5000, min entropy 0.9000\n")
    assert parse_replay(text, "api-cache")["failures"] == 3


def test_solver_mode():
    from dv_solve_simbench.standalone import solver_mode
    assert solver_mode("/x/dv-solve-smt2") == "default"
    assert solver_mode("/x/dv-solve-smt2 --mode=verilator") == "verilator"
    assert solver_mode("/x/dv-solve-smt2 --mode=smt") == "default"
    assert solver_mode(None) == "default"


def test_metric_fields():
    from dv_solve_simbench import metric
    rows = [[str(i), str(i % 2)] for i in range(100)]
    m = metric.field_metrics(rows)
    assert m["n"] == 100
    assert m["fields"][0] == {"distinct": 1.0, "entropy": 1.0}
    assert m["fields"][1]["distinct"] == 0.02
    assert m["min_distinct"] == 0.02
    assert abs(m["fields"][1]["entropy"] - math.log(2) / math.log(100)) < 1e-3


def test_metric_chi2():
    from dv_solve_simbench import metric
    same = [["a"], ["b"]] * 50
    skew = [["a"]] * 90 + [["b"]] * 10
    assert metric.field_metrics(same, same)["max_chi2"] == 0.0
    assert metric.field_metrics(skew, same)["max_chi2"] > 20
    # all-distinct fields have no shared bins: no chi2
    wide = [[str(i)] for i in range(100)]
    assert "chi2" not in metric.field_metrics(wide, wide)["fields"][0]


def test_metric_first_value_diversity():
    from dv_solve_simbench import metric
    assert metric.first_value_diversity([["1"], ["2"], ["1"], ["3"]]) == 0.75
    assert metric.first_value_diversity([]) == 0.0


def test_record_randomization():
    from dv_solve_simbench import metric, records
    from dv_solve_simbench.config import Config
    from dv_solve_simbench.runner import Bench
    cfg = Config(id="vlt-dvs-solver", simulator="verilator", tool="/nonexistent/verilator", solver="x")
    bench = Bench(id="construct.range", tier="smoke", path="bench.sv")
    rand = metric.field_metrics([["1", "2"], ["3", "2"]])
    rec = records.make_record(cfg, bench, parse_result(LINE), {"n": 200, "seed": 1}, 0.1,
                              randomization=rand)
    assert _perf_schema().validate(rec) == []
    assert rec["simbench"]["result"]["randomization"]["min_distinct"] == 0.5


def test_count_answers():
    from dv_solve_simbench.standalone import count_answers
    a = count_answers("sat\n((x #x01))\nunsat\nsat\n(error \"bad\")\n")
    assert a == {"sat": 2, "unsat": 1, "unknown": 0, "error": 1}


def test_extract_cmds_joins_wrapped(tmp_path):
    from dv_solve_simbench.standalone import extract_cmds
    log = tmp_path / "s.smt2"
    log.write_text("< sat\n  (declare-fun w () (_ BitVec 32))\n"
                   "  (assert (= w #x0\n  000001f))\n  (check-sat)\n< sat\n")
    out = tmp_path / "c.smt2"
    assert extract_cmds(str(log), str(out)) == 1
    assert out.read_text().splitlines() == [
        "(declare-fun w () (_ BitVec 32))", "(assert (= w #x0000001f))", "(check-sat)"]


def _bench(tmp_path):
    from dv_solve_simbench.runner import Bench
    return Bench(id="g/b", tier="smoke", path=str(tmp_path / "bench.sv"))


def test_build_cmds_verilator(tmp_path):
    from dv_solve_simbench.runner import build_cmds, image_path, run_cmd
    c = load_configs(environ={}, detect=False)["vlt-z3-default"]
    c.tool = "/v/bin/verilator"
    (cmd,) = build_cmds(c, _bench(tmp_path), "/b")
    assert cmd[:7] == ["/v/bin/verilator", "--binary", "-Wno-fatal", "--top-module",
                       "simbench_top", "-Mdir", "/b"]
    assert cmd[7].endswith("simbench_pkg.sv") and cmd[-1].endswith("sb_time.c")
    assert image_path(c, "/b") == "/b/Vsimbench_top"
    assert run_cmd(c, "/b/Vsimbench_top", ["+sb_n=5"]) == [
        "/b/Vsimbench_top", "+verilator+rand+sampler+default", "+sb_n=5"]


def test_build_cmds_commercial(tmp_path):
    from dv_solve_simbench.runner import build_cmds, image_path, run_cmd
    cfgs = load_configs(environ={}, detect=False)
    b = _bench(tmp_path)
    vcs = cfgs["vcs"]
    (cmd,) = build_cmds(vcs, b, "/b")
    assert cmd[0] == "vcs" and "-sverilog" in cmd and cmd[-1].endswith("sb_time.c")
    assert cmd[cmd.index("-o") + 1] == "/b/simv"
    assert run_cmd(vcs, image_path(vcs, "/b"), ["+sb_n=5"]) == ["/b/simv", "+sb_n=5"]
    assert vcs.run_env() == {} and vcs.version_flag == "-ID"
    x = cfgs["xcelium"]
    (cmd,) = build_cmds(x, b, "/b")
    assert cmd[0] == "xrun" and "-elaborate" in cmd and cmd[cmd.index("-xmlibdirpath") + 1] == "/b"
    assert run_cmd(x, image_path(x, "/b"), ["+sb_n=5"]) == [
        "xrun", "-64bit", "-R", "-xmlibdirpath", "/b", "+sb_n=5"]
    q = cfgs["questa"]
    q.tool = "/q/bin/vsim"
    vlib, vlog = build_cmds(q, b, "/b")
    assert vlib == ["/q/bin/vlib", "/b/work"]
    assert vlog[0] == "/q/bin/vlog" and vlog[-1].endswith("sb_time.c")
    assert run_cmd(q, image_path(q, "/b"), ["+sb_n=5"]) == [
        "/q/bin/vsim", "-c", "-lib", "/b/work", "simbench_top", "-do", "run -all; quit -f", "+sb_n=5"]


def test_build_cmds_xezim(tmp_path):
    from dv_solve_simbench.runner import build_cmds, image_path, run_cmd
    x = load_configs(environ={}, detect=False)["xezim"]
    assert x.version_flag == "-V" and x.run_env() == {} and x.run_plusargs() == []
    x.tool = "/x/bin/xezim"
    elab, cc = build_cmds(x, _bench(tmp_path), "/b")
    # Elaborate first (a bench xezim cannot take fails here, untimed); the
    # DPI library is built last, so it marks a finished build.
    assert elab == ["/x/bin/xezim", "--compile", "-s", "simbench_top", "-F", "/b/sources.f"]
    assert cc[-1].endswith("sb_time.c") and cc[cc.index("-o") + 1] == "/b/sb_time.so"
    assert image_path(x, "/b") == "/b/sb_time.so"
    # --dpi-lib on the command line with an absolute path: the args file
    # ignores options, and dlopen does not search the cwd.
    assert run_cmd(x, "/b/sb_time.so", ["+sb_n=5"]) == [
        "/x/bin/xezim", "--dpi-lib", "/b/sb_time.so", "-s", "simbench_top",
        "-F", "/b/sources.f", "+sb_n=5"]


def test_xezim_provenance():
    from dv_solve_simbench import provenance as p
    v = p.parse_xezim_version("xezim version 0.11.3\ngit 058f2bba (2026-10-23T17:05:55-07:00)\n"
                              "tag 0.11.3\n")
    assert v == {"version": "0.11.3", "git": "058f2bba",
                 "git_date": "2026-10-23T17:05:55-07:00", "tag": "0.11.3"}
    bi = p.parse_build_info_txt(
        "xezim-bin 0.11.3 (release track)\n"
        "xezim       https://github.com/aionhw/xezim       " + "a" * 40 + "\n"
        "xezim-core  https://github.com/aionhw/xezim-core  " + "b" * 40 + "\n"
        "rustc       rustc 1.99.1 (58cf8f9c3 2026-10-13)\n"
        "features    (default; interpreter only)\n")
    assert bi["title"] == "xezim-bin 0.11.3 (release track)"
    assert bi["xezim-core"] == {"repo": "https://github.com/aionhw/xezim-core", "sha": "b" * 40}
    assert bi["features"] == "(default; interpreter only)"
    build = {"git": "058f2bba"}
    p.check_banner("xezim", "=== xezim 0.11.3 ===\ngit 058f2bba (x)\nSIMBENCH_RESULT {}", build)
    with pytest.raises(RuntimeError, match="-V says"):
        p.check_banner("xezim", "=== xezim 0.11.4 ===\ngit 1234abcd (x)\n", build)
    with pytest.raises(RuntimeError, match="no version banner"):
        p.check_banner("xezim", "SIMBENCH_RESULT {}", build)
    p.check_banner("verilator", "", build)       # only xezim prints one


def test_simulator_checks(tmp_path):
    f = tmp_path / "local.yaml"
    f.write_text("configs:\n"
                 "  - id: bad\n    simulator: iverilog\n    tool: ${SH}\n"
                 "  - id: vcs-solver\n    simulator: vcs\n    tool: ${SH}\n    solver: ${SH}\n"
                 "  - id: vcs-ok\n    simulator: vcs\n    tool: ${SH}\n    build_args: [-cm, line]\n")
    cfgs = load_configs(environ={"SIMBENCH_CONFIGS": str(f), "SH": "/bin/sh"})
    assert not cfgs["bad"].available and "unsupported simulator" in cfgs["bad"].reason
    assert not cfgs["vcs-solver"].available and "Verilator-only" in cfgs["vcs-solver"].reason
    assert cfgs["vcs-ok"].available and cfgs["vcs-ok"].build_args == ["-cm", "line"]
    from dv_solve_simbench.runner import BuildError, build_cmds
    cfgs["bad"].simulator = "iverilog"
    with pytest.raises(BuildError, match="unknown simulator"):
        build_cmds(cfgs["bad"], _bench(tmp_path), "/b")


def test_record_sharing_fields(tmp_path, monkeypatch):
    from dv_solve_simbench import records
    from dv_solve_simbench.config import Config
    from dv_solve_simbench.runner import Bench
    sv = tmp_path / "bench.sv"
    sv.write_text("module m; endmodule\n")
    monkeypatch.setenv("SIMBENCH_HOST", "box1")
    cfg = Config(id="vlt-z3-default", simulator="verilator", tool="/nonexistent/verilator", solver="z3 --in")
    rec = records.make_record(cfg, Bench(id="construct.range", tier="smoke", path=str(sv)),
                              parse_result(LINE), {"n": 200, "seed": 1}, 0.1)
    assert rec["machine"]["label"] == "box1" and rec["machine"]["cpu"]
    assert len(rec["simbench"]["bench_sha"]) == 40
    assert "dirty" in rec["run"]
    assert _perf_schema().validate(rec) == []


def _rec(cfg, bench, host, ns, valid=True):
    return {"valid": valid, "reason": "" if valid else "BuildError: x",
            "machine": {"id": "m0", "label": host, "cpu": "c", "cores": 1, "mem_gb": 1, "kernel": "6"},
            "simbench": {"config": cfg, "bench": bench, "result": {"ns_per_call": ns}}}


def test_report_table():
    from dv_solve_simbench.report import table
    recs = [_rec("A", "b1", "h1", 4000), _rec("B", "b1", "h1", 1000),
            _rec("A", "b2", "h1", 2000), _rec("B", "b2", "h1", 2000),
            _rec("B", "b2", "h1", 4000),                      # repeat: last wins
            _rec("A", "b1", "h2", 8000), _rec("B", "b1", "h2", 1, valid=False)]
    t = table(recs, ref="A")
    lines = t.splitlines()
    assert lines[0] == "| bench | A@h1 | A@h2 | B@h1 | B@h2 |"
    assert lines[2] == "| b1 | 4.0 | 8.0 | 1.0 (0.25) | FAIL: BuildError: x |"
    assert lines[3] == "| b2 | 2.0 | - | 4.0 (2.00) | - |"
    assert "0.707 (n=2)" in lines[4]          # geomean of 0.25 and 2.0


_REPLAY_OUT = """build-info commit=0123abcd dirty=0 build_type=Release optimized=1 asan=0 ndebug=1 cc="gcc 13.3.0"
library /x/build/lib/libdv_solve.so
session s.cmds.smt2
  3363 commands, 421 check-sats, 0.3 MB of SMT-LIB
  mode default; 420 solver sessions, 210 randomize() calls, 10 warm-up, 200 timed
  captured 421 problems (421 answered on bitblast, 0 with constraints added under push, 0 unsat), 0 check-sats not captured
api-cache  wall   0.012 s     28.3 us/check-sat   (CPU 0.012 s; 210 distinct, 211 reused; 0 CDCL answers escalated to bitblast, 0 bitblast failures, 0 unsolved)
api-cache  per call      56.5 us   (200 timed calls)
             build (builder)    0.002 s      4.0 us
             compile/bitblast   0.001 s      1.8 us
             solve+read         0.009 s     22.4 us
               on a reused context: 8.1 us per call; on a new one: 36.7 us
api-cache  quality 421 models: 420 checked, 0 invalid, 1 unchecked; 3 fields: 1 forced, 1 stuck, 0 undecided; min distinct 0.0048, min entropy 0.0000
             field a n 420 distinct 1 ratio 0.0024 entropy 0.0000 stuck
             field b n 420 distinct 300 ratio 0.7143 entropy 0.9500
             field k n 420 distinct 1 ratio 0.0024 entropy 0.0000 forced
"""


def test_replay_details():
    from dv_solve_simbench.provenance import replay_details
    d = replay_details(_REPLAY_OUT, "api-cache")
    assert d["commit"] == "0123abcd" and d["optimized"] == 1 and d["asan"] == 0
    assert d["cc"] == "gcc 13.3.0" and d["library"] == "/x/build/lib/libdv_solve.so"
    assert (d["sessions"], d["calls"], d["warmup"], d["timed_calls"]) == (420, 210, 10, 200)
    assert d["warmup_in_average"] is False
    assert d["captured_bitblast"] == 421 and d["distinct"] == 210 and d["reused"] == 211
    assert d["build_us_per_check"] == 4.0 and d["solve_us_per_check"] == 22.4
    assert (d["us_reused"], d["us_new"], d["us_per_call"]) == (8.1, 36.7, 56.5)
    assert replay_details(_REPLAY_OUT, "api").get("distinct") is None


_CENSUS_OUT = """census     210 calls, 11 distinct problems (call repeat 0.948); components per call mean 2.00 max 3; 420 component instances, 10 distinct (component repeat 0.976)
census     calls all closed-form (free/interval) 0.250, all <= small 1.000
census     class free 0.000 interval 0.500 small 0.500 medium 0.000 large 0.000
census     construct compare 1.000 logic 1.000 dist 0.100
             site k vars 2 aux 8 box2 10.0 class small instances 210 keys 10 constructs compare,logic
             site w vars 1 aux 0 box2 32.0 class free instances 210 keys 1 constructs -
"""


def test_replay_census():
    from dv_solve_simbench.provenance import replay_census, replay_details
    c = replay_census(_CENSUS_OUT)
    assert (c["calls"], c["distinct_problems"], c["components_max"]) == (210, 11, 3)
    assert (c["call_repeat"], c["component_repeat"]) == (0.948, 0.976)
    assert (c["calls_closed_form"], c["calls_small"]) == (0.25, 1.0)
    assert c["classes"]["interval"] == 0.5 and c["constructs"]["dist"] == 0.1
    assert c["sites"][0] == {"name": "k", "vars": 2, "aux": 8, "box_log2": 10.0, "class": "small",
                             "instances": 210, "keys": 10, "constructs": ["compare", "logic"]}
    assert c["sites"][1]["constructs"] == []
    assert replay_census("nothing\n") is None
    assert replay_details(_REPLAY_OUT + _CENSUS_OUT, "api-cache")["census"]["calls"] == 210


def test_replay_quality():
    from dv_solve_simbench.provenance import replay_details, replay_quality
    q = replay_details(_REPLAY_OUT, "api-cache")["quality"]
    assert (q["models"], q["checked"], q["invalid"], q["unchecked"]) == (421, 420, 0, 1)
    assert (q["n_fields"], q["forced"], q["stuck"], q["undecided"]) == (3, 1, 1, 0)
    assert (q["min_distinct"], q["min_entropy"]) == (0.0048, 0.0)
    assert [(f["name"], f["status"]) for f in q["fields"]] == \
        [("a", "stuck"), ("b", "varies"), ("k", "forced")]
    assert q["fields"][1] == {"name": "b", "n": 420, "distinct": 300, "ratio": 0.7143,
                              "entropy": 0.95, "status": "varies"}
    assert replay_quality(_REPLAY_OUT, "api") is None
    none = ("api quality 2 models: 2 checked, 0 invalid, 0 unchecked; 1 fields: 1 forced, "
            "0 stuck, 0 undecided; min distinct -, min entropy -\n")
    q = replay_quality(none, "api")
    assert q["min_distinct"] is None and q["fields"] == []


def test_parse_calib_and_build_info():
    from dv_solve_simbench.provenance import parse_build_info, parse_calib
    assert parse_calib("calib cpu_ns_per_iter 1.17 dvs_solve_us 0.75 dvs_compile_us 4.3\n") == \
        {"cpu_ns_per_iter": 1.17, "dvs_solve_us": 0.75, "dvs_compile_us": 4.3}
    assert parse_calib("usage: ...") == {}
    b = parse_build_info('build-info commit=1234567 dirty=1 build_type= optimized=0 asan=1 '
                         'ndebug=0 cc="gcc 12.2.0"\nlibrary /a/libdv_solve.so\n')
    assert b["commit"] == "1234567" and b["dirty"] == 1 and b["asan"] == 1
    assert b["build_type"] == "" and b["library"] == "/a/libdv_solve.so"


def test_env_info(monkeypatch):
    from dv_solve_simbench.provenance import env_info
    monkeypatch.setenv("DV_ENGINE", "cdcl")
    monkeypatch.setenv("LD_LIBRARY_PATH", "/stray/lib")
    monkeypatch.setenv("HOME_UNRELATED_X", "1")
    e = env_info({"VERILATOR_SOLVER": "dv-solve-smt2"})
    assert e["DV_ENGINE"] == "cdcl" and e["LD_LIBRARY_PATH"] == "/stray/lib"
    assert e["VERILATOR_SOLVER"] == "dv-solve-smt2" and "HOME_UNRELATED_X" not in e


def test_session_info_keeps(tmp_path, monkeypatch):
    import gzip
    from dv_solve_simbench.provenance import session_info
    s = tmp_path / "session.cmds.smt2"
    s.write_text("(check-sat)\n")
    monkeypatch.setenv("SIMBENCH_SESSION_DIR", str(tmp_path / "keep"))
    i = session_info(str(s), 1, "dvs-standalone", "construct.range")
    assert i["bytes"] == 12 and i["n_check"] == 1 and len(i["sha256"]) == 64
    with gzip.open(i["kept"], "rt") as fp:
        assert fp.read() == "(check-sat)\n"


def test_capture_bench(tmp_path):
    """A bench.yaml with `capture:` is a capture bench, replayed by native_replay."""
    from dv_solve_simbench.config import Config, dvs_defaults
    from dv_solve_simbench.runner import find_benches
    from dv_solve_simbench.standalone import capture_bench
    root = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "benchmarks")
    caps = {b.id: b for b in find_benches(root) if b.capture}
    assert set(caps) >= {"riscv.illegal_instr_h36", "riscv.illegal_instr_h15"}
    assert all(os.path.isfile(b.path) and b.path.endswith(".dvscap") for b in caps.values())
    bench = caps["riscv.illegal_instr_h15"]
    # A fake dvs_capture_replay: the result comes from its check and total lines.
    for mismatches in (0, 2):
        tool = tmp_path / "replay"
        tool.write_text("#!/bin/sh\necho 'capture x: 1 handles, 4 calls (4 parts calls)'\n"
                        "echo 'check %d mismatches'\n"
                        "echo 'total 4 timed calls, 10.000 us, 2.500 us/call (best of 3 passes)'\n"
                        % mismatches)
        tool.chmod(0o755)
        cfg = Config(id="c", simulator="verilator", tool="verilator", native_replay=str(tool))
        r = capture_bench(cfg, bench, str(tmp_path / "run")).result
        assert (r.n, r.n_req, r.warmup, r.elapsed_ns) == (4, 4, 0, 10000)
        assert r.check_errors == mismatches and r.ok == (mismatches == 0)
    # The real replay tool, when built (SIMBENCH_DVS_CAPTURE_REPLAY or this checkout).
    real = os.environ.get("SIMBENCH_DVS_CAPTURE_REPLAY") \
        or dvs_defaults().get("SIMBENCH_DVS_CAPTURE_REPLAY")
    if not real or not os.access(real, os.X_OK):
        pytest.skip("dvs_capture_replay not built")
    cfg = Config(id="c", simulator="verilator", tool="verilator", native_replay=real)
    # If a capture is rejected (the image format changed) or differs (the
    # sampler changed), see tools/upgrade_capture.py.
    for name, n in (("illegal_instr_h15", 1494), ("illegal_instr_h36", 96)):
        r = capture_bench(cfg, caps["riscv." + name], str(tmp_path / name), passes=1).result
        assert r.ok and r.n == n, name
