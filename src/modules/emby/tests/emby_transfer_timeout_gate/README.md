# emby-transfer-timeout-gate

Checked-in two-sided CTest for `EMBY-SIGNIN-TIMEOUT-01`. A peer that accepts
TCP and withholds the HTTP response used to leave all four Emby sign-in/Connect
requests with no terminal event, so the wizard could wait forever.

Both arms compile the **same** `driver.cpp` against a real
`QNetworkAccessManager` and a real loopback `QTcpServer`. Only the four
request+handler blocks on the include path differ:

| arm | source | expected behavior |
|-----|--------|-------------------|
| RED | `red/emby_ops.h`, sha256-pinned verbatim slice of `EmbyBackend.cpp` at `7703a5e` | no terminal event in 7000 ms |
| GREEN | generated from shipped `src/modules/emby/EmbyBackend.cpp` by `extract_emby_ops.py` (four real 5000 ms transfer timeouts) | one bounded terminal error at ~5 s, no credential state change, no live reply |

Qt reports an inactive transfer as `TimeoutError` (4) on Qt 6.11 and
`OperationCanceledError` (5) on Qt 6.4/6.7. The product's terminal message is
the same on both paths, so the gate asserts the message plus an observed wait of
at least 80 % of the shipped 5000 ms budget; an immediate cancel or cleanup
abort cannot borrow error 5 and pass.

The RED fixture is checked in and hash-verified at test time. The GREEN header
is generated at build time; a missing timeout or a changed block count breaks
the build, and later source drift breaks the test-time equality check.

## Run

```bash
cmake -S . -B build-test -DBUILD_TESTS=ON
cmake --build build-test -j4
ctest --test-dir build-test -R emby-transfer-timeout-gate --output-on-failure
```

`QT_QPA_PLATFORM=offscreen` is set by the CTest property. Evidence (per-case
driver output plus `results.json`) lands in
`<build>/emby-transfer-timeout-gate-evidence/`.

## Contract

Four stall cases cover `authenticate`, `connect_authenticate`,
`fetchConnectServers` and `connect_select_server`:

- RED: zero events, one request issued, no credential state set, no live reply
  after cleanup, elapsed >= 6300 ms.
- GREEN: exactly one error event with the documented message prefix (`CONNECTION
  FAILED:`, `FAILED TO LOAD SERVERS:`, `SERVER EXCHANGE FAILED (HTTP 0)`), one
  request, no credential state set, no live reply, elapsed >= 4000 ms.

Eight controls must be green on **both** arms: healthy JSON for each of the four
ops, HTTP 401 on both sign-in forms, a malformed auth body, and a refused
connection. Controls assert success/failure signals, no stray error event and
zero live replies after cleanup.

The orchestrator also checks that the two driver binaries differ, so a wiring
mistake that compiles both arms from the same header cannot read as a pass.

## Prove the gate discriminates

```bash
cmake -S . -B build-emby-ctl -DBUILD_TESTS=ON -DEMBY_GATE_GREEN_PRE=ON
cmake --build build-emby-ctl -j4
# With the default 'fixed' expectation this MUST fail (GREEN no longer times out):
ctest --test-dir build-emby-ctl -R emby-transfer-timeout-gate
# With the control expectation it MUST pass:
python3 src/modules/emby/tests/emby_transfer_timeout_gate/run_gate.py \
  --red-driver build-emby-ctl/emby-transfer-timeout-gate-red \
  --green-driver build-emby-ctl/emby-transfer-timeout-gate-green \
  --red-fixture src/modules/emby/tests/emby_transfer_timeout_gate/red/emby_ops.h \
  --green-source build-emby-ctl/emby-transfer-timeout-gate/green/emby_ops.h \
  --product-source src/modules/emby/EmbyBackend.cpp \
  --work-dir /tmp/emby-gate-ctl --expect defect
```

Sanitizer coverage is the verification sweep's job, not this ctest entry:
`detect_leaks=1` is rejected on the macOS CI lane. Keep the always-on gate to
the two behavioral arms.

## Scope

Test-only change. Product fix lives in `src/modules/emby/EmbyBackend.cpp`.
