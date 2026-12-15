"""Load the supervisor's JSON-lines event log into a Run."""
from __future__ import annotations

import json
from dataclasses import dataclass, field
from pathlib import Path


@dataclass
class Heartbeat:
    w: str
    seq: int
    rel: int      # ideal release, ns
    wake: int     # actual wake, ns
    done: int     # work finished, ns
    miss: bool

    @property
    def response_ns(self) -> int:
        return self.done - self.rel

    @property
    def jitter_ns(self) -> int:
        return self.wake - self.rel


@dataclass
class ModeChange:
    t: int
    frm: str
    to: str
    cause: str


@dataclass
class Run:
    config: dict[str, dict] = field(default_factory=dict)
    hbs: dict[str, list[Heartbeat]] = field(default_factory=dict)
    modes: list[ModeChange] = field(default_factory=list)
    faults: list[dict] = field(default_factory=list)   # exit/restart/stall/spawn/...
    rollout_events: list[dict] = field(default_factory=list)
    forecasts: list[dict] = field(default_factory=list)
    app_events: list[dict] = field(default_factory=list)    # "wl" events from workloads
    t0: int = 0
    t_end: int = 0
    bad_lines: int = 0

    def rel_s(self, t_ns: int) -> float:
        return (t_ns - self.t0) / 1e9

    def safety_workloads(self) -> list[str]:
        return [n for n, c in self.config.items() if c.get("crit") == "safety"]

    def is_shadow(self, name: str) -> bool:
        return self.config.get(name, {}).get("role") == "shadow" or "~" in name


FAULT_EVENTS = {"exit", "restart", "stall", "unstall", "spawn", "spawn_failed",
                "gave_up", "register", "register_unknown"}
ROLLOUT_EVENTS = {"rollout_start", "shadow_verdict", "safe_point_wait", "safe_point", "promote",
                  "rollout_commit", "rollout_reject", "rollout_abort", "rollback", "cmd"}


def load(path: str | Path) -> Run:
    run = Run()
    first = None
    with open(path) as f:
        for line in f:
            line = line.strip()
            if not line:
                continue
            try:
                e = json.loads(line)
            except json.JSONDecodeError:
                run.bad_lines += 1          # e.g. last line cut off by a crash
                continue
            t = int(e.get("t", 0))
            first = t if first is None else min(first, t)
            run.t_end = max(run.t_end, t)
            ev = e.get("ev")
            if ev == "config":
                run.config[e["w"]] = e
            elif ev == "hb":
                hb = Heartbeat(e["w"], int(e["seq"]), int(e["rel"]), int(e["wake"]),
                               int(e["done"]), bool(e["miss"]))
                run.hbs.setdefault(hb.w, []).append(hb)
                run.t_end = max(run.t_end, hb.done)
            elif ev == "mode":
                run.modes.append(ModeChange(t, e["from"], e["to"], e.get("cause", "")))
            elif ev in FAULT_EVENTS:
                run.faults.append(e)
            elif ev in ROLLOUT_EVENTS:
                run.rollout_events.append(e)
            elif ev in ("forecast", "forecast_clear"):
                run.forecasts.append(e)
            elif ev == "wl":
                run.app_events.append(e)
    run.t0 = first or 0
    for lst in run.hbs.values():
        lst.sort(key=lambda h: h.rel)
    run.modes.sort(key=lambda m: m.t)
    run.faults.sort(key=lambda e: e["t"])
    run.rollout_events.sort(key=lambda e: e["t"])
    run.forecasts.sort(key=lambda e: e["t"])
    run.app_events.sort(key=lambda e: e["t"])
    return run
