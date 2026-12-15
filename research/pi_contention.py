#!/usr/bin/env python3
"""Pi 4 / ONNX Runtime: latency of a model alone vs co-located with another model and CPU load."""
import json, multiprocessing, sys, threading, time
import numpy as np, onnxruntime as ort

def session(path, threads):
    so = ort.SessionOptions(); so.intra_op_num_threads = threads
    s = ort.InferenceSession(path, so, providers=["CPUExecutionProvider"])
    inp = s.get_inputs()[0]
    shape = [d if isinstance(d, int) else 1 for d in inp.shape]
    if "uint8" in inp.type:
        x = np.random.randint(0, 256, size=shape, dtype=np.uint8)
    else:
        x = np.random.rand(*shape).astype(np.float32)
    return s, {inp.name: x}

def hog(stop_at):
    x = 0
    while time.time() < stop_at: x += 1

def measure(s, feed, n):
    s.run(None, feed)
    out = []
    for _ in range(n):
        t = time.perf_counter(); s.run(None, feed); out.append((time.perf_counter() - t) * 1000)
    out.sort()
    q = lambda p: out[min(len(out) - 1, int(round((len(out) - 1) * p)))]
    return {"p50": round(q(.5), 1), "p99": round(q(.99), 1), "max": round(out[-1], 1)}

target, neighbor = sys.argv[1], sys.argv[2]
s, feed = session(target, 4)
res = {}
res["A alone (benchmark)"] = measure(s, feed, 60)
stop = threading.Event()
ns, nfeed = session(neighbor, 4)
def nloop():
    while not stop.is_set(): ns.run(None, nfeed)
t = threading.Thread(target=nloop, daemon=True); t.start(); time.sleep(1)
res["B +second model"] = measure(s, feed, 60)
hogs = [multiprocessing.Process(target=hog, args=(time.time() + 120,), daemon=True) for _ in range(2)]
for h in hogs: h.start()
time.sleep(1)
res["C +second model +2 CPU hogs"] = measure(s, feed, 60)
stop.set(); [h.terminate() for h in hogs]
for k, v in res.items(): print("%-30s p50 %7.1f  p99 %7.1f  max %7.1f ms" % (k, v["p50"], v["p99"], v["max"]))
print(json.dumps(res))
