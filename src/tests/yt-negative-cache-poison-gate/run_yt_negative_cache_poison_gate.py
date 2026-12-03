#!/usr/bin/env python3
"""Orchestrator for the checked-in yt-negative-cache-poison-gate CTest.

Runs three binaries per arm, all built from IDENTICAL driver.cpp:
  plain (-O2)  -> behavioral contract on the real production path
  ubsan        -> UBSan (signed-add wrap + float-cast) memory-safety arm
  asan         -> ASan + LeakSanitizer arm
and asserts the full two-sided contract for YT-NEGATIVE-CACHE-TTL-OVERFLOW-01.

  RED   = sha256-pinned verbatim shipped YtNegativeCache.h fixture (97a5c6cc...)
  GREEN = the shipped src/util/YtNegativeCache.h

Cases (names match driver.cpp buildEntry): inside boundary past wrap poison
future missing_at missing_reason transient. Each (arm, case) runs as its own
subprocess so a sanitizer abort maps to exactly one case and one defect.

Exit 0 only when every assertion holds; otherwise print each failure and exit 1.
"""

import argparse
import hashlib
import os
import re
import subprocess
import sys

EXPECTED_FIXTURE_SHA256 = "97a5c6cc272906ca6f4dce144bd20e4d8ac6f344b476752bb1819757bc0c6c03"

CASES = [
    "inside", "boundary", "past", "wrap", "poison", "future",
    "missing_at", "missing_reason", "transient",
]

# plain -O2 expectations: (arm, case) -> token.
# RED demonstrates the two connected defects:
#   wrap  -> empty class (silent permanent-refresh symptom), because the huge
#            finite stamp makes `failedAt + TTL` wrap negative, so the
#            permanent-class verdict is dropped on every resolve.
#   future -> UNPLAYABLE (a desynced/future clock permanently suppresses).
# GREEN must reject wrap/poison/future (empty) deterministically.
PLAIN_EXPECT = {
    ("red", "wrap"): "",
    ("red", "future"): "UNPLAYABLE",
    ("green", "wrap"): "",
    ("green", "poison"): "",
    ("green", "future"): "",
}

# Cross-arm controls: identical, byte-for-byte, on both arms under plain -O2.
CONTROL_EXPECT = {
    "inside": "UNPLAYABLE",
    # boundary is strict-at-TTL: now - TTL expires, so empty on both arms.
    "boundary": "",
    "past": "",
    "missing_at": "",
    "missing_reason": "",
    "transient": "",
}

# UBSan arm: RED must abort on the two defects; GREEN must be clean AND reject
# the poison stamps with an empty class (no sanitizer report).
UBSAN_RED_ABORT = ["wrap", "poison"]


def parse_args():
    p = argparse.ArgumentParser()
    p.add_argument("--red-plain", required=True)
    p.add_argument("--green-plain", required=True)
    p.add_argument("--red-ubsan", required=True)
    p.add_argument("--green-ubsan", required=True)
    p.add_argument("--red-asan", required=True)
    p.add_argument("--green-asan", required=True)
    p.add_argument("--fixture", required=True)
    p.add_argument("--expected-fixture-sha256", default=EXPECTED_FIXTURE_SHA256)
    return p.parse_args()


def run_one(binary, arm, case):
    """Run one (arm, case) subprocess. Return (exitcode, sanitizer_report?, tok)."""
    proc = subprocess.run([binary, arm, case], capture_output=True, text=True)
    out = proc.stdout + proc.stderr
    report = bool(re.search(r"runtime error|ERROR: AddressSanitizer|LeakSanitizer|"
                            r"direct leak|SUMMARY: AddressSanitizer", out))
    m = re.search(r"CLASS=([^\s]*)", out)
    tok = m.group(1) if m else "<none>"
    return proc.returncode, report, tok


def main():
    args = parse_args()
    failures = []
    passed = []

    def check(cond, msg):
        if cond:
            return True
        failures.append(msg)
        return False

    # 1. Fixture integrity: RED really is the pinned pre-fix header. Without
    # this, a "RED" arm compiled from fixed text invalidates the whole gate.
    with open(args.fixture, "rb") as fh:
        fixture_sha = hashlib.sha256(fh.read()).hexdigest()
    check(fixture_sha == args.expected_fixture_sha256,
          f"RED fixture sha256 {fixture_sha} != pinned {args.expected_fixture_sha256}")

    # 2. UBSan arm.
    print("--- UBSan arm ---")
    for case in UBSAN_RED_ABORT:
        ec, report, _ = run_one(args.red_ubsan, "red", case)
        ok = check(ec != 0 or report,
                   f"UBSan RED {case}: expected abort/nonzero, got exit {ec} report={report}")
        if ok:
            passed.append(f"UBSan red/{case} aborts (defect reproducible)")
    for case in ("wrap", "poison", "future"):
        ec, report, tok = run_one(args.green_ubsan, "green", case)
        ok = check(ec == 0 and not report, f"UBSan GREEN {case}: not clean (exit {ec}, report={report})")
        ok &= check(tok == "", f"UBSan GREEN {case}: rejected class should be empty, got '{tok}'")
        if ok:
            passed.append(f"UBSan green/{case} clean, rejects empty")

    # 3. Plain -O2 behavioral arm (the real production path).
    print("--- plain -O2 arm ---")
    for (arm, case), want in PLAIN_EXPECT.items():
        bin_ = args.red_plain if arm == "red" else args.green_plain
        ec, report, tok = run_one(bin_, arm, case)
        ok = check(ec == 0 and not report,
                   f"plain {arm}/{case}: expected clean run (exit {ec}, report={report})")
        ok &= check(tok == want,
                    f"plain {arm}/{case}: CLASS '{tok}' != expected '{want}'")
        if ok:
            passed.append(f"plain {arm}/{case} -> '{want}'")

    # 4. Controls identical across both arms (plain -O2).
    print("--- controls (both arms identical) ---")
    for case, want in CONTROL_EXPECT.items():
        for arm, bin_ in (("red", args.red_plain), ("green", args.green_plain)):
            ec, report, tok = run_one(bin_, arm, case)
            ok = check(ec == 0 and not report,
                       f"control plain {arm}/{case}: unexpected report (exit {ec}, report={report})")
            ok &= check(tok == want,
                        f"control plain {arm}/{case}: CLASS '{tok}' != expected '{want}'")
            if ok:
                passed.append(f"control plain {arm}/{case} -> '{want}'")

    # 5. ASan + LeakSanitizer clean on every case, both arms.
    print("--- ASan/LSan arm ---")
    for arm, bin_ in (("red", args.red_asan), ("green", args.green_asan)):
        for case in CASES:
            ec, report, _ = run_one(bin_, arm, case)
            ok = check(ec == 0 and not report,
                       f"ASan {arm}/{case}: not clean (exit {ec}, report={report})")
            if ok:
                passed.append(f"ASan {arm}/{case} clean")

    print(f"yt-negative-cache-poison-gate: {len(passed)} passed, {len(failures)} failed")
    for line in passed:
        print("  PASS:", line)
    for f in failures:
        print("  FAIL:", f)
    return 0 if not failures else 1


if __name__ == "__main__":
    sys.exit(main())
