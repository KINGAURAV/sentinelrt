# Codelab: Keep a 10 ms control loop on time on QNX 8.0 while the AI misbehaves

**Time:** about 45 minutes · **Level:** intermediate C and Linux · **You need:** QNX SDP 8.0 (free via QNX Everywhere) and a Linux x86_64 host with KVM (native or WSL2)

Robots now run AI perception next to hard-deadline control loops. In this codelab you will:

1. Boot QNX 8.0 in QEMU with 4 CPUs and KVM acceleration
2. Build a **periodic task** that releases on a precise timer pulse and survives overruns correctly
3. Supervise tasks over **QNX message passing**, sending the system mode back in the reply
4. **Isolate** a safety task on its own core, and learn the QNX 8.0 runmask rule that trips people up
5. Inject faults and watch a live dashboard
6. Use **tracelogger** and **traceprinter** to prove *who* stole the CPU

Everything here is from the [SentinelRT](../README.md) repository. The output shown comes from real runs on QNX 8.0.0.

---

## 1. Set up the host (10 min)

Install SDP 8.0 with the QNX Software Center, then load the environment and check the toolchain:

```sh
source ~/qnx800/qnxsdp-env.sh
qcc -V
```
```
cc: targets available in .../host/linux/x86_64/etc/qcc:
	12.2.0,gcc_ntox86_64	(default)
	12.2.0,gcc_ntoaarch64le
	...
```

Install QEMU and check that KVM is available. On WSL2 on Windows 11 it usually is:

```sh
sudo apt install -y qemu-system-x86 qemu-utils git make python3-venv
ls -l /dev/kvm          # crw-rw---- root kvm ...  -> add yourself to the kvm group
```

Clone the code and set up the host tools:

```sh
git clone https://github.com/KINGAURAV/sentinelrt && cd sentinelrt
python3 -m venv .venv && .venv/bin/pip install -e 'host[dev]'
```

## 2. Boot QNX 8.0 in QEMU (5 min)

`mkqnximage` ships with SDP 8.0 and builds a complete bootable image. We want **4 CPUs**, because isolation needs more than one core, a 512 MB data partition (the default 60 MB fills up with the kernel trace), and key-based root SSH:

```sh
[ -f ~/.ssh/id_ed25519 ] || ssh-keygen -q -t ed25519 -N '' -f ~/.ssh/id_ed25519
mkdir -p ~/images/x86 && cd ~/images/x86
mkqnximage --type=qemu --arch=x86_64 --cpu=4 --ram=2G --data-size=512 \
           --ssh-ident=$HOME/.ssh/id_ed25519.pub --build
cd - && tools/qnx-vm.sh start
```
```
booting (--enable-kvm --cpu host, 4 cpus, 2G).. ... ssh ready on port 2240
```

> **Why not `mkqnximage --run`?** It uses a bridged network that needs root-owned bridge setup (`brctl`, a setuid bridge helper). `tools/qnx-vm.sh` uses the same machine, disk and kernel arguments with QEMU **user-mode networking** and forwards SSH to `localhost:2240`, so no root is needed.

Check that the target has 4 CPUs:

```sh
tools/qnx-vm.sh ssh 'uname -a; pidin info | head -7'
```
```
QNX sentinel 8.0.0 2026/10/30-09:10:05EDT x86pc x86_64
Processes: 22, Threads: 143
Processor1: 721582 Intel 686 F6M183S1 2303MHz FPU
...
Processor4: 721582 Intel 686 F6M183S1 2303MHz FPU
```

## 3. A periodic task done right (10 min)

Open `target/common/sentinel.c`. A periodic task on QNX needs three pieces: a channel, a timer that delivers a **pulse** to it, and a loop that blocks in `MsgReceive`.

```c
ctx->chid = ChannelCreate(0);
ctx->timer_coid = ConnectAttach(0, 0, ctx->chid, _NTO_SIDE_CHANNEL, 0);

struct sigevent ev;
SIGEV_PULSE_INIT(&ev, ctx->timer_coid, ctx->prio, SENTINEL_PULSE_PERIOD, 0);
timer_create(CLOCK_MONOTONIC, &ev, &ctx->timer_id);

/* absolute first release, fixed interval, and TIMER_PRECISE */
timer_settime(ctx->timer_id, TIMER_ABSTIME | TIMER_PRECISE, &its, NULL);
```

**QNX 8.0 detail:** older guides shorten the 1 ms system tick with `ClockPeriod()`. On 8.0 that call returns *Not supported*. Use `TIMER_PRECISE` on the individual timer instead.

### The overrun trap
What happens when the task is starved for 10 seconds? The timer keeps firing and the kernel **queues the pulses**. A naive loop then runs hundreds of stale cycles back to back. A loop that counts pulses also drifts: in our first version, the cycle counter ended up one slot *ahead* of real time after a starvation event. Every later cycle then looked like a deadline miss, and the robot never left its safe-stop mode.

The fix is to **derive the slot from the clock and discard pulses for slots that have already run:**

```c
uint64_t now  = sentinel_now_ns();
uint64_t slot = (now + slack - ctx->t0_ns) / ctx->period_ns;   /* slack = period/4 */
if (slot < ctx->seq)
    continue;                 /* stale pulse: this slot already ran */
ctx->seq = slot;              /* skipped slots show up as a jump in seq */
ctx->t_release_ns = ctx->t0_ns + ctx->seq * ctx->period_ns;
```

✅ **Checkpoint:** `cd target && make ARCH=x86_64` builds `sentinel-supervisor`, `control_loop`, `perception` and `cpu_hog`.

> **Pitfall:** don't name your own type `msg_t`. QNX defines it in `<sys/types.h>`, and you'll get `conflicting types for 'msg_t'`.

## 4. Supervise over message passing (5 min)

The supervisor (`target/supervisor/supervisor.c`) registers a name, and each workload connects to it:

```c
S.attach = name_attach(NULL, "sentinel", 0);         /* supervisor */
ctx->sup_coid = name_open("sentinel", 0);            /* each workload */
```

Every cycle, a workload sends one heartbeat carrying its release, wake and done timestamps. The supervisor checks the deadline, updates the system mode, and **returns the mode in the reply**:

```c
MsgSend(ctx->sup_coid, &hb, sizeof hb, &rep, sizeof rep);   /* workload */
...
on_heartbeat(&msg.hb);                                      /* supervisor */
rep.mode = S.mode;          /* NOMINAL / DEGRADED / SAFE */
MsgReply(rcvid, EOK, &rep, sizeof rep);
```

Because message passing is synchronous, the control loop learns about a mode change in the **same call** that reports its own timing. It needs no polling and no extra IPC, and it can switch to its fallback controller on the very next cycle.

Two more QNX patterns in the supervisor are worth copying:
- **Stall watchdog:** a periodic timer pulse at supervisor priority checks how long it has been since each workload's last heartbeat.
- **Signals in a multi-threaded server:** block `SIGTERM`/`SIGINT` in every thread, collect them on one `sigwait()` thread, and forward them to the main loop as a **pulse**. Then spawn children with `posix_spawnattr_setsigmask()` set to an empty mask, or they inherit the blocked signals and `slay` can't stop them.

## 5. Isolation, and the QNX 8.0 runmask rule (5 min)

The plan: reserve core 0 for the 10 ms control loop and keep everything else off it, using `ThreadCtl(_NTO_TCTL_RUNMASK, mask)`. Try it with the probe program:

```c
uint32_t masks[] = {0x1, 0x2, 0x3, 0x4, 0x8, 0xE, 0xF, 0x6};
for (...) ThreadCtl(_NTO_TCTL_RUNMASK, (void *)(uintptr_t)masks[i]);
```
```
runmask 0x1 -> ok
runmask 0x2 -> ok
runmask 0x3 -> Invalid argument
runmask 0x4 -> ok
runmask 0x8 -> ok
runmask 0xe -> Invalid argument
runmask 0xf -> ok
runmask 0x6 -> Invalid argument
```

**QNX 8.0 binds threads to scheduler clusters.** By default there is one cluster per CPU plus one with all CPUs (see `struct cluster_entry` in `<sys/syspage.h>`). A mask is valid only if it matches a cluster. So "everything except core 0" (`0xE`) is rejected.

The design that works: **pin every workload to a single core.** The manifest compiler does this for you, round-robin outside the reserved cores:

```sh
.venv/bin/python -m sentinelc manifest/warehouse-bot.yaml -o build
```
```
workload        crit          prio  runmask   period  deadline      U
control_loop    safety          54      0x1   10.00m    10.00m   0.15
perception      mission         39      0x2   33.33m    33.33m   0.42
```

## 6. Break things and watch (5 min)

Deploy and run the scripted scenario. It injects an inference overload, a crash, and a high-priority CPU hog (priority 57, above the control loop's 54): first with isolation, then without.

```sh
tools/deploy.sh
tools/qnx-vm.sh ssh 'tail -n +1 -F /tmp/sentinel/events.jsonl' | .venv/bin/python -m deadline_doctor live &
tools/qnx-vm.sh ssh 'cd /tmp/sentinel && on -p 59 ./scenario.sh'
```

Watch the dashboard during the unisolated hog:
```
 SentinelRT live · QNX 8.0 · t = +  48.0 s

      SAFE       control_loop: no heartbeat for 3 periods

 workload      crit      deadline     last    worst  misses
 control_loop  safety      10.0ms    1.4ms    2.2ms       0  ▂▂▂▂▂▂▂▂▂▂▂▂▂▂▂▂▂▂▂▂  STALLED
 perception    mission     33.3ms   13.6ms   15.8ms      22  ▄▄▄▄▄▄▃▄▄▄▄▄▄▃▄▄▄▃  STALLED
```

What you should see across the run:

| t | Fault | Result |
|---|---|---|
| 10 s | inference ×20 | perception silent → **DEGRADED** in 100 ms, control timing unchanged |
| 22 s | perception crash | restarted in 200 ms → NOMINAL |
| 30 s | hog off core 0 | perception starved → DEGRADED; **control untouched** |
| 45 s | hog on all cores | control starved → **SAFE** in 30 ms → recovers when the hog ends |

## 7. Prove who stole the CPU with tracelogger (5 min)

The scenario recorded the kernel during the whole run with:
```sh
tracelogger -s 70 -w -S 200M -f /tmp/sentinel/traces/scenario.kev
```

Copy the log and trace to the host and let Deadline Doctor explain each incident. It runs `traceprinter` for you:

```sh
tools/qnx-vm.sh ssh 'cat /tmp/sentinel/events.jsonl' > logs/run.jsonl
tools/qnx-vm.sh ssh 'cat /tmp/sentinel/traces/scenario.kev' > logs/run.kev
.venv/bin/python -m deadline_doctor analyze logs/run.jsonl --trace logs/run.kev
```
```
(kernel trace aligned using 1740 cycle markers (offset -117.779 ms))
Incident 1: DEGRADED at +10.22 s
  - Kernel trace, core 1 ...: perception 92.5%, idle 5.9%. perception itself held the core: its own work overran (not starvation).
Incident 3: DEGRADED at +30.46 s
  - Kernel trace, core 1 ...: cpu_hog 99.7%. STARVATION: cpu_hog held perception's core.
Incident 4: SAFE at +45.48 s
  - SAFETY VIOLATED: control_loop stopped running for part of the incident.
  - Kernel trace, core 0 ...: cpu_hog 99.2%. STARVATION: cpu_hog held safety_gate's core.
```

**How the two clocks are matched:** the trace counts CPU cycles (`TRACE_CYCLES_PER_SEC` in its header), while the supervisor logs `CLOCK_MONOTONIC`. At the end of every cycle, libsentinel writes a user event with `trace_logf(_NTO_TRACE_USERFIRST + 1, "control_loop seq=%llu ...")`. In `traceprinter` output these appear as `USREVENT :EVENT:1 STR:"control_loop seq=0 rt_us=1284"`. Matching `(workload, seq)` against the log gives the exact offset.

**Reading `traceprinter` output yourself:**
```
t:0xe09b135ab9 CPU:00 THREAD          :THRUNNING          pid:3616790 tid:1 priority:59 policy:2
t:0xe09b15deef CPU:00 PROCESS         :PROCCREATE_NAME
                      ppid:3616791
                       pid:3629081
                      name:tmp/sentinel/bin/control_loop
```
Process names span several lines. The idle thread is `pid:1` at `priority:0`.

## 8. Gate timing in CI (2 min)

Commit a clean run and fail the build when a timing budget in the manifest is exceeded:

```yaml
budget:
  p99_response_ms: 5
  max_misses: 0
```
```sh
.venv/bin/python -m deadline_doctor ci logs/nominal.jsonl --manifest manifest/warehouse-bot.yaml
```
```
timing budgets met ✓
```
The repository's GitHub Actions workflow runs exactly this check on a committed real QNX 8.0 run log.

---

## What you learned
- Periodic tasks with `timer_create` and a pulse, plus `TIMER_PRECISE`, because `ClockPeriod()` is gone in 8.0
- Overrun handling that survives starvation: derive the slot from the clock and drop stale pulses
- A synchronous heartbeat whose reply carries the system mode, for degradation within one cycle
- QNX 8.0's cluster-based CPU affinity: pin to one core, not an arbitrary mask
- Signal handling in multi-threaded QNX servers: `sigwait` thread → pulse
- `tracelogger` / `traceprinter`, and matching a kernel trace to an application log

## Pitfalls checklist
| Symptom | Cause | Fix |
|---|---|---|
| `conflicting types for 'msg_t'` | QNX defines `msg_t` | rename your type |
| `ThreadCtl(_NTO_TCTL_RUNMASK): Invalid argument` | multi-CPU subset mask on 8.0 | single-CPU (or all-CPU) masks |
| `ClockPeriod: Not supported` | removed in 8.0 | `TIMER_PRECISE` |
| every cycle a "miss" after a long stall | pulse-counting drift | clock-derived slot, drop stale pulses |
| `slay` can't stop children | children inherited blocked signals | `posix_spawnattr_setsigmask` |
| `mkqnximage --run`: `Cannot find brctl` | bridged networking | `tools/qnx-vm.sh` (user-mode net) |
| `events.jsonl` has gaps, no SAFE during a starvation test | the kernel trace filled the default 60 MB `/data` partition | `mkqnximage --data-size=512`; deleted files are freed at the next `sync` |
| WSL2: background job dies after `ssh` exits | WSL shuts the distro down when idle | keep a session open while it runs |
