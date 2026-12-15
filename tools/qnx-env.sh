# Source this file:  source tools/qnx-env.sh
# Mounts the QNX volume from the external drive (if needed) and loads the
# QNX SDP 8.0 environment (qcc, QNX_HOST, QNX_TARGET) into the current shell.
QNX_BUNDLE="/Volumes/Gaurav's HD/QNX-dev.sparsebundle"
QNX_VOL="/Volumes/QNX"
QNX_SDP="${QNX_SDP:-$QNX_VOL/qnx800}"

if [ ! -d "$QNX_VOL/qnx800" ]; then
    if [ ! -e "$QNX_BUNDLE" ]; then
        echo "qnx-env: external drive not connected ($QNX_BUNDLE missing)"; return 1
    fi
    hdiutil attach -quiet "$QNX_BUNDLE" || { echo "qnx-env: mount failed"; return 1; }
fi

if [ -f "$QNX_SDP/qnxsdp-env.sh" ]; then
    . "$QNX_SDP/qnxsdp-env.sh" >/dev/null
    echo "qnx-env: SDP loaded from $QNX_SDP ($(qcc --version 2>/dev/null | head -1))"
else
    echo "qnx-env: volume mounted, but SDP is not installed at $QNX_SDP yet"
fi
