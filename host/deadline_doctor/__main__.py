"""Deadline Doctor: explain timing incidents recorded by the SentinelRT supervisor.

  python -m deadline_doctor analyze events.jsonl
  python -m deadline_doctor report  events.jsonl -o report.html [--manifest m.yaml]
  python -m deadline_doctor ci      events.jsonl --manifest m.yaml
  python -m deadline_doctor simulate -o sim.jsonl [--scenario unisolated]
  python -m deadline_doctor attribute trace.txt --cpus 0 --from 30.0 --to 33.0
  python -m deadline_doctor live --replay logs/scenario.jsonl      (or pipe events on stdin)
  python -m deadline_doctor rollouts logs/rollout.jsonl
  python -m deadline_doctor wave --version v2 robot-a.jsonl robot-b.jsonl   (fleet GO/NO-GO)
"""
from __future__ import annotations

import argparse
import sys
from pathlib import Path

from . import analyze, events, kernel, live, report, simulate, wave


def _load_manifest(path: str | None) -> dict | None:
    if not path:
        return None
    import yaml
    with open(path) as f:
        return yaml.safe_load(f)


def _incidents(run, trace_path):
    incs = analyze.incidents(run)
    note = None
    if trace_path:
        try:
            tr = kernel.load_trace(trace_path)
        except (RuntimeError, OSError) as e:
            return incs, f"kernel trace not used: {e}"
        note = analyze.attribute_incidents(run, incs, tr)
        note = note or "kernel trace could not be aligned with this log (no matching cycle markers)"
    return incs, note


def cmd_analyze(a) -> int:
    run = events.load(a.log)
    stats = analyze.workload_stats(run)
    print(f"{'workload':<14}{'crit':<9}{'cycles':>8}{'misses':>8}{'p50':>10}{'p99':>10}{'max':>10}  (ms)")
    for s in stats:
        print(f"{s.name:<14}{s.crit:<9}{s.cycles:>8}{s.misses:>8}{s.rt_p50_ms:>10.2f}"
              f"{s.rt_p99_ms:>10.2f}{s.rt_max_ms:>10.2f}")
    incs, note = _incidents(run, a.trace)
    if note:
        print(f"\n({note})")
    for i, inc in enumerate(incs, 1):
        print(f"\nIncident {i}: {inc.peak_mode} at +{run.rel_s(inc.start):.2f} s "
              f"({inc.duration_s(run):.2f} s)")
        for line in inc.findings:
            print(f"  - {line}")
    if not incs:
        print("\nNo incidents.")
    _print_rollouts(run)
    _print_gate(run)
    return 0


def _print_gate(run) -> None:
    g = analyze.gate_report(run)
    if g.present:
        print("\nSafety gate (AI action supervision):")
        for line in g.findings:
            print(f"  - {line}")


def _print_rollouts(run) -> None:
    for r in analyze.rollouts(run):
        print(f"\nRollout {r.workload} {r.frm} -> {r.to}: {r.outcome.upper()} (+{run.rel_s(r.start):.1f} s)")
        for line in r.findings:
            print(f"  - {line}")


def cmd_rollouts(a) -> int:
    run = events.load(a.log)
    rs = analyze.rollouts(run)
    if not rs:
        print("No rollouts in this log.")
    _print_rollouts(run)
    return 0


def cmd_report(a) -> int:
    run = events.load(a.log)
    stats = analyze.workload_stats(run)
    manifest = _load_manifest(a.manifest)
    fails = analyze.check_budgets(stats, manifest) if manifest else None
    out = Path(a.out)
    incs, note = _incidents(run, a.trace)
    if note:
        print(note)
    out.write_text(report.render(run, stats, incs, a.title, fails, analyze.rollouts(run),
                                 analyze.gate_report(run)))
    print(f"wrote {out}")
    return 0


def cmd_ci(a) -> int:
    run = events.load(a.log)
    fails = analyze.check_budgets(analyze.workload_stats(run), _load_manifest(a.manifest))
    for name in run.safety_workloads():
        if any(f["ev"] == "stall" and f.get("w") == name for f in run.faults):
            fails.append(f"{name}: safety workload stalled")
    for r in analyze.rollouts(run):
        for line in r.findings:
            if line.startswith("SAFETY VIOLATED"):
                fails.append(f"rollout {r.frm}->{r.to}: {line}")
    g = analyze.gate_report(run)
    if g.collisions:
        fails.append(f"safety gate: {g.collisions} collision(s)")
    if fails:
        print("TIMING BUDGET FAILED")
        for f in fails:
            print(f"  ✗ {f}")
        return 1
    print("timing budgets met ✓")
    return 0


def cmd_simulate(a) -> int:
    n = simulate.write(a.out, a.scenario, duration_s=a.duration)
    print(f"wrote {n} events to {a.out} (scenario={a.scenario})")
    return 0


def cmd_attribute(a) -> int:
    with open(a.trace, errors="replace") as f:
        tr = kernel.parse_trace(f, a.cycles_per_sec)
    evs = tr.events
    if not evs:
        print("no thread events parsed; check traceprinter format (see kernel.py TODO)")
        return 1
    t0 = evs[0].t_ns
    cpus = {int(c) for c in a.cpus.split(",")}
    acc = kernel.cpu_attribution(evs, cpus, t0 + int(a.frm * 1e9), t0 + int(a.to * 1e9), tr)
    print(f"CPU time on cores {sorted(cpus)} between +{a.frm}s and +{a.to}s:")
    for name, ms in acc.items():
        print(f"  {name:<24}{ms:>10.2f} ms")
    return 0


def cmd_wave(a) -> int:
    d = wave.decide(a.logs, a.version, a.failure_allowance, a.min_robots)
    print(wave.to_json(d) if a.json else wave.render_text(d))
    return 0 if d.decision == "GO" else 1


def cmd_live(a) -> int:
    if a.replay:
        return live.replay(a.replay, a.speed)
    return live.run_live()


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(prog="deadline_doctor", description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)

    p = sub.add_parser("analyze"); p.add_argument("log")
    p.add_argument("--trace", help="kernel trace: traceprinter text or .kev (needs traceprinter)")
    p.set_defaults(fn=cmd_analyze)
    p = sub.add_parser("report"); p.add_argument("log"); p.add_argument("-o", "--out", default="report.html")
    p.add_argument("--manifest"); p.add_argument("--title", default="SentinelRT timing report")
    p.add_argument("--trace", help="kernel trace: traceprinter text or .kev (needs traceprinter)")
    p.set_defaults(fn=cmd_report)
    p = sub.add_parser("ci"); p.add_argument("log"); p.add_argument("--manifest", required=True)
    p.set_defaults(fn=cmd_ci)
    p = sub.add_parser("simulate"); p.add_argument("-o", "--out", default="sim.jsonl")
    p.add_argument("--scenario", choices=["isolated", "unisolated"], default="isolated")
    p.add_argument("--duration", type=float, default=40.0); p.set_defaults(fn=cmd_simulate)
    p = sub.add_parser("attribute"); p.add_argument("trace", help="traceprinter text output")
    p.add_argument("--cpus", default="0"); p.add_argument("--from", dest="frm", type=float, default=0.0)
    p.add_argument("--to", type=float, default=1e9); p.add_argument("--cycles-per-sec", type=float, default=None,
                   help="override; normally read from the trace header")
    p.set_defaults(fn=cmd_attribute)

    p = sub.add_parser("rollouts", help="explain on-robot model rollouts in a log")
    p.add_argument("log"); p.set_defaults(fn=cmd_rollouts)

    p = sub.add_parser("wave", help="GO/NO-GO for the next fleet rollout wave from robot logs")
    p.add_argument("logs", nargs="+", help="one events.jsonl per robot in the wave")
    p.add_argument("--version", required=True, help="model version being rolled out")
    p.add_argument("--failure-allowance", type=float, default=0.0,
                   help="fraction of robots allowed to reject/roll back (default 0)")
    p.add_argument("--min-robots", type=int, default=1)
    p.add_argument("--json", action="store_true", help="machine-readable output")
    p.set_defaults(fn=cmd_wave)

    p = sub.add_parser("live", help="live terminal dashboard (reads events.jsonl lines on stdin)")
    p.add_argument("--replay", help="replay a recorded events.jsonl instead of reading stdin")
    p.add_argument("--speed", type=float, default=1.0, help="replay speed multiplier")
    p.set_defaults(fn=cmd_live)

    a = ap.parse_args(argv)
    return a.fn(a)


if __name__ == "__main__":
    sys.exit(main())
