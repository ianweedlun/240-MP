# yt-rss-bounded-gate

Checked-in two-sided CTest gate for `YT-RSS-FEED-UNBOUNDED-01`: an unbounded
`parseRssFeed()` parses and retains every `<entry>` of an attacker-controlled
YouTube subscription feed before `buildFeed()` later applies its 100-row cap.

## What the gate does

`ctest -R yt-rss-bounded-gate` runs one orchestrator
(`run_yt_rss_bounded_gate.py`) over two driver binaries built from the *same*
`driver.cpp`. Only the include path for `rss_parse.inc` differs:

| arm | `rss_parse.inc` source | expected behavior |
|-----|------------------------|-------------------|
| RED | `red/rss_parse.inc`, sha256-pinned verbatim pre-fix `watchUrlFor` + `parseRssFeed` from rev `7703a5e` | retains all N rows, exceeds 50 ms |
| GREEN | build-generated include extracted from the **shipped** `src/modules/youtube/YouTubeBackend.cpp` by `extract_rss_parse.py` | 100 rows (`kMaxFeedItems`), under 50 ms, retained-entry cost 1.0-3.0 KB/entry |

GREEN is the product source, not a scratch copy. Delete or rename the entry
cap in `parseRssFeed()` and the next rebuild extracts the uncapped function,
so the gate fails. The extractor hard-fails on a missing/ambiguous function
signature; the cap's presence is a reported assertion (`cap_marker_present`)
alongside the behavioral row-count assertion.

The known-bad fixture is **generated** in C++ (`buildFeed()`): 1,000 and
20,000 `<entry>` elements (~0.18 MB / ~3.6 MB), deterministic and cheap, so CI
never carries a 14 MB blob. Both arms run each case in a fresh process.

Assertions:
- Controls (both arms, byte-identical rows): 8-row small feed in order, empty
  feed zero rows, malformed XML `false`/zero rows, foreign `media:title`
  ignored in favour of atom `title`, duplicate `videoId` rows preserved
  verbatim.
- Large sweep: RED retains all N rows and is slower; GREEN returns exactly
  100 rows, stays under 50 ms, and the RED-minus-GREEN RSS delta divided by N
  stays in 1.0-3.0 KB/entry. RSS uses `/proc/self/statm` on Linux and the mach
  `resident_size` proxy on macOS; platforms with neither skip that assertion
  with a NOTE, never a fake pass.

## Run

```bash
cmake -S . -B build-test -DBUILD_TESTS=ON
cmake --build build-test -j4
ctest --test-dir build-test -R yt-rss-bounded-gate --output-on-failure
```

Raw per-case JSON and `results.json` land in
`<build>/yt-rss-bounded-gate-evidence/run/`.

## Reproduce the RED arm (revert the cap)

The gate discriminates without editing product code: `YTRSS_SOURCE` overrides
which `YouTubeBackend.cpp` the extractor reads. Point it at the pre-fix
revision (no 100-row cap) and the same ctest MUST go red:

```bash
# 1. Materialise the pinned pre-fix product source (no worktree edits).
git show 7703a5e9449113603af84848248f8e4b509b3127:src/modules/youtube/YouTubeBackend.cpp \
  > /tmp/yt-rss-prefix-YouTubeBackend.cpp

# 2. Build a control tree against that source.
cmake -S . -B build-ctl -DBUILD_TESTS=ON \
  -DYTRSS_SOURCE=/tmp/yt-rss-prefix-YouTubeBackend.cpp
cmake --build build-ctl -j4
ctest --test-dir build-ctl -R yt-rss-bounded-gate --output-on-failure   # FAIL: cap absent

# 3. Restore the default to the shipped source and the same test passes.
cmake -S . -B build-test -DBUILD_TESTS=ON
cmake --build build-test -j4
ctest --test-dir build-test -R yt-rss-bounded-gate --output-on-failure   # PASS
```

The RED *arm* of every run also proves the fixture is genuinely known-bad: it
must retain all N rows and exceed 50 ms. If RED ever reports 100 rows, the
pinned fixture is stale and the orchestrator's integrity check fails first.

## Plain g++ reproduction (no CMake)

```bash
G=src/tests/yt-rss-bounded-gate
E=/tmp/ytrss-evidence; mkdir -p "$E"
python3 "$G/extract_rss_parse.py" --source src/modules/youtube/YouTubeBackend.cpp \
  --out "$E/rss_parse.inc" --meta "$E/product_meta.json"
g++ -std=c++17 -O2 -fno-sanitize=address,undefined -I"$G/red" -I"$G" \
  "$G/driver.cpp" -o "$E/red" $(pkg-config --cflags --libs Qt6Core)
g++ -std=c++17 -O2 -fno-sanitize=address,undefined -I"$E" -I"$G" \
  "$G/driver.cpp" -o "$E/green" $(pkg-config --cflags --libs Qt6Core)
python3 "$G/run_yt_rss_bounded_gate.py" --red-driver "$E/red" --green-driver "$E/green" \
  --red-fixture "$G/red/rss_parse.inc" --product-meta "$E/product_meta.json" --work-dir "$E/run"
```
