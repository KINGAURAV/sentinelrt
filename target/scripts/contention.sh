#!/bin/sh
# Contention experiment on QNX (compare with the Linux measurements in rnd/FINDINGS.md):
# does robot software sharing the AI's core hurt the AI's tail latency?
#   ./contention.sh   -> events_<label>.jsonl for: base, lowprio_same_core, lowprio_all_cores, highprio_same_core
D=/tmp/sentinel
cd "$D" || exit 1
run() {   # label  hog-args...
    label=$1; shift
    rm -f events.jsonl
    "$D/bin/sentinel-supervisor" "$D/sentinel.conf" > /dev/null 2>&1 &
    SUP=$!
    sleep 3
    [ $# -gt 0 ] && "$D/bin/cpu_hog" "$@" -d 15 > /dev/null 2>&1 &
    sleep 15
    kill -TERM $SUP; sleep 1
    mv events.jsonl "events_$label.jsonl"
    echo "done $label"
}
run base
run lowprio_same_core  -t 2 -p 10 -m 0x2
run lowprio_all_cores  -t 4 -p 10
run highprio_same_core -t 1 -p 45 -m 0x2
