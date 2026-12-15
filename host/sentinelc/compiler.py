"""sentinelc: compile a SentinelRT manifest into QNX runtime configuration.

The manifest says WHAT each workload needs in time (criticality, period,
deadline, WCET, failure policy). The compiler decides HOW to get it on QNX:

* SCHED_FIFO priorities: criticality bands, rate-monotonic inside a band
  (shorter period -> higher priority), unless a priority is given explicitly.
* CPU isolation: safety workloads get the reserved cores exclusively via a
  QNX runmask; everything else is kept off those cores.
* Supervisor config: deadlines, miss windows, restart policies.
* A schedulability check per core group (Liu & Layland RM utilization bound),
  so an overcommitted design is caught before it ever runs.
"""
from __future__ import annotations

import hashlib
import math
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

import yaml

CRIT_BANDS = {           # (lowest, highest) SCHED_FIFO priority per band
    "safety": (50, 54),
    "mission": (20, 39),
    "best_effort": (10, 19),
}
FAIL_POLICIES = {"restart", "safe", "ignore"}


class ManifestError(ValueError):
    pass


@dataclass
class Workload:
    name: str
    criticality: str
    period_ms: float
    deadline_ms: float
    wcet_ms: float | None
    cmd: str
    args: list[str]
    on_failure: str
    max_restarts: int
    miss_window: int
    miss_threshold: int
    priority: int | None
    budget: dict[str, float] = field(default_factory=dict)
    runmask: int = 0
    version: str | None = None
    versions: dict[str, list[str]] = field(default_factory=dict)
    models: dict[str, tuple[str, str]] = field(default_factory=dict)   # vid -> (target path, sha256)

    @property
    def utilization(self) -> float:
        return (self.wcet_ms or 0.0) / self.period_ms


@dataclass
class Plan:
    robot: str
    cpus: int
    reserved: list[int]
    backend: str
    supervisor_prio: int
    tick_ms: float
    recover_ms: int
    clock_period_us: int
    log_path: str
    workloads: list[Workload]
    warnings: list[str] = field(default_factory=list)
    rollout: dict[str, Any] = field(default_factory=dict)
    forecast: dict[str, Any] = field(default_factory=dict)


def _req(d: dict, key: str, ctx: str) -> Any:
    if key not in d:
        raise ManifestError(f"{ctx}: missing required field '{key}'")
    return d[key]


def load_manifest(path: str | Path) -> dict:
    with open(path) as f:
        data = yaml.safe_load(f)
    if not isinstance(data, dict):
        raise ManifestError("manifest must be a YAML mapping")
    return data


def _sha256(path: Path) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 16), b""):
            h.update(chunk)
    return h.hexdigest()


def plan(manifest: dict, base_dir: str | Path | None = None) -> Plan:
    """base_dir: directory relative paths in the manifest resolve against
    (normally the manifest's own directory)."""
    base = Path(base_dir) if base_dir else Path.cwd()
    mcfg = manifest.get("models") or {}
    models_host = (base / mcfg.get("host_dir", "../models")).resolve()
    models_target = str(mcfg.get("target_dir", "/tmp/sentinel/models")).rstrip("/")
    iso = manifest.get("isolation", {}) or {}
    sup = manifest.get("supervisor", {}) or {}
    cpus = int(iso.get("cpus", 1))
    reserved = [int(c) for c in iso.get("reserved_for_safety", [])]
    backend = iso.get("backend", "runmask")
    if backend not in {"runmask", "aps"}:
        raise ManifestError(f"isolation.backend must be runmask or aps, got {backend!r}")
    for c in reserved:
        if not 0 <= c < cpus:
            raise ManifestError(f"reserved core {c} outside 0..{cpus - 1}")

    raw = _req(manifest, "workloads", "manifest")
    if not raw:
        raise ManifestError("manifest has no workloads")

    wls: list[Workload] = []
    seen: set[str] = set()
    for i, w in enumerate(raw):
        ctx = f"workloads[{i}]"
        name = _req(w, "name", ctx)
        ctx = f"workload '{name}'"
        if name in seen:
            raise ManifestError(f"{ctx}: duplicate name")
        if len(name) >= 32 or " " in name:
            raise ManifestError(f"{ctx}: name must be <32 chars with no spaces")
        seen.add(name)
        crit = w.get("criticality", "best_effort")
        if crit not in CRIT_BANDS:
            raise ManifestError(f"{ctx}: criticality must be one of {sorted(CRIT_BANDS)}")
        period = float(_req(w, "period_ms", ctx))
        deadline = float(w.get("deadline_ms", period))
        if period <= 0 or deadline <= 0:
            raise ManifestError(f"{ctx}: period/deadline must be positive")
        if deadline > period:
            raise ManifestError(f"{ctx}: deadline ({deadline}) > period ({period}) not supported")
        fail = w.get("on_failure", "restart")
        if fail not in FAIL_POLICIES:
            raise ManifestError(f"{ctx}: on_failure must be one of {sorted(FAIL_POLICIES)}")
        mp = w.get("miss_policy", {}) or {}
        args = [str(a) for a in w.get("args", [])]
        versions: dict[str, list[str]] = {}
        models: dict[str, tuple[str, str]] = {}
        for vid, vd in (w.get("versions") or {}).items():
            vid = str(vid)
            if not vid.replace("-", "").replace("_", "").replace(".", "").isalnum() or len(vid) >= 16:
                raise ManifestError(f"{ctx}: version id {vid!r} must be short and alphanumeric")
            versions[vid] = [str(a) for a in ((vd or {}).get("args") or [])]
            if (vd or {}).get("model"):
                mname = str(vd["model"])
                src = models_host / mname
                if not src.is_file():
                    raise ManifestError(f"{ctx}: model file for {vid} not found: {src}")
                tgt = f"{models_target}/{mname}"
                models[vid] = (tgt, _sha256(src))      # pinned at build time
                versions[vid] += ["-M", tgt]
        version = str(w["version"]) if "version" in w else None
        if version is not None and versions:
            if version not in versions:
                raise ManifestError(f"{ctx}: version {version!r} not in versions {sorted(versions)}")
            args = versions[version]          # the active version defines the args
        for a in args + [a for v in versions.values() for a in v]:
            if "," in a or " " in a:
                raise ManifestError(f"{ctx}: args may not contain commas or spaces")
        if len(name) + 1 + max((len(v) for v in versions), default=0) >= 32:
            raise ManifestError(f"{ctx}: name + version id must be < 32 chars")
        wls.append(Workload(
            name=name, criticality=crit, period_ms=period, deadline_ms=deadline,
            wcet_ms=float(w["wcet_ms"]) if "wcet_ms" in w else None,
            cmd=_req(w, "cmd", ctx), args=args, on_failure=fail,
            max_restarts=int(w.get("max_restarts", 5)),
            miss_window=int(mp.get("window", 10)),
            miss_threshold=int(mp.get("threshold", 3)),
            priority=int(w["priority"]) if "priority" in w else None,
            budget={k: float(v) for k, v in (w.get("budget") or {}).items()},
            version=version, versions=versions, models=models,
        ))

    p = Plan(
        robot=(manifest.get("robot") or {}).get("name", "robot"),
        cpus=cpus, reserved=reserved, backend=backend,
        supervisor_prio=int(sup.get("priority", 60)),
        tick_ms=float(sup.get("tick_ms", 1)),
        recover_ms=int(sup.get("recover_ms", 2000)),
        clock_period_us=int(sup.get("clock_period_us", 0)),
        log_path=sup.get("log", "/tmp/sentinel/events.jsonl"),
        workloads=wls,
    )
    _assign_priorities(p)
    _assign_runmasks(p)
    _check_schedulability(p)
    p.rollout = _plan_rollout(manifest.get("rollout") or {}, p)
    fc = manifest.get("forecast") or {}
    if fc:
        action = fc.get("action", "warn")
        if action not in ("warn", "degrade"):
            raise ManifestError("forecast.action must be warn or degrade")
        p.forecast = {"window_ms": int(fc.get("window_ms", 2000)), "warn_ms": int(fc.get("warn_ms", 3000)),
                      "min_slope_us_s": int(float(fc.get("min_slope_ms_per_s", 0.5)) * 1000),
                      "action": action}
        if p.forecast["window_ms"] < 500:
            raise ManifestError("forecast.window_ms must be >= 500")
    return p


def _plan_rollout(r: dict, p: Plan) -> dict[str, Any]:
    if not r:
        return {}
    names = {w.name for w in p.workloads}
    sp = r.get("safe_point", "")
    if sp and sp not in names:
        raise ManifestError(f"rollout.safe_point {sp!r} is not a workload")
    core = r.get("shadow_core")
    mask = 0
    if core is not None:
        core = int(core)
        if not 0 <= core < p.cpus:
            raise ManifestError(f"rollout.shadow_core {core} outside 0..{p.cpus - 1}")
        if core in p.reserved:
            raise ManifestError(f"rollout.shadow_core {core} is reserved for safety workloads")
        mask = 1 << core
        if any(w.runmask == mask for w in p.workloads):
            p.warnings.append(f"rollout.shadow_core {core} is shared with an active workload; "
                              f"shadow timing will include that interference")
    rate = float(r.get("max_miss_rate", 0.02))
    if not 0 <= rate <= 1:
        raise ManifestError("rollout.max_miss_rate must be between 0 and 1")
    out = {
        "shadow_cycles": int(r.get("shadow_cycles", 150)),
        "max_miss_rate": rate,
        "watch_cycles": int(r.get("watch_cycles", 300)),
        "safe_point": sp,
        "shadow_runmask": mask,
        "shadow_prio": int(r.get("shadow_priority", 15)),
        "idle_timeout_ms": int(r.get("idle_timeout_ms", 15000)),
    }
    if "p99_budget_ms" in r:
        out["p99_budget_us"] = int(float(r["p99_budget_ms"]) * 1000)
    if out["shadow_prio"] >= min((w.priority for w in p.workloads), default=99):
        p.warnings.append("rollout.shadow_priority is not below every active workload")
    return out


def _assign_priorities(p: Plan) -> None:
    for crit, (lo, hi) in CRIT_BANDS.items():
        band = [w for w in p.workloads if w.criticality == crit and w.priority is None]
        band.sort(key=lambda w: (w.period_ms, w.name))      # rate monotonic
        if len(band) > hi - lo + 1:
            raise ManifestError(f"too many {crit} workloads for priority band {lo}-{hi}")
        for i, w in enumerate(band):
            w.priority = hi - i
    for w in p.workloads:
        if w.priority >= p.supervisor_prio:
            p.warnings.append(f"{w.name}: priority {w.priority} >= supervisor "
                              f"{p.supervisor_prio}; supervisor may be starved")


def _assign_runmasks(p: Plan) -> None:
    all_mask = (1 << p.cpus) - 1
    res_mask = sum(1 << c for c in p.reserved)
    rest = all_mask & ~res_mask
    has_safety = any(w.criticality == "safety" for w in p.workloads)
    if has_safety and not res_mask:
        p.warnings.append("no cores reserved for safety workloads: isolation relies on "
                          "priority alone")
    if not rest:
        p.warnings.append("all cores reserved: non-safety workloads share safety cores")
        rest = all_mask
    # QNX 8.0 binds threads to scheduler clusters: by default each single CPU
    # and the set of all CPUs. Arbitrary multi-CPU runmasks (e.g. 0xE) are
    # rejected with EINVAL, so every workload is pinned to ONE core, assigned
    # round-robin within its allowed set. Isolation is preserved: non-safety
    # work never lands on a reserved core.
    def cores(mask: int) -> list[int]:
        return [c for c in range(p.cpus) if mask >> c & 1]
    pools = {"safety": cores(res_mask or all_mask), "other": cores(rest)}
    nxt = {"safety": 0, "other": 0}
    for w in p.workloads:
        pool = "safety" if w.criticality == "safety" else "other"
        c = pools[pool][nxt[pool] % len(pools[pool])]
        nxt[pool] += 1
        w.runmask = 1 << c


def rm_bound(n: int) -> float:
    return n * (2 ** (1 / n) - 1) if n else 1.0


def _check_schedulability(p: Plan) -> None:
    groups: dict[int, list[Workload]] = {}
    for w in p.workloads:
        groups.setdefault(w.runmask, []).append(w)
    for mask, ws in groups.items():
        missing = [w.name for w in ws if w.wcet_ms is None]
        if missing:
            p.warnings.append(f"no wcet_ms for {', '.join(missing)}: schedulability unchecked")
        n_cores = bin(mask).count("1")
        u = sum(w.utilization for w in ws)
        # Partitioned approximation: compare per-core load to the RM bound.
        bound = rm_bound(len(ws))
        if u / n_cores > bound:
            p.warnings.append(
                f"cores {mask:#x}: utilization {u:.2f} over {n_cores} core(s) exceeds RM bound "
                f"{bound:.2f}; deadlines may be missed under worst case")
        for w in ws:
            if w.wcet_ms is not None and w.wcet_ms > w.deadline_ms:
                p.warnings.append(f"{w.name}: wcet {w.wcet_ms} ms > deadline {w.deadline_ms} ms")


# --------------------------------------------------------------- emitters --

def emit_conf(p: Plan) -> str:
    lines = [
        f"# Generated by sentinelc for {p.robot}. Do not edit; edit the manifest.",
        f"supervisor_prio {p.supervisor_prio}",
        f"tick_us {int(p.tick_ms * 1000)}",
        f"recover_ms {p.recover_ms}",
        f"clock_period_us {p.clock_period_us}",
        f"log {p.log_path}",
    ]
    for w in p.workloads:
        parts = [
            "workload",
            f"name={w.name}",
            f"crit={w.criticality}",
            f"prio={w.priority}",
            f"runmask={w.runmask:#x}",
            f"period_us={round(w.period_ms * 1000)}",
            f"deadline_us={round(w.deadline_ms * 1000)}",
            f"cmd={w.cmd}",
            f"on_failure={w.on_failure}",
            f"max_restarts={w.max_restarts}",
            f"miss_window={w.miss_window}",
            f"miss_threshold={w.miss_threshold}",
        ]
        if w.version:
            parts.append(f"version={w.version}")
        if w.args:
            parts.append("args=" + ",".join(w.args))
        lines.append(" ".join(parts))
    for w in p.workloads:
        for vid, args in w.versions.items():
            line = f"version workload={w.name} id={vid}" + (" args=" + ",".join(args) if args else "")
            if vid in w.models:
                tgt, digest = w.models[vid]
                line += f" model={tgt} sha256={digest}"
            lines.append(line)
    if p.forecast:
        lines.append("forecast " + " ".join(f"{k}={v}" for k, v in p.forecast.items()))
    if p.rollout:
        r = p.rollout
        parts = ["rollout"] + [f"{k}={v:#x}" if k == "shadow_runmask" else f"{k}={v}"
                               for k, v in r.items() if v != ""]
        lines.append(" ".join(parts))
    return "\n".join(lines) + "\n"


def emit_aps(p: Plan) -> str:
    """Experimental: adaptive-partitioning setup. Verify APS exists in SDP 8.0."""
    out = ["#!/bin/sh",
           "# EXPERIMENTAL: adaptive partitioning setup generated by sentinelc.",
           "# TODO(day 1): confirm the 'aps' utility and SchedCtl(SCHED_APS_*) are",
           "# available in QNX SDP 8.0 before relying on this backend."]
    by_crit: dict[str, float] = {}
    for w in p.workloads:
        by_crit[w.criticality] = by_crit.get(w.criticality, 0.0) + w.utilization
    for crit, u in by_crit.items():
        budget = max(5, min(90, math.ceil(u * 150 / p.cpus)))   # 1.5x headroom
        out.append(f"aps create -b {budget} {crit}")
    return "\n".join(out) + "\n"


def summary(p: Plan) -> str:
    rows = [f"SentinelRT plan for {p.robot}: {p.cpus} cores, reserved {p.reserved}, "
            f"backend={p.backend}",
            f"{'workload':<16}{'crit':<13}{'prio':>5}{'runmask':>9}{'period':>9}"
            f"{'deadline':>10}{'U':>7}"]
    for w in p.workloads:
        rows.append(f"{w.name:<16}{w.criticality:<13}{w.priority:>5}{w.runmask:>#9x}"
                    f"{w.period_ms:>8.2f}m{w.deadline_ms:>9.2f}m{w.utilization:>7.2f}")
    for msg in p.warnings:
        rows.append(f"warning: {msg}")
    return "\n".join(rows)
