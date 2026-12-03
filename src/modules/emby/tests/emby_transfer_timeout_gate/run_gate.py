#!/usr/bin/env python3
"""Orchestrator for the checked-in EMBY-SIGNIN-TIMEOUT-01 two-sided CTest.

Two binaries built from the IDENTICAL driver.cpp:
  RED   = sha256-pinned verbatim pre-fix slice at 7703a5e
  GREEN = the four request/handler blocks extracted from shipped EmbyBackend.cpp

Exit 0 only when RED shows the known-bad zero-terminal shape at all four sign-in
sites, GREEN finishes with a bounded terminal error at each, and all eight
controls are green on both arms. Prints and records every failure.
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
from extract_emby_ops import (ops_from_header, ops_slice, sha256_text,  # noqa: E402
                              validate_green)

PINNED_RED_SLICE_SHA256 = (
    "d6b930ced86aec607fd86f1186b04d825f3d51768cdb20486d1ac905ff57fe5b"
)

STALL_CASES = [
    ("stall-authenticate", "authenticate"),
    ("stall-connect-authenticate", "connect_authenticate"),
    ("stall-fetch-servers", "fetchConnectServers"),
    ("stall-connect-select-server", "connect_select_server"),
]
CONTROL_CASES = [
    ("control-healthy-authenticate", "authenticate", "healthy", "200"),
    ("control-healthy-connect-authenticate", "connect_authenticate", "healthy", "200"),
    ("control-healthy-fetch-servers", "fetchConnectServers", "healthy", "200"),
    ("control-healthy-connect-select-server", "connect_select_server", "healthy", "200"),
    ("control-http401-authenticate", "authenticate", "healthy", "401"),
    ("control-http401-connect-authenticate", "connect_authenticate", "healthy", "401"),
    ("control-malformed-authenticate", "authenticate", "malformed", "200"),
    ("control-refused-authenticate", "authenticate", "refused", "200"),
]
EXPECTED_CASES = ([name for name, _ in STALL_CASES]
                  + [name for name, _, _, _ in CONTROL_CASES])

STALL_ERROR_PREFIX = {
    "authenticate": "errorOccurred:CONNECTION FAILED:",
    "connect_authenticate": "connectFailed:CONNECTION FAILED:",
    "fetchConnectServers": "connectFailed:FAILED TO LOAD SERVERS:",
    "connect_select_server": "connectFailed:SERVER EXCHANGE FAILED (HTTP 0)",
}
CONTROL_ERROR = {
    "control-http401-authenticate": ("errorOccurred:", "INCORRECT USERNAME OR PASSWORD"),
    "control-http401-connect-authenticate": ("connectFailed:",
                                             "INCORRECT EMBY CONNECT EMAIL OR PASSWORD"),
    "control-malformed-authenticate": ("errorOccurred:", "INVALID AUTH RESPONSE"),
    "control-refused-authenticate": ("errorOccurred:", "CONNECTION FAILED:"),
}

STALL_WAIT_MS = 7000
CONTROL_WAIT_MS = 1500
# Qt 6.11 reports TimeoutError (4); Qt 6.4/6.7 report OperationCanceledError (5).
# The product's terminal message is identical on both paths, so the gate asserts
# the message plus a wait that tracks the shipped 5000 ms budget.
TIMEOUT_BUDGET_MS = 5000
MIN_OBSERVED_WAIT_MS = int(TIMEOUT_BUDGET_MS * 0.8)


def sha256_file(path):
    with open(path, "rb") as fh:
        return hashlib.sha256(fh.read()).hexdigest()


def is_error(event):
    return event.startswith("errorOccurred:") or event.startswith("connectFailed:")


def defect_shape(case):
    events = case.get("events", [])
    return (events == [] and case.get("requests") == 1
            and not case.get("access_token_set") and not case.get("user_id_set")
            and case.get("elapsed_ms", 0) >= STALL_WAIT_MS * 0.9
            and case.get("live_replies_after_cleanup") == 0)


def fixed_shape(case, op):
    events = case.get("events", [])
    prefix = STALL_ERROR_PREFIX[op]
    # Exactly one terminal error, carrying the documented message. On some Qt
    # versions the explicit TimeoutError leg is not the branch that fires, so
    # the assertion is on the terminal shape, not the internal error code.
    terminal = [e for e in events if e.startswith(prefix) and is_error(e)]
    return (len(events) == 1 and len(terminal) == 1
            and case.get("requests") == 1
            and not case.get("access_token_set") and not case.get("user_id_set")
            and case.get("elapsed_ms", 0) >= MIN_OBSERVED_WAIT_MS
            and case.get("live_replies_after_cleanup") == 0)


def control_shape(case, name):
    events = case.get("events", [])
    errors = [e for e in events if is_error(e)]
    if name.startswith("control-healthy-"):
        return ("authStateChanged" in events and len(errors) == 0
                and case.get("access_token_set") and case.get("user_id_set")
                and case.get("live_replies_after_cleanup") == 0)
    prefix, needle = CONTROL_ERROR[name]
    matched = [e for e in errors if e.startswith(prefix) and needle in e]
    return (len(errors) == 1 and len(matched) == 1
            and not case.get("access_token_set")
            and case.get("live_replies_after_cleanup") == 0)


def parse_driver_output(text):
    cases = []
    for line in text.splitlines():
        if line.startswith("RESULT "):
            cases.append(json.loads(line[len("RESULT "):]))
    return cases


def run_arm(driver, arm, work_dir, env, failures):
    outdir = os.path.join(work_dir, arm)
    os.makedirs(outdir, exist_ok=True)
    cases = {}
    raw = []
    for name, op in STALL_CASES:
        raw.append((name, op, "stall", "200", STALL_WAIT_MS))
    for name, op, mode, status in CONTROL_CASES:
        raw.append((name, op, mode, status, CONTROL_WAIT_MS))
    for name, op, mode, status, wait in raw:
        argv = [driver, "--arm", arm, "--case", name, "--op", op,
                "--mode", mode, "--status", status, "--wait-ms", str(wait),
                "--timeout-ms", str(TIMEOUT_BUDGET_MS)]
        try:
            proc = subprocess.run(argv, env=env, cwd=outdir,
                                  capture_output=True, text=True, timeout=90)
        except subprocess.TimeoutExpired as exc:
            failures.append(f"{arm} {name}: driver timeout {exc}")
            continue
        if proc.returncode != 0:
            failures.append(f"{arm} {name}: exit {proc.returncode} "
                            f"{(proc.stderr or proc.stdout).strip()}")
        parsed = parse_driver_output(proc.stdout)
        if len(parsed) != 1:
            failures.append(f"{arm} {name}: expected 1 RESULT, got {len(parsed)}")
            continue
        cases[name] = parsed[0]
        with open(os.path.join(outdir, name + ".out"), "w", encoding="utf-8") as fh:
            fh.write(proc.stdout + "\n--- stderr ---\n" + proc.stderr)
    return cases


def main():
    p = argparse.ArgumentParser()
    p.add_argument("--red-driver", required=True)
    p.add_argument("--green-driver", required=True)
    p.add_argument("--red-fixture", required=True)
    p.add_argument("--green-source", required=True)
    p.add_argument("--product-source", required=True)
    p.add_argument("--work-dir", required=True)
    p.add_argument("--expect", choices=("fixed", "defect"), default="fixed",
                   help="'defect' compiles GREEN from the pinned pre-fix "
                        "fixture (discrimination control)")
    args = p.parse_args()
    for key in ("red_driver", "green_driver", "work_dir"):
        setattr(args, key, os.path.abspath(getattr(args, key)))

    failures, passed = [], []

    def check(cond, msg):
        if cond:
            return True
        failures.append(msg)
        return False

    with open(args.red_fixture, "r", encoding="utf-8") as fh:
        red_slice = ops_from_header(fh.read())
    red_sha = sha256_text(red_slice)
    check(red_sha == PINNED_RED_SLICE_SHA256,
          f"RED slice sha256 {red_sha} != pinned {PINNED_RED_SLICE_SHA256}")
    check("setTransferTimeout" not in red_slice,
          "RED fixture unexpectedly carries a transfer timeout")

    with open(args.product_source, "r", encoding="utf-8") as fh:
        product_slice = ops_slice(fh.read())
    with open(args.green_source, "r", encoding="utf-8") as fh:
        green_slice = ops_from_header(fh.read())
    try:
        validate_green(product_slice)
    except ValueError as exc:
        failures.append(f"product source lost its fix: {exc}")
    check(green_slice == product_slice,
          "GREEN header drifted from shipped EmbyBackend.cpp — rebuild")

    if args.expect == "fixed":
        check(sha256_file(args.red_driver) != sha256_file(args.green_driver),
              "RED and GREEN driver binaries are identical — arms not wired")

    if os.path.isdir(args.work_dir):
        shutil.rmtree(args.work_dir)
    os.makedirs(args.work_dir)

    env = dict(os.environ)
    env["QT_QPA_PLATFORM"] = "offscreen"
    arms = {
        "red": run_arm(args.red_driver, "red", args.work_dir, env, failures),
        "green": run_arm(args.green_driver, "green", args.work_dir, env, failures),
    }

    for arm in ("red", "green"):
        order = list(arms[arm])
        check(order == EXPECTED_CASES,
              f"{arm} case names/order differ from spec: {order}")

    for name in EXPECTED_CASES:
        for arm in ("red", "green"):
            check(name in arms[arm], f"{arm} missing case {name}")

    for name in EXPECTED_CASES:
        for arm in ("red", "green"):
            case = arms[arm].get(name)
            if case is None:
                continue
            if name.startswith("control-"):
                ok = control_shape(case, name)
                check(ok, f"CONTROL {arm} {name}: {case}")
                if ok:
                    passed.append(f"control {name}: green on {arm}")
            elif arm == "red":
                ok = defect_shape(case)
                check(ok, f"RED {name}: expected zero-terminal defect shape, got {case}")
                if ok:
                    passed.append(f"RED {name}: zero terminal events in {STALL_WAIT_MS} ms")
            else:
                op = dict(STALL_CASES)[name]
                if args.expect == "defect":
                    ok = defect_shape(case)
                    check(ok, f"GREEN(control) {name}: expected defect shape, got {case}")
                else:
                    ok = fixed_shape(case, op)
                    check(ok, f"GREEN {name}: expected bounded terminal shape, got {case}")
                if ok:
                    passed.append(f"GREEN {name}: "
                                  f"{'defect control' if args.expect == 'defect' else 'bounded terminal error'}")

    report = {
        "scenario_id": "EMBY-SIGNIN-TIMEOUT-01",
        "expect": args.expect,
        "pins": {
            "red_slice_sha256": red_sha,
            "product_slice_sha256": sha256_text(product_slice),
            "timeout_budget_ms": TIMEOUT_BUDGET_MS,
            "min_observed_wait_ms": MIN_OBSERVED_WAIT_MS,
        },
        "red": arms["red"],
        "green": arms["green"],
        "passed": passed,
        "failures": failures,
        "verdict": "PASS" if not failures else "FAIL",
    }
    with open(os.path.join(args.work_dir, "results.json"), "w", encoding="utf-8") as fh:
        json.dump(report, fh, indent=2)

    print(f"emby-transfer-timeout-gate: work dir {args.work_dir}")
    for line in passed:
        print("  PASS:", line)
    for line in failures:
        print("  FAIL:", line)
    print(f"emby-transfer-timeout-gate: {len(passed)} passed, {len(failures)} failed, "
          f"expect={args.expect}, verdict={report['verdict']}")
    return 0 if not failures else 1


if __name__ == "__main__":
    sys.exit(main())
