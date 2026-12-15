#!/bin/sh
# Run on the QNX target. Starts kernel tracing in the background, then the
# supervisor (which launches every workload from sentinel.conf).
#
#   ./run_demo.sh                  # normal run
#   NO_TRACE=1 ./run_demo.sh       # skip tracelogger
D=/tmp/sentinel
cd "$D" || exit 1
mkdir -p "$D/traces"

if [ -z "$NO_TRACE" ]; then
    # Ring mode (-r): the kernel keeps recording the most recent events and
    # tracelogger writes them out when stopped (inject.sh stop-trace), so the
    # moments before an incident are always captured. -w = wide events.
    tracelogger -r -w -f "$D/traces/run.kev" &
    echo $! > "$D/tracelogger.pid"
    echo "run_demo: tracelogger started (pid $(cat $D/tracelogger.pid))"
fi

exec "$D/bin/sentinel-supervisor" "$D/sentinel.conf"
