# yt-hls-scheme-guard

Checked-in two-sided CTest for `YT-HLS-SHAPED-URI-SCHEME-01`: non-http(s) URIs
in a shaped YouTube live-HLS master survive into the playlist handed to mpv
(`--ytdl=no`), which opens them as local paths/data URIs.

## What the gate does

`ctest -R yt-hls-scheme-guard` runs one orchestrator
(`run_yt_hls_scheme_guard.py`) over two driver binaries built from the same
`driver.cpp` and `cases.h`:

| arm | `YtHlsSelect.h` source | expected behavior |
|-----|------------------------|-------------------|
| RED | `red/YtHlsSelect.h`, sha256-pinned verbatim pre-fix header (`cc23314d…`) | leaks every discriminator |
| GREEN | the shipped `src/util/YtHlsSelect.h` | blocks every discriminator, preserves every healthy control byte-for-byte |

GREEN is the product header, not a scratch copy. Removing either guard path
(the AUDIO rendition skip or the variant skip) makes GREEN leak and fails the
test; replacing the RED fixture with fixed text fails the fixture integrity
check.

The 16 cases are six discriminators (`file:///etc/passwd` rendition,
`data:text/html,hello` variant, `ftp://`, `rtsp://`, `javascript:alert(1)`, and
a sole `file://` variant) plus ten healthy controls (plain https, relative
variants, relative audio URI, no-RESOLUTION fallback, no AUDIO group, empty,
malformed, invalid cap, other base, off-host https). Shaped output is written
to `<build>/yt-hls-scheme-guard-evidence/{red,green}/` for inspection.

The orchestrator also checks that the two binaries differ structurally: the
`isHttpUrl` helper symbol is absent from RED and present in GREEN. `nm` is
optional; if unavailable the symbol check is skipped with a note, never
counted as a pass.

## Run

```bash
cmake -S . -B build-test -DBUILD_TESTS=ON
cmake --build build-test -j4
ctest --test-dir build-test -R yt-hls-scheme-guard --output-on-failure
```

## Control runs (prove the gate discriminates)

`YTLS_PRODUCT_INCLUDE` overrides which header the GREEN arm compiles. The
default is always the shipped header; the override exists only for control
runs against pinned/guarded copies:

```bash
# GREEN pointed at the pre-fix fixture -> the test MUST fail
cmake -S . -B build-ctl -DBUILD_TESTS=ON \
  -DYTLS_PRODUCT_INCLUDE=$PWD/src/tests/yt-hls-scheme-guard/red
cmake --build build-ctl -j4
ctest --test-dir build-ctl -R yt-hls-scheme-guard
```

A guarded copy in the override must make the same test pass. Delete one guard
path from that copy and the corresponding discriminators must fail again.
