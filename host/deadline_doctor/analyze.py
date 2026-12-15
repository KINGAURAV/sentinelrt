"""Statistics, incident extraction and plain-English diagnosis.

Everything here is deterministic: each sentence in a diagnosis is derived
from measured events, so the output can be trusted and diffed in CI.
"""
from __future__ import annotations

from dataclasses import dataclass, field

from .events import Heartbeat, Run

MS = 1e6


def percentile(values: list[float], p: float) -> float:
    if not values:
        return 0.0
    s = sorted(values)
    k = (len(s) - 1) * p / 100.0
    lo, hi = int(k), min(int(k) + 1, len(s) - 1)
    return s[lo] + (s[hi] - s[lo]) * (k - lo)


@dataclass
class WorkloadStats:
    name: str
    crit: str
    deadline_ms: float
    period_ms: float
    cycles: int
    misses: int
    rt_p50_ms: float
    rt_p99_ms: float
    rt_max_ms: float
    jitter_p99_ms: float
    stalls: int
    exits: int
    restarts: int

    @property
    def miss_rate(self) -> float:
        return self.misses / self.cycles if self.cycles else 0.0


def _stats_for(name: str, hbs: list[Heartbeat], run: Run) -> WorkloadStats:
    cfg = run.config.get(name, {})
    rts = [h.response_ns / MS for h in hbs]
    jit = [h.jitter_ns / MS for h in hbs]
    count = lambda ev: sum(1 for f in run.faults if f.get("ev") == ev and f.get("w") == name)
    return WorkloadStats(
        name=name, crit=cfg.get("crit", "?"),
        deadline_ms=cfg.get("deadline_us", 0) / 1000, period_ms=cfg.get("period_us", 0) / 1000,
        cycles=len(hbs), misses=sum(h.miss for h in hbs),
        rt_p50_ms=percentile(rts, 50), rt_p99_ms=percentile(rts, 99),
        rt_max_ms=max(rts, default=0.0), jitter_p99_ms=percentile(jit, 99),
        stalls=count("stall"), exits=count("exit"), restarts=count("restart"),
    )


def workload_stats(run: Run) -> list[WorkloadStats]:
    names = list(run.config) + [n for n in run.hbs if n not in run.config]
    return [_stats_for(n, run.hbs.get(n, []), run) for n in names]


@dataclass
class Incident:
    start: int
    end: int | None                 # None = still degraded when the log ended
    peak_mode: str
    causes: list[str]
    start_mode: str = ""
    findings: list[str] = field(default_factory=list)

    def duration_s(self, run: Run) -> float:
        return ((self.end or run.t_end) - self.start) / 1e9


def incidents(run: Run) -> list[Incident]:
    """An incident spans from leaving NOMINAL until returning to NOMINAL."""
    out: list[Incident] = []
    cur: Incident | None = None
    rank = {"NOMINAL": 0, "DEGRADED": 1, "SAFE": 2}
    for m in run.modes:
        if m.frm == m.to:
            continue
        if cur is None and m.to != "NOMINAL":
            cur = Incident(start=m.t, end=None, peak_mode=m.to, causes=[m.cause], start_mode=m.to)
        elif cur is not None:
            if rank.get(m.to, 0) > rank.get(cur.peak_mode, 0):
                cur.peak_mode = m.to
            if m.to == "NOMINAL":
                cur.end = m.t
                out.append(cur)
                cur = None
            else:
                cur.causes.append(m.cause)
    if cur is not None:
        out.append(cur)
    for inc in out:
        inc.findings = diagnose(run, inc)
    return out


def _window(hbs: list[Heartbeat], t0: int, t1: int) -> list[Heartbeat]:
    return [h for h in hbs if t0 <= h.rel <= t1]


def diagnose(run: Run, inc: Incident, lookback_ns: int = 2_000_000_000) -> list[str]:
    t_start, t_end = inc.start, inc.end or run.t_end
    f: list[str] = []

    # 1. What went wrong first. For misses: the first miss among the last
    #    `recent` cycles before the mode change (the burst that tripped the
    #    window). For exits/stalls: the latest one before the mode change.
    #    The overall trigger is the earliest of those candidates.
    recent = 10
    triggers: list[tuple[int, str]] = []
    for name, hbs in run.hbs.items():
        before = [h for h in hbs if t_start - lookback_ns <= h.done <= t_start][-recent:]
        first_miss = next((h for h in before if h.miss), None)
        if first_miss:
            triggers.append((first_miss.done, f"first deadline miss by {name} "
                             f"(response {first_miss.response_ns / MS:.1f} ms vs deadline "
                             f"{run.config.get(name, {}).get('deadline_us', 0) / 1000:.1f} ms)"))
    faults = [e for e in run.faults
              if e["ev"] in ("exit", "stall") and t_start - lookback_ns <= e["t"] <= t_start]
    if faults:
        e = faults[-1]
        if e["ev"] == "stall":
            # Detection latency is measured from the last heartbeat, not from
            # the moment the watchdog declared the stall.
            t_trig = e["t"] - int(e.get("since_ms", 0)) * 1_000_000
            triggers.append((t_trig, f"last heartbeat from {e['w']} before it went silent"))
        else:
            what = (f"{e['w']} exited (signal {e['signal']})" if "signal" in e
                    else f"{e['w']} exited (code {e.get('code')})")
            triggers.append((e["t"], what))
    if triggers:
        t_trig, what = min(triggers)
        f.append(f"Trigger at +{run.rel_s(t_trig):.3f} s: {what}.")
        f.append(f"Supervisor reacted in {(t_start - t_trig) / MS:.1f} ms and entered "
                 f"{inc.start_mode} ({inc.causes[0]}).")
    else:
        f.append(f"Entered {inc.start_mode} at +{run.rel_s(t_start):.3f} s ({inc.causes[0]}).")
    if inc.peak_mode != inc.start_mode:
        f.append(f"Escalated to {inc.peak_mode} during the incident ({inc.causes[-1]}).")
    if inc.causes and "forecast" in inc.causes[0]:
        who = inc.causes[0].split(":", 1)[0]
        fc = next((e for e in run.forecasts if e["ev"] == "forecast" and e.get("w") == who
                   and abs(e["t"] - t_start) < 200_000_000), None)
        miss = next((h for h in run.hbs.get(who, []) if h.miss and h.done >= t_start), None)
        if fc and miss:
            predicted = fc["t"] + fc["ttb_ms"] * 1_000_000
            f.append(f"PROACTIVE: forecast predicted {who}'s first deadline miss "
                     f"{fc['ttb_ms'] / 1000:.1f} s ahead (trend +{fc['slope_us_s'] / 1000:.1f} ms/s); the "
                     f"system degraded {(miss.done - t_start) / 1e9:.1f} s before the first actual miss "
                     f"at +{run.rel_s(miss.done):.2f} s (prediction error {abs(miss.done - predicted) / 1e9:.2f} s).")
        elif fc:
            f.append(f"PROACTIVE: forecast predicted a breach {fc['ttb_ms'] / 1000:.1f} s ahead and the "
                     f"system degraded; no deadline was actually missed.")

    # 2. How the misbehaving workloads degraded, relative to their baseline.
    for name, hbs in run.hbs.items():
        if run.config.get(name, {}).get("crit") == "safety":
            continue
        during = _window(hbs, t_start - lookback_ns, t_end)
        before = [h for h in hbs if h.rel < t_start - lookback_ns]
        misses = sum(h.miss for h in during)
        if not misses:
            continue
        base = percentile([h.response_ns / MS for h in before], 50) if before else 0.0
        peak = max(h.response_ns / MS for h in during)
        f.append(f"{name}: response time rose from a baseline p50 of {base:.1f} ms to "
                 f"{peak:.1f} ms, with {misses} deadline misses during the incident.")

    # 3. Restarts and recovery.
    for e in run.faults:
        if e["ev"] == "restart" and t_start <= e["t"] <= t_end:
            f.append(f"{e['w']} restarted by supervisor at +{run.rel_s(e['t']):.3f} s "
                     f"(restart #{e['n']}).")
    if inc.end:
        f.append(f"Back to NOMINAL at +{run.rel_s(inc.end):.3f} s; incident lasted "
                 f"{inc.duration_s(run):.2f} s including the recovery hysteresis.")
    else:
        f.append("System had not recovered when the log ended.")

    # 4. The headline: did the safety workloads hold?
    for name in run.safety_workloads():
        hbs = _window(run.hbs.get(name, []), t_start - lookback_ns, t_end)
        dl = run.config[name].get("deadline_us", 0) / 1000
        stalls = [e for e in run.faults if e["ev"] == "stall" and e.get("w") == name
                  and t_start - lookback_ns <= e["t"] <= t_end]
        misses = sum(h.miss for h in hbs)
        worst = max((h.response_ns / MS for h in hbs), default=0.0)
        if not hbs or stalls:
            f.append(f"SAFETY VIOLATED: {name} stopped running for part of the incident. "
                     f"Likely starvation by higher-priority work on its cores; run the "
                     f"kernel-trace attribution to see who held the CPU.")
            if name == "safety_gate":
                f.append("While the safety gate itself is starved, no software can protect the robot: a real "
                         "motor controller would keep executing the last command. This is the case a hardware "
                         "watchdog / e-stop must cover, and why the gate's core must stay isolated.")
        elif misses:
            f.append(f"SAFETY VIOLATED: {name} missed {misses} deadlines (worst "
                     f"{worst:.2f} ms vs {dl:.1f} ms).")
        else:
            f.append(f"SAFETY HELD: {name} met all {len(hbs)} deadlines during the incident "
                     f"(worst {worst:.2f} ms vs {dl:.1f} ms deadline).")
    return f


def check_budgets(stats: list[WorkloadStats], manifest: dict) -> list[str]:
    """CI gate: compare measured stats to `budget:` blocks in the manifest."""
    budgets = {w["name"]: (w.get("budget") or {}) for w in manifest.get("workloads", [])}
    by_name = {s.name: s for s in stats}
    failures = []
    for name, b in budgets.items():
        s = by_name.get(name)
        if s is None or s.cycles == 0:
            if b:
                failures.append(f"{name}: no data, cannot verify budget")
            continue
        if "p99_response_ms" in b and s.rt_p99_ms > b["p99_response_ms"]:
            failures.append(f"{name}: p99 response {s.rt_p99_ms:.2f} ms > budget "
                            f"{b['p99_response_ms']} ms")
        if "max_misses" in b and s.misses > b["max_misses"]:
            failures.append(f"{name}: {s.misses} misses > budget {int(b['max_misses'])}")
        if "max_jitter_ms" in b and s.jitter_p99_ms > b["max_jitter_ms"]:
            failures.append(f"{name}: p99 release jitter {s.jitter_p99_ms:.3f} ms > budget "
                            f"{b['max_jitter_ms']} ms")
    return failures


def attribute_incidents(run: Run, incs: list[Incident], tr) -> str | None:
    """Add kernel-trace findings to each incident: who ran on the affected
    workload's core while it was unhealthy. Distinguishes starvation (someone
    else held the core) from overrun (the workload itself was running).
    Returns a note about alignment, or None if the trace could not be aligned."""
    from . import kernel
    hb_done = {(h.w, h.seq): h.done for hbs in run.hbs.values() for h in hbs}
    matched = kernel.align(tr, hb_done)
    if not matched:
        return None
    t_lo = min(e.t_ns for e in tr.events) + tr.offset_ns if tr.events else 0
    t_hi = max(e.t_ns for e in tr.events) + tr.offset_ns if tr.events else 0

    for inc in incs:
        who = inc.causes[0].split(":", 1)[0].strip() if inc.causes else ""
        cfg = run.config.get(who)
        if not cfg:
            continue
        mask = int(cfg.get("runmask", 0))
        cores = {c for c in range(32) if mask >> c & 1}
        if not cores:
            continue
        start = inc.start - 100_000_000
        end = next((f["t"] for f in run.faults if f.get("w") == who and f["t"] > inc.start
                    and f["ev"] in ("unstall", "register")), inc.end or run.t_end)
        if end <= t_lo or start >= t_hi:
            inc.findings.append(f"Kernel trace does not cover this incident.")
            continue
        start, end = max(start, t_lo), min(end, t_hi)
        acc = kernel.cpu_attribution(tr.events, cores, start - tr.offset_ns, end - tr.offset_ns, tr)
        total = sum(acc.values()) or 1.0
        top = [(n, ms) for n, ms in acc.items() if ms / total >= 0.01][:3]
        core_s = ", ".join(str(c) for c in sorted(cores))
        parts = ", ".join(f"{n} {ms / total:.1%}" for n, ms in top)
        f = (f"Kernel trace, core {core_s} from +{run.rel_s(start):.2f} s to +{run.rel_s(end):.2f} s: {parts}.")
        if top:
            lead = top[0][0]
            if lead == who:
                f += f" {who} itself held the core: its own work overran (not starvation)."
            elif lead == "idle" and "process down" in inc.causes[0]:
                f += f" The core was mostly idle: {who} had crashed, nothing was starved."
            elif lead == "idle":
                f += f" The core was mostly idle: {who} was blocked, not starved."
            else:
                f += f" STARVATION: {lead} held {who}'s core."
        inc.findings.append(f)
    return f"kernel trace aligned using {matched} cycle markers (offset {tr.offset_ns / 1e6:.3f} ms)"


# ------------------------------------------------------------- rollouts --

@dataclass
class Rollout:
    workload: str
    frm: str
    to: str
    start: int
    end: int | None = None
    outcome: str = "in progress"          # committed | rejected | rolled back | aborted
    reason: str = ""
    shadow: dict = field(default_factory=dict)
    safe_point_wait_ms: int | None = None
    promote_t: int | None = None
    promote_ms: int | None = None
    findings: list[str] = field(default_factory=list)


_OUTCOME = {"rollout_commit": "committed", "rollout_reject": "rejected",
            "rollback": "rolled back", "rollout_abort": "aborted"}


def rollouts(run: Run) -> list[Rollout]:
    """Reconstruct each on-robot rollout and judge it with the timing data."""
    out: list[Rollout] = []
    cur: Rollout | None = None
    for e in run.rollout_events:
        ev = e["ev"]
        if ev == "rollout_start":
            cur = Rollout(e["w"], e.get("from", ""), e["to"], e["t"])
            out.append(cur)
        elif cur is None:
            continue
        elif ev == "shadow_verdict":
            cur.shadow = e
        elif ev == "safe_point":
            cur.safe_point_wait_ms = int(e.get("waited_ms", 0))
        elif ev == "promote":
            cur.promote_t = e["t"]
            cur.promote_ms = int(e.get("waited_ms", 0))
        elif ev in _OUTCOME:
            cur.end, cur.outcome, cur.reason = e["t"], _OUTCOME[ev], e.get("reason", "")
            cur = None
    for r in out:
        r.findings = _judge(run, r)
    return out


def _misses(run: Run, name: str, t0: int, t1: int) -> tuple[int, int]:
    hbs = [h for h in run.hbs.get(name, []) if t0 <= h.done <= t1]
    return sum(h.miss for h in hbs), len(hbs)


def _judge(run: Run, r: Rollout) -> list[str]:
    f: list[str] = []
    end = r.end or run.t_end
    sh = r.shadow
    if sh:
        f.append(f"Shadow ({sh.get('cycles')} cycles on a spare core): p99 {sh.get('p99_us', 0) / 1000:.1f} ms "
                 f"vs budget {sh.get('budget_us', 0) / 1000:.1f} ms, {sh.get('misses')}/{sh.get('cycles')} misses; "
                 f"active {r.frm} p99 at the time {sh.get('active_p99_us', 0) / 1000:.1f} ms. "
                 f"Verdict: {'PASS' if sh.get('pass') else 'FAIL'}.")
    if r.outcome == "rejected":
        f.append(f"{r.to} was rejected before promotion ({r.reason}). The robot never acted on {r.to}'s output.")
    if r.safe_point_wait_ms is not None:
        f.append(f"Waited {r.safe_point_wait_ms / 1000:.1f} s for a safe point (robot mid-task), then promoted "
                 f"{r.promote_ms} ms later.")
    if r.promote_t:
        m, n = _misses(run, r.workload, r.promote_t, end)
        if r.outcome == "committed":
            f.append(f"After promotion: {n} cycles, {m} misses. Committed ({r.reason}).")
        elif r.outcome == "rolled back":
            f.append(f"After promotion {r.to} missed {m} of {n} deadlines and was rolled back to {r.frm} "
                     f"{(end - r.promote_t) / 1e9:.1f} s after promotion ({r.reason}).")
    for s in run.safety_workloads():
        m, n = _misses(run, s, r.start, end)
        if n == 0:
            continue                    # rejected instantly: nothing ran
        tag = "SAFETY HELD" if m == 0 else "SAFETY VIOLATED"
        f.append(f"{tag}: {s} {m} misses in {n} cycles during the rollout.")
    return f


# ---------------------------------------------------------- safety gate --

@dataclass
class GateReport:
    present: bool
    findings: list[str] = field(default_factory=list)
    collisions: int = 0
    episodes: list[dict] = field(default_factory=list)


_RULE_TEXT = {"vmax": "speed limit", "stopping_distance": "braking-distance limit",
              "human_zone": "human-proximity zone", "deadman": "dead-man stop"}


def gate_report(run: Run) -> GateReport:
    """Explain what the AI-action safety gate did: each intervention episode,
    collisions, and the gate's own timing."""
    gate = "safety_gate"
    if gate not in run.config:
        return GateReport(False)
    rep = GateReport(True)
    open_eps: dict[str, dict] = {}
    for e in run.app_events:
        if e.get("w") == gate and e.get("kind") == "gate":
            if e.get("phase") == "start":
                open_eps[e["rule"]] = e
            elif e.get("phase") == "end" and e["rule"] in open_eps:
                st = open_eps.pop(e["rule"])
                rep.episodes.append({"rule": e["rule"], "start": st["t"], "end": e["t"], **e})
        elif e.get("w") == gate and e.get("kind") == "collision":
            rep.collisions += 1
    for rule, st in open_eps.items():                       # still active at end of log
        rep.episodes.append({"rule": rule, "start": st["t"], "end": run.t_end, "ms": (run.t_end - st["t"]) // 1_000_000,
                             "max_proposed": st.get("proposed", 0), "min_allowed": st.get("allowed", 0)})
    rep.episodes.sort(key=lambda x: x["start"])
    # Merge flicker: same rule re-engaging within 0.5 s is one intervention.
    merged: list[dict] = []
    for ep in rep.episodes:
        prev = next((m for m in reversed(merged) if m["rule"] == ep["rule"]), None)
        if prev and ep["start"] - prev["end"] < 500_000_000:
            prev["end"] = max(prev["end"], ep["end"])
            prev["ms"] = (prev["end"] - prev["start"]) // 1_000_000
            for k, f in (("max_proposed", max), ("peak_speed", max), ("min_allowed", min), ("min_d_human", min)):
                if k in ep:
                    prev[k] = f(prev.get(k, ep[k]), ep[k])
            prev["n"] = prev.get("n", 1) + 1
        else:
            merged.append(dict(ep))
    rep.episodes = merged

    def mode_at(t: int) -> str:
        m = "NOMINAL"
        for mc in run.modes:
            if mc.t <= t:
                m = mc.to
        return m

    halluc = [e for e in run.app_events if e.get("kind") == "fault" and e.get("what") == "policy_hallucination"]
    for ep in rep.episodes:
        at = f"+{run.rel_s(ep['start']):.1f} s"
        dur = ep.get("ms", 0) / 1000
        if ep["rule"] == "human_zone":
            rep.findings.append(
                f"{at}: person in the robot's path for {dur:.1f} s. The gate limited speed to "
                f"{ep.get('min_allowed', 0):.1f} m/s (policy asked for up to {ep.get('max_proposed', 0):.1f}); "
                f"closest approach {ep.get('min_d_human', -1):.2f} m. Speed when the zone was entered: "
                f"{ep.get('peak_speed', 0):.2f} m/s, braked at the gate's deceleration limit.")
        elif ep["rule"] == "deadman":
            rep.findings.append(
                f"{at}: policy stopped sending commands for {dur:.1f} s. The dead-man rule brought the robot "
                f"to a controlled stop from {ep.get('peak_speed', 0):.2f} m/s.")
        else:
            hal = any(h["on"] and h["t"] <= ep["start"] + 50_000_000 for h in halluc) and \
                not any((not h["on"]) and ep["start"] - 50_000_000 > h["t"] > max(
                    (x["t"] for x in halluc if x["on"] and x["t"] <= ep["start"] + 50_000_000), default=0)
                    for h in halluc)
            md = mode_at(ep["start"])
            cause = ("while the policy was hallucinating" if hal else
                     f"while the robot was in {md} (fallback controller driving)" if md != "NOMINAL" else "")
            rep.findings.append(
                f"{at}: {_RULE_TEXT.get(ep['rule'], ep['rule'])} engaged for {dur:.1f} s {cause}: proposed up to "
                f"{ep.get('max_proposed', 0):.1f} m/s, allowed {ep.get('min_allowed', 0):.1f} m/s, "
                f"peak actual {ep.get('peak_speed', 0):.2f} m/s.".replace("  ", " "))
    hbs = run.hbs.get(gate, [])
    if hbs:
        rts = [h.response_ns / 1e6 for h in hbs]
        rep.findings.append(f"Gate timing: {len(hbs)} cycles, {sum(h.miss for h in hbs)} deadline misses, "
                            f"p99 {percentile(rts, 99):.2f} ms.")
    rep.findings.append(("NO COLLISIONS" if rep.collisions == 0 else f"COLLISIONS: {rep.collisions}") +
                        f" across {len(rep.episodes)} gate interventions.")
    return rep
