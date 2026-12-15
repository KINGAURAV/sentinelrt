#!/bin/sh
# Fault injection for the demo. Run on the QNX target in a second shell.
#
#   ./inject.sh overload       toggle perception inference x20 (deadline misses)
#   ./inject.sh crash          crash perception (supervisor restarts it)
#   ./inject.sh garbage        toggle low-confidence nonsense detections
#   ./inject.sh hog-isolated   4 hogs at prio 57 (above safety band, below supervisor), kept off core 0, 10 s
#   ./inject.sh hog-unisolated 4 hogs at prio 57 (above safety band, below supervisor), all cores, 10 s
#   ./inject.sh stop-trace     stop tracelogger and flush the ring buffer
D=/tmp/sentinel

case "$1" in
    overload)       slay -s SIGUSR1 perception ;;
    crash)          slay -s SIGUSR2 perception ;;
    garbage)        slay -s SIGHUP perception ;;
    hog-isolated)   "$D/bin/cpu_hog" -t 4 -p 57 -m 0xE -d 10 ;;
    hog-unisolated) "$D/bin/cpu_hog" -t 4 -p 57 -d 10 ;;
    stop-trace)
        if [ -f "$D/tracelogger.pid" ]; then
            kill -INT "$(cat $D/tracelogger.pid)" && rm -f "$D/tracelogger.pid"
            echo "trace written to $D/traces/run.kev"
        fi ;;
    *)
        sed -n '2,10p' "$0"; exit 2 ;;
esac
