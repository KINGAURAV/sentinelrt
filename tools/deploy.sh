#!/bin/bash
# Build SentinelRT, compile the manifest, and copy everything to the QNX VM
# started by tools/qnx-vm.sh (ssh forwarded on QNX_VM_PORT, default 2240).
#
#   tools/deploy.sh [manifest.yaml]
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/.." && pwd)
MANIFEST=${1:-$ROOT/manifest/warehouse-bot.yaml}
ARCH=${ARCH:-x86_64}
PORT=${QNX_VM_PORT:-2240}
OPTS=(-o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o LogLevel=ERROR)

[ -n "${QNX_TARGET:-}" ] || source "${QNX_SDP:-$HOME/qnx800}/qnxsdp-env.sh" >/dev/null
make -s -C "$ROOT/target" ARCH="$ARCH"
"$ROOT/.venv/bin/python" -m sentinelc "$MANIFEST" -o "$ROOT/build" >/dev/null

# Stop anything left from a previous run: running binaries can't be
# overwritten ("Resource busy") and an old supervisor holds the name. Old
# kernel traces go too: they can fill the target's data partition (qnx6fs
# frees deleted blocks at the next snapshot, hence the sync).
ssh -p "$PORT" "${OPTS[@]}" root@127.0.0.1 \
    "slay -f -Q sentinel-supervisor control_loop perception cpu_hog sentinel-http safety_gate tracelogger 2>/dev/null; sleep 1; rm -f /tmp/sentinel/traces/*.kev; sync; mkdir -p /tmp/sentinel/bin" </dev/null
scp -q -P "$PORT" "${OPTS[@]}" "$ROOT/target/build/$ARCH/"* root@127.0.0.1:/tmp/sentinel/bin/
scp -q -P "$PORT" "${OPTS[@]}" "$ROOT/target/scripts/"*.sh "$ROOT/build/sentinel.conf" root@127.0.0.1:/tmp/sentinel/
ssh -p "$PORT" "${OPTS[@]}" root@127.0.0.1 "mkdir -p /tmp/sentinel/models /tmp/sentinel/web" </dev/null
scp -q -P "$PORT" "${OPTS[@]}" "$ROOT/target/web/index.html" root@127.0.0.1:/tmp/sentinel/web/
scp -q -P "$PORT" "${OPTS[@]}" "$ROOT/models/"* root@127.0.0.1:/tmp/sentinel/models/
ssh -p "$PORT" "${OPTS[@]}" root@127.0.0.1 "chmod +x /tmp/sentinel/*.sh /tmp/sentinel/bin/*" </dev/null
echo "deployed $ARCH build + $(basename "$MANIFEST") to the QNX VM"
