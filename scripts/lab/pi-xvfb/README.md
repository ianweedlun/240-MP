# Headless Pi recording rig

Records the whole app stack — UI, mpv, RetroArch — to one video file with audio,
on the device, with no capture hardware. Full rationale, measured limits and
open items: `docs/pi-xvfb-recording-rig.md`.

## Requirements on the device

```
xvfb x11-utils xdotool x11-xserver-utils ffmpeg
```

plus `snd-aloop` loadable (present in the running kernel's module tree; add it to
`/etc/modules-load.d/` to persist across reboots).

## Use

```sh
./start-rig.sh                       # display :99 at 720x480 + audio loopback
./run-lab-app.sh &                   # app under xcb, isolated HOME
./record.sh 300 runs/walk/walk.mp4   # record 5 minutes
./stop-rig.sh
```

Drive keys through the app's own control channel while the recorder runs. The
recording is one file, one clock: screen and loopback audio are taken by the
same ffmpeg process.

Verify the rig itself before trusting any walk:

```sh
./selftest.sh    # prints SELFTEST PASS and leaves artifacts under runs/
```

## Isolation

`RIG_STATE` (default `./state`) holds the lab `HOME` and its `.asoundrc`. The
recommended device layout is a deploy directory outside any checkout, with
`RIG_DIR` pointing at it, so recordings and lab state never land in git.

## Environment

| Variable | Default | Meaning |
|---|---|---|
| `RIG_DIR` | script directory | scripts, logs, runs |
| `RIG_STATE` | `$RIG_DIR/state` | lab HOME and ALSA routing |
| `DISP` | `:99` | virtual display |
| `GEOM` | `720x480x24` | virtual screen, product timing |
| `APP` | `/opt/240mp/bin/240mp` | binary under test |

## Gotchas

- Audio is deliberately silent on the speakers: samples go to the loopback ring.
- Do not point `ctl.!default` at the Loopback card; the app's startup mixer probe
  then fails.
- The loopback rejects mono and 44.1 kHz; `asoundrc.lab` pins the format.
- Teardown kills only clients of `:99`; the deployed service keeps running.
