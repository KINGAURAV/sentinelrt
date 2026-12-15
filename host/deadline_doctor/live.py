"""Live terminal dashboard for a running (or replayed) SentinelRT system.

  # live, from a QNX target:
  tools/qnx-vm.sh ssh 'tail -n +1 -f /tmp/sentinel/events.jsonl' | python -m deadline_doctor live
  # replay a recorded run in real time (or faster):
  python -m deadline_doctor live --replay logs/scenario.jsonl --speed 1
"""
from __future__ import annotations

import json
import queue
import sys
import threading
import time
from collections import deque
from dataclasses import dataclass, field

SPARK = "▁▂▃▄▅▆▇█"
RESET, BOLD, DIM = "\033[0m", "\033[1m", "\033[2m"
RED, GREEN, YELLOW, CYAN = "\033[31m", "\033[32m", "\033[33m", "\033[36m"
MODE_STYLE = {"NOMINAL": "\033[30;42m", "DEGRADED": "\033[30;43m", "SAFE": "\033[97;41m"}
WINDOW = 48          # sparkline width (cycles)


@dataclass
class WState:
    crit: str = "?"
    deadline_ms: float = 0.0
    rts: deque = field(default_factory=lambda: deque(maxlen=WINDOW))
    misses_recent: deque = field(default_factory=lambda: deque(maxlen=WINDOW))
    misses: int = 0
    cycles: int = 0
    state: str = "starting"
    last_hb: int = 0


class Dashboard:
    def __init__(self, speed: float = 1.0) -> None:
        self.speed = speed
        self.w: dict[str, WState] = {}
        self.mode, self.cause = "NOMINAL", "startup"
        self.stopping = False
        self.rollout = ""            # current rollout status line
        self.versions: dict[str, str] = {}
        self.shadows: set[str] = set()
        self.t0: int | None = None
        self.now = 0
        self.wall_at_now = time.monotonic()   # advance the clock between events
        self.feed: deque = deque(maxlen=8)

    def rel(self, t: int) -> float:
        return (t - (self.t0 or t)) / 1e9

    def ingest(self, e: dict) -> None:
        t = int(e.get("t", 0))
        if self.t0 is None:
            self.t0 = t
        if t > self.now:
            self.now, self.wall_at_now = t, time.monotonic()
        ev, name = e.get("ev"), e.get("w")
        ws = self.w.setdefault(name, WState()) if name else None
        if ev == "config":
            ws.crit, ws.deadline_ms = e.get("crit", "?"), e.get("deadline_us", 0) / 1000
            if e.get("role") == "shadow":
                self.shadows.add(name)
                ws.crit = "shadow"
            elif e.get("v"):
                self.versions[name] = e["v"]
        elif ev == "hb":
            rt = (e["done"] - e["rel"]) / 1e6
            ws.rts.append(rt)
            ws.misses_recent.append(bool(e["miss"]))
            ws.cycles += 1
            ws.misses += int(e["miss"])
            ws.last_hb = t
            if ws.state in ("starting", "STALLED", "restarted"):
                ws.state = "running"
        elif ev == "mode":
            if e["from"] != e["to"]:
                self.feed.append((t, f"MODE {e['from']} → {e['to']}  ({e.get('cause', '')})"))
            self.mode, self.cause = e["to"], e.get("cause", "")
        elif ev == "stall":
            ws.state = "STALLED"
            self.feed.append((t, f"{name}: no heartbeat for {e.get('since_ms')} ms"))
        elif ev == "exit":
            how = f"signal {e['signal']}" if "signal" in e else f"code {e.get('code')}"
            if self.stopping:
                ws.state = "stopped"
                self.feed.append((t, f"{name}: stopped"))
            else:
                ws.state = "DOWN"
                self.feed.append((t, f"{name}: exited ({how})"))
        elif ev == "restart":
            ws.state = "restarted"
            self.feed.append((t, f"{name}: restarted by supervisor (#{e.get('n')})"))
        elif ev == "wl" and e.get("kind") == "gate" and e.get("phase") == "start":
            rule = {"vmax": "speed limit", "stopping_distance": "braking distance",
                    "human_zone": "PERSON in path", "deadman": "DEAD-MAN stop"}.get(e["rule"], e["rule"])
            self.feed.append((t, f"GATE {rule}: policy {e.get('proposed', 0):.1f} m/s → allowed "
                                 f"{e.get('allowed', 0):.1f} m/s"))
        elif ev == "wl" and e.get("kind") == "fault":
            self.feed.append((t, f"fault injected: {e.get('what')} {'ON' if e.get('on') else 'OFF'}"))
        elif ev == "wl" and e.get("kind") == "collision":
            self.feed.append((t, "COLLISION"))
        elif ev == "forecast":
            self.feed.append((t, f"FORECAST {name}: deadline breach in {e['ttb_ms'] / 1000:.1f} s "
                                 f"(+{e['slope_us_s'] / 1000:.1f} ms/s) → acting now"))
        elif ev == "forecast_clear":
            self.feed.append((t, f"forecast cleared for {name}"))
        elif ev == "rollout_start":
            self.rollout = f"{e['w']} {e['from']} → {e['to']}: SHADOW on spare core ({e.get('shadow_cycles')} cycles)"
            self.feed.append((t, f"rollout {e['from']} → {e['to']} requested: shadow started"))
        elif ev == "shadow_verdict":
            ok = "PASS" if e.get("pass") else "FAIL"
            self.feed.append((t, f"shadow {e['to']} {ok}: p99 {e.get('p99_us', 0) / 1000:.1f} ms, "
                                 f"{e.get('misses')}/{e.get('cycles')} misses"))
            if e.get("pass"):
                self.rollout = f"{e['w']} → {e['to']}: shadow PASS, waiting for safe point (robot busy)"
        elif ev == "safe_point":
            self.safe_wait_ms = int(e.get("waited_ms", 0))
        elif ev == "promote":
            self.versions[e["w"]] = e["to"]
            self.rollout = f"{e['w']} {e['from']} → {e['to']}: PROMOTED, watching"
            waited = getattr(self, "safe_wait_ms", 0) / 1000
            self.feed.append((t, f"{e['to']} promoted at safe point (robot idle after {waited:.1f} s)"))
            self.w.pop(f"{e['w']}~{e['to']}", None)
        elif ev in ("rollout_commit", "rollout_reject", "rollback", "rollout_abort"):
            word = {"rollout_commit": "COMMITTED", "rollout_reject": "REJECTED",
                    "rollback": "ROLLED BACK", "rollout_abort": "ABORTED"}[ev]
            self.versions[e["w"]] = e.get("active", self.versions.get(e["w"], ""))
            self.rollout = ""
            self.feed.append((t, f"rollout {e['from']} → {e['to']} {word}: {e.get('reason', '')}"))
            self.w.pop(f"{e['w']}~{e['to']}", None)
        elif ev == "shutdown":
            self.stopping = True
            self.feed.append((t, "supervisor shutting down"))

    def render(self) -> str:
        out = ["\033[H\033[2J"]
        shown = self.rel(self.now) + (time.monotonic() - self.wall_at_now) * self.speed
        out.append(f"{BOLD} SentinelRT live{RESET}{DIM} · QNX 8.0 · t = +{shown:6.1f} s{RESET}\n\n")
        style = MODE_STYLE.get(self.mode, "")
        out.append(f" {style}{BOLD}  {self.mode:^10}  {RESET}  {self.cause}\n")
        out.append(f" {CYAN}rollout: {self.rollout}{RESET}\n\n" if self.rollout else f" {DIM}rollout: idle{RESET}\n\n")
        out.append(f"{DIM} {'workload':<14}{'crit':<9}{'deadline':>9}{'last':>9}{'worst':>9}"
                   f"{'misses':>8}  response vs deadline (last {WINDOW} cycles){RESET}\n")
        for name, ws in self.w.items():
            if not ws.deadline_ms and not ws.cycles:
                continue
            last = f"{ws.rts[-1]:.1f}ms" if ws.rts else "—"
            worst = f"{max(ws.rts):.1f}ms" if ws.rts else "—"
            spark = []
            for rt, miss in zip(ws.rts, ws.misses_recent):
                lvl = min(len(SPARK) - 1, int(rt / (ws.deadline_ms or 1) * (len(SPARK) - 1)))
                spark.append(f"{RED if miss else GREEN}{SPARK[lvl]}")
            state = ws.state
            stalled = state in ("STALLED", "DOWN")
            tag = f"  {RED}{BOLD}{state}{RESET}" if stalled else ""
            mcol = RED if ws.misses else ""
            label = f"{name}@{self.versions[name]}" if name in self.versions else name
            out.append(f" {label:<14}{ws.crit:<9}{ws.deadline_ms:>7.1f}ms{last:>9}{worst:>9}"
                       f"{mcol}{ws.misses:>8}{RESET}  {''.join(spark)}{RESET}{tag}\n")
        out.append(f"\n{DIM} events{RESET}\n")
        for t, msg in self.feed:
            col = RED if ("SAFE" in msg or "exited" in msg or "REJECTED" in msg or "ROLLED BACK" in msg
                          or "FAIL" in msg or "COLLISION" in msg) else YELLOW if ("DEGRADED" in msg
                          or "no heartbeat" in msg or "FORECAST" in msg or "GATE" in msg) \
                else CYAN if ("restarted" in msg or "rollout" in msg or "promoted" in msg) \
                else GREEN if ("NOMINAL" in msg or "COMMITTED" in msg or "PASS" in msg) else ""
            out.append(f"  {DIM}+{self.rel(t):6.2f}s{RESET}  {col}{msg}{RESET}\n")
        return "".join(out)


def _reader(stream, q: queue.Queue) -> None:
    for line in stream:
        q.put(line)
    q.put(None)


def run_live(stream=None, fps: float = 8.0, speed: float = 1.0) -> int:
    dash = Dashboard(speed)
    q: queue.Queue = queue.Queue()
    threading.Thread(target=_reader, args=(stream or sys.stdin, q), daemon=True).start()
    done = False
    try:
        while not done:
            deadline = time.monotonic() + 1 / fps
            while time.monotonic() < deadline:
                try:
                    line = q.get(timeout=max(0.0, deadline - time.monotonic()))
                except queue.Empty:
                    break
                if line is None:
                    done = True
                    break
                try:
                    dash.ingest(json.loads(line))
                except (json.JSONDecodeError, KeyError, TypeError):
                    continue
            sys.stdout.write(dash.render())
            sys.stdout.flush()
            if done:
                dash.wall_at_now = time.monotonic()   # freeze clock on the final frame
    except KeyboardInterrupt:
        pass
    return 0


def replay(path: str, speed: float = 1.0, fps: float = 8.0) -> int:
    """Feed a recorded log into the dashboard at real-time pace x speed."""
    r, w = _pipe_lines()

    def pump() -> None:
        with open(path) as f:
            lines = [l for l in f if l.strip()]
        t_first = None
        start = time.monotonic()
        for line in lines:
            try:
                t = json.loads(line)["t"]
            except (json.JSONDecodeError, KeyError):
                continue
            t_first = t if t_first is None else t_first
            wait = (t - t_first) / 1e9 / speed - (time.monotonic() - start)
            if wait > 0:
                time.sleep(wait)
            w(line)
        w(None)

    threading.Thread(target=pump, daemon=True).start()
    return run_live(r, fps, speed)


def _pipe_lines():
    q: queue.Queue = queue.Queue()

    def gen():
        while (item := q.get()) is not None:
            yield item
    return gen(), q.put
