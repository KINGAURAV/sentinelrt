#!/usr/bin/env python3
"""Measure how an edge model's latency changes under realistic co-location.

Talks to a model server's POST /infer (raw uint8 frames) and reads the
X-Latency-Ms (engine) and X-Server-Ms (whole request) headers. Stdlib only
(runs on JetPack 4.6's Python 3.6).

  contention_probe.py --target 8081 --shape 640,640,3 --n 200 \
      [--neighbor 8080:640,640,3:2] [--cpu-hogs 2] [--duration 180] --label B --out results.jsonl
"""
import argparse, http.client, json, multiprocessing, os, threading, time

def frame(shape):
    h, w, c = shape
    return os.urandom(h * w * c), "%d,%d,%d" % (h, w, c)

def infer(conn, body, shape_hdr):
    t0 = time.perf_counter()
    conn.request("POST", "/infer?format=npy", body,
                 {"Content-Type": "application/octet-stream", "X-Shape": shape_hdr})
    r = conn.getresponse()
    r.read()
    wall = (time.perf_counter() - t0) * 1000
    if r.status != 200:
        return None
    return float(r.getheader("X-Latency-Ms") or 0), float(r.getheader("X-Server-Ms") or 0), wall

def neighbor_loop(port, shape, stop):
    conn = http.client.HTTPConnection("127.0.0.1", port, timeout=30)
    body, hdr = frame(shape)
    while not stop.is_set():
        try:
            infer(conn, body, hdr)
        except Exception:
            time.sleep(0.05)
            conn = http.client.HTTPConnection("127.0.0.1", port, timeout=30)

def cpu_hog(stop_at):
    x = 0
    while time.time() < stop_at:
        x += 1

def pct(v, p):
    s = sorted(v)
    return s[min(len(s) - 1, int(round((len(s) - 1) * p / 100.0)))]

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--target", type=int, required=True)
    ap.add_argument("--shape", required=True)
    ap.add_argument("--n", type=int, default=200)
    ap.add_argument("--duration", type=float, default=0, help="run for N seconds instead of --n requests")
    ap.add_argument("--neighbor", action="append", default=[], help="port:H,W,C:threads")
    ap.add_argument("--cpu-hogs", type=int, default=0)
    ap.add_argument("--label", default="run")
    ap.add_argument("--out", default="results.jsonl")
    a = ap.parse_args()
    shape = tuple(int(x) for x in a.shape.split(","))

    stop = threading.Event()
    threads = []
    for spec in a.neighbor:
        port, nshape, n = spec.split(":")
        for _ in range(int(n)):
            t = threading.Thread(target=neighbor_loop, args=(int(port), tuple(int(x) for x in nshape.split(",")), stop), daemon=True)
            t.start(); threads.append(t)
    hog_until = time.time() + (a.duration or 3600) + 30
    hogs = [multiprocessing.Process(target=cpu_hog, args=(hog_until,), daemon=True) for _ in range(a.cpu_hogs)]
    for h in hogs: h.start()
    time.sleep(2 if (a.neighbor or hogs) else 0)          # let contention settle

    conn = http.client.HTTPConnection("127.0.0.1", a.target, timeout=60)
    body, hdr = frame(shape)
    infer(conn, body, hdr)                               # warm-up
    eng, srv, wall, ts = [], [], [], []
    t_start = time.time()
    i = 0
    while (a.duration and time.time() - t_start < a.duration) or (not a.duration and i < a.n):
        r = infer(conn, body, hdr)
        if r:
            eng.append(r[0]); srv.append(r[1]); wall.append(r[2]); ts.append(round(time.time() - t_start, 2))
        i += 1
    stop.set()
    for h in hogs: h.terminate()

    rec = {"label": a.label, "target": a.target, "neighbors": a.neighbor, "cpu_hogs": a.cpu_hogs, "n": len(eng),
           "engine_ms": {"p50": pct(eng, 50), "p90": pct(eng, 90), "p99": pct(eng, 99), "max": max(eng)},
           "server_ms": {"p50": pct(srv, 50), "p99": pct(srv, 99), "max": max(srv)},
           "wall_ms": {"p50": pct(wall, 50), "p99": pct(wall, 99), "max": max(wall)},
           "series": list(zip(ts, [round(x, 2) for x in eng]))[:: max(1, len(eng) // 400)]}
    with open(a.out, "a") as f:
        f.write(json.dumps(rec) + "\n")
    print("%-28s n=%4d engine p50 %6.1f p99 %6.1f max %6.1f | request p50 %6.1f p99 %6.1f ms" % (
        a.label, len(eng), rec["engine_ms"]["p50"], rec["engine_ms"]["p99"], rec["engine_ms"]["max"],
        rec["wall_ms"]["p50"], rec["wall_ms"]["p99"]))

if __name__ == "__main__":
    main()
