# Devpost submission draft (QNX Global Hackathon)

**Category:** Robotics & Medical
**Repository:** https://github.com/KINGAURAV/sentinelrt (make it **public** before submitting; MIT license is in the root)
**Codelab URL (Best Codelab field):** https://github.com/KINGAURAV/sentinelrt/blob/main/docs/CODELAB.md
**Video:** *(YouTube link, public, under 3 min)*

---

## Tagline
AI proposes. Real time decides. A QNX 8.0 supervisor that keeps a robot's safety loop on deadline while its AI misbehaves, and proves why afterwards.

## Inspiration
Robots now run AI perception next to hard-deadline control loops on the same chip. When inference spikes, a model process crashes, or a noisy neighbour hogs the CPU, a general-purpose OS can let the 10 ms obstacle-avoidance loop slip. When that happens in the field, teams get a vague bug report and no timeline. We wanted the opposite: **timing declared up front, enforced at runtime, and explained after every incident.**

We are the team behind **EdgeOS** (edge-os.tech), our startup that delivers AI models to robot fleets. Getting models onto robots safely is our day job; SentinelRT is what we think the robot itself needs once those models arrive on a hard-real-time OS.

## What it does
- **Declare timing, don't hand-tune it.** A YAML manifest lists each workload's criticality, period, deadline, WCET and failure policy. `sentinelc` compiles it into QNX scheduling (SCHED_FIFO priority bands, rate-monotonic within each band), single-core CPU pinning that reserves cores for safety tasks, a supervisor config and a schedulability check.
- **Supervise at runtime.** `sentinel-supervisor` launches the workloads and receives a heartbeat every cycle over **QNX message passing**. It checks deadlines, detects stalls with a **timer-pulse** watchdog, restarts crashed processes with backoff, and computes the system mode, NOMINAL → DEGRADED → SAFE.
- **Degrade within one cycle.** The mode travels back in each heartbeat's **reply**, so the control loop switches from its AI path to a conservative fallback on its very next cycle. Stale AI output is never acted on: detections are timestamped and published through a seqlock in shared memory.
- **Explain every incident.** Deadline Doctor turns the supervisor log plus a **tracelogger** kernel trace into a report for each incident: trigger, detection latency, recovery, whether safety held, and **who held the CPU**. From the trace alone it tells overrun ("perception itself held the core") apart from starvation ("cpu_hog held control_loop's core").
- **Roll out new AI models safely, on the robot.** A candidate version runs in **shadow** on a spare core: real work, no output used, every cycle timed. It is promoted **only at a safe point**, when the control loop is not mid-task, through the reply to its own heartbeat. It is then watched, and rolled back automatically if deadlines slip. A model that would blow the deadline is rejected before the robot ever acts on it.
- **AI-action safety gate:** the AI policy only proposes velocities. A small safety-critical QNX process owns the motors and enforces speed, braking distance, **human-proximity zones** and a **dead-man stop**. Results: a hallucinating policy (3 m/s) was capped at 1.5 m/s; the robot stopped 0.99 m from a person; a frozen policy triggered a controlled stop; **0 collisions**.
- **Deadline forecasting:** trend analysis predicts deadline breaches. A gradual slowdown was **predicted 3.0 s ahead** and the robot degraded **2.7 s before the first miss** (prediction error 0.22 s).
- **Model integrity:** each version's SHA-256 is pinned at build time and checked on the robot before the model may start. A tampered file is refused.
- **Fleet-agent interface:** a QNX **resource manager** at `/dev/sentinel` serves live JSON health and accepts `swap` / `rollback` commands. `sentinel-http` exposes it as the robot's local HTTP API. `deadline_doctor wave` turns a rollout wave's logs into GO / NO-GO for the next wave.
- **Mission Control:** a live web console **served by the QNX robot itself**. It shows a top-down view of the robot, obstacles and people with their safety zones; the gate's proposed vs allowed speed; per-task timing charts; rollout and forecast panels; and an event feed. Buttons inject every fault and request rollouts, so the entire demo is driven from a browser. Screenshots are in `docs/img/`.
- **Watch it live and gate it in CI.** A terminal dashboard streams the target's events, and a CI check fails the build when a timing budget in the manifest is exceeded.

## Measured results (real QNX 8.0.0, QEMU x86_64 + KVM, 4 vCPUs)
| Run | control_loop (10 ms deadline) | perception (33 ms) |
|---|---|---|
| Nominal, 20 s | 2,061 cycles, **0 misses**, p99 2.58 ms | 0 misses, p99 13.2 ms |
| Fault injection, 62 s | 5,278 cycles, **0 misses**, p99 1.75 ms | 24 misses (injected) |

The fault run injects an inference overload (DEGRADED in 100 ms), a crash (restart in 200 ms), a priority-57 CPU hog kept off the safety core (control untouched), and the same hog on all cores (control starved → **SAFE in 30 ms** → recovered). That's the same QNX image with and without isolation. Kernel-trace attribution for core 0 during the unisolated hog: **cpu_hog 99.2%**.

### On-robot rollouts (real run, `logs/rollout.jsonl`)
| Request | Outcome |
|---|---|
| v1 → v2 (faster) | shadow pass (p99 10.1 ms), waited 6.4 s for a safe point, promoted, **committed** |
| v2 → v3 (too slow) | shadow p99 63.2 ms vs 33.3 ms budget: **rejected**, never drove the robot |
| v2 → v4 (production-only regression, simulated) | shadow pass, promoted, then missed 3 of 153 deadlines live: **rolled back** in 5.2 s |
| v2 → v5 (model file tampered on the robot) | SHA-256 mismatch: **refused**, nothing ran |

The control loop missed **0 deadlines** across all rollouts.

### Why QNX, measured
We measured the problem on real Linux edge devices first. On a Jetson Nano and a Raspberry Pi 4 running multiple AI models, application tail latency was **2-3.7x the single-model benchmark** (Jetson detector: 79 ms benchmark, 154 ms p99; Pi 4: 505 ms alone, 1,845 ms co-located after thermal throttling).

Then the same interference, a CPU-busy process on the AI task's own core:
- **QNX 8.0: p99 +0.6%, 0 misses.**
- Linux on the Jetson, default scheduler: **+28% to +73% p99 (two runs), up to 4 misses**, even with the busy process at `nice 19`.
- Linux on the Jetson with the task on `SCHED_FIFO` (root): **no degradation**, 0 misses.

So configured Linux can protect a task too. QNX's edge is that this priority model is its **default, system-wide** behaviour (drivers and resource managers run at their client's priority), it is **safety-certified**, and isolation doesn't depend on every process being configured correctly. Scripts and data are in `research/`.

## How we built it (where QNX is used)
| QNX feature | File / function |
|---|---|
| `MsgSend` / `MsgReceive` / `MsgReply`, `name_attach` / `name_open` | `target/common/sentinel.c` `sentinel_heartbeat`; `target/supervisor/supervisor.c` `main` |
| Pulses: `SIGEV_PULSE_INIT`, `MsgSendPulse`, `_PULSE_CODE_DISCONNECT` | timer watchdog, reaper and signal threads → main loop (`supervisor.c`) |
| `timer_create` + `timer_settime(TIMER_ABSTIME \| TIMER_PRECISE)` | `sentinel_init` |
| `ThreadCtl(_NTO_TCTL_RUNMASK)`, `SCHED_FIFO` | `sentinel_apply_sched`; bands and pinning in `host/sentinelc/compiler.py` |
| `posix_spawnattr_setsigmask`, `sigwait` → pulse | `supervisor.c` |
| `trace_logf` user events, `tracelogger`, `traceprinter` | `sentinel_trace`; `target/scripts/scenario.sh`; `host/deadline_doctor/kernel.py` |
| Resource manager (`resmgr_attach`, `dispatch_*`, `iofunc_*`) at `/dev/sentinel` | `target/supervisor/devctl.c` |
| Promotion in a `MsgReply`: new identity, priority and core adopted mid-flight | `target/supervisor/rollout.c` `promote`; `sentinel_heartbeat` |
| `mkqnximage`, `qcc` (x86_64 and aarch64le) | `tools/qnx-vm.sh`, `target/Makefile` |

## Challenges we ran into (QNX 8.0 specifics)
- **CPU affinity is cluster-based.** `ThreadCtl(_NTO_TCTL_RUNMASK)` accepts single-CPU or all-CPU masks but rejects subsets like `0xE` with EINVAL. We redesigned isolation to pin each workload to one core.
- **`ClockPeriod()` is unsupported on 8.0,** so we moved to per-timer `TIMER_PRECISE`.
- **A starvation bug we only saw on a real QNX target.** After 10 s of starvation, queued timer pulses pushed our cycle counter one slot ahead of real time. Every later cycle then logged as a miss, and the robot never left SAFE. We fixed it by deriving the slot from the clock and discarding stale pulses. The codelab teaches this pattern.
- **Matching kernel traces to application logs:** we did it by emitting a user trace event at the end of every cycle.

## Accomplishments we're proud of
- On real QNX 8.0, a 10 ms safety loop met **every deadline through overload, crash and an isolated CPU hog**, and the system demonstrably failed safe when isolation was removed.
- The incident report names the culprit from the kernel trace, not from guesswork.
- Everything is reproducible: one script boots QNX, one deploys, one runs the scenario. CI gates on a committed real QNX run.

## What we learned
QNX 8.0's scheduler model (clusters, precise timers), the value of synchronous message passing for degradation within one cycle, and that overrun handling is where periodic real-time code silently goes wrong.

## What's next: SentinelRT inside EdgeOS
EdgeOS delivers AI models to robot fleets running on edge hardware such as NVIDIA Jetson and Raspberry Pi. Models are signed with the customer's key and checked on the robot before they load. A few canary robots run a new version in shadow first, then it rolls out in staged waves. Updates wait until a robot is idle, and crashes, latency, error rates and missed control deadlines are watched on every robot, with automatic rollback.

EdgeOS decides **which** robots get a version, and **when**. SentinelRT is the on-robot, hard-real-time half for QNX robots: it decides, with real-time evidence, **whether** the version may drive each robot.

**How we plan to integrate them:**
1. **EdgeOS drives SentinelRT on QNX robots.** The EdgeOS robot agent requests swaps, rollbacks and aborts through `/dev/sentinel` (or `sentinel-http`) and reads live status from it.
2. **Real-time evidence goes back to the fleet.** Each robot's shadow verdict, safe-point wait and watch-window result are reported to EdgeOS, so the fleet console shows why a version was accepted or rejected on each robot.
3. **Waves are gated on that evidence.** `deadline_doctor wave` becomes the GO / NO-GO step between EdgeOS rollout waves.
4. **Timing travels with the model.** A version's timing budgets (the manifest's `budget:` blocks) ship with it, so every robot checks the same contract.
5. **AI models on QNX.** EdgeOS runs models with ONNX Runtime, and bringing it to QNX robots has already started: we found and fixed a wrong-results bug in ONNX Runtime's QNX x86_64 build ([qnx-ports/build-files#372](https://github.com/qnx-ports/build-files/pull/372)).

The manifest, SDK interface, supervisor logic and Deadline Doctor don't depend on the OS, and QNX is the backend that **guarantees** the timing. Next steps:
- a best-effort Linux backend, so teams develop on Linux and ship on QNX with the same manifest
- running on Raspberry Pi 5
- a QNX Hypervisor configuration where QNX runs the safety tasks and a Linux guest runs GPU inference

## Built with
QNX SDP 8.0 · C (qcc / gcc 12.2) · QNX message passing, pulses, timers · tracelogger / traceprinter · mkqnximage · QEMU + KVM · Python (manifest compiler, analyzer, dashboard)

---
### Before you submit
- [ ] Repo **public**, license visible in the About section
- [ ] Video uploaded **public** on YouTube, < 3:00, no copyrighted music
- [ ] Category: Robotics & Medical; codelab URL in the Best Codelab field
- [x] README build/run section re-checked from a fresh clone (Dec 3: build, image, full scenario with kernel trace, nominal CI run; aarch64le functional run)
