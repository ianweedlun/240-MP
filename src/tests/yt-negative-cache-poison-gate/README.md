# yt-negative-cache-poison-gate

Checked-in two-sided CTest for `YT-NEGATIVE-CACHE-TTL-OVERFLOW-01`: the shipped
`YtNegativeCache::freshFailureClass()` casts an untrusted, user-editable,
restart-persistent `failedAt` value from `youtube_resolve_failures.json`
straight into a `qint64` and adds the TTL to it. Two distinct failures live in
one predicate (`src/util/YtNegativeCache.h:71-75`):

1. **Signed-add wrap** — a representable-but-huge finite double near 2^63
   (`2^63 - 2^10 = 9223372036854774784.0`, a legal qint64; the JSON writer
   truncates to doubles) makes `failedAt + kNegativeCacheTtlS` wrap negative
   under UBSan and, on a release build, makes `nowEpoch >= negative`
   permanently true. The permanent-class verdict is silently dropped on every
   resolve → the resolver re-runs forever for that video.
2. **float->int cast overflow** — `1e308` trips `static_cast<qint64>` itself
   (`float-cast-overflow`, UB).

Plus a related wrong behavior on any *future* stamp (`failedAt > nowEpoch`):
RED returns the class (unverified suppression), so a desynced clock
permanently suppresses rather than guards.

## What the gate does

`ctest -R yt-negative-cache-poison-gate` runs one orchestrator
(`run_yt_negative_cache_poison_gate.py`) over **three binaries per arm**, all
built from the same `driver.cpp`:

| arm | `YtNegativeCache.h` source | plain -O2 | ubsan | asan |
|-----|----------------------------|-----------|-------|------|
| RED | `red/YtNegativeCache.h`, sha256-pinned verbatim shipped header (`97a5c6cc…`) | `wrap`→empty (silent permanent-refresh symptom), `future`→UNPLAYABLE | `wrap`/`poison` abort (the two defects) | every case clean, no leak |
| GREEN | the shipped `src/util/YtNegativeCache.h` | `wrap`/`poison`/`future` all reject empty | clean + rejects | every case clean |

GREEN is the product header, not a scratch copy. Reverting the fix in
`src/util/YtNegativeCache.h` turns GREEN red; replacing the RED fixture with
fixed text fails the fixture integrity check.

The 9 cases are exercised as subprocesses so a sanitizer abort maps to exactly
one (arm, case): `inside`, `boundary` (strict-at-TTL expiry), `past` (10×TTL),
`wrap` (2^63-2^10), `poison` (1e308), `future` (now+1000s), `missing_at`,
`missing_reason`, `transient` (NETWORK). Cases run against a fixed clock
`now = 1800000000000`, so both arms and every build mode see byte-identical
inputs.

Assertions:

- UBSan RED aborts on `wrap` and `poison` (nonzero exit or sanitizer report).
- UBSan GREEN is clean and rejects `wrap`/`poison`/`future` (empty class).
- Plain -O2 RED shows the real production path: `wrap`→empty (permanent-refresh
  dropped verdict) and `future`→`UNPLAYABLE` (permanent suppression).
- Plain -O2 GREEN rejects `wrap`/`poison`/`future`.
- In-ttl, strict-TTL-boundary, past-ttl, missing (at / reason) and transient
  controls are identical across both arms under plain -O2.
- ASan+LeakSanitizer is clean on every case, both arms.

## Run

```bash
cmake -S . -B build-negcache -DBUILD_TESTS=ON
cmake --build build-negcache -j4 --target \
  yt-negative-cache-poison-gate-red-plain \
  yt-negative-cache-poison-gate-red-ubsan \
  yt-negative-cache-poison-gate-red-asan \
  yt-negative-cache-poison-gate-green-plain \
  yt-negative-cache-poison-gate-green-ubsan \
  yt-negative-cache-poison-gate-green-asan
ctest --test-dir build-negcache -R yt-negative-cache-poison-gate --output-on-failure
```

`cmake --build` with `-j4` without the `--target` list also builds them (they
are `BUILD_TESTS`-gated, not in the default `all` target).

## Control run (prove the gate discriminates)

`YTNEG_PRODUCT_INCLUDE` overrides which header the GREEN arm compiles. The
default is always the shipped header; the override exists only for control
runs against pinned/guarded copies — e.g. point GREEN at the current (unfixed)
product header to watch the gate catch the live defect, or at a copy with only
one guard removed to confirm the corresponding case flips:

```bash
cmake -S . -B build-ctl -DBUILD_TESTS=ON \
  -DYTNEG_PRODUCT_INCLUDE=$PWD/src/tests/yt-negative-cache-poison-gate/red
cmake --build build-ctl -j4
ctest --test-dir build-ctl -R yt-negative-cache-poison-gate
```
