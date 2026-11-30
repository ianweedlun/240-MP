# vc-plan-total-overflow-gate

Checked-in two-sided CTest for `VC-PLAN-TOTAL-OVERFLOW-01`: an oversized
`minutes` value in a hand-edited persisted channel JSON used to overflow the
`int` accumulator in `DayPlan::totalMinutes()`, publish a negative
`plan["totalMinutes"]` to the QML plan screen, and make `DayPlan::isValid()`
drop a fully populated plan.

## What it tests

`ctest -R vc-plan-total-overflow-gate` runs one executable, `driver.cpp`, linked
against the **shipped** virtual-channels product objects. It therefore tracks
the product code, not a paraphrase of it. The two arms are:

| arm | input path | hardening it guards |
|-----|------------|---------------------|
| DIRECT | oversized blocks handed straight to `vchan::DayPlan` | widened/saturating accumulator in `ScheduleGenerator.cpp` |
| PERSISTED | oversized `minutes` in a real `channels.json`, read through `readPlans()` and published by `channel_plans()` | read-time `[1,1440]` clamp in `VirtualChannelsBackend.cpp` |

Both arms assert the value at the published consumer field
(`plan["totalMinutes"]`), not just the helper's return. PERSISTED reads that
field off a real `VirtualChannelsBackend::channel_plans(3)` call; DIRECT uses
the same one-line recording the product performs in `channel_plans()`.

### Cases

- KNOWN-BAD DIRECT: `715827883 x3` and `1073741823 + 1073741824 + 1` must
  publish `INT_MAX`, stay valid, and never publish a negative number.
- KNOWN-BAD PERSISTED: the same values on disk must clamp into `[1,1440]`:
  `715827883 x3 -> 1440 x3 -> 4320`; `1073741823+1073741824+1 ->
  1440+1440+1 -> 2881`. Both publish a positive, valid plan — never a
  negative wrap, never `INT_MAX`, never a dropped plan. Reverting the read-time
  clamp publishes `INT_MAX` here.
- HEALTHY: `30+60+90 -> 180` on both arms; invalid blocks `0/-5` are skipped;
  a blockless plan is `0` and invalid; the accumulator boundary
  `1073741823+1073741824+0 -> INT_MAX` stays valid.

## Run

```bash
cmake -S . -B build-test -DBUILD_TESTS=ON
cmake --build build-test --target vc-plan-total-overflow-gate-tests -j4
ctest --test-dir build-test -R vc-plan-total-overflow-gate --output-on-failure
```

The test is registered under `BUILD_TESTS`, the same option CI uses, so it runs
in both CI lanes without any extra flag.

## Control runs (prove the gate discriminates)

The driver links the shipped product objects, so reverting a product hunk and
rebuilding makes the corresponding arm fail. Confirmed locally:

```bash
# 1) Revert the accumulator hunk in ScheduleGenerator.cpp:totalMinutes() to
#    `int total = 0;` with a bare `return total;` (no qint64, no saturation).
# 2) Rebuild and run: DIRECT red/edge publish a negative total -> MUST fail.
cmake --build build-test --target vc-plan-total-overflow-gate-tests -j4
ctest --test-dir build-test -R vc-plan-total-overflow-gate   # MUST fail
git checkout -- src/modules/virtual_channels/ScheduleGenerator.cpp

# 3) Revert the read-time clamp hunk in VirtualChannelsBackend.cpp:readPlans()
#    to `block.minutes = bo.value("minutes").toInt(0);`.
# 4) Rebuild and run: PERSISTED publishes INT_MAX, not 4320/2881 -> MUST fail.
cmake --build build-test --target vc-plan-total-overflow-gate-tests -j4
ctest --test-dir build-test -R vc-plan-total-overflow-gate   # MUST fail
git checkout -- src/modules/virtual_channels/VirtualChannelsBackend.cpp
```

Observed on this tree: accumulator reverted -> 8 failed checks; clamp reverted
-> 6 failed checks; both restored -> 1/1 passed.

The wider UBSan proof (four compiled arms, signed-overflow handler count,
sabotage arm) stays in the scratch lab gate; this checked-in test is the
permanent behavioural regression that CI runs on every push.
