# jsonstate-oversize-valid-clobber

Checked-in two-sided CTest for `STATE-OVERSIZE-VALID-CLOBBER-01`: the shipped
`JsonStateFile::load()` treats a state file larger than the 64 KiB read budget
as a `ParseError`, quarantines the truncated prefix and _deletes the live file
in the process_. When that file is a **fully valid** JSON object (a legitimate
2xx KB auth/config file), the delete destroys intact state; a downstream
`saveConfig()` on `{}` or a re-auth on `Missing` silently replaces it.

This test pins that defect shape. It FAILS against the shipped header (the red
marker) and turns green once an oversize file is classified as `ReadError` and
left byte-for-byte untouched.

## What the gate does

`ctest -R jsonstate-oversize-valid-clobber` runs one orchestrator
(`run_jsonstate_oversize_valid_clobber.py`) over two driver binaries built from
the same `driver.cpp`:

| arm | header | expected behavior |
|-----|--------|-------------------|
| RED | `red/JsonStateFile.h`, sha256-pinned verbatim shipped header at `a4bfc04` (`02c01ba`) | valid_oversize **must not be clobbered** — today it FAILS (parse-error, live file deleted, 65563 B unparseable `.corrupt`) |
| GREEN | `green/JsonStateFile.h`, the fixed header (`fc13a26`) | valid_oversize: `read-error`, file intact, no `.corrupt`; corrupt_oversize: `read-error`, file intact |

Both arms run the real `jsonstate::load()` against a fixture set of four cases
in a fresh hermetic temp dir (no network, no writes outside the build tree):
`valid_small` (~2 KB valid JSON), `valid_oversize` (>64 KiB real valid JSON,
generated programmatically), `corrupt_small` (1 B), `corrupt_oversize`
(~200 KB garbage). The two "valid" fixtures are re-parsed by an **independent
parser** (Python `json`) and size-checked above the read budget before they are
trusted, so a valid file being destroyed is a genuine clobber, not a fixture
mislabel.

- The four fixtures are generated in the driver (`padObject`) and written out
  verbatim (`fixt_*.json`) for the independent re-parse.
- RED (shipped) must pass the **not-clobbered** invariant for `valid_oversize`
  and `corrupt_oversize`; while the header reproduces the clobber this fails,
  which is the red marker the gate wants today.
- GREEN (fixed) must return `read-error` with the file intact (full size, no
  `.corrupt`) for both oversize cases.
- Negative controls: `valid_small` and `corrupt_small` must be byte-identical
  between the arms (same status, same quarantine size, same live-file outcome),
  so the guard cannot weaken existing quarantine behavior.

The header pins are hash-checked at runtime, so RED cannot be relinked from
fixed text and GREEN cannot silently drift.

Evidence (status lines, `cases.json`, `fixt_*.json`) lands in
`<build>/jsonstate-oversize-valid-clobber-evidence/{red,green}/`.

## Run

```bash
cmake -S . -B build-oversize -DBUILD_TESTS=ON
cmake --build build-oversize -j4 --target \
  jsonstate-oversize-valid-clobber-red jsonstate-oversize-valid-clobber-green
ctest --test-dir build-oversize -R jsonstate-oversize-valid-clobber --output-on-failure
# expected TODAY: nonzero exit, FAIL naming valid_oversize + the 65563 B marker
```

## Control run (prove it turns green on the fix)

Swap the RED arm's header for the fixed header in a scratch build to see the
gate flip green (this is what happens once the fix ships in the product):

```bash
cp green/JsonStateFile.h /tmp/JsonStateFile.h
# point RED's include dir at the fixed copy via a one-off build dir, e.g. by
# editing the red/ include path target for a local configure
```
