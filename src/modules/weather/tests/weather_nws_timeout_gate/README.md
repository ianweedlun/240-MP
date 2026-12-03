# weather-nws-timeout-gate

Checked-in two-sided CTest for `WEATHER-NWS-TIMEOUT-01`: a loopback peer that
accepts TCP and never answers used to leave all three NWS call sites with no
terminal event at all, so the weather view could wait forever.

Both arms compile the **same** `driver.cpp` against a real `QNetworkAccessManager`
and a real loopback `QTcpServer`. Only the `nwsRequest()` on the include path differs:

| arm | `nwsRequest()` source | expected behavior |
|-----|-----------------------|-------------------|
| RED | `red/nws_request.h`, sha256-pinned verbatim `WeatherBackend.cpp:176-180 @7703a5e` (`700c4a4a…b0a8`) | no `finished`, no `errorOccurred`, no state completion in 3000 ms |
| GREEN | generated from the shipped `src/modules/weather/WeatherBackend.cpp` by `extract_nws_request.py` (real 5000 ms transfer timeout) | bounded-timeout terminal error, exactly one `finished` and one `errorOccurred`, error surfaced, retry allowed, nothing applied, zero live replies |

Qt reports the transfer timeout differently by version: `TimeoutError` (4) on
the lab's Qt 6.11, `OperationCanceledError` (5) on Qt 6.4 (arm64 CI) and the
Qt 6.7 SDK (x86 CI). Both are accepted, but only alongside an observed wait of
at least 80 % of the product's 5000 ms transfer budget, so an immediate cancel
cannot borrow the code and pass.

The RED fixture is checked in and hash-verified at test time. The GREEN header
is generated from the product source at build time, so deleting the transfer
timeout from the fix breaks the build (`extract_nws_request.py` fails hard) and
any later source drift breaks the test-time equality check. Neither arm is a
scratch copy.

## Run

```bash
cmake -S . -B build-test -DBUILD_TESTS=ON
cmake --build build-test -j4
ctest --test-dir build-test -R weather-nws-timeout-gate --output-on-failure
```

`QT_QPA_PLATFORM=offscreen` is set by the CTest property and by the
orchestrator for direct runs. The orchestrator exits non-zero if either arm's
expectation is violated, either binary is missing, or the pins drift. Evidence
(case JSON + raw driver output) lands in
`<build>/weather-nws-timeout-gate-evidence/`.

## Contract

Three call-site shapes (`points`, `stations`, `observations/stations`):

- RED: `natural_finish=0`, `finished=0`, `errorOccurred=0`, `error_surfaced=0`,
  `applied=0`, `retry_allowed=0` after the full 3000 ms window. Counts are
  snapshotted **before** harness cleanup, so the cleanup abort cannot fake a
  terminal event.
- GREEN: `natural_finish=1`, `finished=1`, `errorOccurred=1`, `last_error` in
  `{4, 5}`, `error_surfaced=1`, `retry_allowed=1`, `applied=0`, zero live replies
  after cleanup, and elapsed >= 80 % of the product transfer budget.

Five controls must be green on **both** arms: healthy JSON applied once; 403
surfaces one error; malformed body handled with one error; connection refused
emits `errorOccurred` (error 1); five repeated healthy requests give five
finishes / five applies / zero live replies.

The orchestrator also checks that the RED and GREEN driver binaries differ, so
a wiring mistake that compiles both arms from the same header cannot read as a
pass.

## Prove the gate discriminates

Point the GREEN arm at the pinned pre-fix fixture and require the defect shape:

```bash
cmake -S . -B build-ctl -DBUILD_TESTS=ON -DWEATHER_NWS_GATE_GREEN_PRE=ON
cmake --build build-ctl -j4
# With the default 'fixed' expectation this MUST fail (GREEN no longer times out):
ctest --test-dir build-ctl -R weather-nws-timeout-gate
# With the control expectation it MUST pass:
python3 src/modules/weather/tests/weather_nws_timeout_gate/run_gate.py \
  --red-driver build-ctl/weather-nws-timeout-gate-red \
  --green-driver build-ctl/weather-nws-timeout-gate-green \
  --red-fixture src/modules/weather/tests/weather_nws_timeout_gate/red/nws_request.h \
  --green-source build-ctl/weather-nws-timeout-gate/green/nws_request.h \
  --product-source src/modules/weather/WeatherBackend.cpp \
  --work-dir /tmp/weather-nws-gate-ctl --expect defect
```

Sanitizer coverage is the verification sweep's job, not this ctest entry: the
ASan/UBSan/LSan arm uses `detect_leaks=1`, which is rejected on the macOS CI
lane. Keep the always-on gate to the two behavioral arms.

## Scope

Test-only change. No product behavior is altered; the fix itself lives in
`src/modules/weather/WeatherBackend.cpp` (commit `91bb642`).
