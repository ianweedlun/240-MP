#!/usr/bin/env bash
# Record the whole virtual screen plus the loopback audio into one file.
# usage: record.sh <seconds> <out.mp4> [extra ffmpeg args...]
set -euo pipefail
SECS="${1:?seconds}"; OUT="${2:?output path}"; shift 2 || true
mkdir -p "$(dirname "$OUT")"

exec ffmpeg -hide_banner -loglevel warning -stats \
    -f x11grab -draw_mouse 0 -video_size 720x480 -framerate 30 -i "${DISP:-:99}" \
    -f alsa -sample_rate 48000 -channels 2 -i hw:Loopback,1,0 \
    -t "$SECS" \
    -c:v libx264 -preset ultrafast -crf 18 -pix_fmt yuv420p -g 30 \
    -c:a aac -b:a 128k -ar 48000 \
    -movflags +faststart -y "$OUT" "$@"
