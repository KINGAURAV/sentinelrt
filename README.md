# SentinelRT

[![host-tools](https://github.com/KINGAURAV/sentinelrt/actions/workflows/host.yml/badge.svg)](https://github.com/KINGAURAV/sentinelrt/actions/workflows/host.yml)

**AI proposes. Real time decides.**
A QNX 8.0 runtime supervisor that keeps the safety-critical tasks of an AI-powered robot on schedule while the AI misbehaves, and explains every incident afterwards.
Built by the team behind **[EdgeOS](https://edge-os.tech)**, our startup that delivers AI models to robot fleets.

> Category: **Robotics & Medical** · Also targeting: **Best use of QNX-specific Technologies**, **Best Codelab**

---

![SentinelRT Mission Control, served by the QNX robot: the AI policy proposes 3 m/s with a person 0.98 m ahead; the safety gate allows 0](docs/img/console-gate.png)

## The problem
Robots now run AI perception next to hard-deadline control loops. On a general-purpose OS, an inference spike, a crashed model process, or a noisy neighbour can delay the control loop. A robot that misses its 10 ms obstacle-avoidance deadline is a safety incident. Teams usually find out from a vague field report, with no timeline of what happened.

## What SentinelRT does
1. **Declare timing, don't hand-tune it.** You write a manifest (criticality, period, deadline, WCET, failure policy). `sentinelc` compiles it into QNX scheduling configuration: SCHED_FIFO priority bands (rate-monotonic within a band), CPU runmasks that reserve cores for safety tasks, and a supervisor config. It also runs a schedulability check that catches an overcommitted design before it runs.
2. **Supervise at runtime.** `sentinel-supervisor` launches every workload and receives a heartbeat per cycle over **QNX message passing**. It checks each response time against its deadline, detects stalls with a **timer pulse** watchdog, and restarts crashed processes with backoff. It computes a system mode: `NOMINAL → DEGRADED → SAFE`.
3. **Degrade gracefully, within one cycle.** The mode travels back in every heartbeat **reply**, so the control loop switches from the AI path to a conservative fallback controller on its very next cycle. It also never acts on stale AI output: detections are timestamped and published through a seqlock in shared memory.
4. **Explain every incident (Deadline Doctor).** The supervisor writes an event log and emits user events into the **QNX kernel trace**. On the host, `deadline_doctor` turns these into a report: trigger, detection latency, how the misbehaving workload degraded, restarts, recovery, and the headline verdict *"SAFETY HELD: control_loop met all 923 deadlines during the incident"*. If the verdict is a violation, kernel-trace attribution shows which process held the CPU.
5. **Gate timing in CI.** `deadline_doctor ci` compares a run against the `budget:` blocks in the manifest and fails the build on a timing regression.
6. **Roll out new AI models safely, on the robot.** A new model version runs in **shadow** on a spare core: it does the real work but publishes nothing, and every cycle is timed against the budgets. It is **promoted only at a safe point**, when the control loop reports it is not mid-task, inside the reply to the candidate's own heartbeat. It is then **watched**: deadline misses, a stall or a crash **roll it back automatically**. A bad model is rejected without the robot ever acting on it.
7. **AI-action safety gate.** The AI policy only *proposes* velocities; `safety_gate`, a small safety-critical QNX process, **owns the motors**. Every 10 ms it enforces a speed limit, braking distance to the nearest obstacle, **human-proximity zones** (slow under 2 m, stop under 1 m, cf. ISO/TS 15066), an acceleration limit and a **dead-man stop** when proposals stop arriving. It uses its own safety sensor, not the AI perception it protects against.
8. **Deadline forecasting.** The supervisor fits a trend to each workload's response times and predicts the time to a deadline breach. Gradual slowdowns (throttling, memory growth, drift) trigger **degradation before the first miss**.
9. **Model integrity before loading.** `sentinelc` pins each model version's SHA-256 at build time. The supervisor re-hashes the file on the robot before a candidate may start; a tampered model is refused and nothing runs.
10. **Mission Control, a web console served by the robot.** `sentinel-http` serves a self-contained live console from QNX (no internet needed). It shows a top-down view of the robot, obstacles and people with their safety zones; the gate's proposed vs allowed speed; live response-time charts per task; rollout and forecast state; and an event feed. Its buttons inject every demo fault and request model rollouts, so the whole demo can be driven from a browser.
11. **A fleet-agent interface over QNX file I/O and HTTP.** The `/dev/sentinel` resource manager serves live JSON health (`cat /dev/sentinel/status`) and accepts commands (`echo "swap perception v2" > /dev/sentinel/ctl`). `sentinel-http` exposes the same thing as the robot's local HTTP API (`GET /status`, `POST /swap?workload=&version=`) from a separate low-priority process. `deadline_doctor wave` turns the logs of a rollout wave into **GO / NO-GO** for the next wave, with an allowance for failed robots, JSON output and an exit code for CI/CD.

## Demo (what the video shows)
| t | Injected fault | What happens |
|---|---|---|
| 0 s | none | Robot drives on the AI path, control loop at ~1.5 ms of its 10 ms budget |
| 10 s | `inject.sh overload`: inference ×20 | Perception misses deadlines → **DEGRADED** → control switches to fallback within one cycle; control timing unchanged |
| 22 s | `inject.sh crash`: perception aborts | Supervisor restarts it in 200 ms → recovers to **NOMINAL** after hysteresis |
| 30 s | `inject.sh hog-isolated`: 4 threads at prio 57, kept off core 0 | Perception is starved, but the control loop is untouched because of core isolation |
| 45 s | `inject.sh hog-unisolated`: same hog, all cores | Control loop starves → **SAFE** stop. Deadline Doctor names `cpu_hog` as the culprit |

The last two rows are the same QNX image with isolation on and off. That comparison is the answer to "why QNX?"

## Where QNX is used (for reviewers)
| QNX feature | Where |
|---|---|
| Message passing `MsgSend` / `MsgReceive` / `MsgReply` / `MsgError` | `target/common/sentinel.c` (`sentinel_heartbeat`), `target/supervisor/supervisor.c` (`main` loop) |
| Name service `name_attach` / `name_open`, `_IO_CONNECT` handling | `supervisor.c` `main`, `sentinel.c` `sentinel_init` |
| Pulses: `SIGEV_PULSE_INIT`, `MsgSendPulse`, `_PULSE_CODE_DISCONNECT` | timer watchdog and reaper → main loop in `supervisor.c`; periodic release in `sentinel.c` |
| Channels / side-channel connections `ChannelCreate`, `ConnectAttach(_NTO_SIDE_CHANNEL)` | `sentinel_init`, supervisor `main` |
| CPU isolation `ThreadCtl(_NTO_TCTL_RUNMASK)` | `sentinel_apply_sched` in `sentinel.c` |
| Real-time scheduling `SCHED_FIFO` priorities | `sentinel_apply_sched`; bands assigned in `host/sentinelc/compiler.py` |
| Precise timers `timer_settime(TIMER_ABSTIME \| TIMER_PRECISE)` | `sentinel_init` |
| Signal handling via `sigwait` thread → pulse; `posix_spawnattr_setsigmask` | `supervisor.c` `signal_thread`, `spawn_workload` |
| Starvation-safe periodic release: clock-derived slot, stale pulses dropped | `sentinel_wait_period` |
| Kernel tracing `trace_logf`, `tracelogger`, `traceprinter` | `sentinel_trace`; `target/scripts/run_demo.sh`; `host/deadline_doctor/kernel.py` |
| QNX toolchain `qcc -Vgcc_nto<arch>` | `target/Makefile` |
| **Resource manager** `resmgr_attach`, `dispatch_*`, `iofunc_*` (`/dev/sentinel/status`, `/ctl`) | `target/supervisor/devctl.c` |
| io-sock BSD sockets (`-lsocket`) for the local HTTP API | `target/tools/sentinel_http.c` |
| Safety gate: policy → gate proposals over `MsgSend`; gate server thread + 100 Hz periodic thread, both pinned to the safety core | `target/workloads/safety_gate.c` |
| Workload → supervisor app events (`SENTINEL_MSG_EVENT`) | `sentinel_event` in `target/common/sentinel.c` |
| Promotion carried in a `MsgReply` (new identity, priority, core) | `rollout.c` `promote`, `sentinel_heartbeat` |
| QEMU image + launcher `mkqnximage`, KVM | `tools/qnx-vm.sh`, `tools/deploy.sh` |

## Repository layout
```
manifest/warehouse-bot.yaml    example manifest
target/                        runs on QNX 8.0 (C, built with qcc)
  common/                      libsentinel + protocol + shared-memory world
  supervisor/                  supervisor.c (core), rollout.c (on-robot rollouts), devctl.c (/dev/sentinel)
  workloads/                   safety_gate (owns motors), control_loop (AI policy), perception (AI stand-in), cpu_hog
  scripts/                     run_demo.sh, inject.sh
host/                          runs on your laptop (Python 3.10+)
  sentinelc/                   manifest → QNX config compiler
  deadline_doctor/             analyzer, HTML report, CI gate, live dashboard, rollouts, fleet wave check
  tests/
docs/                          CODELAB.md, QNX8_FINDINGS.md, SUBMISSION.md, VIDEO.md
```

## Build and run
**Tested configuration:** QNX SDP 8.0 (QNX 8.0.0, kernel 2.8.0), target **QEMU x86_64 with KVM, 4 vCPUs, 2 GB**, image built with `mkqnximage`, toolchain `qcc` 12.2.0 (`gcc_ntox86_64`). Host: Ubuntu 22.04 (WSL2), Python 3.10+. The whole path below was re-run from a fresh clone on Dec 3, 2026.

**aarch64le:** `make ARCH=aarch64le` builds, and `ARCH=aarch64le tools/deploy.sh` runs it on the QNX 8.0 `virt` image for aarch64le (`QNX_VM_PORT=2241 tools/qnx-vm.sh start ~/images/aarch64`).

### Scripted demo
```sh
# 1. Host tools
cd host && python3 -m venv ../.venv && ../.venv/bin/pip install -e '.[dev]'
../.venv/bin/python -m sentinelc ../manifest/warehouse-bot.yaml -o ../build

# 2. QNX target: build a QEMU image once, then boot it (KVM if available)
source ~/qnx800/qnxsdp-env.sh
[ -f ~/.ssh/id_ed25519 ] || ssh-keygen -q -t ed25519 -N '' -f ~/.ssh/id_ed25519
mkdir -p ~/images/x86 && (cd ~/images/x86 && mkqnximage --type=qemu --arch=x86_64 --cpu=4 --ram=2G --data-size=512 \
    --ssh-ident=$HOME/.ssh/id_ed25519.pub --build)
cd .. && tools/qnx-vm.sh start          # user-mode networking, ssh on localhost:2240

# 3. Build + deploy + run the scripted demo
tools/deploy.sh
tools/qnx-vm.sh ssh 'cd /tmp/sentinel && on -p 59 ./scenario.sh'     # or: ./scenario.sh nominal

# 4. Analyze
tools/qnx-vm.sh ssh 'cat /tmp/sentinel/events.jsonl' > logs/run.jsonl
.venv/bin/python -m deadline_doctor report logs/run.jsonl --manifest manifest/warehouse-bot.yaml -o report.html
```

### Mission Control
```sh
tools/deploy.sh
tools/qnx-vm.sh ssh /tmp/sentinel/console.sh      # robot runs until stopped
# open http://localhost:8081/ on the host (QEMU forwards the robot's port 8081)
```
![Rollout in progress: the v2 candidate runs in shadow on core 3 while v1 drives; the rollout waits for the robot to be idle](docs/img/console-rollout.png)

## Measured results (real QNX 8.0 runs, `logs/`)
| Run | control_loop (10 ms deadline) | perception (33 ms deadline) |
|---|---|---|
| Nominal, 20 s | 2,061 cycles, **0 misses**, p99 2.58 ms | 618 cycles, 0 misses, p99 13.2 ms |
| Full fault injection, 62 s | 5,278 cycles, **0 misses**, p99 1.75 ms | 24 misses (injected) |

In the full run the supervisor caught all four faults: overload (DEGRADED in 100 ms), crash (restart in 200 ms), isolated hog (perception starved, **control untouched**) and unisolated hog (control starved → **SAFE** in 30 ms → recovered). Kernel-trace attribution for core 0 during the unisolated hog: `cpu_hog` 99.2%.

### On-robot model rollouts (real QNX 8.0 run, `logs/rollout.jsonl`)
| Request | On the robot | Outcome |
|---|---|---|
| perception v1 → **v2** (faster) | shadow p99 10.1 ms, 0/150 misses; waited 6.4 s for the robot to stop; promoted 19 ms later; 300 healthy cycles | ✅ committed |
| v2 → **v3** (too slow) | shadow p99 **63.2 ms** vs 33.3 ms budget, 150/150 misses | ❌ rejected in shadow; never drove the robot |
| v2 → **v4** (regresses in production, simulated) | shadow p99 12.0 ms (pass); after promotion it missed 3 of 153 deadlines | ↩️ rolled back to v2 5.2 s after promotion |
| v2 → **v5** (model file tampered on the robot) | SHA-256 mismatch against the digest pinned at build time | ❌ refused before anything ran |

The control loop missed **0 deadlines across all rollouts**. The wave check says **GO for v2, NO-GO for v3, v4 and v5**. During the run, the robot's HTTP API answered `GET /status` with the live shadow state and rejected malformed input with a 400. v4 shows why the watch window exists: shadow testing alone would have passed it.

### AI-action safety gate (real run, `logs/gate.jsonl`)
| Situation | Gate response |
|---|---|
| Policy hallucinates 3 m/s for 5 s | capped at **1.50 m/s** |
| Person steps in 1.8 m ahead (robot at 1.47 m/s) | braked; **closest approach 0.99 m** (stop zone 1.0 m) |
| Hallucination **and** a person 1.5 m ahead | **held at 0 m/s** |
| Policy freezes (SIGSTOP) | **dead-man stop** from 0.69 m/s in the same tick the supervisor saw the stall |

**0 collisions.** The gate itself: 2,957 cycles, 0 misses, p99 1.33 ms. In the fault-injection run, the gate also caught the hand-written **fallback controller** creeping toward an obstacle on an over-optimistic dead-reckoned estimate while perception was down. The one case software can't cover is a starved gate (the deliberately unisolated hog): a real motor controller would keep the last command, which is what a hardware watchdog / e-stop is for, and why the gate's core stays isolated.

### Deadline forecasting (real run, `logs/forecast.jsonl`)
A gradual "thermal" slowdown (+2.8 ms/s) in perception: the supervisor **predicted the deadline breach 3.0 s ahead** and degraded immediately. The first actual miss came 2.7 s later, 0.22 s from the predicted time. The control loop missed nothing.

### Why QNX: the same interference, measured on QNX vs Linux
A CPU-busy "robot software" process on the **same core** as a periodic AI task (details and scripts in `research/`):

| OS | Busy process | AI task p99 change | Deadline misses |
|---|---|---|---|
| **QNX 8.0** (SentinelRT) | low priority | **+0.6%** | **0** |
| Linux (Jetson Nano, bare metal) | normal priority | +14% | 0 |
| Linux (Jetson Nano, bare metal) | lowest priority (`nice 19`) | **+28% to +73%** (two runs) | **0 to 4** |
| Linux (Jetson Nano, bare metal) | normal priority, task on **`SCHED_FIFO`** (root) | none (p99 12.2 ms) | 0 |

**What this shows, honestly:** Linux's default scheduler lets background work into the task's tail even at the lowest priority, but Linux configured with `SCHED_FIFO` protects the task as well as QNX does in this test. QNX's advantage is not that Linux can't; it is that strict priority scheduling is QNX's **default, system-wide model** (resource managers and drivers run at their client's priority), it is **safety-certified**, and isolation doesn't depend on every process on the box being configured correctly. This single-task test doesn't exercise those.

On real Linux devices running multiple models, we also measured application tail latency at **2-3.7x the single-model benchmark** (Jetson Nano TensorRT detector: 79 ms benchmark, 154 ms p99; Pi 4: 505 ms alone, 1,845 ms co-located and thermally throttled). That gap is what SentinelRT on QNX is built to close.

### QNX 8.0 behaviour we found (and designed around)
- **Runmasks must be a single CPU or all CPUs.** QNX 8.0 binds threads to scheduler clusters, so `0xE` is rejected. `sentinelc` pins every workload to one core.
- **`ClockPeriod()` is not supported**, so libsentinel uses `TIMER_PRECISE` timers.
- **Adaptive partitioning is not in the default image**, so isolation uses CPU pinning plus priority bands.
- **Periodic wake-up delay is constant within a run but varies between runs** (0.9–1.9 ms p50, with ~0.2 ms spread), which points to timer phase relative to the kernel tick. Execution time is unaffected (1.00 ms). This is an open question.


**No QNX target yet?** `python -m deadline_doctor simulate --scenario unisolated -o sim.jsonl` generates a synthetic run, so you can try the analyzer and report.

## From the team behind EdgeOS
SentinelRT comes from the team building **[EdgeOS](https://edge-os.tech)**, our startup. EdgeOS delivers AI models to robot fleets running on edge hardware such as NVIDIA Jetson and Raspberry Pi. Models are signed with the customer's key and checked on the robot before they load. A few canary robots run a new version in shadow first, then it rolls out in staged waves. Updates wait until a robot is idle, and crashes, latency, error rates and missed control deadlines are watched on every robot, with automatic rollback.

EdgeOS decides **which** robots get a model version, and **when**. SentinelRT is the on-robot, hard-real-time half for robots that run QNX: it decides, on each robot and on real-time evidence, **whether** that version may drive it (shadow, safe point, promote, watch, rollback), while the robot's safety loop keeps every deadline.

**How we plan to integrate them:**
1. **EdgeOS drives SentinelRT on QNX robots.** The EdgeOS robot agent requests swaps, rollbacks and aborts through `/dev/sentinel` (or `sentinel-http`) and reads live status from it.
2. **Real-time evidence goes back to the fleet.** Each robot's shadow verdict, safe-point wait and watch-window result are reported to EdgeOS, so the fleet console shows why a version was accepted or rejected on each robot.
3. **Waves are gated on that evidence.** `deadline_doctor wave` becomes the GO / NO-GO step between EdgeOS rollout waves.
4. **Timing travels with the model.** A version's timing budgets (the manifest's `budget:` blocks) ship with it, so every robot checks the same contract.
5. **AI models on QNX.** EdgeOS runs models with ONNX Runtime, and bringing it to QNX robots has already started: we found and fixed a wrong-results bug in ONNX Runtime's QNX x86_64 build ([qnx-ports/build-files#372](https://github.com/qnx-ports/build-files/pull/372)).

The manifest, analyzer and rollout logic don't depend on the OS; QNX is the backend that **guarantees** the timing.

## Codelab
Step-by-step tutorial using real QNX 8.0 output: [docs/CODELAB.md](docs/CODELAB.md).

## Scope
SentinelRT is a runtime safety layer and development tool, not a certified safety system.

## License
MIT. See [LICENSE](LICENSE).
