"""Self-contained HTML report (inline SVG, no external assets)."""
from __future__ import annotations

import html

from .analyze import GateReport, Incident, Rollout, WorkloadStats
from .events import Run

W, H, PAD_L, PAD_R, PAD_T, PAD_B = 900, 220, 56, 16, 14, 28
MODE_COLOR = {"DEGRADED": "var(--warn-bg)", "SAFE": "var(--bad-bg)"}


def _mode_spans(run: Run) -> list[tuple[int, int, str]]:
    spans, cur_mode, cur_t = [], "NOMINAL", run.t0
    for m in run.modes:
        if m.to != cur_mode:
            if cur_mode != "NOMINAL":
                spans.append((cur_t, m.t, cur_mode))
            cur_mode, cur_t = m.to, m.t
    if cur_mode != "NOMINAL":
        spans.append((cur_t, run.t_end, cur_mode))
    return spans


def _chart(run: Run, name: str, rollouts: list[Rollout] | None = None) -> str:
    hbs = run.hbs.get(name, [])
    if not hbs:
        return "<p class='muted'>No heartbeats recorded.</p>"
    dl = run.config.get(name, {}).get("deadline_us", 0) / 1000
    t0, t1 = run.t0, max(run.t_end, run.t0 + 1)
    pw, ph = W - PAD_L - PAD_R, H - PAD_T - PAD_B

    # Bucket by x pixel, keep the max response per bucket (worst case matters).
    buckets: dict[int, tuple[float, bool]] = {}
    for h in hbs:
        x = int((h.rel - t0) / (t1 - t0) * pw)
        rt = h.response_ns / 1e6
        if x not in buckets or rt > buckets[x][0]:
            buckets[x] = (rt, h.miss)
    ymax = max(max(v[0] for v in buckets.values()), dl * 1.5, 1e-3)
    sy = lambda v: PAD_T + ph - min(v, ymax) / ymax * ph
    sx = lambda t: PAD_L + (t - t0) / (t1 - t0) * pw

    parts = [f"<svg viewBox='0 0 {W} {H}' role='img' aria-label='{html.escape(name)} response time'>"]
    for a, b, mode in _mode_spans(run):
        parts.append(f"<rect x='{sx(a):.1f}' y='{PAD_T}' width='{max(sx(b) - sx(a), 1):.1f}' "
                     f"height='{ph}' fill='{MODE_COLOR[mode]}'><title>{mode}</title></rect>")
    for frac in (0, 0.5, 1):
        v = ymax * frac
        parts.append(f"<line x1='{PAD_L}' x2='{W - PAD_R}' y1='{sy(v):.1f}' y2='{sy(v):.1f}' class='grid'/>"
                     f"<text x='{PAD_L - 6}' y='{sy(v) + 4:.1f}' class='axis' text-anchor='end'>{v:.0f} ms</text>")
    pts = " ".join(f"{PAD_L + x:.1f},{sy(v[0]):.1f}" for x, v in sorted(buckets.items()))
    parts.append(f"<polyline points='{pts}' class='series'/>")
    for x, (v, miss) in buckets.items():
        if miss:
            parts.append(f"<circle cx='{PAD_L + x:.1f}' cy='{sy(v):.1f}' r='2.5' class='miss'/>")
    if dl:
        parts.append(f"<line x1='{PAD_L}' x2='{W - PAD_R}' y1='{sy(dl):.1f}' y2='{sy(dl):.1f}' class='deadline'/>"
                     f"<text x='{W - PAD_R - 4}' y='{sy(dl) - 5:.1f}' class='axis' text-anchor='end'>"
                     f"deadline {dl:.1f} ms</text>")
    for r in rollouts or []:
        if r.workload != name:
            continue
        marks = []
        if r.promote_t:
            marks.append((r.promote_t, f"{r.to} promoted", "promote"))
        if r.end and r.outcome == "rolled back":
            marks.append((r.end, f"rollback to {r.frm}", "rollback"))
        elif r.end and r.outcome == "rejected":
            marks.append((r.end, f"{r.to} rejected in shadow", "reject"))
        for t, label, cls in marks:
            x = sx(t)
            parts.append(f"<line x1='{x:.1f}' x2='{x:.1f}' y1='{PAD_T}' y2='{PAD_T + ph}' class='mark {cls}'/>"
                         f"<text x='{x + 3:.1f}' y='{PAD_T + 11}' class='axis {cls}'>{html.escape(label)}</text>")
    dur = (t1 - t0) / 1e9
    for i in range(6):
        t = t0 + (t1 - t0) * i / 5
        parts.append(f"<text x='{sx(t):.1f}' y='{H - 8}' class='axis' text-anchor='middle'>"
                     f"{dur * i / 5:.0f}s</text>")
    parts.append("</svg>")
    return "".join(parts)


def _rollout_html(run: Run, rollouts: list[Rollout]) -> str:
    if not rollouts:
        return ""
    e = html.escape
    icon = {"committed": "✅", "rejected": "❌", "rolled back": "↩️", "aborted": "⏹", "in progress": "…"}
    rows = "".join(
        f"<tr><td>{e(r.workload)}</td><td>{e(r.frm)} → {e(r.to)}</td><td>+{run.rel_s(r.start):.1f} s</td>"
        f"<td>{icon.get(r.outcome, '')} {e(r.outcome)}</td>"
        f"<td>{(r.shadow.get('p99_us', 0) / 1000):.1f} ms</td>"
        f"<td>{'' if r.safe_point_wait_ms is None else f'{r.safe_point_wait_ms / 1000:.1f} s'}</td></tr>"
        for r in rollouts)
    cards = []
    for r in rollouts:
        items = "".join(f"<li class='{'bad' if 'VIOLATED' in x else 'good' if 'HELD' in x else ''}'>{e(x)}</li>"
                        for x in r.findings)
        cards.append(f"<h4>{icon.get(r.outcome, '')} {e(r.workload)} {e(r.frm)} → {e(r.to)}: {e(r.outcome)}</h4><ul>{items}</ul>")
    return (f"<section class='card'><h3>On-robot model rollouts</h3>"
            f"<p class='muted'>Each candidate ran in shadow on a spare core, was promoted only at a safe point, "
            f"and was watched after promotion.</p><div class='table-wrap'><table>"
            f"<tr><th>workload</th><th>version</th><th>started</th><th>outcome</th><th>shadow p99</th>"
            f"<th>safe-point wait</th></tr>{rows}</table></div>{''.join(cards)}</section>")


def _gate_html(g: GateReport | None) -> str:
    if not g or not g.present:
        return ""
    e = html.escape
    items = "".join(f"<li class='{'good' if x.startswith('NO COLLISIONS') else 'bad' if x.startswith('COLLISIONS') else ''}'>"
                    f"{e(x)}</li>" for x in g.findings)
    return ("<section class='card'><h3>AI action safety gate</h3><p class='muted'>The policy only proposes "
            "velocities; the gate owns the motors and enforces speed, braking distance, human zones and a "
            f"dead-man stop.</p><ul>{items}</ul></section>")


def render(run: Run, stats: list[WorkloadStats], incs: list[Incident], title: str,
           ci_failures: list[str] | None = None, rollouts: list[Rollout] | None = None,
           gate: GateReport | None = None) -> str:
    e = html.escape
    rows = "".join(
        f"<tr><td>{e(s.name)}</td><td>{'shadow' if run.is_shadow(s.name) else e(s.crit)}</td><td>{s.deadline_ms:.1f}</td><td>{s.cycles}</td>"
        f"<td class='{'bad' if s.misses else ''}'>{s.misses}</td><td>{s.rt_p50_ms:.2f}</td>"
        f"<td>{s.rt_p99_ms:.2f}</td><td>{s.rt_max_ms:.2f}</td><td>{s.jitter_p99_ms * 1000:.0f}</td>"
        f"<td>{s.exits}/{s.restarts}/{s.stalls}</td></tr>" for s in stats)

    inc_html = []
    for i, inc in enumerate(incs, 1):
        items = "".join(
            f"<li class='{'bad' if ('VIOLATED' in x or 'STARVATION' in x) else 'good' if ('HELD' in x or 'PROACTIVE' in x) else 'trace' if x.startswith('Kernel trace') else ''}'>{e(x)}</li>"
            for x in inc.findings)
        inc_html.append(
            f"<section class='card'><h3>Incident {i}: {e(inc.peak_mode)} at "
            f"+{run.rel_s(inc.start):.2f} s <span class='muted'>({inc.duration_s(run):.2f} s)</span></h3>"
            f"<ul>{items}</ul></section>")

    charts = "".join(f"<section class='card'><h3>{e(n)}: response time per cycle</h3>{_chart(run, n, rollouts)}</section>"
                     for n in run.hbs if not run.is_shadow(n))
    ci = ""
    if ci_failures is not None:
        ci = ("<section class='card'><h3>CI budget check</h3>" +
              ("<p class='good'>All budgets met.</p>" if not ci_failures else
               "<ul>" + "".join(f"<li class='bad'>{e(x)}</li>" for x in ci_failures) + "</ul>") +
              "</section>")

    return f"""<!doctype html><html lang="en"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1"><title>{e(title)}</title>
<style>
:root{{--bg:#fafaf9;--fg:#1c1917;--muted:#78716c;--card:#fff;--line:#e7e5e4;--accent:#2563eb;
--bad:#b91c1c;--good:#15803d;--warn-bg:rgba(234,179,8,.18);--bad-bg:rgba(220,38,38,.18)}}
@media (prefers-color-scheme:dark){{:root{{--bg:#0c0a09;--fg:#f5f5f4;--muted:#a8a29e;--card:#1c1917;
--line:#292524;--accent:#60a5fa;--bad:#f87171;--good:#4ade80}}}}
body{{margin:0;background:var(--bg);color:var(--fg);font:15px/1.5 system-ui,sans-serif}}
main{{max-width:960px;margin:0 auto;padding:24px 16px}} h1{{font-size:22px;margin:0 0 4px}}
.card{{background:var(--card);border:1px solid var(--line);border-radius:10px;padding:16px;margin:16px 0}}
h3{{margin:0 0 8px;font-size:16px}} .muted{{color:var(--muted);font-weight:400}}
table{{width:100%;border-collapse:collapse;font-variant-numeric:tabular-nums;font-size:14px}}
th,td{{text-align:right;padding:6px 8px;border-bottom:1px solid var(--line)}}
th:first-child,td:first-child,th:nth-child(2),td:nth-child(2){{text-align:left}}
.table-wrap{{overflow-x:auto}} .bad{{color:var(--bad)}} .good{{color:var(--good)}}
svg{{width:100%;height:auto}} .grid{{stroke:var(--line)}} .axis{{fill:var(--muted);font-size:11px}}
.series{{fill:none;stroke:var(--accent);stroke-width:1.4}} .miss{{fill:var(--bad)}}
.deadline{{stroke:var(--bad);stroke-dasharray:5 4}} li{{margin:4px 0}}
li.trace{{font-family:ui-monospace,Menlo,monospace;font-size:13px}}
h4{{margin:14px 0 4px;font-size:15px}} .mark{{stroke-width:1.5;stroke-dasharray:3 3}}
.mark.promote{{stroke:var(--accent)}} .mark.rollback,.mark.reject{{stroke:var(--bad)}}
text.promote{{fill:var(--accent)}} text.rollback,text.reject{{fill:var(--bad)}}
</style></head><body><main>
<h1>{e(title)}</h1><p class="muted">{(run.t_end - run.t0) / 1e9:.1f} s recorded · {len(incs)} incident(s)
{f' · {run.bad_lines} unreadable log line(s)' if run.bad_lines else ''}</p>
{ci}
<section class="card"><h3>Workloads</h3><div class="table-wrap"><table>
<tr><th>workload</th><th>crit</th><th>deadline ms</th><th>cycles</th><th>misses</th><th>p50 ms</th>
<th>p99 ms</th><th>max ms</th><th>p99 jitter µs</th><th>exit/restart/stall</th></tr>{rows}</table></div></section>
{_gate_html(gate)}
{_rollout_html(run, rollouts or [])}
{''.join(inc_html) or "<section class='card'><p class='good'>No incidents.</p></section>"}
{charts}
<p class="muted">Shaded bands: yellow = DEGRADED, red = SAFE. Red dots: deadline misses.</p>
</main></body></html>"""
