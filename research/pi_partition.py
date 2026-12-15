#!/usr/bin/env python3
"""Same co-location as pi_contention.py, but with a chosen thread split per model.
   pi_partition.py target.onnx neighbor.onnx <target_threads> <neighbor_threads>"""
import sys, threading, time
import numpy as np, onnxruntime as ort

def session(path, threads):
    so = ort.SessionOptions(); so.intra_op_num_threads = threads; so.inter_op_num_threads = 1
    s = ort.InferenceSession(path, so, providers=["CPUExecutionProvider"])
    i = s.get_inputs()[0]; shape = [d if isinstance(d, int) else 1 for d in i.shape]
    x = np.random.randint(0, 256, size=shape, dtype=np.uint8) if "uint8" in i.type else np.random.rand(*shape).astype(np.float32)
    return s, {i.name: x}

def q(v, p): v = sorted(v); return v[min(len(v) - 1, int(round((len(v) - 1) * p)))]

t_path, n_path, tt, nt = sys.argv[1], sys.argv[2], int(sys.argv[3]), int(sys.argv[4])
s, feed = session(t_path, tt); ns, nfeed = session(n_path, nt)
stop = threading.Event(); ncount = [0]
def nloop():
    while not stop.is_set(): ns.run(None, nfeed); ncount[0] += 1
th = threading.Thread(target=nloop, daemon=True); th.start(); time.sleep(1)
s.run(None, feed); lat = []; t0 = time.time()
for _ in range(60):
    a = time.perf_counter(); s.run(None, feed); lat.append((time.perf_counter() - a) * 1000)
el = time.time() - t0; stop.set(); th.join(timeout=10)
print("threads target=%d neighbor=%d | target p50 %6.1f p99 %6.1f ms | neighbor throughput %.2f inf/s"
      % (tt, nt, q(lat, .5), q(lat, .99), ncount[0] / (el + 1)))
