# JSONSTATE-READ-QUARANTINE-AMPLIFY-01 gate

Two-sided CTest gate for the bounded local state-file read + quarantine in
`src/util/JsonStateFile.h`.

## Arms

- **RED** — the three pre-fix functions (`quarantineRaw`, `load`,
  `recoverStringField`) verbatim from pin
  `7703a5e9449113603af84848248f8e4b509b3127`, stored as
  `jsonstate_read_quarantine/red_extract.inc`. sha256
  `dfeedac6672853cc307ef3f874cca5077d40371a5fd453d958d00abcfe3464a5`, 2601 B.
  The orchestrator checks that pin; on a full checkout it also re-extracts the
  three line ranges with `git show` and compares byte-for-byte. This arm is a
  permanent negative control: it must **fail** the bounded gate at every size.
- **GREEN** — the product header under test, compiled straight from
  `src/util/JsonStateFile.h`. It must **pass**.

No full-size fixture is committed. `driver.py` generates the 1/8/16/64 MiB
corrupt JSON files at runtime in a temporary evidence directory.

## Gate

For each of 1, 8, 16 and 64 MiB, with a 20 ms same-thread heartbeat timer, the
two arms assert different shapes for an **oversize** file (either arm's
expectation pins its contract):

| assertion | RED (pre-fix readAll) | GREEN (fixed) |
|---|---|---|
| load status | `ParseError` | `ReadError` |
| quarantine marker | present | absent |
| live file | quarantined/preserved truncated | present at full original size |
| bytes retained in `LoadResult::raw` | <= 64 KiB (FALSE: readAll) | empty |
| quarantine bytes on disk | <= 64 KiB + 256 B (FALSE: full copy) | 0 |
| peak RSS delta | <= 24 MiB | <= 24 MiB |
| max same-thread heartbeat gap | <= 60 ms | <= 60 ms |
| `deviceId` recovered from raw | `recoverable-device-id` | empty (raw cleared) |

RED must **fail** the gate at every size (its `readAll` reads and copies the
whole file, overshooting the budget); GREEN must **pass** — an oversize file is
classified `ReadError` and left byte-for-byte intact with no quarantine
(STATE-OVERSIZE-VALID-CLOBBER-01), so it is never parsed, copied or scanned.

Six behavior controls run on **both** arms: `valid` (two round-trips),
`corrupt` (first-incident rename + routine save refused), `explicit` (explicit
save replaces quarantine), `missing`, `readerror` (000 mode), `repeat` (first
quarantine kept, one timestamped sibling). Small-file semantics are unchanged:
first incident renames with no byte copy, repeat keeps the first quarantine,
explicit save replaces it, routine save after quarantine is refused.

A separate ASan+UBSan binary runs correctness-only spot checks (three controls
and the 1 MiB RED oversize case); RSS is sampled on the plain binary because
ASan quarantine distorts peak RSS. The `__asan` symbol must be present.

CTest exits 0 only when RED fails all four sizes, GREEN passes all four, all 12
control rows pass, the RED provenance matches, and the sanitizer spot-checks are
clean. A regression in the product header makes GREEN fail and ctest go red.

## Run

```sh
cd <worktree>
cmake -S . -B build-test -DBUILD_TESTS=ON
cmake --build build-test -j4
ctest --test-dir build-test -R jsonstate-read-quarantine --output-on-failure
```

The test is `RUN_SERIAL` because the heartbeat bound is timing-sensitive. To
keep the evidence:

```sh
JSONSTATE_GATE_EVIDENCE_DIR=/home/ian/.hermes/cache/evidence/<case> \
  ctest --test-dir build-test -R jsonstate-read-quarantine --output-on-failure
```

`results.json` and `gate-table.md` land in that directory. The driver prints
`RESULT_JSON=<path>` on stdout either way.

## Caveats

- Synthetic corrupt fixture only; a naturally oversized auth/config state file
  was not reproduced.
- The heartbeat gap is inferred from the synchronous load window (no Qt timer
  callback can fire on a blocked thread), not observed as a dropped callback.
- Pi timing scaling is unmeasured; the thresholds come from one x86_64
  Qt 6.11.2 host with canary calibration. Counters (quarantine bytes, raw size)
  are the primary gate.
