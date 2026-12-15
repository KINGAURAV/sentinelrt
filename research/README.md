# Research: why a real-time OS (measured)

These experiments measured, on real hardware, how much co-located workloads hurt an AI task's tail
latency, and how QNX compares with Linux.

| File | What it measures | Where it ran |
|---|---|---|
| `contention_probe.py` | Jetson Nano: a TensorRT detector behind an HTTP model server, alone vs with a second model on the GPU and CPU load | Jetson Nano, JetPack 4.6 |
| `pi_contention.py`, `pi_partition.py` | Pi 4: an ONNX Runtime model alone vs co-located; effect of splitting cores between models | Raspberry Pi 4, Debian 13 |
| `pi_soak.py`, `pi_soak_results.jsonl` | Pi 4: 15-minute soak, per-minute p99, temperature, throttling | Raspberry Pi 4 |
| `periodic.c` | Linux twin of SentinelRT's perception task (33 ms period, 12 ms CPU), with a busy process on the same core | Jetson Nano (bare-metal Linux) |
| `../target/scripts/contention.sh`, `../logs/contention/` | The same interference on QNX 8.0 with SentinelRT | QNX 8.0, QEMU+KVM |

## Results
**Linux, real devices: tail latency is 2-3.7x the single-model benchmark**
- Jetson Nano detector: engine benchmark 79 ms, application p99 **154 ms** with a second model and CPU load.
- Pi 4 anomaly model: 505 ms alone, **1,460 ms** co-located with load; after 15 min at 82 °C (throttled),
  p99 peaked at **1,845 ms**.

**The same interference, QNX vs Linux** (a CPU-busy process on the AI task's own core)

| OS | Busy process | p99 change | Misses |
|---|---|---|---|
| **QNX 8.0** | low priority | **+0.6%** | **0** |
| Linux (Jetson, bare metal) | normal | +14% | 0 |
| Linux (Jetson, bare metal) | lowest (nice 19) | **+28% to +73%** (two runs) | **0 to 4** |
| Linux (Jetson, bare metal) | normal; task on `SCHED_FIFO` (root) | none (p99 12.2 ms) | 0 |

On QNX, strict priority preemption plus core pinning make a fully busy, lower-priority process
practically invisible to the AI task. Linux's default fair scheduler still gives it time slices, so even at
`nice 19` the tail grows and deadlines can be missed. **With the task on `SCHED_FIFO`, Linux protects it
just as well** (the busy process even keeps the CPU clock up, so p99 dropped to 12.2 ms). The difference
is defaults, system-wide consistency (QNX services inherit their client's priority) and certification,
not raw capability. The hardware differs (x86 VM vs ARM board), so compare the shape, not the exact numbers.

**Discarded runs (kept honest):** a Linux run inside WSL2 (hypervisor-scheduled virtual CPUs gave
contradictory results) and a first Jetson run whose benchmark calibrated its work on wall time instead
of CPU time.
