"""Generate a synthetic supervisor event log.

Lets the host tooling (analysis, report, CI gate) be developed and tested
before a QNX target is available. Two phases:

  1. Workload activity: heartbeats produced by each workload using the same
     skip-on-overrun policy as libsentinel, plus crash/restart markers.
  2. Supervisor replay: events are fed in time order through the same logic
     as supervisor.c (sliding miss window, stall detection on a 1 ms tick,
     recovery hysteresis) to produce mode changes.

The timings are invented; real runs replace them.

Scenarios (40 s by default)
  isolated    t=10-15 s perception overload x20; t=22 s perception crash.
              The control loop keeps every deadline.
  unisolated  the same, plus t=30-33 s a high-priority CPU hog on all cores:
              the control loop stalls and the supervisor goes SAFE.
"""
from __future__ import annotations

import heapq
import json
import random

MS = 1_000_000
S = 1_000_000_000
T0 = 1_000 * S

CFG = {
    "control_loop": dict(crit="safety", prio=54, runmask=1, period_us=10_000, deadline_us=10_000),
    "perception": dict(crit="mission", prio=39, runmask=2, period_us=33_333, deadline_us=33_333),
}
WINDOW, THRESHOLD, STALL_PERIODS, RECOVER = 10, 3, 3, 2 * S


def _activity(scenario: str, duration_s: float, rnd: random.Random) -> list[tuple[int, int, str, dict]]:
    """Phase 1: returns (t, order, kind, data) tuples."""
    end = T0 + int(duration_s * S)
    out: list[tuple[int, int, str, dict]] = []
    overload = (T0 + 10 * S, T0 + 15 * S)
    crash = T0 + 22 * S
    restart = crash + 200 * MS
    hog = (T0 + 30 * S, T0 + 33 * S) if scenario == "unisolated" else None

    # control loop: 100 Hz, ~1.15 ms of work, tiny release jitter.
    per = CFG["control_loop"]["period_us"] * 1000
    k = 0
    while T0 + k * per < end:
        rel = T0 + k * per
        if not (hog and hog[0] <= rel < hog[1]):
            wake = rel + int(rnd.uniform(0.005, 0.03) * MS)
            done = wake + int(rnd.gauss(1.15, 0.05) * MS)
            out.append((done, 1, "hb", dict(w="control_loop", seq=k, rel=rel, wake=wake, done=done)))
        k += 1

    # perception: 30 Hz, 12 ms inference (240 ms under overload), skip on overrun.
    per = CFG["perception"]["period_us"] * 1000
    t_free, seq0, pid = T0, 0, 4102
    out.append((crash, 0, "exit", dict(w="perception", pid=pid, signal=6)))
    out.append((restart, 0, "restart", dict(w="perception", n=1)))
    out.append((restart, 0, "spawn", dict(w="perception", pid=4177)))
    out.append((restart + 3 * MS, 0, "register", dict(w="perception", pid=4177)))
    while True:
        slot = max(0, -(-(t_free - T0) // per))          # first slot at/after t_free
        rel = T0 + slot * per
        if rel >= end:
            break
        if crash <= rel < restart + 3 * MS:
            t_free, seq0 = restart + 3 * MS, None          # dead until re-registered
            continue
        if seq0 is None:
            seq0 = slot                                    # new process restarts seq at 0
        wake = rel + int(rnd.uniform(0.02, 0.2) * MS)
        over = overload[0] <= rel < overload[1]
        if hog and hog[0] <= rel < hog[1]:
            wake = max(wake, hog[1])                       # starved by the hog too
        cost = (240 if over else 12) * MS + int(rnd.gauss(0, 0.4) * MS)
        done = wake + cost
        if done <= crash or rel >= restart:
            out.append((done, 1, "hb", dict(w="perception", seq=slot - seq0, rel=rel, wake=wake, done=done)))
        t_free = done
    return out


def simulate(scenario: str = "isolated", duration_s: float = 40.0, seed: int = 7) -> list[dict]:
    rnd = random.Random(seed)
    ev: list[dict] = []
    emit = lambda t, **kw: ev.append({"t": t, **kw})

    for w, c in CFG.items():
        emit(T0, ev="config", w=w, **c)
    emit(T0, ev="spawn", w="control_loop", pid=4101)
    emit(T0, ev="spawn", w="perception", pid=4102)
    emit(T0, ev="mode", **{"from": "NOMINAL", "to": "NOMINAL", "cause": "startup"})

    queue = _activity(scenario, duration_s, rnd)
    end = T0 + int(duration_s * S)
    queue += [(t, 2, "tick", {}) for t in range(T0, end, MS)]
    heapq.heapify(queue)

    mode = "NOMINAL"
    ring = {w: [0] * WINDOW for w in CFG}
    pos = {w: 0 for w in CFG}
    alive = {w: True for w in CFG}
    stalled = {w: False for w in CFG}
    last_hb = {w: T0 for w in CFG}
    last_bad: dict[str, int] = {}
    rank = {"NOMINAL": 0, "DEGRADED": 1, "SAFE": 2}

    def evaluate(t: int) -> None:
        nonlocal mode
        want, cause = "NOMINAL", "all workloads healthy"
        for w, c in CFG.items():
            misses = sum(ring[w])
            bad = (not alive[w]) or stalled[w] or misses >= THRESHOLD
            if bad:
                last_bad[w] = t
            recovering = w in last_bad and t - last_bad[w] < RECOVER
            if not (bad or recovering):
                continue
            m = "SAFE" if c["crit"] == "safety" else "DEGRADED"
            if rank[m] > rank[want]:
                want = m
                cause = (f"{w}: process down" if not alive[w] else
                         f"{w}: no heartbeat for {STALL_PERIODS} periods" if stalled[w] else
                         f"{w}: {misses}/{WINDOW} deadline misses" if bad else
                         f"{w}: recovering (hysteresis)")
        if want != mode:
            emit(t, ev="mode", **{"from": mode, "to": want, "cause": cause})
            mode = want

    while queue:
        t, _, kind, d = heapq.heappop(queue)
        if kind == "tick":
            for w, c in CFG.items():
                if alive[w] and not stalled[w] and t - last_hb[w] > STALL_PERIODS * c["period_us"] * 1000:
                    stalled[w] = True
                    emit(t, ev="stall", w=w, since_ms=(t - last_hb[w]) // MS)
            evaluate(t)
        elif kind == "hb":
            w = d["w"]
            miss = d["done"] - d["rel"] > CFG[w]["deadline_us"] * 1000
            ring[w][pos[w]] = int(miss)
            pos[w] = (pos[w] + 1) % WINDOW
            last_hb[w] = t
            if stalled[w]:
                stalled[w] = False
                emit(t, ev="unstall", w=w)
            emit(t, ev="hb", **d, miss=int(miss))
            evaluate(t)
        elif kind == "exit":
            alive[d["w"]] = False
            emit(t, ev="exit", **d)
            evaluate(t)
        elif kind == "register":
            w = d["w"]
            alive[w], stalled[w], last_hb[w] = True, False, t
            ring[w], pos[w] = [0] * WINDOW, 0
            emit(t, ev="register", **d)
        else:
            emit(t, ev=kind, **d)
    return ev


def write(path: str, scenario: str = "isolated", **kw) -> int:
    events = simulate(scenario, **kw)
    with open(path, "w") as f:
        for e in events:
            f.write(json.dumps(e, separators=(",", ":")) + "\n")
    return len(events)
