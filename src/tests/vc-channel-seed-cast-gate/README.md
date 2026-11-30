# vc-channel-seed-cast-gate

Checked-in two-sided regression for **VC-CHANNEL-SEED-CAST-UB-01**: the
unchecked `static_cast<quint32>(...toDouble(channelNumber))` at
`src/modules/virtual_channels/VirtualChannelsBackend.cpp:2230` in pinned RC tip
`7703a5e9449113603af84848248f8e4b509b3127`.

Run it with:

```
cmake -S . -B build -DBUILD_TESTS=ON
cmake --build build -j4
ctest --test-dir build -R vc-channel-seed-cast-gate --output-on-failure
```

## What the two arms are

Both arms compile `driver.cpp` and the same `cases.h`; only `gate_seed.h`
differs. `run_gate.py` asserts GREEN passes and RED fails on all six known-bad
inputs, so a weakened assertion cannot make the gate green.

* **GREEN** links the shipped virtual-channels product objects and calls the
  extracted seam `vchan::sanitizedSeed(const QJsonValue &, quint32)`. It also
  calls the shipped `vchan::serializeSchedule()` for the persistence arm.
* **RED** replaces the seam with the sha256-pinned pre-fix expression
  (`red/gate_seed.h`, pin `f3a9bfa559061beb1aeab23c56ba78c9e5704e649f8ebb9e1a449b2f680585fb`).
  The product line it paraphrases hashes to
  `733aa9f2c07e4f472d7e345c3bea105ab65cb96c6b6afb1f27ffd460585b96c2` at the
  pinned tip.

`driver.cpp` includes `<gate_seed.h>` with angle brackets on purpose: a quoted
include would resolve the header beside the driver and both arms would compile
the GREEN parser.

## Cases

| input | expected `def.seed` |
|---|---|
| `1.7e308`, `-5`, `4294967296` | fallback (`channelNumber`) |
| NaN, +inf, -inf | fallback |
| `4294967295` | `4294967295` |
| `42` / `0` / `-0.0` | `42` / `0` / `0` |
| absent key | `7` |
| JSON string `"90000"` | `7` (legacy `toDouble` fallback, not UB) |
| `3.9` | `3` (documented truncate-to-integer policy) |
| `1.7e308` / absent with fallback `3` | `3` (proves fallback is the channel number) |

Each case also asserts the first `std::mt19937` draw matches a reference value
(recorded in `cases.h`), and the accepted ones assert that `serializeSchedule()`
writes `double(def.seed)` and that reloading that value through the parser
returns the same seed. Reference draws came from a standalone `std::mt19937`
probe compiled with GCC 15.3: `7 -> 327741615`, `42 -> 1608637542`,
`0 -> 2357136044`, `3 -> 2365658986`, `4294967295 -> 419326371`.

NaN/inf cannot go through a JSON document (Qt rejects them), so those cases
exercise the parser on an in-memory `QJsonValue` only. Every other case is also
written to `channels.json` inside a `QTemporaryDir` dataRoot and re-read, so no
real user profile is touched.

## Negative control

`run_gate.py` writes `green.log` and `red.log` under
`<build>/vc-channel-seed-cast-gate-evidence/`. If RED ever passes, or fails on
fewer than the six known-bad inputs, the test fails. If the fix is reverted in
the product tree, GREEN starts failing exactly like RED.
