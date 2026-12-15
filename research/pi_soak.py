#!/usr/bin/env python3
"""Thermal soak: the co-located EdgeQC mix (default config) for N minutes; per-minute p99, temp, throttling."""
import json, subprocess, sys, threading, time
import numpy as np, onnxruntime as ort

def session(path, threads):
    so = ort.SessionOptions(); so.intra_op_num_threads = threads
    s = ort.InferenceSession(path, so, providers=["CPUExecutionProvider"])
    i = s.get_inputs()[0]; shape = [d if isinstance(d, int) else 1 for d in i.shape]
    x = np.random.randint(0, 256, size=shape, dtype=np.uint8) if "uint8" in i.type else np.random.rand(*shape).astype(np.float32)
    return s, {i.name: x}

def vc(*a): return subprocess.run(["vcgencmd", *a], capture_output=True, text=True).stdout.strip().split("=")[-1]

target, neighbor, minutes = sys.argv[1], sys.argv[2], float(sys.argv[3])
s, feed = session(target, 4); ns, nfeed = session(neighbor, 4)
stop = threading.Event()
threading.Thread(target=lambda: [ns.run(None, nfeed) for _ in iter(lambda: stop.is_set(), True)], daemon=True).start()
t0 = time.time(); bucket = []; minute = 0
while time.time() - t0 < minutes * 60:
    a = time.perf_counter(); s.run(None, feed); bucket.append((time.perf_counter() - a) * 1000)
    if time.time() - t0 >= (minute + 1) * 60:
        b = sorted(bucket); minute += 1
        rec = {"min": minute, "n": len(b), "p50": round(b[len(b) // 2], 1), "p99": round(b[int(len(b) * .99)], 1),
               "temp_c": vc("measure_temp").rstrip("'C"), "arm_mhz": int(vc("measure_clock", "arm")) // 1000000,
               "throttled": vc("get_throttled")}
        print(json.dumps(rec), flush=True); bucket = []
stop.set()
