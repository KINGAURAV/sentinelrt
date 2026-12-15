"""Fleet wave check: GO / NO-GO for the next rollout wave.

A fleet manager rolls a model version out in waves: canaries first,
then batches, with a failure allowance per wave. Each robot's SentinelRT
supervisor decides on the robot whether the version may drive it (shadow ->
safe point -> promote -> watch). This turns the logs of one wave into a
decision for the next one:

  python -m deadline_doctor wave --version v2 robot-a.jsonl robot-b.jsonl ...
  python -m deadline_doctor wave --version v2 --failure-allowance 0.1 --json logs/*.jsonl

Exit code 0 = GO, 1 = NO-GO (so a CI/CD pipeline can stop on it).
"""
from __future__ import annotations

import json
from dataclasses import asdict, dataclass, field
from pathlib import Path

from . import analyze, events


@dataclass
class RobotResult:
    robot: str
    outcome: str                 # committed | rejected | rolled back | aborted | in progress | not attempted
    reason: str = ""
    shadow_p99_ms: float | None = None
    live_p99_ms: float | None = None
    live_misses: int = 0
    safety_misses: int = 0
    findings: list[str] = field(default_factory=list)


@dataclass
class WaveDecision:
    version: str
    decision: str                # GO | NO-GO
    robots: int
    committed: int
    failed: int
    failure_allowance: float
    reasons: list[str]
    results: list[RobotResult]


def _robot_result(path: Path, version: str) -> RobotResult:
    run = events.load(path)
    rs = [r for r in analyze.rollouts(run) if r.to == version]
    if not rs:
        return RobotResult(path.stem, "not attempted")
    r = rs[-1]                                   # the latest attempt decides
    res = RobotResult(path.stem, r.outcome, r.reason, findings=r.findings)
    if r.shadow:
        res.shadow_p99_ms = round(r.shadow.get("p99_us", 0) / 1000, 2)
    end = r.end or run.t_end
    if r.promote_t:
        hbs = [h for h in run.hbs.get(r.workload, []) if r.promote_t <= h.done <= end]
        if hbs:
            res.live_p99_ms = round(analyze.percentile([h.response_ns / 1e6 for h in hbs], 99), 2)
            res.live_misses = sum(h.miss for h in hbs)
    for s in run.safety_workloads():
        res.safety_misses += sum(h.miss for h in run.hbs.get(s, []) if r.start <= h.done <= end)
    return res


def decide(paths: list[str | Path], version: str, failure_allowance: float = 0.0,
           min_robots: int = 1) -> WaveDecision:
    results = [_robot_result(Path(p), version) for p in paths]
    attempted = [r for r in results if r.outcome != "not attempted"]
    committed = [r for r in attempted if r.outcome == "committed"]
    failed = [r for r in attempted if r.outcome in ("rejected", "rolled back", "aborted")]
    pending = [r for r in attempted if r.outcome == "in progress"]
    reasons: list[str] = []

    if len(attempted) < min_robots:
        reasons.append(f"only {len(attempted)} robot(s) attempted {version}, need {min_robots}")
    if pending:
        reasons.append(f"{len(pending)} robot(s) still rolling out: " + ", ".join(r.robot for r in pending))
    allowed = int(failure_allowance * len(attempted) + 1e-9)
    if len(failed) > allowed:
        reasons.append(f"{len(failed)} of {len(attempted)} robot(s) failed (allowance is {allowed}): " +
                       "; ".join(f"{r.robot} {r.outcome} ({r.reason})" for r in failed))
    unsafe = [r for r in attempted if r.safety_misses]
    if unsafe:                                   # safety misses are never allowed
        reasons.append("safety deadline misses during rollout on: " +
                       ", ".join(f"{r.robot} ({r.safety_misses})" for r in unsafe))
    decision = "NO-GO" if reasons else "GO"
    if not reasons:
        reasons.append(f"{len(committed)}/{len(attempted)} robot(s) committed {version} within the "
                       f"failure allowance; no safety misses during rollout")
    return WaveDecision(version, decision, len(attempted), len(committed), len(failed),
                        failure_allowance, reasons, results)


def render_text(d: WaveDecision) -> str:
    icon = {"committed": "✅", "rejected": "❌", "rolled back": "↩️", "aborted": "⏹",
            "in progress": "…", "not attempted": "·"}
    lines = [f"Wave check for {d.version}: {d.decision}", ""]
    lines.append(f"{'robot':<18}{'outcome':<16}{'shadow p99':>11}{'live p99':>10}{'live miss':>10}{'safety miss':>12}")
    for r in d.results:
        sp = f"{r.shadow_p99_ms:.1f}ms" if r.shadow_p99_ms is not None else "-"
        lp = f"{r.live_p99_ms:.1f}ms" if r.live_p99_ms is not None else "-"
        lines.append(f"{r.robot:<18}{icon.get(r.outcome, '')} {r.outcome:<13}{sp:>11}{lp:>10}"
                     f"{r.live_misses:>10}{r.safety_misses:>12}")
    lines.append("")
    lines += [f"- {x}" for x in d.reasons]
    return "\n".join(lines)


def to_json(d: WaveDecision) -> str:
    out = asdict(d)
    for r in out["results"]:
        r.pop("findings", None)
    return json.dumps(out, indent=2)
