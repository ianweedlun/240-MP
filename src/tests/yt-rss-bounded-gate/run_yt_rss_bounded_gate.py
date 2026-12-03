#!/usr/bin/env python3
"""Orchestrator for the checked-in YT-RSS-FEED-UNBOUNDED-01 CTest gate.

Runs two driver binaries built from IDENTICAL driver.cpp:
  RED   = sha256-pinned verbatim pre-fix watchUrlFor + parseRssFeed
  GREEN = the helpers extracted at build time from the shipped product
          YouTubeBackend.cpp (so removing the cap turns this test red)
and asserts the full two-sided contract: control cases, the 100-row cap, the
50 ms parse ceiling, and the retained-entry cost band.

Exit 0 only when every assertion holds; otherwise print every failure and 1.
"""

import argparse
import hashlib
import json
import os
import shutil
import subprocess
import sys

EXPECTED_RED_FIXTURE_SHA256 = "a538d0b23f39bf10dc96779b6ee937a7984f27208d899968199ddd9b51fab921"

MAX_ROWS = 100             # product kMaxFeedItems
MAX_PARSE_MS = 50          # GUI-thread parse ceiling for a known-bad large feed
LARGE_NS = [1000, 20000]   # ~0.18 MB / ~3.6 MB; deterministic, generated in C++
CONTROL_CASES = ["small", "empty", "malformed", "namespace", "dupes"]

CONTROL_EXPECT = {
    "small":     dict(ok=1, videos=8, row_ids="vid0|vid1|vid2|vid3|vid4|vid5|vid6|vid7|",
                      first_title="Correct0", name="Probe Channel"),
    "empty":     dict(ok=1, videos=0, row_ids="", name="Probe Channel"),
    "malformed": dict(ok=0, videos=0, row_ids=""),
    "namespace": dict(ok=1, videos=1, first_title="CORRECT", name="Probe Channel"),
    "dupes":     dict(ok=1, videos=8,
                      row_ids="d0|d1|d2|d0|d1|d2|d0|d1|", name="Probe Channel"),
}


def parse_args():
    p = argparse.ArgumentParser()
    p.add_argument("--red-driver", required=True)
    p.add_argument("--green-driver", required=True)
    p.add_argument("--red-fixture", required=True)
    p.add_argument("--product-meta", required=True)
    p.add_argument("--work-dir", required=True)
    return p.parse_args()


def main():
    args = parse_args()
    failures, passed, notes = [], [], []

    def check(cond, msg):
        if cond:
            return True
        failures.append(msg)
        return False

    # 1. RED fixture integrity: a "RED" arm compiled from fixed text would
    #    invalidate the whole gate.
    with open(args.red_fixture, "rb") as fh:
        red_sha = hashlib.sha256(fh.read()).hexdigest()
    check(red_sha == EXPECTED_RED_FIXTURE_SHA256,
          f"RED fixture sha256 {red_sha} != pinned {EXPECTED_RED_FIXTURE_SHA256}")

    # 2. GREEN provenance: the extractor must have found the cap in the
    #    product source and produced a block distinct from the RED fixture.
    with open(args.product_meta, "r", encoding="utf-8") as fh:
        meta = json.load(fh)
    check(bool(meta.get("parse_bytes")), "GREEN extractor produced an empty parseRssFeed block")
    check(bool(meta.get("cap_marker_present")),
          "GREEN product source has no entry-cap marker (kMax*); cap was removed or renamed")
    check(meta.get("include_sha256") != red_sha,
          "GREEN product include is byte-identical to the RED fixture (cap absent)")

    # 3. Fresh work dir; a stale JSON must never pass a case.
    if os.path.isdir(args.work_dir):
        shutil.rmtree(args.work_dir)
    os.makedirs(args.work_dir)

    def run(arm, driver, case, n=None):
        outdir = os.path.join(args.work_dir, arm)
        os.makedirs(outdir, exist_ok=True)
        cmd = [driver, arm, case] + ([str(n)] if n is not None else [])
        proc = subprocess.run(cmd, capture_output=True, text=True, cwd=outdir)
        if proc.returncode != 0:
            raise RuntimeError(f"{cmd} rc={proc.returncode}: "
                               f"{proc.stderr.strip() or proc.stdout.strip()}")
        rows = [line for line in proc.stdout.splitlines() if line.startswith('{"arm"')]
        if len(rows) != 1:
            raise RuntimeError(f"{cmd} emitted {len(rows)} JSON rows: {proc.stdout!r}")
        rec = json.loads(rows[0])
        with open(os.path.join(outdir, f"{arm}_{case}{'' if n is None else '_' + str(n)}.json"),
                  "w", encoding="utf-8") as fh:
            json.dump(rec, fh, indent=2, sort_keys=True)
            fh.write("\n")
        return rec

    try:
        arms = {
            "red": {c: run("red", args.red_driver, c) for c in CONTROL_CASES},
            "green": {c: run("green", args.green_driver, c) for c in CONTROL_CASES},
        }
        large = {}
        for n in LARGE_NS:
            large[n] = {
                "red": run("red", args.red_driver, "large", n),
                "green": run("green", args.green_driver, "large", n),
            }
    except (RuntimeError, ValueError) as exc:
        print("yt-rss-bounded-gate: FAIL (driver could not produce results)")
        print("  FAIL:", exc)
        for f in failures:
            print("  FAIL:", f)
        return 1

    # 4. Controls: both arms must implement the same parse contract.
    for case in CONTROL_CASES:
        ok_all = True
        for arm in ("red", "green"):
            rec = arms[arm][case]
            for field, want in CONTROL_EXPECT[case].items():
                ok_all &= check(rec.get(field) == want,
                                f"{arm}/{case}.{field}: got {rec.get(field)!r}, want {want!r}")
        ok_all &= check(arms["red"][case]["row_sig"] == arms["green"][case]["row_sig"],
                        f"{case}: RED/GREEN row signatures differ on a control")
        if ok_all:
            passed.append(f"control {case}: both arms match contract, identical rows")

    # 5. Large sweep: RED unbounded (known-bad) vs GREEN capped (product).
    retention = {}
    for n in LARGE_NS:
        r, g = large[n]["red"], large[n]["green"]
        ok_all = True
        ok_all &= check(r["videos"] == n and n > MAX_ROWS,
                        f"large.{n}.red_retains_all: RED rows={r['videos']} want {n}")
        ok_all &= check(g["videos"] == MAX_ROWS and g["ok"] == 1,
                        f"large.{n}.green_capped: GREEN rows={g['videos']} ok={g['ok']} "
                        f"want {MAX_ROWS}/1")
        ok_all &= check(r["videos"] != g["videos"] and r["row_sig"] != g["row_sig"],
                        f"large.{n}.discrimination: rows {r['videos']}/{g['videos']}, "
                        f"sig {r['row_sig']}/{g['row_sig']}")
        ok_all &= check(g["elapsed_ms"] <= MAX_PARSE_MS,
                        f"large.{n}.green_time: {g['elapsed_ms']} ms <= {MAX_PARSE_MS} ms")
        ok_all &= check(r["elapsed_ms"] > g["elapsed_ms"],
                        f"large.{n}.red_slower: RED {r['elapsed_ms']} ms vs "
                        f"GREEN {g['elapsed_ms']} ms")
        if ok_all:
            passed.append(f"large {n}: RED={r['videos']} rows/{r['elapsed_ms']}ms, "
                          f"GREEN={g['videos']} rows/{g['elapsed_ms']}ms")

        supported = r["rss_before_kb"] > 0 and g["rss_before_kb"] > 0
        if supported:
            per_entry = round((r["rss_delta_kb"] - g["rss_delta_kb"]) / n, 3)
            retention[str(n)] = per_entry
            if check(1.0 <= per_entry <= 3.0,
                     f"large.{n}.retention_band: (RED {r['rss_delta_kb']} - "
                     f"GREEN {g['rss_delta_kb']}) / {n} = {per_entry} KB/entry "
                     f"(want 1.0-3.0)"):
                passed.append(f"large {n}: retained-entry cost {per_entry} KB/entry in band")
        else:
            notes.append(f"large {n}: RSS proxy unavailable on this platform; "
                         "retention-band assertion skipped (never faked)")

    # 6. Verdict.
    result = {
        "scenario_id": "YT-RSS-FEED-UNBOUNDED-01",
        "gate": "yt-rss-bounded-gate",
        "verdict": "GATE RED" if failures else "GATE GREEN",
        "red_fixture_sha256": red_sha,
        "product": meta,
        "budget": {"max_rows": MAX_ROWS, "max_parse_ms": MAX_PARSE_MS,
                   "retention_kb_per_entry": [1.0, 3.0]},
        "retention_kb_per_entry": retention,
        "controls": {a: {c: arms[a][c] for c in CONTROL_CASES} for a in ("red", "green")},
        "large": large,
        "checks_passed": len(passed),
        "checks_failed": len(failures),
        "passed": passed,
        "failures": failures,
        "notes": notes,
    }
    with open(os.path.join(args.work_dir, "results.json"), "w", encoding="utf-8") as fh:
        json.dump(result, fh, indent=2, sort_keys=True)
        fh.write("\n")

    print(f"yt-rss-bounded-gate: work dir {args.work_dir}")
    for line in passed:
        print("  PASS:", line)
    for note in notes:
        print("  NOTE:", note)
    for f in failures:
        print("  FAIL:", f)
    print(f"yt-rss-bounded-gate: {len(passed)} passed, {len(failures)} failed "
          f"-> {result['verdict']}")
    return 0 if not failures else 1


if __name__ == "__main__":
    sys.exit(main())
