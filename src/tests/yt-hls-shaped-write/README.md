# YT-HLS-SHAPED-WRITE-CLOBBER-01 regression

Two-sided CTest coverage for the shaped live-HLS playlist write in
`YouTubeBackend::launchHlsResolve()`. No `WILL_FAIL` property is used.

## Invariant

When a shaped master cannot be written in full, the resolve must return no
playlist path, leave no truncated or stale playlist on disk, create no URL-cache
entry, and emit exactly one `live-hls-fail` telemetry plus one
`playbackResolveFailed(..., "LIVE_WAITING")`. Healthy and stale-replaced
resolves still return the committed 357-byte playlist and cache it.

## Cases

| ctest entry | What it proves |
|---|---|
| `yt-hls-shaped-write-legacy` | The sha256-pinned verbatim pre-fix block (`red_write_block.inc`, `8dfcf554...`) still clobbers under `RLIMIT_FSIZE=16`: 16 of 357 bytes on disk, cache entry, zero failure telemetry. Open-fail and validation guards stay clean on this arm. |
| `yt-hls-shaped-write-fixed` | The real backend, driven through a loopback HLS origin, fails clean on short-write, open-fail and all four validation cases, and serves a fully committed playlist on healthy/stale. |
| `yt-hls-shaped-write-controls` | Healthy and stale-replaced pass on both arms. |

Every case gets its own TMPDIR and data root. `videoId` is `dQw4w9WgXcQ`, the
master shapes to the genuine 357-byte two-variant playlist at cap 720. The
short-write arm ignores `SIGXFSZ`, sets soft `RLIMIT_FSIZE=16`, and restores both
the handler and the limit before any cache/disk evidence is read.

## Run

```sh
cmake -B build-test -DBUILD_TESTS=ON
cmake --build build-test --target yt-hls-shaped-write-regression-tests -j4
ctest --test-dir build-test -R '^yt-hls-shaped-write-' --output-on-failure
```

## Replay the negative case

`YT_HLS_SOURCE_ROOT` compiles the fixed arm's backend from a pinned tree so the
gate can be re-proven without editing the worktree's product source:

```sh
mkdir -p /tmp/yt-hls-prefix
git -C /home/ian/src/240-MP archive 7703a5e src/modules/youtube src/util \
  | tar -x -C /tmp/yt-hls-prefix
cmake -B build-test-red -DBUILD_TESTS=ON -DYT_HLS_SOURCE_ROOT=/tmp/yt-hls-prefix
cmake --build build-test-red --target yt-hls-shaped-write-regression-tests -j4
ctest --test-dir build-test-red -R '^yt-hls-shaped-write-' --output-on-failure
```

Expected on the pre-fix snapshot: `yt-hls-shaped-write-fixed` fails at
`fixedShortWriteFailsClean` only (`urlReady == 1`, truncated playlist cached);
`yt-hls-shaped-write-legacy` and `yt-hls-shaped-write-controls` stay green.
The live (fixed) source must pass all three entries.
