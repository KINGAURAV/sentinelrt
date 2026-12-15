# Demo video script (target 2:50, hard limit 3:00)

**Recommended setup:** drive the whole demo from **Mission Control** (`tools/qnx-vm.sh ssh /tmp/sentinel/console.sh`, open `http://localhost:8081/`). Every fault and rollout is a button. Use a terminal only for the closing report shot.

**Before each take:** fresh robot (redeploy + restart the console: NOMINAL, perception v1, all faults off). Chrome full screen at 1920x1080, zoom 100%, bookmarks bar hidden. Run `caffeinate -d` so the Mac doesn't sleep. Record with QuickTime (File > New Screen Recording) or OBS, and do the voice-over live or dub it afterwards.

| Time | Click | Point the cursor at | Voice-over |
|---|---|---|---|
| 0:00–0:15 | nothing | the header, then the verdict strip | "A warehouse robot on QNX 8.0. An AI policy drives it, but it never touches the motors. On the left, what the AI asks for; in yellow, what the motors actually get. This console is served by the robot itself." |
| 0:15–0:30 | **Policy hallucinates** | blue 3.00 against yellow; hazard stripes say OVERRIDE; RULE THAT FIRED | "The policy hallucinates and asks for 3 metres a second. The safety gate, on its own reserved core, caps it to what can still brake in time." |
| 0:30–0:45 | **Person steps in** | floor: red stop zone, robot holds; verdict: MOTORS GET 0.00, PERSON ZONE | "A person steps in. The AI still asks for full speed. The motors get zero, and the robot holds one metre away." |
| 0:45 | turn **Person** and **Hallucinates** off | | (no voice, or "clear the aisle") |
| 0:47–1:05 | **Thermal ramp**, wait ~3 s, turn it off once DEGRADED shows | perception card: AT RISK + forecast line; header turns amber DEGRADED | "Now inference slowly gets slower. SentinelRT forecasts the deadline breach seconds before it happens and switches to the fallback while nothing is late yet." |
| 1:05–1:15 | **Crash AI** | Events: exited, then restarted by supervisor | "The model crashes. The supervisor restarts it in 200 milliseconds." |
| 1:15–1:25 | **CPU hog, isolated** | control_loop card: misses stay 0 | "A rogue process at higher priority than the safety loop. With core isolation, the safety loop doesn't miss a single deadline." |
| 1:25–1:50 | **CPU hog, all cores** (after the isolated hog ends, ~8 s) | the red "No data from the robot for … s" line, then the red SAFE header and the events | "Same QNX image, isolation off. The hog takes every core, even the robot's own web server, which is why this screen freezes. The supervisor still fails safe in 30 milliseconds." |
| 1:50–2:05 | **v3** | rollout track: Shadow; Events: shadow FAIL, REJECTED | "New models roll out on the robot. v3 runs in shadow on a spare core first. It's too slow for the 33 ms budget, so it's rejected before it ever drives." |
| 2:05–2:30 | **v2** | track: Shadow, Safe point, Promote, Watch; v2 turns blue; Events: COMMITTED | "v2 passes in shadow, waits for the robot to be idle, takes over, and is committed after 300 healthy cycles." |
| 2:30–2:45 | switch to the Deadline Doctor report (`logs/scenario_report.html`) | "STARVATION: cpu_hog held safety_gate's core (99.2%)" | "Afterwards, Deadline Doctor reads the QNX kernel trace and explains every incident, down to the process that stole the CPU." |
| 2:45–2:55 | repo + codelab URL card | | "SentinelRT, from the team behind EdgeOS. AI proposes, real time decides." |

**Timing notes from the dry run:** the all-cores hog freezes the page for about 8 s and it catches up after about 11 s. Don't click during the freeze. The v2 safe point arrived after about 1.6 s, and the commit takes about 10 s more. If a take goes wrong, stop and reset rather than continuing from a messy state.

---

### Alternative: terminal-only version

**Setup for recording:** two terminals side by side on the lab PC (or your Mac using `--replay`):
- **Left:** `tools/qnx-vm.sh ssh 'tail -n +1 -f /tmp/sentinel/events.jsonl' | .venv/bin/python -m deadline_doctor live`
- **Right:** `tools/qnx-vm.sh ssh 'cd /tmp/sentinel && on -p 59 ./scenario.sh'` (prints `[scenario +Ns] ...` markers)

If live recording is awkward, run the scenario once, copy `events.jsonl`, and record
`python -m deadline_doctor live --replay logs/scenario.jsonl`. It plays back at real-time pace from real QNX data.
Say so honestly in the voice-over ("replayed from a real QNX run").

| Time | Screen | Voice-over |
|---|---|---|
| 0:00–0:15 | Title card → dashboard, all green, NOMINAL | "This robot runs an AI vision model next to a 10-millisecond safety loop, on QNX 8.0. What happens when the AI misbehaves?" |
| 0:15–0:35 | `manifest/warehouse-bot.yaml` → `sentinelc` table (prio, runmask) | "You declare timing. SentinelRT compiles it into QNX priorities, a reserved core for the safety loop, and a supervisor that talks to every task over QNX message passing." |
| 0:35–1:00 | +10 s overload: perception sparkline goes red, banner DEGRADED | "Inference slows twenty times. Within 100 milliseconds the supervisor degrades, and the robot switches to its fallback controller on the next cycle. The safety loop's timing doesn't move." |
| 1:00–1:15 | +22 s crash → "restarted by supervisor" → NOMINAL | "The model process crashes. It's back in 200 milliseconds." |
| 1:15–1:50 | +30 s isolated hog (control stays green) → +45 s unisolated hog: banner **SAFE**, control STALLED | "Now a rogue process at higher priority than the safety loop. With isolation, the safety core is untouched. Same QNX image, isolation off: the safety loop starves, and the supervisor fails safe in 30 milliseconds." |
| 1:50–2:30 | HTML report: SAFETY HELD ×3, SAFETY VIOLATED, "STARVATION: cpu_hog held safety_gate's core (99.2%)" | "Afterwards, Deadline Doctor reads the QNX kernel trace and explains every incident, telling overrun apart from starvation and naming the process that stole the CPU." |
| 2:30–2:45 | GitHub Actions green "timing budgets met" | "And it guards timing in CI, against a real QNX run." |
| 2:45–2:55 | Repo URL + codelab URL | "SentinelRT, from the team behind EdgeOS. AI proposes, real time decides." |

**Numbers to show on screen** (from `logs/`): control loop 5,278 cycles, 0 misses, p99 1.75 ms; SAFE in 30 ms; restart in 200 ms; cpu_hog 99.2% of core 0.
