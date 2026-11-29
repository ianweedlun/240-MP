# VC-TOPUP-SCAN-STALL-01 two-sided gate

Checked-in regression for moving the virtual-channel top-up scan off the GUI
thread. Configure with `cmake -B build-test -DBUILD_TESTS=ON`, build all
targets, then `ctest --test-dir build-test -R vc-topup --output-on-failure`.
A configure without `BUILD_TESTS=ON` registers no cases.

## Structure

- `VcTopupGate.cpp` — one probe binary, two namespaces with identical shims:
  `gate::red` (sha256-pinned verbatim `7703a5e` bodies) and `gate::green`
  (the same bodies extracted from the working tree, linked against the real
  `vchan::TopUpScanRunner` / `probeSchedule` seam).
- `vc_topup_gate/baseline/*.inc` — the five verbatim slices and `manifest.json`
  (source path, git rev, line ranges, per-slice and combined sha256). The
  combined RED sha256 is `83e4ad9685e17f353e002368d8b87149ebc74b62fec30949d41b10dd160b0f26`.
- `vc_topup_gate/extract.py` — build-time extractor. Verifies the RED hashes,
  extracts GREEN bodies by signature with brace matching, and hard-fails on a
  missing or ambiguous anchor, a changed RED hash, or a missing runner seam
  signature. The generated harness copies of `ChannelSchedule::load` and
  `fromJson` carry one counter statement at the opening brace; the checked-in
  baseline stays byte-for-byte.
- `vc_topup_gate/gen_fixture.py` — cold/empty/zero-byte/truncated/missing/
  oversize fixtures, all files `chmod 0600`, in a per-case scratch dir.
- `vc_topup_gate/run_vc_topup_gate.py` — orchestrator: canary calibration,
  RED/FIXED assertions, controls, cancellation, sanitizer and anti-weakening
  locks. Writes JSON evidence into the per-case work dir.

## Cases

| Case | Assertion |
|---|---|
| `negative` | RED: N opens/parses/resolutions, heartbeat >= max(40, canary+40) ms, promote-time queue N, one regenerate. GREEN: `samples[0]` loads/parses/resolutions <= 256, all final counters N (async OK), heartbeat <= max(20, canary+20) ms, one regenerate. |
| `controls` | Empty, zero-byte, truncated, small, missing, tuned (`resolutions == 9`, first generated `2`, queue `8`), warm zero-reads at N=1000/10000, exactly-one re-read after touching one file, 0600 preserved on every file. |
| `cancellation` | GREEN generation bump mid-scan: `sweepFinished` emitted, no `regenerate()`, generation advanced. RED smoke only. |
| `anti-weakening` | RED combined hash unchanged; GREEN bodies still contain the runner/cancel seam and no verbatim GUI-thread parse. |
| `sanitizers` | ASan+UBSan+LSan correctness controls on both arms (plain probe compiled with `-fno-sanitize=address,undefined`). |

The RED handoff is a real 100 ms `Qt::PreciseTimer` on the calling thread armed
before the call; settle uses a real `QEventLoop` with a 650 ms quit timer.
`queue_size_at_promote` adds the one entry consumed by `takeFirst()` back to the
post-call queue so the RED column can assert the shipped N-entry promotion.

## Bootstrap

`python3 vc_topup_gate/extract.py --bootstrap-baseline --repo <repo-with-pin>`
rewrites the baseline from `7703a5e...` and fails unless the combined hash
matches. Do not run it to make a failing gate pass.
