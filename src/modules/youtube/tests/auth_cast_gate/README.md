# YT-AUTH-EXPIRES-CAST-UB-01 — checked-in two-sided regression gate

Proves the defect in the persisted OAuth `expires` `double → qint64` cast and
that the guarded load fixes it. Fully self-contained: every input is a checked-
in fixture, every pin is a checked-in file with a hard sha256 assertion, the
clock is fixed, and all paths are derived from this directory. It does not read
a scratch directory, a worktree, or the live product source, so its verdict is
identical before and after the product fix lands.

## What is pinned (and never edited)

| File | sha256 | What it is |
|---|---|---|
| `pin_cast.inc` | `1b3f4d0a580baa01943e2cd4e19f9941d2da33c6f73ce67d327ec90bc898288d` | verbatim pre-fix cast line, `7703a5e:src/modules/youtube/YouTubeBackend.cpp:1886` (dev tip `831b9b3c:1899`, line text unchanged) |
| `pin_access_expired.inc` | `c9ce4c1e2464e57a3be20b581b44eb62d5a14252460d583f7830a3f12a77d91d` | verbatim `accessExpired()` block, `YtAuthGate.h:43-48` |
| `YtAuthGate.h` | `0a9e447a72c1a2dadefe100482612c544a37a41b3fd95271670af7759b5cc1de` | verbatim consumer header, unchanged from pin base through dev tip |

The oracle also cross-checks each pinned file byte-for-byte against
`git show 7703a5e:<path>` from the repo's own history when that object is
present (a shallow clone skips this; the sha256 assertions remain the hard
gate).

## Arms

| Arm | Compile defines | Sanitizers | Role |
|---|---|---|---|
| `red_plain` | `ARM_RED` | none | pinned cast: `INT64_MIN` poison, wrong decisions |
| `red_ubsan` | `ARM_RED` | float-cast + signed-overflow, abort | one runtime error per known-bad input |
| `red_asan` | `ARM_RED` | ASan only | ASan/LSan hygiene on the RED shape |
| `green_plain` | guarded load | none | deterministic reject, no poison |
| `green_ubsan` | guarded load | float-cast + signed-overflow, abort | zero diagnostics; **no float-cast handler symbol at all** |
| `green_asan` | guarded load | ASan + UBSan + float-cast | ASan/LSan clean, zero UBSan |
| `discrim_plain` | `ARM_GREEN`, pinned cast substituted | none | must reproduce the RED poison |
| `discrim_san` | `ARM_GREEN`, pinned cast substituted | float-cast + signed-overflow | must reproduce the UBSan report |

A distinct binary per arm avoids stale-object cross-talk. Each case runs in
its own process because libubsan dedups identical reports from one source
location.

`red_ubsan` and `discrim_san` carry
`__ubsan_handle_float_cast_overflow_abort`; the guarded GREEN arms carry **no**
float-cast handler. The oracle checks the symbols with `nm` before trusting any
"no diagnostic" result, and asserts the abort handler is absent from both GREEN
arms.

## Cases

Known-bad `expires` (must fail on RED, fixed on GREEN): `1.7e308`,
`-1.7e308`, `9.3e18`.

Controls: finite future/past epochs, `0`, negative, missing, string and bool
`expires`, fractional `1.5` (truncates to `1`), the inclusive `9e15` cap and its
±1 neighbours, second-load no-op (`ensureAuthLoaded()`), `saveAuthFile()`
round-trip of a valid epoch, and `signedIn()` with/without a refresh token.
The `signed_in_no_refresh` field is the canary for "a garbage credential is
reported live without a refresh token": RED reports `1` on all three known-bad
inputs, GREEN reports `0`. With a refresh token, both arms stay signed in so
the refresh path is armed. The 4000-load RSS loop is reported as evidence that
this is a UB/decision defect, not a leak.

## Run it

Fast local path (compiles the eight arms with `g++` + `pkg-config Qt6Core`,
then drives every case — no full project configure):

```
cd <repo>
python3 src/modules/youtube/tests/auth_cast_gate/check_gate.py \
  --bindir build-yt-auth-cast --build --mode all --verbose
```

CMake / CTest matrix (opt-in, off in normal builds):

```
cmake -S . -B build-yt-auth-cast -DBUILD_YT_AUTH_EXPIRES_CAST_GATE=ON \
  -DBUILD_TESTS=ON -DCMAKE_BUILD_TYPE=Debug
cmake --build build-yt-auth-cast -j4
ctest --test-dir build-yt-auth-cast -R '^yt-auth-expires-cast-gate-' --output-on-failure
```

Five CTest entries: `yt-auth-expires-cast-gate-{pin,plain,ubsan,asan,discrim}`.
`BUILD_TESTS=ON` is mandatory — without it ctest reports "No tests were found"
and exits 0. Configuration fails loudly on a compiler without GCC/Clang
sanitizer support, so the gate can never silently become a passing no-op.

Expected: GREEN arm of the oracle prints `GATE PASSED (mode=all, 17 cases,
expect_red=False)`. Each arm's `--mode` entry passes independently. Run
`check_gate.py --bindir <dir> --mode ubsan --expect-red` against a build whose
GREEN source is the substituted pre-fix cast to see the discrimination arm
flip the GREEN expectations and fail.

`--build` writes only to the directory named by `--bindir`; use a fresh path
for each build. Nothing is written into the source tree.
