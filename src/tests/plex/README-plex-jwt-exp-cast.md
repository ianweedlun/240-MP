# PLEX-JWT-EXP-CAST-UB-01 — checked-in two-sided CTest

Regression gate for the unguarded `double → qint64` casts in
`PlexBackend::jwtExpClaim()` and `PlexBackend::checkAndRefreshOnStartup()`.
An out-of-range finite double casts to `INT64_MIN`; the `exp - 86400` consumer
then overflows to a large positive value, so startup takes the wrong branch and
**skips** proactive refresh (`DECISION=PROCEED`).

The gate is self-contained: it compiles sha256-pinned pre-fix blocks, not the
live product source, so it keeps discriminating after the fix lands.

## Files

- `plex-jwt-exp-cast-pins.txt` — verbatim blocks, hash-annotated.
  - `jwtExpClaim`, `PlexBackend.cpp:418-426`,
    sha256 `51d974810c8d4174fb5cf9a7b8a1b889b1c1b3b5580e699d7eb16b2702d24faa`
  - cast + decision, `PlexBackend.cpp:570-601`,
    sha256 `acabd3eb446a6644bf01ba987db2acf28dc3d7e693cf094052e6670eb8791180`
  - Both pins were taken from the pre-fix RC tip `7703a5e9449113603af84848248f8e4b509b3127`.
- `PlexJwtExpCastDriver.cpp.tmpl` — offscreen Qt Core driver scaffolding plus
  the two `@@JWTEXP@@` / `@@CASTDEC@@` injection points.
- `generate_plex_jwt_exp_cast.py` — verifies both pin hashes, generates the
  RED source verbatim, derives GREEN by exactly two guarded cast substitutions,
  and proves byte identity (RED contains both pinned blocks; rebuilding GREEN
  backwards reproduces RED exactly).
- `run_plex_jwt_exp_cast_case.py` — runs all 15 inputs through the three arms
  and asserts every acceptance condition; writes JSON/text evidence.

## Arms

| Binary | Source | Sanitizer | Purpose |
|---|---|---|---|
| `plex-jwt-exp-cast-red-plain` | pinned verbatim | none | wrong-branch proof without UBSan |
| `plex-jwt-exp-cast-red-san` | pinned verbatim | explicit float-cast + signed-overflow | UB proof |
| `plex-jwt-exp-cast-green-san` | pinned blocks, two guarded casts | same explicit sanitizers | fixed behavior, zero UB |

GREEN's guard rejects non-double, non-finite, negative, and `>= 2^63` values and
returns 0 (expired). Nothing else differs between RED and GREEN.

Sanitized arms compile with explicit
`-fsanitize=float-cast-overflow,signed-integer-overflow` because GCC 15.3's
`-fsanitize=undefined` bundle emits **no** float-cast handler
(`nm … | grep -c float_cast` = 0). The gate asserts the handler proof directly:
`red_plain` = 0, `red_san` = 1, `green_san` = 1.

## Cases (15)

Bad inputs (must discriminate):

- `jwt_exp = 1.7e308`
- `jwt_exp = -1.7e308` — mandatory; never drop or soften this case
- JWT payload `{"exp":1.7e308}`

Controls (must pass identically on all arms): valid future, past, exactly 24 h
boundary, just outside boundary, missing/empty token, empty auth object, valid
JWT with no `jwt_exp`, malformed JWT, empty JWT payload, non-double string,
fractional in range, negative in range.

Acceptance asserted by the orchestrator:

- RED plain: `DECISION=PROCEED` on all three bad inputs, zero UBSan.
- RED sanitized: exactly two reports per bad input — one float-cast overflow at
  the cast and one signed overflow at `-9223372036854775808 - 86400`.
- GREEN sanitized: `DECISION=REFRESH` on all three bad inputs and zero UBSan on
  every input; all controls keep their original decisions on every arm.

## Run

```sh
cmake -B build-test -DBUILD_TESTS=ON
cmake --build build-test --target plex-jwt-exp-cast-probe-red-plain \
  plex-jwt-exp-cast-probe-red-san plex-jwt-exp-cast-probe-green-san -j4
ctest --test-dir build-test -R plex-jwt-exp-cast --output-on-failure
```

Evidence lands in `<build-dir>/plex-jwt-exp-cast-evidence/`.

The CTest is registered on Linux/GCC only: the float-cast handler assertion and
the `nm` symbol spelling are toolchain-specific, and the defect was reproduced
on GCC 15.3. No Qt Quick, mpv, network, or Pi is involved.

## Re-pin audit

To re-prove the pins are cmp-identical to the recorded pre-fix source:

```sh
git show 7703a5e9449113603af84848248f8e4b509b3127:src/modules/plex/PlexBackend.cpp \
  > /tmp/plex-jwt-exp-cast-prefix.cpp
python3 src/tests/plex/generate_plex_jwt_exp_cast.py \
  --pins src/tests/plex/plex-jwt-exp-cast-pins.txt \
  --template src/tests/plex/PlexJwtExpCastDriver.cpp.tmpl \
  --out-dir /tmp/plex-jwt-exp-cast-generated \
  --source /tmp/plex-jwt-exp-cast-prefix.cpp
```

Any hash drift, line-range drift, or deviation beyond the two guarded cast
sites aborts generation instead of silently compiling a stale gate.
