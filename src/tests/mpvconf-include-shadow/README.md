# mpvconf-include-shadow-guard

Checked-in two-sided CTest for `MPV-CONF-INCLUDE-SHADOW-01`: a Settings edit to
a managed playback option is written to `mpv.conf` but silently shadowed when
a later `include <file>` assigns the same option. `effectiveTokens()` follows
the include, so the UI snaps back to the included value.

## What the gate does

`ctest -R mpvconf-include-shadow-guard` runs one orchestrator
(`run_mpvconf_include_shadow_guard.py`) over two driver binaries built from
the same `driver.cpp` and case table:

| arm | sources | expected behavior |
|-----|---------|-------------------|
| RED | `red/MpvBasicOptions.cpp` + `red/MpvBasicOptions.h`, sha256-pinned verbatim pre-fix sources at `7703a5e` | every managed key still shows the included token |
| GREEN | the shipped `src/util/MpvBasicOptions.cpp` + `.h` | every managed key shows the token just written by `setUiValue()` |

Both arms call the real consumer pair in-process: `mpvopts::setUiValue()` then
`mpvopts::effectiveTokens()` on the same fixture path. GREEN is the product
source, not a scratch patch; dropping the re-assert-after-last-include fix
makes this test fail. RED is pinned and hash-checked, so the defect cannot be
hidden by weakening the assertion or relinking RED from fixed text.

Cases: four discriminators (`audio_gain`, `replaygain`, `deinterlace`,
`audio_channels`, each using its real conf-option and menu-token mapping) plus
four controls (no include → in-place edit, key absent → append after include,
config with no managed keys → byte-identical no-op, unknown token → rejected
and byte-identical). Controls are asserted byte-identical on both arms.
`include=<file>` is recorded in the result JSON as information only. The audit
decision (`t_913ebda6`) is to document that spelling as a known limitation with
no parser behavior change, so neither arm asserts its token.

Evidence JSON and fixture files land in
`<build>/mpvconf-include-shadow-evidence/{red,green}/`.

## Run

```bash
cmake -S . -B build-shadow-guard -DBUILD_TESTS=ON
cmake --build build-shadow-guard -j4 --target mpvconf-include-shadow-guard-red mpvconf-include-shadow-guard-green
ctest --test-dir build-shadow-guard -R mpvconf-include-shadow-guard --output-on-failure
```

## Control run (prove the gate discriminates)

`MPCONF_PRODUCT_DIR` overrides where the GREEN arm reads its `MpvBasicOptions`
sources. The default is always the shipped `src/util`. Point it at the
pre-fix pin and the SAME test MUST fail — every shadow case reports the
shadowed token where the edit token was expected:

```bash
cmake -S . -B build-shadow-ctl -DBUILD_TESTS=ON \
  -DMPCONF_PRODUCT_DIR=$PWD/src/tests/mpvconf-include-shadow/red
cmake --build build-shadow-ctl -j4 --target mpvconf-include-shadow-guard-red mpvconf-include-shadow-guard-green
ctest --test-dir build-shadow-ctl -R mpvconf-include-shadow-guard
# expected: nonzero exit, "GREEN effective token ... -- re-assert ... missing"
```
