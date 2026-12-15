# QNX 8.0 findings

SentinelRT's target code was first written against the QNX API documentation. These are the assumptions we then checked on a real QNX SDP 8.0 target (QEMU x86_64 + KVM, 4 vCPUs), and what we changed when one turned out wrong.

## Assumptions checked on QNX SDP 8.0 (Dec 2, 2026)
| # | Assumption | Result | What we did |
|---|---|---|---|
| 1 | `ThreadCtl(_NTO_TCTL_RUNMASK, mask)` accepts any CPU mask | ❌ **Only single-CPU masks or all-CPUs** (0x1, 0x2, 0x4, 0x8, 0xF ok; 0x3, 0x6, 0xE → EINVAL). QNX 8.0 binds threads to scheduler *clusters* (one per CPU + all). | `sentinelc` pins each workload to one core, round-robin within its allowed set; `cpu_hog -m` spreads threads one-per-core |
| 2 | Root can use priorities up to 60 | ✅ | |
| 3 | `_PULSE_CODE_DISCONNECT` on the name_attach channel | ✅ harmless | |
| 4 | Zero-timeout `TimerTimeout` + `MsgReceive` drains queued pulses | ⚠️ not reliably after long starvation | Slot is now derived from the clock; stale pulses for already-run slots are discarded |
| 5 | `tracelogger` flags | ✅ `-s <sec>` timed, `-r` ring, `-w` wide, `-S` size cap | Fixed in `scenario.sh` / `run_demo.sh` |
| 6 | `traceprinter` output format | ✅ thread events as assumed; process names are **multi-line** | Parser updated; real sample in `host/tests/data/` |
| 7 | Adaptive partitioning (`aps`) in SDP 8.0 | ❌ `aps` not in the default image | Runmask backend is the default |
| 8 | `/tmp` writable | ✅ symlink to `/data/var/tmp` (disk-backed qnx6fs, not RAM) | |
| + | `ClockPeriod()` to shrink the 1 ms tick | ❌ "Not supported" on 8.0 | Use `TIMER_PRECISE` on `timer_settime` instead |
| + | Release latency | ~1.0 ms constant offset, ~200 µs spread (p50 1.02 ms, p99 1.22 ms) with `TIMER_PRECISE` | Open question: why the constant offset remains |

The two most useful ones for anyone writing periodic real-time code on QNX 8.0 (runmasks and the starvation-safe periodic release) are walked through step by step in the [codelab](CODELAB.md).
