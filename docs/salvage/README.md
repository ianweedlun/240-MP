# Salvage: the 2026-12-03 local-clone working tree

Recovered from `/home/ian/src/240-MP` while it was 63 commits behind `origin/dev`
with 4 modified tracked files and 4 untracked paths sitting uncommitted. That
clone was the reason a real fix (WEATHER-MUSIC-SPAWN-FAIL-01) appeared to be on
a branch for three days while it was actually only in this dirty tree.

Nothing here is validated and nothing runs in CI yet — these files are inert
until a card wires them up.

## What is in here

- `docs/salvage/2026-12-03-local-clone.patch` — the exact `git diff HEAD` from
  the stale clone: a YouTube bounded-reply-body change with its changelog entry,
  a virtual-channels schedule mtime cache, a `MoveChannelRollback` test hook, and
  the CMake wiring for the two fixture gates below.
- `src/tests/jsonstate-oversize-valid-clobber/` — STATE-OVERSIZE-VALID-CLOBBER-01
  two-sided gate: a sha256-pinned verbatim copy of the shipped `JsonStateFile.h`
  (which classifies a >64 KiB state file as ParseError and quarantines then
  deletes it, clobbering a fully valid file) as the RED arm, the fixed header as
  GREEN.
- `src/tests/mpvconf-include-shadow/` — the mpv config include-shadow gate,
  same two-sided shape (a `MpvBasicOptions` copy that resolves an included
  config into the wrong root as RED).
- `src/modules/virtual_channels/tests/MoveChannelRollbackTest.cpp` — the test
  body referenced by the patch's `runMoveChannelRollbackTests()` hook.

## State

The patch applied cleanly to `origin/dev` for everything except `CMakeLists.txt`,
which has moved since the clone went stale. The untracked fixtures are committed
here; their CMake targets are NOT. Reviving any of this means re-doing that
wiring against current `CMakeLists.txt` and running the gates two-sided (they
must fail on the RED arm) before it counts as landed.
