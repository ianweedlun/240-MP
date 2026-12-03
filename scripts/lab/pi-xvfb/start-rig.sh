#!/usr/bin/env bash
# Bring up the headless 720x480 X server and the kernel audio loopback.
# Runs on the device. Idempotent: safe to call when the rig is already up.
set -euo pipefail
RIG_DIR="${RIG_DIR:-$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)}"
RIG_STATE="${RIG_STATE:-$RIG_DIR/state}"
DISP="${DISP:-:99}"
GEOM="${GEOM:-720x480x24}"
mkdir -p "$RIG_DIR/logs" "$RIG_STATE/home"

if ! xdpyinfo -display "$DISP" >/dev/null 2>&1; then
    nohup Xvfb "$DISP" -screen 0 "$GEOM" -nolisten tcp -ac \
        >"$RIG_DIR/logs/xvfb.log" 2>&1 &
    for _ in $(seq 1 50); do
        xdpyinfo -display "$DISP" >/dev/null 2>&1 && break
        sleep 0.1
    done
fi
xdpyinfo -display "$DISP" | grep -E '^\s+dimensions:' \
    || { echo "FATAL: Xvfb did not come up on $DISP"; exit 1; }

if ! grep -qi loopback /proc/asound/cards; then
    sudo -n modprobe snd-aloop || { echo "FATAL: cannot load snd-aloop"; exit 1; }
    sleep 0.5
fi
grep -i loopback /proc/asound/cards >/dev/null \
    || { echo "FATAL: no Loopback card"; exit 1; }

# The lab session reads its ALSA routing from its own HOME.
install -m 644 "$RIG_DIR/asoundrc.lab" "$RIG_STATE/home/.asoundrc"

echo "display: $DISP $GEOM"
echo "audio:   $(grep -i loopback /proc/asound/cards | head -1 | tr -s ' ')"
echo "ready"
