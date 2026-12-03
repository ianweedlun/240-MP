#!/usr/bin/env python3
"""Orchestrator for the vc-channel-seed-cast-gate two-sided CTest.

GREEN must pass every case against the shipped parser. RED must fail on the
known-bad inputs using the sha256-pinned pre-fix cast. The orchestrator exits
non-zero if either arm misbehaves or if the pin text drifts.
"""
import argparse
import hashlib
import os
import pathlib
import subprocess
import sys

# Exact RED line (4-space indent, no trailing newline).
RED_PIN = "f3a9bfa559061beb1aeab23c56ba78c9e5704e649f8ebb9e1a449b2f680585fb"
# Verbatim pinned product line at VirtualChannelsBackend.cpp:2230,
# RC tip 7703a5e9449113603af84848248f8e4b509b3127 (kept for provenance).
PRODUCT_PIN = "733aa9f2c07e4f472d7e345c3bea105ab65cb96c6b6afb1f27ffd460585b96c2"
RED_MARKER = "    return static_cast<quint32>(value.toDouble(fallback));"
BAD_CASES = ("huge-double", "negative", "over-u32", "nan", "pos-inf", "neg-inf")


def sha(line):
    return hashlib.sha256(line.encode("utf-8")).hexdigest()


def check_pin(path):
    lines = pathlib.Path(path).read_text(encoding="utf-8").splitlines()
    hits = [ln for ln in lines if ln.strip() == RED_MARKER.strip()]
    if len(hits) != 1:
        return False, "expected exactly one RED cast line, found %d" % len(hits)
    got = sha(hits[0])
    return got == RED_PIN, "pin sha256 %s (want %s)" % (got, RED_PIN)


def sha_file(path):
    return hashlib.sha256(pathlib.Path(path).read_bytes()).hexdigest()


def run(binary, work_dir, name):
    proc = subprocess.run([binary], cwd=work_dir, capture_output=True, text=True)
    pathlib.Path(work_dir, name + ".log").write_text(
        proc.stdout + proc.stderr, encoding="utf-8")
    return proc


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--green", required=True)
    ap.add_argument("--red", required=True)
    ap.add_argument("--pin", required=True)
    ap.add_argument("--work-dir", required=True)
    args = ap.parse_args()
    args.green = os.path.abspath(args.green)
    args.red = os.path.abspath(args.red)
    args.pin = os.path.abspath(args.pin)
    pathlib.Path(args.work_dir).mkdir(parents=True, exist_ok=True)

    pin_ok, pin_detail = check_pin(args.pin)
    print("PIN       %s (%s)" % ("OK" if pin_ok else "VIOLATED", pin_detail))
    if not pin_ok:
        return 1

    binaries_differ = sha_file(args.green) != sha_file(args.red)
    print("ARMS      %s (green %s / red %s)"
          % ("DIFFER" if binaries_differ else "IDENTICAL - include-path pitfall",
             sha_file(args.green)[:12], sha_file(args.red)[:12]))
    if not binaries_differ:
        return 1

    green = run(args.green, args.work_dir, "green")
    green_ok = green.returncode == 0 and "0 failed" in green.stdout
    print("GREEN     %s rc=%d" % ("PASS" if green_ok else "FAIL", green.returncode))

    red = run(args.red, args.work_dir, "red")
    failed_names = [c for c in BAD_CASES
                    if ("FAIL  " + c + " seed:") in red.stdout]
    red_ok = red.returncode != 0 and len(failed_names) == len(BAD_CASES)
    print("RED       %s rc=%d known-bad failures=%d/%d (%s)"
          % ("DISCRIMINATES" if red_ok else "NOT DISCRIMINATING",
             red.returncode, len(failed_names), len(BAD_CASES),
             ",".join(failed_names)))

    ok = green_ok and red_ok
    print("VERDICT   %s" % ("PASS" if ok else "FAIL"))
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
