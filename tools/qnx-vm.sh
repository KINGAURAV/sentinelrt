#!/bin/bash
# Run a QNX 8.0 QEMU image built by mkqnximage, without a root-owned bridge.
#
# Uses QEMU user-mode networking with SSH forwarded to the host, so no sudo,
# bridge or tap device is needed. KVM is used when /dev/kvm is writable.
#
#   tools/qnx-vm.sh start [image_dir]   boot headless (serial log: <dir>/output/serial.log);
#                                       x86_64 images use KVM, aarch64le images TCG emulation
#   tools/qnx-vm.sh stop  [image_dir]
#   tools/qnx-vm.sh ssh   [cmd...]      ssh root@target
#   tools/qnx-vm.sh status
#
# The target's sentinel-http API (port 8081) is forwarded to localhost:$QNX_VM_HTTP (8081).
#
# Env: QNX_VM_DIR (default ~/images/x86), QNX_VM_PORT (default 2240),
#      QNX_VM_CPUS (default 4), QNX_VM_RAM (default 2G), QNX_VM_CPU_MODEL (KVM CPU model, default host)
set -u
CMD=${1:-status}; shift || true
DIR=${QNX_VM_DIR:-$HOME/images/x86}
case "$CMD" in start|stop) [ $# -gt 0 ] && { DIR=$1; shift; } ;; esac
PORT=${QNX_VM_PORT:-2240}
HTTP=${QNX_VM_HTTP:-8081}
CPUS=${QNX_VM_CPUS:-4}
RAM=${QNX_VM_RAM:-2G}
PIDF="$DIR/output/qemu.pid"
SSH_OPTS=(-p "$PORT" -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o LogLevel=ERROR -o ConnectTimeout=5)

running() { [ -f "$PIDF" ] && kill -0 "$(cat "$PIDF")" 2>/dev/null; }

case "$CMD" in
start)
    running && { echo "already running (pid $(cat "$PIDF"))"; exit 0; }
    [ -f "$DIR/output/ifs.bin" ] || { echo "no image in $DIR (run mkqnximage --build first)"; exit 1; }
    NET="user,id=net0,hostfwd=tcp:127.0.0.1:$PORT-:22,hostfwd=tcp:127.0.0.1:$HTTP-:8081"
    cd "$DIR" || exit 1
    if grep -q "^OPT_ARCH='aarch64le'" local/options 2>/dev/null; then
        # Arm guest on an x86 host: no KVM, so multi-threaded TCG emulation.
        ACCEL=(-accel tcg,thread=multi -machine virt-4.2 -cpu cortex-a57)
        qemu-system-aarch64 \
            -smp "$CPUS" "${ACCEL[@]}" -m "$RAM" \
            -drive file=output/disk-qemu.vmdk,if=none,id=drv0 -device virtio-blk-device,drive=drv0 \
            -netdev "$NET" -device virtio-net-device,netdev=net0 \
            -object rng-random,filename=/dev/urandom,id=rng0 -device virtio-rng-device,rng=rng0 \
            -kernel output/ifs.bin \
            -display none -serial file:output/serial.log \
            -pidfile output/qemu.pid -daemonize || exit 1
        WAIT=180
    else
        ACCEL=(--cpu max); [ -w /dev/kvm ] && ACCEL=(--enable-kvm --cpu "${QNX_VM_CPU_MODEL:-host}")
        qemu-system-x86_64 \
            -smp "$CPUS" "${ACCEL[@]}" -m "$RAM" \
            -drive file=output/disk-qemu.vmdk,if=ide,id=drv0 \
            -netdev "$NET" \
            -device virtio-net-pci,netdev=net0 \
            -object rng-random,filename=/dev/urandom,id=rng0 -device virtio-rng-pci,rng=rng0 \
            -kernel output/ifs.bin \
            -display none -serial file:output/serial.log \
            -pidfile output/qemu.pid -daemonize || exit 1
        WAIT=60
    fi
    echo -n "booting (${ACCEL[*]}, $CPUS cpus, $RAM)"
    for _ in $(seq 1 "$WAIT"); do
        if ssh -n "${SSH_OPTS[@]}" root@127.0.0.1 true 2>/dev/null; then echo " ... ssh ready on port $PORT"; exit 0; fi
        echo -n "."; sleep 2
    done
    echo; echo "ssh not reachable yet; see $DIR/output/serial.log"; exit 1 ;;
stop)
    running && kill "$(cat "$PIDF")" && echo stopped || echo "not running" ;;
ssh)
    exec ssh "${SSH_OPTS[@]}" root@127.0.0.1 "$@" ;;
status)
    running && echo "running (pid $(cat "$PIDF")), ssh port $PORT" || echo "not running" ;;
*)
    sed -n '2,13p' "$0"; exit 2 ;;
esac
