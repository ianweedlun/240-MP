# WEATHER-NET-QROUND-UB-01 two-sided gate

Checked-in regression for the unguarded `double -> int` conversions on network
weather JSON. Five arm binaries, 21 named cases, one process per case so an
assert abort or a sanitizer report cannot suppress another case.

## What is pinned

Three byte-verbatim pre-fix slices from the unfixed tip (`7703a5e`, byte-identical
at the live tip `f5584ad`), each sha256-checked in `CMakeLists.txt` at configure
time and again in `check_gate.py` at test time:

| File | Upstream slice | sha256 |
|---|---|---|
| `pin_current.inc` | `WeatherBackend.cpp:1096-1116` | `d1868761…66523` |
| `pin_nws.inc` | `WeatherBackend.cpp:1300-1333` | `09f80bbe…67d3a6` |
| `pin_cardinal.inc` | `WeatherCodes.h:249-258` | `20c44188…e64` |

RED compiles **only** those blocks. No product source reaches a RED target.

## What GREEN compiles

`guard.h` includes the real product `WeatherCodes.h` and delegates to
`wxcodes::netNumber()`, `wxcodes::boundedRound()` and `wxcodes::cardinal()`.
`green_driver.cpp` mirrors the two shaping blocks using those helpers. The
oracle additionally asserts that the product source still calls the helpers at
every network value site, that the old unguarded expressions are gone, and
that the only remaining `qRound(` in `WeatherBackend.cpp` is the local
`m_musicApplied` value (not network-fed).

`1.7e308` is a **finite** double: Qt's guards against `NaN`/`Infinity` do not
stop it. It must be rejected by the finite/range check before the cast.

## Cases

- 11 known-bad: `1.7e308` on temperature, humidity, dew point, wind direction,
  wind speed, visibility, UV index (Open-Meteo current) and humidity, wind
  direction, wind speed, visibility (NWS overlay).
- 10 controls: normal current/NWS values, zero, missing key, empty payload,
  negative bearing with modular wrap to `NW`. Controls must be identical on
  both arms.

## Arms and modes

| Arm | Build | Known-bad evidence |
|---|---|---|
| `weatherq_red_plain` | `-DQT_NO_DEBUG` | `INT_MIN` persisted, bearing reads `N` instead of `SSE` |
| `weatherq_red_ubsan` | `-DQT_NO_DEBUG` + UBSan | one `float-cast-overflow` diagnostic per case |
| `weatherq_red_debug` | asserts + UBSan | `Q_ASSERT` abort |
| `weatherq_green_plain` | guarded | bounded fields, no sanitizer output |
| `weatherq_green_ubsan` | guarded + UBSan | bounded fields, zero diagnostics |
| `weatherq_green_asan` | guarded + ASan | bounded fields, ASan/LSan clean |

CTest entries: `weather-qround-gate-{pin,plain,ubsan,debug,asan}`.

## Run

```bash
cmake -S . -B build-gate -DBUILD_TESTS=ON -DBUILD_WEATHER_QROUND_GATE=ON
cmake --build build-gate --parallel 4
ctest --test-dir build-gate -R weather-qround-gate --output-on-failure
```

## Discrimination proof

Build a second tree with `-DGATE_UNGUARDED=ON`. That compiles the GREEN arm
with the raw pre-fix conversions (still no scratch path, no product edit):

```bash
cmake -S . -B build-gate-red -DBUILD_TESTS=ON \
    -DBUILD_WEATHER_QROUND_GATE=ON -DGATE_UNGUARDED=ON
cmake --build build-gate-red --parallel 4
python3 src/modules/weather/tests/weather_qround_gate/check_gate.py \
    --bindir build-gate-red/src/modules/weather/tests/weather_qround_gate \
    --mode plain --expect-red        # must PASS: pre-fix shapes observed
python3 src/modules/weather/tests/weather_qround_gate/check_gate.py \
    --bindir build-gate-red/src/modules/weather/tests/weather_qround_gate \
    --mode plain                     # must FAIL: guarded shape required
```

## Adjacent sites

The fix deliberately shares the same helpers with other network-fed values in
`WeatherBackend.cpp`: multi-location Open-Meteo rows, the other-location NWS
overlay, US AQI and forecast lo/hi. Those are the same UB class and the same
JSON shapes but different QML consumers. They are **not** added to the
confirmed 11-case behavioural contract; the product-source assertions above
are what keep them covered. `qRound(m_musicApplied)` is a local volume value,
not network input, and is intentionally left alone.
