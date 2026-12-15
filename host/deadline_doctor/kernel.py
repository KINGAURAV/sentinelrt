"""Kernel-trace analysis: who actually held the CPU when a deadline slipped?

Input is `traceprinter` text output from a QNX `tracelogger` .kev file (or the
.kev itself if `traceprinter` is on PATH). The line formats below were
verified against a real SDP 8.0 trace (host/tests/data/traceprinter_sample.txt):

  t:0xe09b135ab9 CPU:00 THREAD          :THRUNNING          pid:3616790 tid:1 priority:59 policy:2
  t:0xe09b14abf0 CPU:00 PROCESS         :PROCCREATE_NAME
                        ppid:16386
                         pid:16387
                        name:tmp/sentinel/bin/control_loop
  t:0xe09c5f88a1 CPU:00 USREVENT        :EVENT:1            STR:"control_loop seq=0 rt_us=1284", ...

The header carries TRACE_CYCLES_PER_SEC, used to convert t: to nanoseconds.

Clock alignment: trace timestamps count CPU cycles, the supervisor log uses
CLOCK_MONOTONIC. libsentinel writes a user event ("<workload> seq=N ...")
at the end of every cycle, right when it takes the `done` timestamp it sends
to the supervisor, so matching (workload, seq) pairs gives the offset.
"""
from __future__ import annotations

import re
import shutil
import statistics
import subprocess
from collections import defaultdict
from dataclasses import dataclass, field
from pathlib import Path


@dataclass
class KEvent:
    t_ns: int
    cpu: int
    pid: int
    tid: int
    state: str          # RUNNING, READY, SEND, REPLY, RECEIVE, MUTEX, SEM, CONDVAR, ...
    prio: int = -1


@dataclass
class Trace:
    events: list[KEvent] = field(default_factory=list)
    names: dict[int, str] = field(default_factory=dict)
    # (workload, seq) -> trace time of libsentinel's end-of-cycle marker
    done_marks: dict[tuple[str, int], int] = field(default_factory=dict)
    offset_ns: int = 0   # add to a trace time to get supervisor-log time

    def name(self, e: KEvent) -> str:
        if e.pid == 1 and e.prio == 0:
            return "idle"
        return self.names.get(e.pid, f"pid {e.pid}")


_THREAD_RE = re.compile(
    r"t:(?P<t>0x[0-9a-fA-F]+|\d+)\s+CPU:(?P<cpu>\d+)\s+THREAD\s*:TH(?P<state>[A-Z]+)\s+"
    r"pid:(?P<pid>\d+)\s+tid:(?P<tid>\d+)(?:\s+priority:(?P<prio>\d+))?")
_USER_DONE_RE = re.compile(
    r"t:(?P<t>0x[0-9a-fA-F]+|\d+)\s+CPU:\d+\s+USREVENT\s*:EVENT:1\s+STR:\"(?P<w>\S+) seq=(?P<seq>\d+)")
_PROCNAME_RE = re.compile(r"PROCESS\s*:PROCCREATE_NAME")
_CPS_RE = re.compile(r"TRACE_CYCLES_PER_SEC::\s*(\d+)")
_PID_RE = re.compile(r"^\s+pid:(\d+)\s*$")
_NAME_RE = re.compile(r"^\s+name:(\S+)")


def parse_trace(lines, cycles_per_sec: float | None = None) -> Trace:
    tr = Trace()
    cps = cycles_per_sec
    pending_pid: int | None = None
    in_procname = False
    for line in lines:
        if cps is None:
            m = _CPS_RE.search(line)
            if m:
                cps = float(m.group(1))
                continue
        scale = 1e9 / (cps or 1e9)
        m = _THREAD_RE.search(line)
        if m:
            in_procname = False
            tr.events.append(KEvent(int(int(m["t"], 0) * scale), int(m["cpu"]), int(m["pid"]),
                                    int(m["tid"]), m["state"],
                                    int(m["prio"]) if m["prio"] else -1))
            continue
        m = _USER_DONE_RE.search(line)
        if m:
            tr.done_marks[(m["w"], int(m["seq"]))] = int(int(m["t"], 0) * scale)
            continue
        if _PROCNAME_RE.search(line):
            in_procname, pending_pid = True, None
            continue
        if in_procname:
            if (p := _PID_RE.match(line)):
                pending_pid = int(p.group(1))
            elif (n := _NAME_RE.match(line)) and pending_pid is not None:
                tr.names[pending_pid] = n.group(1).rsplit("/", 1)[-1]
                in_procname = False
            elif line.startswith("t:"):
                in_procname = False
    tr.events.sort(key=lambda e: e.t_ns)
    return tr


def parse_traceprinter(lines, cycles_per_sec: float | None = None):
    """Compatibility wrapper: returns (events, pid->name)."""
    tr = parse_trace(lines, cycles_per_sec)
    return tr.events, tr.names


def load_trace(path: str | Path) -> Trace:
    """Load traceprinter text, or a .kev file by running traceprinter."""
    path = Path(path)
    if path.suffix == ".kev":
        if not path.is_file() or path.stat().st_size == 0:
            raise RuntimeError(f"{path} is missing or empty (was the scenario run with a kernel trace?)")
        tp = shutil.which("traceprinter")
        if not tp:
            raise RuntimeError("traceprinter not on PATH; source qnxsdp-env.sh or pass its text output")
        r = subprocess.run([tp, "-f", str(path)], capture_output=True, text=True)
        if r.returncode != 0:
            raise RuntimeError(f"traceprinter could not read {path}: {(r.stderr or r.stdout).strip()[:200]}")
        return parse_trace(r.stdout.splitlines())
    with open(path, errors="replace") as f:
        return parse_trace(f)


def align(tr: Trace, hb_done: dict[tuple[str, int], int]) -> int | None:
    """Set tr.offset_ns from (workload, seq) -> log `done` time. Returns the
    number of matched markers, or None if nothing matched."""
    diffs = [hb_done[k] - t for k, t in tr.done_marks.items() if k in hb_done]
    if not diffs:
        return None
    tr.offset_ns = int(statistics.median(diffs))
    return len(diffs)


def cpu_attribution(events: list[KEvent], cpus: set[int], t0: int, t1: int,
                    names: dict[int, str] | Trace | None = None) -> dict[str, float]:
    """Milliseconds each process spent RUNNING on `cpus` during [t0, t1]
    (trace time). A RUNNING event starts a slice that lasts until the next
    RUNNING event on the same CPU (or t1)."""
    namer = names.name if isinstance(names, Trace) else \
        (lambda e: (names or {}).get(e.pid, f"pid {e.pid}"))
    per_cpu: dict[int, list[KEvent]] = defaultdict(list)
    for e in events:
        if e.state == "RUNNING" and e.cpu in cpus:
            per_cpu[e.cpu].append(e)
    acc: dict[str, float] = defaultdict(float)
    for evs in per_cpu.values():
        for i, e in enumerate(evs):
            end = evs[i + 1].t_ns if i + 1 < len(evs) else t1
            lo, hi = max(e.t_ns, t0), min(end, t1)
            if hi > lo:
                acc[namer(e)] += (hi - lo) / 1e6
    return dict(sorted(acc.items(), key=lambda kv: -kv[1]))


def blocked_at(events: list[KEvent], t: int, names: dict[int, str] | None = None) -> list[str]:
    """Threads in a blocking state at time t (last known state per thread)."""
    names = names or {}
    last: dict[tuple[int, int], KEvent] = {}
    for e in events:
        if e.t_ns > t:
            break
        last[(e.pid, e.tid)] = e
    blocking = {"SEND", "REPLY", "MUTEX", "SEM", "CONDVAR", "JOIN", "INTR"}
    return [f"{names.get(p, p)}/{tid}: {e.state}-blocked"
            for (p, tid), e in last.items() if e.state in blocking]
