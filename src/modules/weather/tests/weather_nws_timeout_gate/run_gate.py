#!/usr/bin/env python3
"""Orchestrator for the checked-in WEATHER-NWS-TIMEOUT-01 two-sided CTest.

Runs two binaries built from the IDENTICAL driver.cpp:
  RED   = sha256-pinned verbatim pre-fix nwsRequest() slice
  GREEN = nwsRequest() extracted verbatim from the shipped product source

Exit 0 only when the full contract holds: RED shows the known-bad zero-terminal
shape at all three call-site shapes, GREEN finishes with TimeoutError and one
terminal leg at each, and all five controls are green on both arms. Any
violation prints every failure and exits 1.
"""

import argparse
import hashlib
import json
import os
import shutil
import subprocess
import sys

sys.dont_write_bytecode = True
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from extract_nws_request import extract_function, fixed_timeout_ms  # noqa: E402

PINNED_SLICE_SHA256 = "700c4a4a25c41c047de87108242c0087230f75ad738b9a60084b4723bda8b0a8"

STALL_CASES = [
    "stall-current-conditions",
    "stall-stations-list",
    "stall-obs-stations",
]
CONTROL_CASES = [
    "control-healthy-json",
    "control-http-403",
    "control-malformed-body",
    "control-connection-refused",
    "control-repeat-healthy",
]
EXPECTED_CASES = STALL_CASES + CONTROL_CASES

CONTROL_ASSERT = {
    "control-healthy-json": lambda c: (
        c.get("finished") == 1 and c.get("applied") == 1
        and c.get("error_surfaced") == 0 and c.get("last_error") == 0
        and c.get("http_status") == 200),
    "control-http-403": lambda c: (
        c.get("finished") == 1 and c.get("error_surfaced") == 1
        and c.get("http_status") == 403 and c.get("applied") == 0),
    "control-malformed-body": lambda c: (
        c.get("finished") == 1 and c.get("error_surfaced") == 1
        and c.get("applied") == 0),
    "control-connection-refused": lambda c: (
        c.get("error_occurred") == 1 and c.get("finished") == 1
        and c.get("last_error") == 1),
    "control-repeat-healthy": lambda c: (
        c.get("finished") == 5 and c.get("applied") == 5
        and c.get("live_replies_after_cleanup") == 0
        and c.get("reply_destroyed") is True),
}


def sha256_file(path):
    with open(path, "rb") as fh:
        return hashlib.sha256(fh.read()).hexdigest()


def parse_driver_output(text):
    cases = []
    for line in text.splitlines():
        if line.startswith("RESULT "):
            cases.append(json.loads(line[len("RESULT "):]))
    return cases


def defect_shape(c):
    """Known-bad shipped shape: no terminal event inside the observation window."""
    return (c.get("natural_finish") is False and c.get("finished") == 0
            and c.get("error_occurred") == 0 and c.get("error_surfaced") == 0
            and c.get("applied") == 0 and c.get("retry_allowed") == 0
            and c.get("elapsed_ms", 0) >= 2900)


def fixed_shape(c, timeout_ms):
    """Fixed shape: bounded transfer timeout, exactly one terminal leg, no leak.

    Qt 6.4 and the CI's Qt 6.7 SDK report an inactive-transfer timeout as
    OperationCanceledError (5); Qt 6.11 reports TimeoutError (4). Both are the
    same product behavior. Require the observed wait to track the product's
    transfer budget so an immediate cancel or a harness abort cannot borrow
    either code and pass.
    """
    timeout_band_ms = int(timeout_ms * 0.8)
    return (c.get("natural_finish") is True and c.get("finished") == 1
            and c.get("error_occurred") == 1 and c.get("last_error") in (4, 5)
            and c.get("elapsed_ms", 0) >= timeout_band_ms
            and c.get("error_surfaced") == 1 and c.get("retry_allowed") == 1
            and c.get("applied") == 0
            and c.get("live_replies_after_cleanup") == 0
            and c.get("reply_destroyed") is True)


def main():
    p = argparse.ArgumentParser()
    p.add_argument("--red-driver", required=True)
    p.add_argument("--green-driver", required=True)
    p.add_argument("--red-fixture", required=True)
    p.add_argument("--green-source", required=True,
                   help="generated GREEN nws_request.h")
    p.add_argument("--product-source", required=True,
                   help="shipped src/modules/weather/WeatherBackend.cpp")
    p.add_argument("--work-dir", required=True)
    p.add_argument("--expect", choices=("fixed", "defect"), default="fixed",
                   help="'defect' is the control mode where GREEN is compiled "
                        "from the pinned pre-fix fixture")
    args = p.parse_args()
    # Drivers run from per-arm evidence subdirectories, so relative paths given
    # by a direct invocation must be pinned to absolute before spawning them.
    args.red_driver = os.path.abspath(args.red_driver)
    args.green_driver = os.path.abspath(args.green_driver)
    args.work_dir = os.path.abspath(args.work_dir)

    failures = []
    passed = []

    def check(cond, msg):
        if cond:
            return True
        failures.append(msg)
        return False

    # 1. RED fixture integrity: the embedded slice really is the pinned blob.
    with open(args.red_fixture, "r", encoding="utf-8") as fh:
        red_fn = extract_function(fh.read())
    red_sha = hashlib.sha256(red_fn.encode("utf-8")).hexdigest()
    check(red_sha == PINNED_SLICE_SHA256,
          f"RED fixture slice sha256 {red_sha} != pinned {PINNED_SLICE_SHA256}")
    check("setTransferTimeout" not in red_fn,
          "RED fixture unexpectedly contains a transfer timeout")

    # 2. GREEN source integrity: generated header still equals the product
    #    function, and that product function still bounds the transfer.
    with open(args.product_source, "r", encoding="utf-8") as fh:
        product_fn = extract_function(fh.read())
    with open(args.green_source, "r", encoding="utf-8") as fh:
        green_fn = extract_function(fh.read())
    timeout_ms = fixed_timeout_ms(product_fn)
    check(green_fn == product_fn,
          "GREEN header has drifted from the shipped nwsRequest() — rebuild")
    check(timeout_ms > 0,
          f"product nwsRequest() transfer timeout is {timeout_ms} ms")

    # 3. The two drivers must actually be different binaries. Skipped in the
    #    control mode, where both arms are deliberately the same fixture.
    if args.expect == "fixed":
        check(sha256_file(args.red_driver) != sha256_file(args.green_driver),
              "RED and GREEN driver binaries are identical — arms not wired")

    # 4. Fresh evidence dir, then run both arms.
    if os.path.isdir(args.work_dir):
        shutil.rmtree(args.work_dir)
    os.makedirs(args.work_dir)

    env = dict(os.environ)
    env["QT_QPA_PLATFORM"] = "offscreen"
    arms = {}
    raw = {}
    for arm, driver in (("red", args.red_driver), ("green", args.green_driver)):
        outdir = os.path.join(args.work_dir, arm)
        os.makedirs(outdir)
        stall_ms = 3000 if arm == "red" else 9000
        argv = [driver, "--arm", arm, "--stall-ms", str(stall_ms),
                "--control-ms", "2500"]
        try:
            proc = subprocess.run(argv, env=env, cwd=outdir, capture_output=True,
                                  text=True, timeout=180)
        except subprocess.TimeoutExpired as exc:
            failures.append(f"{arm} driver timed out: {exc}")
            continue
        raw[arm] = {"stdout": proc.stdout, "stderr": proc.stderr,
                    "returncode": proc.returncode}
        if proc.returncode != 0:
            failures.append(f"{arm} driver exited {proc.returncode}: "
                            f"{proc.stderr.strip() or proc.stdout.strip()}")
        cases = parse_driver_output(proc.stdout)
        arms[arm] = {c.get("case"): c for c in cases}
        arms[arm]["__order"] = [c.get("case") for c in cases]

    if set(arms) != {"red", "green"}:
        print("weather-nws-timeout-gate: FAIL (missing arm results)")
        for f in failures:
            print("  FAIL:", f)
        return 1

    for arm in ("red", "green"):
        order = arms[arm]["__order"]
        check(order == EXPECTED_CASES,
              f"{arm} case names/order differ from spec: {order}")

    # 5. Five controls must be green on BOTH arms.
    for name, fn in CONTROL_ASSERT.items():
        for arm in ("red", "green"):
            c = arms[arm].get(name)
            ok = c is not None and fn(c)
            check(ok, f"CONTROL {arm} {name}: {c}")
        if all(arms[a].get(name) is not None and fn(arms[a][name])
               for a in ("red", "green")):
            passed.append(f"control {name}: green on both arms")

    # 6. Three call-site shapes: RED must show the known-bad shape, GREEN the
    #    fixed shape (or the defect shape in --expect defect control mode).
    for name in STALL_CASES:
        c = arms["red"].get(name)
        ok = c is not None and defect_shape(c)
        check(ok, f"RED {name}: expected zero-terminal defect shape, got {c}")
        if ok:
            passed.append(f"RED {name}: zero terminal events in 3000 ms")

        c = arms["green"].get(name)
        if args.expect == "defect":
            ok = c is not None and defect_shape(c)
            check(ok, f"GREEN(control) {name}: expected defect shape, got {c}")
        else:
            ok = c is not None and fixed_shape(c, timeout_ms)
            check(ok, f"GREEN {name}: expected bounded-timeout terminal shape, got {c}")
        if ok:
            passed.append(f"GREEN {name}: "
                          f"{'defect control' if args.expect == 'defect' else 'TimeoutError terminal leg'}")

    report = {
        "scenario_id": "WEATHER-NWS-TIMEOUT-01",
        "expect": args.expect,
        "pins": {
            "verbatim_slice_sha256": PINNED_SLICE_SHA256,
            "red_fixture_sha256": red_sha,
            "product_timeout_ms": timeout_ms,
            "accepted_timeout_errors": [4, 5],
            "timeout_band_ms": int(timeout_ms * 0.8),
        },
        "red": {k: v for k, v in arms["red"].items() if k != "__order"},
        "green": {k: v for k, v in arms["green"].items() if k != "__order"},
        "raw": raw,
        "passed": passed,
        "failures": failures,
        "verdict": "PASS" if not failures else "FAIL",
    }
    with open(os.path.join(args.work_dir, "results.json"), "w", encoding="utf-8") as fh:
        json.dump(report, fh, indent=2)

    print(f"weather-nws-timeout-gate: work dir {args.work_dir}")
    for line in passed:
        print("  PASS:", line)
    for f in failures:
        print("  FAIL:", f)
    print(f"weather-nws-timeout-gate: {len(passed)} passed, {len(failures)} failed, "
          f"expect={args.expect}")
    return 0 if not failures else 1


if __name__ == "__main__":
    sys.exit(main())
