#!/usr/bin/env bash
# Launch the product binary on the virtual display with an isolated HOME, so the
# lab never touches deployed state and never competes with the running service.
# Exporting DISPLAY selects the app's desktop path: no VT hand-off, no --vo=drm.
set -euo pipefail
RIG_DIR="${RIG_DIR:-$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)}"
RIG_STATE="${RIG_STATE:-$RIG_DIR/state}"
APP="${APP:-/opt/240mp/bin/240mp}"

export DISPLAY="${DISP:-:99}"
export HOME="$RIG_STATE/home"
export XDG_CONFIG_HOME="$HOME/.config"
export XDG_DATA_HOME="$HOME/.local/share"
export XDG_CACHE_HOME="$HOME/.cache"
export XDG_RUNTIME_DIR="$HOME/run"
mkdir -p "$XDG_CONFIG_HOME" "$XDG_DATA_HOME" "$XDG_CACHE_HOME" "$XDG_RUNTIME_DIR"
chmod 700 "$XDG_RUNTIME_DIR"

export QT_QPA_PLATFORM=xcb
export MP240_AUTOSTART=1

# If a box ever picks a DRM video output here, set
#   "mpv_video_args": "--vo=x11 --hwdec=v4l2m2m-copy"
# in this HOME's config.json. No source change needed.
echo "HOME=$HOME DISPLAY=$DISPLAY"
exec "$APP" "$@"
