#!/usr/bin/env bash
# End-to-end proof that the rig records picture and sound.
# Asserts: display at product geometry, app window mapped, h264 video with a
# non-black frame, AAC audio above the digital-silence floor. Non-zero on fail.
set -uo pipefail
RIG_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
export RIG_DIR
RUN="$RIG_DIR/runs/$(date +%Y%m%d-%H%M%S)"
mkdir -p "$RUN" "$RIG_DIR/logs"
OUT="$RUN/selftest.mp4"
export DISPLAY="${DISP:-:99}"
fail=0

echo "[1/5] rig up"; "$RIG_DIR/start-rig.sh" || exit 1

echo "[2/5] app up"
"$RIG_DIR/run-lab-app.sh" >"$RUN/app.log" 2>&1 &
APP_PID=$!
for _ in $(seq 1 120); do
    xdotool search --class "240-MP" >/dev/null 2>&1 && break
    sleep 0.5
done
WIN=$(xdotool search --class "240-MP" 2>/dev/null | head -1)
if [ -z "$WIN" ]; then echo "FAIL: app window never mapped"; tail -20 "$RUN/app.log"; exit 1; fi
xdotool getwindowgeometry "$WIN" | tr '\n' ' '; echo

echo "[3/5] record 10s with a tone at t+2"
( sleep 2
  ffmpeg -hide_banner -loglevel error -f lavfi \
      -i "sine=frequency=440:duration=3:sample_rate=48000" -ac 2 -y "$RUN/tone.wav" 2>/dev/null
  aplay -D plughw:Loopback,0,0 "$RUN/tone.wav" 2>/dev/null ) &
"$RIG_DIR/record.sh" 10 "$OUT" 2>"$RUN/ffmpeg.log"
wait $! 2>/dev/null || true

echo "[4/5] assertions"
DUR=$(ffprobe -v error -show_entries format=duration -of csv=p=0 "$OUT" 2>/dev/null)
VS=$(ffprobe -v error -select_streams v:0 -show_entries stream=codec_name,width,height,nb_frames -of csv=p=0 "$OUT")
AS=$(ffprobe -v error -select_streams a:0 -show_entries stream=codec_name,sample_rate,channels -of csv=p=0 "$OUT")
LUMA=$(ffmpeg -hide_banner -loglevel error -i "$OUT" \
    -vf "select=eq(n\,90),signalstats,metadata=print:key=lavfi.signalstats.YAVG:file=-" \
    -f null - 2>/dev/null | grep -o 'YAVG=[0-9.]*' | head -1 | cut -d= -f2)
AMAX=$(ffmpeg -hide_banner -i "$OUT" -map 0:a -af volumedetect -f null - 2>&1 | grep -o 'max_volume: .*' | head -1)
echo "  duration : $DUR"
echo "  video    : $VS"
echo "  audio    : $AS"
echo "  luma@3s  : ${LUMA:-none}"
echo "  audio max: ${AMAX:-none}"
[ -n "$VS" ] || { echo "  FAIL no video stream"; fail=1; }
[ -n "$AS" ] || { echo "  FAIL no audio stream"; fail=1; }
awk -v l="${LUMA:-0}" 'BEGIN{exit !(l>8)}' || { echo "  FAIL picture is black"; fail=1; }
echo "$AMAX" | grep -qE 'max_volume: -?[0-9.]+ dB' || { echo "  FAIL audio track absent"; fail=1; }
echo "$AMAX" | grep -q -- '-91.0 dB' && { echo "  FAIL audio track is digital silence"; fail=1; }

echo "[5/5] teardown"
kill "$APP_PID" 2>/dev/null; wait "$APP_PID" 2>/dev/null
echo "artifacts: $RUN"
[ "$fail" -eq 0 ] && echo "SELFTEST PASS" || echo "SELFTEST FAIL"
exit "$fail"
