#!/usr/bin/env bash
# Tear the rig down. Only clients of the rig display are killed, so the device
# service on the real display is untouched.
set -uo pipefail
DISP="${DISP:-:99}"
SOCK="/tmp/.X11-unix/X${DISP#:}"
sync
if [ -S "$SOCK" ]; then
    sudo -n fuser -k "$SOCK" 2>/dev/null || fuser -k "$SOCK" 2>/dev/null || true
fi
pkill -x Xvfb 2>/dev/null || true
echo "rig stopped"
