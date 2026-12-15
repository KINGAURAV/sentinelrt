#!/bin/sh
# Scripted demo timeline (run on the QNX target). Produces events.jsonl and,
# unless NO_TRACE=1, a kernel trace of the whole run.
#
#   ./scenario.sh            full demo (~62 s)
#   ./scenario.sh nominal    20 s, no faults (baseline / CI)
#   ./scenario.sh rollout    ~60 s, on-robot model rollouts via /dev/sentinel,
#                            each request sent once the previous one finished:
#        swap perception v2 (faster)          -> shadow pass -> promote at safe point -> commit
#        swap perception v3 (too slow)        -> rejected in shadow (never drives the robot)
#        swap perception v4 (regresses live)  -> promoted -> automatic rollback to v2
#        swap perception v5 (file tampered)   -> refused: SHA-256 mismatch, nothing runs
#      sentinel-http runs during this mode (port 8081) so a fleet agent can watch/drive it
#   ./scenario.sh forecast   ~24 s: t=4 perception "thermal ramp" (+3 ms/s) -> supervisor
#                            forecasts the deadline breach and degrades BEFORE the first
#                            miss; t=14 ramp off -> recovery
#   ./scenario.sh gate       ~30 s, the AI-action safety gate:
#        t=3  policy hallucinates 3 m/s            -> clamped to vmax / braking distance
#        t=10 person steps in 1.8 m ahead           -> slow zone, then stop at 1 m
#        t=16 hallucination + person 1.5 m ahead   -> held at 0
#        t=23 policy freezes (SIGSTOP) for 1.5 s    -> dead-man stop, supervisor SAFE
#
#  t= 0  start supervisor + workloads
#  t=10  perception overload ON (inference x20)     -> DEGRADED, fallback
#  t=15  perception overload OFF                    -> NOMINAL after hysteresis
#  t=22  perception crash                           -> restart -> NOMINAL
#  t=30  CPU hog, 4 threads @57, kept off core 0    -> control unaffected
#  t=45  CPU hog, 4 threads @57, all cores          -> control starves -> SAFE
#  t=62  stop
D=/tmp/sentinel
cd "$D" || exit 1
MODE=${1:-full}
mark() { echo "[scenario +$(( $(date +%s) - T0 ))s] $*"; }

rm -f events.jsonl
mkdir -p traces
rm -f traces/scenario.kev
# The trace shares the disk with events.jsonl: a full disk silently loses event
# lines, so cap the trace at what is free (keeping 20 MB) or skip it.
FREE_MB=$(df -P -k "$D" | awk 'NR==2 {print int($4 / 1024)}')
TRACE_MB=$(( FREE_MB - 20 )); [ "$TRACE_MB" -gt 200 ] && TRACE_MB=200
if [ -z "$NO_TRACE" ] && [ "$TRACE_MB" -lt 100 ]; then
    echo "scenario: only ${FREE_MB} MB free on $D, skipping the kernel trace" >&2
    echo "          (build the image with mkqnximage --data-size=512)" >&2
    NO_TRACE=1
fi
if [ -z "$NO_TRACE" ]; then
    # Timed capture of the whole run, wide events, capped at 200 MB.
    DUR=70; [ "$MODE" = nominal ] && DUR=26; [ "$MODE" = rollout ] && DUR=80; [ "$MODE" = forecast ] && DUR=30; [ "$MODE" = gate ] && DUR=36
    tracelogger -s $DUR -w -S ${TRACE_MB}M -f "$D/traces/scenario.kev" >/dev/null 2>&1 &
    TL=$!
fi
"$D/bin/sentinel-supervisor" "$D/sentinel.conf" > "$D/supervisor.out" 2>&1 &
SUP=$!
if [ "$MODE" = rollout ]; then
    sleep 1; "$D/bin/sentinel-http" > "$D/http.out" 2>&1 &
    HTTPD=$!
fi
T0=$(date +%s)
mark "supervisor pid $SUP"

at() { while [ $(( $(date +%s) - T0 )) -lt "$1" ]; do sleep 1; done; }

ctl()  { mark "ctl: $*"; echo "$*" > /dev/sentinel/ctl; }
snap() { echo "--- +$(( $(date +%s) - T0 ))s $1" >> "$D/status.log"; cat /dev/sentinel/status >> "$D/status.log"; }
# wait until the supervisor reports no rollout in progress (max $1 s)
wait_idle() {
    n=0
    while ! grep -q '"rollout":{"state":"IDLE"' /dev/sentinel/status; do
        sleep 1; n=$((n + 1)); [ $n -ge "$1" ] && { mark "rollout still busy after ${1}s"; return 1; }
    done
    mark "rollout finished: $(sed -n 's/.*"last":"\([^"]*\)".*/\1/p' /dev/sentinel/status)"
}

if [ "$MODE" = nominal ]; then
    at 20
elif [ "$MODE" = gate ]; then
    W="$D/bin/worldctl"
    at 3;  mark "policy hallucination ON";  slay -s SIGUSR1 control_loop
    at 6;  mark "$($W show)"
    at 8;  mark "policy hallucination OFF"; slay -s SIGUSR1 control_loop
    at 10; mark "person steps in 1.8 m ahead"; $W human 1.8 >/dev/null
    at 13; mark "$($W show)"
    at 14; mark "person leaves"; $W human off >/dev/null
    at 16; mark "hallucination ON + person 1.5 m ahead"; slay -s SIGUSR1 control_loop; $W human 1.5 >/dev/null
    at 19; mark "$($W show)"
    at 21; mark "hallucination OFF, person leaves"; slay -s SIGUSR1 control_loop; $W human off >/dev/null
    at 23; mark "policy FREEZES (SIGSTOP)"; slay -s SIGSTOP control_loop
    sleep 1; mark "$($W show)"; sleep 1
    mark "policy resumes (SIGCONT)"; slay -s SIGCONT control_loop
    at 30; mark "$($W show)"
elif [ "$MODE" = forecast ]; then
    at 4;  mark "thermal ramp ON";  slay -s SIGWINCH perception
    at 14; mark "thermal ramp OFF"; slay -s SIGWINCH perception
    at 24
elif [ "$MODE" = rollout ]; then
    rm -f "$D/status.log"
    at 4;  ctl "swap perception v2"; sleep 2; snap "v2 in shadow"; wait_idle 40
    snap "after v2"; ctl "swap perception v3"; wait_idle 30
    snap "after v3"; ctl "swap perception v4"; wait_idle 40
    snap "after v4"
    mark "tampering with models/perception-v5.onnx on the robot"
    echo "malicious bytes" >> "$D/models/perception-v5.onnx"
    ctl "swap perception v5"; wait_idle 10
    snap "end"; sleep 2
else
    at 10; mark "overload ON";  slay -s SIGUSR1 perception
    at 15; mark "overload OFF"; slay -s SIGUSR1 perception
    at 22; mark "crash";        slay -s SIGUSR2 perception
    at 30; mark "hog isolated (off core 0)"
    "$D/bin/cpu_hog" -t 4 -p 57 -m 0xE -d 10 >/dev/null
    at 45; mark "hog UNisolated (all cores)"
    "$D/bin/cpu_hog" -t 4 -p 57 -d 10 >/dev/null
    at 62
fi

mark "stopping"
[ -n "$HTTPD" ] && kill "$HTTPD" 2>/dev/null
[ "$MODE" = gate ] && mark "final: $("$D/bin/worldctl" show)"
kill -TERM "$SUP"; sleep 1
[ -n "$TL" ] && kill -INT "$TL" 2>/dev/null
sleep 1
mark "done: $(grep -c '"ev":"hb"' events.jsonl) heartbeats, $(grep -c '"ev":"mode"' events.jsonl) mode events"
