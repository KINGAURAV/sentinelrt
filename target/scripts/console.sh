#!/bin/sh
# Run the robot for interactive use with the Mission Control web console.
# Open http://<target>:8081/ (QEMU: forwarded to localhost:8081 on the host).
#   ./console.sh            run until Ctrl-C / SIGTERM
D=/tmp/sentinel
cd "$D" || exit 1
"$D/bin/sentinel-supervisor" "$D/sentinel.conf" > "$D/supervisor.out" 2>&1 &
SUP=$!
sleep 1
"$D/bin/sentinel-http" > "$D/http.out" 2>&1 &
HTTPD=$!
echo "console: supervisor pid $SUP, Mission Control on :8081"
trap 'kill $HTTPD 2>/dev/null; kill -TERM $SUP 2>/dev/null; sleep 1; exit 0' INT TERM
wait $SUP
kill $HTTPD 2>/dev/null
