import json
from pathlib import Path

import pytest

from deadline_doctor import analyze, events, kernel, report, simulate
from sentinelc.compiler import ManifestError, emit_conf, load_manifest, plan

ROOT = Path(__file__).resolve().parents[2]
MANIFEST = ROOT / "manifest" / "warehouse-bot.yaml"


# ------------------------------------------------------------- sentinelc --

def test_manifest_compiles_with_isolation():
    p = plan(load_manifest(MANIFEST), MANIFEST.parent)
    by = {w.name: w for w in p.workloads}
    assert by["control_loop"].runmask == 0x1          # reserved core only
    assert by["perception"].runmask == 0x2            # single core, off core 0
    assert by["control_loop"].priority > by["perception"].priority
    assert all(w.priority < p.supervisor_prio for w in p.workloads)
    conf = emit_conf(p)
    assert "name=control_loop" in conf and "runmask=0x1" in conf
    assert "args=-w,1000" in conf


def test_runmasks_are_single_core_round_robin():
    # QNX 8.0 rejects multi-CPU subset masks; every workload gets one core.
    m = {"isolation": {"cpus": 4, "reserved_for_safety": [0]}, "workloads": [
        {"name": f"w{i}", "criticality": "mission", "period_ms": 10 + i, "cmd": "/x"} for i in range(4)
    ] + [{"name": "ctl", "criticality": "safety", "period_ms": 10, "cmd": "/x"}]}
    by = {w.name: w.runmask for w in plan(m).workloads}
    assert by["ctl"] == 0x1
    assert all(bin(v).count("1") == 1 for v in by.values())
    assert [by[f"w{i}"] for i in range(4)] == [0x2, 0x4, 0x8, 0x2]


def test_rate_monotonic_within_band():
    m = {"isolation": {"cpus": 2}, "workloads": [
        {"name": "slow", "criticality": "mission", "period_ms": 100, "cmd": "/x"},
        {"name": "fast", "criticality": "mission", "period_ms": 10, "cmd": "/x"},
    ]}
    by = {w.name: w for w in plan(m).workloads}
    assert by["fast"].priority > by["slow"].priority


@pytest.mark.parametrize("bad", [
    {"workloads": [{"name": "a", "period_ms": 10, "cmd": "/x", "deadline_ms": 20}]},
    {"workloads": [{"name": "a", "period_ms": 10, "cmd": "/x", "criticality": "vip"}]},
    {"workloads": [{"name": "a", "period_ms": 10}]},
    {"isolation": {"cpus": 2, "reserved_for_safety": [5]},
     "workloads": [{"name": "a", "period_ms": 10, "cmd": "/x"}]},
])
def test_manifest_rejects_invalid(bad):
    with pytest.raises(ManifestError):
        plan(bad)


def test_overcommit_warns():
    m = {"isolation": {"cpus": 1}, "workloads": [
        {"name": "a", "criticality": "mission", "period_ms": 10, "wcet_ms": 6, "cmd": "/x"},
        {"name": "b", "criticality": "mission", "period_ms": 10, "wcet_ms": 6, "cmd": "/x"},
    ]}
    assert any("RM bound" in w for w in plan(m).warnings)


# -------------------------------------------------------- deadline_doctor --

@pytest.fixture
def run_iso(tmp_path):
    path = tmp_path / "iso.jsonl"
    simulate.write(str(path), "isolated")
    return events.load(path)


@pytest.fixture
def run_uniso(tmp_path):
    path = tmp_path / "uniso.jsonl"
    simulate.write(str(path), "unisolated")
    return events.load(path)


def test_isolated_run_safety_holds(run_iso):
    incs = analyze.incidents(run_iso)
    assert len(incs) == 2                                  # overload, crash
    assert all(i.peak_mode == "DEGRADED" for i in incs)
    assert all(any("SAFETY HELD" in f for f in i.findings) for i in incs)
    stats = {s.name: s for s in analyze.workload_stats(run_iso)}
    assert stats["control_loop"].misses == 0
    assert stats["perception"].exits == 1 and stats["perception"].restarts == 1


def test_unisolated_run_detects_starvation(run_uniso):
    incs = analyze.incidents(run_uniso)
    safe = [i for i in incs if i.peak_mode == "SAFE"]
    assert len(safe) == 1
    assert any("SAFETY VIOLATED" in f for f in safe[0].findings)


def test_stall_trigger_uses_last_heartbeat(run_uniso):
    safe = next(i for i in analyze.incidents(run_uniso) if i.peak_mode == "SAFE")
    react = next(f for f in safe.findings if f.startswith("Supervisor reacted"))
    ms = float(react.split("reacted in ")[1].split(" ms")[0])
    assert 20 < ms < 50          # 3 periods of 10 ms, plus tick granularity


def test_ci_budget_gate(run_iso):
    manifest = load_manifest(MANIFEST)
    fails = analyze.check_budgets(analyze.workload_stats(run_iso), manifest)
    assert any("perception" in f for f in fails)           # overload blew p99
    assert not any("control_loop" in f for f in fails)


def test_truncated_log_line_is_tolerated(tmp_path):
    p = tmp_path / "cut.jsonl"
    p.write_text(json.dumps({"t": 1, "ev": "config", "w": "a", "crit": "safety",
                             "deadline_us": 10000, "period_us": 10000}) + "\n{\"t\":2,\"ev\":\"hb\",\"w")
    run = events.load(p)
    assert run.bad_lines == 1 and "a" in run.config


def test_report_renders(run_uniso):
    html = report.render(run_uniso, analyze.workload_stats(run_uniso),
                         analyze.incidents(run_uniso), "t", [])
    assert html.startswith("<!doctype html>") and "<svg" in html and "SAFETY VIOLATED" in html


# ----------------------------------------------------------------- kernel --

def test_cpu_attribution():
    # Synthetic lines in the verified SDP 8.0 format (multi-line process names).
    lines = [
        "  TRACE_CYCLES_PER_SEC:: 1000000000",
        "t:0x0 CPU:00 PROCESS         :PROCCREATE_NAME   ",
        "                      ppid:1",
        "                       pid:10",
        "                      name:tmp/sentinel/bin/control_loop",
        "t:0x0 CPU:00 PROCESS         :PROCCREATE_NAME   ",
        "                      ppid:1",
        "                       pid:20",
        "                      name:tmp/sentinel/bin/cpu_hog",
        "t:0 CPU:00 THREAD          :THRUNNING          pid:10 tid:1 priority:54 policy:1",
        "t:2000000 CPU:00 THREAD          :THRUNNING          pid:20 tid:2 priority:57 policy:1",
        "t:9000000 CPU:00 THREAD          :THRUNNING          pid:10 tid:1 priority:54 policy:1",
        "t:9000000 CPU:01 THREAD          :THRUNNING          pid:20 tid:3 priority:57 policy:1",
    ]
    evs, names = kernel.parse_traceprinter(lines)
    acc = kernel.cpu_attribution(evs, {0}, 0, 10_000_000, names)
    assert acc == {"cpu_hog": 7.0, "control_loop": 3.0}


def test_parses_real_qnx8_trace_sample():
    sample = Path(__file__).parent / "data" / "traceprinter_sample.txt"
    with open(sample) as f:
        evs, names = kernel.parse_traceprinter(f)
    assert len(evs) > 100
    assert names.get(3629081) == "control_loop"
    assert {e.cpu for e in evs} == {0, 1, 2, 3}
    assert "RUNNING" in {e.state for e in evs}
    # 2.3 GHz cycle counter converted to ns: the excerpt spans well under 1 s
    assert 0 < evs[-1].t_ns - evs[0].t_ns < 1_000_000_000


def test_trace_attribution_names_the_culprit(run_uniso):
    # Build a trace whose clock is offset 5 s from the supervisor log, with
    # libsentinel end-of-cycle markers for alignment and cpu_hog holding
    # core 0 while the control loop is starved (sim: t=+30..+33 s).
    OFF = 5_000_000_000
    hbs = run_uniso.hbs["control_loop"]
    lines = ["  TRACE_CYCLES_PER_SEC:: 1000000000"]
    for pid, name in ((10, "control_loop"), (20, "cpu_hog")):
        lines += ["t:0x0 CPU:00 PROCESS         :PROCCREATE_NAME   ",
                  "                      ppid:1", f"                       pid:{pid}",
                  f"                      name:tmp/sentinel/bin/{name}"]
    for h in hbs[:50]:
        lines.append(f't:{h.done - OFF} CPU:00 USREVENT        :EVENT:1            '
                     f'STR:"control_loop seq={h.seq} rt_us=1000", d0:0x0')
    t_hog = run_uniso.t0 + 30 * 10**9 - OFF
    lines += [f"t:{run_uniso.t0 - OFF} CPU:00 THREAD          :THRUNNING          pid:10 tid:1 priority:54 policy:1",
              f"t:{t_hog} CPU:00 THREAD          :THRUNNING          pid:20 tid:1 priority:57 policy:1",
              f"t:{t_hog + 3 * 10**9} CPU:00 THREAD          :THRUNNING          pid:10 tid:1 priority:54 policy:1",
              f"t:{run_uniso.t_end - OFF} CPU:00 THREAD          :THRUNNING          pid:10 tid:1 priority:54 policy:1"]
    tr = kernel.parse_trace(lines)
    incs = analyze.incidents(run_uniso)
    note = analyze.attribute_incidents(run_uniso, incs, tr)
    assert note and tr.offset_ns == OFF
    safe = next(i for i in incs if i.peak_mode == "SAFE")
    assert any("STARVATION: cpu_hog held control_loop's core" in f for f in safe.findings)


def test_live_dashboard_tracks_state(run_uniso, tmp_path):
    from deadline_doctor import live
    d = live.Dashboard()
    path = tmp_path / "u.jsonl"
    simulate.write(str(path), "unisolated")
    seen_safe = False
    for line in open(path):
        d.ingest(json.loads(line))
        seen_safe |= d.mode == "SAFE"
    frame = d.render()
    assert seen_safe and d.mode == "NOMINAL"
    assert "control_loop" in frame and "perception" in frame
    assert d.w["perception"].cycles > 0


# ---------------------------------------------------- rollouts (real QNX log) --

REAL_ROLLOUT = ROOT / "logs" / "rollout.jsonl"


def test_real_rollout_outcomes():
    run = events.load(REAL_ROLLOUT)
    rs = analyze.rollouts(run)
    assert [(r.to, r.outcome) for r in rs] == [("v2", "committed"), ("v3", "rejected"),
                                               ("v4", "rolled back"), ("v5", "rejected")]
    v2, v3, v4, v5 = rs
    assert "sha256 mismatch" in v5.reason and not v5.shadow and v5.promote_t is None
    assert v2.safe_point_wait_ms and v2.safe_point_wait_ms > 0 and v2.promote_t
    assert v3.promote_t is None and "never acted" in " ".join(v3.findings)
    assert v4.promote_t and "rolled back to v2" in " ".join(v4.findings)
    assert all(any(f.startswith("SAFETY HELD") for f in r.findings) for r in (v2, v3, v4))
    assert not any(f.startswith("SAFETY VIOLATED") for r in rs for f in r.findings)


def test_wave_gate_on_real_log(tmp_path):
    from deadline_doctor import wave
    assert wave.decide([REAL_ROLLOUT], "v2").decision == "GO"
    assert wave.decide([REAL_ROLLOUT], "v3").decision == "NO-GO"
    d4 = wave.decide([REAL_ROLLOUT], "v4")
    assert d4.decision == "NO-GO"
    r4 = d4.results[0]
    assert r4.live_p99_ms > r4.shadow_p99_ms * 2          # shadow missed what watch caught
    # a wave of 2 robots, one rejected v2: NO-GO with allowance 0, GO with allowance 0.5
    bad = tmp_path / "robot-b.jsonl"
    lines = [l for l in open(REAL_ROLLOUT)]
    out = []
    for l in lines:
        e = json.loads(l)
        if e.get("ev") == "rollout_commit" and e.get("to") == "v2":
            e["ev"], e["reason"] = "rollout_reject", "synthetic: shadow p99 over budget"
        out.append(json.dumps(e))
    bad.write_text("\n".join(out) + "\n")
    assert wave.decide([REAL_ROLLOUT, bad], "v2").decision == "NO-GO"
    assert wave.decide([REAL_ROLLOUT, bad], "v2", failure_allowance=0.5).decision == "GO"
    assert wave.decide([REAL_ROLLOUT], "v9").decision == "NO-GO"     # nobody attempted it
    assert wave.decide([REAL_ROLLOUT], "v5").decision == "NO-GO"     # tampered model


def test_live_dashboard_shows_rollouts():
    from deadline_doctor import live
    d = live.Dashboard()
    texts = []
    for l in open(REAL_ROLLOUT):
        d.ingest(json.loads(l))
        if d.rollout and (not texts or texts[-1] != d.rollout):
            texts.append(d.rollout)
    assert any("SHADOW" in t for t in texts) and any("PROMOTED" in t for t in texts)
    assert d.versions["perception"] == "v2"                    # after the v4 rollback
    assert any("ROLLED BACK" in m for _, m in d.feed)


def test_compiler_emits_versions_and_rollout():
    import hashlib
    p = plan(load_manifest(MANIFEST), MANIFEST.parent)
    conf = emit_conf(p)
    assert "version workload=perception id=v3 args=-c,40000,-V,v3,-M,/tmp/sentinel/models/perception-v3.onnx" in conf
    assert "safe_point=control_loop" in conf and "shadow_runmask=0x8" in conf
    assert "version=v1 args=-c,12000,-V,v1,-M,/tmp/sentinel/models/perception-v1.onnx" in conf
    digest = hashlib.sha256((ROOT / "models" / "perception-v2.onnx").read_bytes()).hexdigest()
    assert f"model=/tmp/sentinel/models/perception-v2.onnx sha256={digest}" in conf


def test_missing_model_file_is_an_error(tmp_path):
    m = {"workloads": [{"name": "p", "period_ms": 33, "cmd": "/x", "version": "v1",
                        "versions": {"v1": {"model": "nope.onnx"}}}]}
    with pytest.raises(ManifestError):
        plan(m, tmp_path)


@pytest.mark.parametrize("bad", [
    {"workloads": [{"name": "p", "period_ms": 33, "cmd": "/x", "version": "v9",
                    "versions": {"v1": {"args": []}}}]},
    {"isolation": {"cpus": 4, "reserved_for_safety": [0]}, "rollout": {"shadow_core": 0},
     "workloads": [{"name": "p", "period_ms": 33, "cmd": "/x"}]},
    {"rollout": {"safe_point": "nope"}, "workloads": [{"name": "p", "period_ms": 33, "cmd": "/x"}]},
])
def test_rollout_manifest_validation(bad):
    with pytest.raises(ManifestError):
        plan(bad)


def test_real_forecast_degrades_before_first_miss():
    run = events.load(ROOT / "logs" / "forecast.jsonl")
    assert any(e["ev"] == "forecast" for e in run.forecasts)
    incs = analyze.incidents(run)
    inc = incs[0]
    assert "forecast" in inc.causes[0]
    pro = next(f for f in inc.findings if f.startswith("PROACTIVE"))
    lead = float(pro.split("degraded ")[1].split(" s before")[0])
    assert lead > 1.0                                   # acted well before the miss
    control = next(s for s in analyze.workload_stats(run) if s.name == "control_loop")
    assert control.misses == 0


def test_real_safety_gate_run():
    run = events.load(ROOT / "logs" / "gate.jsonl")
    g = analyze.gate_report(run)
    assert g.present and g.collisions == 0
    rules = {ep["rule"] for ep in g.episodes}
    assert {"vmax", "human_zone", "deadman"} <= rules
    human = next(ep for ep in g.episodes if ep["rule"] == "human_zone")
    assert 0.9 <= human["min_d_human"] <= 1.1               # stopped at the 1 m zone
    vmax = next(ep for ep in g.episodes if ep["rule"] == "vmax")
    assert vmax["max_proposed"] == 3.0 and vmax["peak_speed"] <= 1.5 + 1e-6
    gate_stats = next(s for s in analyze.workload_stats(run) if s.name == "safety_gate")
    assert gate_stats.misses == 0
    assert any(f.startswith("NO COLLISIONS") for f in g.findings)
