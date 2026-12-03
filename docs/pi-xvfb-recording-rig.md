# Headless recording rig for Pi validation

Continuous video and audio of the whole app stack, captured on the device, with
no capture hardware and without touching the CRT session. This extends the
CRT-validation wheel (`docs/crt-validation-cases.md`) with the one class of
evidence screenshots cannot produce: motion, and everything that renders
outside the Qt scene.

## Why it exists

The wheel asserts navigation depth and state-log markers from named screenshots.
Three things escape it:

1. **Motion.** Transitions, VHS overlay, scroll coalescing and thumbnail pop-in
   are only visible as a sequence, not a still.
2. **Foreign renderers.** mpv and RetroArch own the display while they run.
   Their output never enters the Qt framebuffer, so `grabWindow()` is blind to
   exactly the moments playback is being judged.
3. **No software capture path on the product display.** Measured on the device,
   not assumed:
   - `ffmpeg -f kmsgrab` fails: `Failed to get plane resources: Operation not
     supported`. The device boots fake KMS, which exposes no universal planes.
   - `ffmpeg -f fbdev -i /dev/fb0` returns a solid image, byte-identical across
     frames. The eglfs client never writes to the framebuffer emulation.
   - No X server, no Wayland compositor, no `xwd`/`import`/`grim`, and no UVC
     capture device is attached.

So the rig changes the display backend instead of the hardware: the same binary
runs on a virtual X server at the product geometry, and the whole root window is
recorded. Owner CRT passes stay the acceptance path for display truth.

## What the device already supports

- Qt 6.8.2 with the `xcb` platform plugin installed alongside `eglfs`.
- `ffmpeg` 7.1.5 and `mpv` 0.40.0.
- `snd-aloop` present in the running kernel's module tree, loadable at runtime.
- Pi 4-class hardware; 720x480 software X is not a load concern.

`DisplayHandoff::isHeadless()` is only "no `DISPLAY`, no `WAYLAND_DISPLAY`", so
exporting `DISPLAY` puts the app on its existing desktop path: no VT hand-off,
no `--vo=drm`, mpv runs as a normal window. The rig needs no product code
change to work.

## Geometry and fidelity

Xvfb runs at 720x480x24, the composite output timing. Layout, scaling and font
metrics match the CRT frame, so a recording is directly comparable to what the
owner sees. It is not a substitute for it: scanout, overscan, NTSC artifacts and
KMS page-flip timing do not exist in the virtual display.

## Layout

```
scripts/lab/pi-xvfb/
  start-rig.sh      Xvfb :99 at 720x480x24 + load snd-aloop + assert both
  run-lab-app.sh    product binary under xcb, isolated HOME/XDG, no device state
  record.sh         one ffmpeg process: x11grab + ALSA -> single mp4
  selftest.sh       end-to-end proof, non-zero exit on failure
  stop-rig.sh       kills only clients of the rig display
  asoundrc.lab      ALSA routing used by the lab session
  runs/ logs/ state/  generated, ignored by git
```

`RIG_DIR` overrides the scratch root; deployment copies the directory to a
stable path on the device and runs it from there.

## Audio

`snd-aloop` gives a kernel-level loopback pair. The lab session's `.asoundrc`
makes the loopback playback side the default PCM, so Qt sound effects and mpv's
ALSA output both land in it, and the recorder reads the capture side. Audio and
video are taken by one ffmpeg process, so they share a container clock instead
of needing post-hoc alignment.

Three details that cost real time to find:

- The playback side pins 48 kHz / S16 / stereo through a `plug` wrapper. Without
  it a mono 44.1 kHz source fails with `cannot set channel count to 1`.
- `ctl.!default` must stay on the real card. Pointing it at the loopback breaks
  the app's startup mixer probe (`sget-volume` exits non-zero).
- The lab session is silent on the speakers by design: samples go to the
  loopback ring, not the jack. Headless rig, no owner impact.

The module is loaded by `start-rig.sh`; to survive reboots add `snd-aloop` to
`/etc/modules-load.d/`.

## Selftest contract

`selftest.sh` boots the rig, launches the app, records ten seconds while a 440 Hz
tone plays, then asserts:

| Assertion | Threshold |
|---|---|
| X display up at product geometry | `720x480` |
| App window mapped | window geometry matches the display |
| Video stream present | h264, 720x480, ~300 frames over 10 s |
| Picture is not black | luma of a mid-recording frame above 8 |
| Audio stream present | 48 kHz stereo |
| Audio is not silence | max level well above the `-91 dB` digital floor |

Last observed result on the device: `SELFTEST PASS`, luma 35.9, audio max
-21.0 dB, and the recorded frame matches the app's module list at 720x480.

## Isolated state

The lab app runs with `HOME`, `XDG_CONFIG_HOME`, `XDG_DATA_HOME`,
`XDG_CACHE_HOME` and `XDG_RUNTIME_DIR` pointed under the rig directory. It never
touches the deployed binary's state, settings, resume history or mpv.conf. The
device service keeps running on the real display throughout; teardown kills only
clients of the virtual display.

## Limits, stated so nobody over-claims

- Does not cover eglfs/KMS behaviour: VT hand-off, direct scanout, modeset,
  composite timing, overscan, CRT legibility.
- mpv runs with an X video output, not the product's DRM output. Decode path is
  the same; presentation is not.
- A/V drift is unmeasured past short recordings. Long soaks need a periodic
  beep-and-flash marker before the timing is trusted.
- Audio routing changes which device receives the samples.

Acceptance for those remains the owner's composite pass on a named subset:
display hand-off, playback on the product VO, overrun and geometry, and boot.

## Next steps

1. Confirm mpv holds cadence under the rig, or set `mpv_video_args` to
   `--vo=x11 --hwdec=v4l2m2m-copy` in the lab config.
2. Point RetroArch's video and audio drivers at x11 and alsa in the lab config.
3. Teach the wheel to start and stop the recorder around each case, and write
   keypress timestamps into the same log the recording is indexed by.
4. Measure drift across a multi-minute soak.
5. Reduce the composite acceptance subset to a written case list.
