#!/usr/bin/env python3
"""Orchestrate the checked-in PLEX-JWT-EXP-CAST-UB-01 two-sided gate.

Runs 15 inputs (12 controls + 3 known-bad) through three probe arms:

  red_plain   verbatim pre-fix cast, no sanitizer  -> wrong DECISION, no UBSan
  red_san     verbatim pre-fix cast, UBSan         -> wrong DECISION + 2 reports
  green_san   guarded cast, UBSan                  -> bounded DECISION, clean

Every assertion lives here, so the probes always exit 0 and the ctest row is a
plain pass/fail on behavior. Evidence is written to --evidence.
"""
import argparse
import base64
import hashlib
import json
import os
import re
import subprocess
import sys
import time

PINS = {
    "jwtExpClaim": "51d974810c8d4174fb5cf9a7b8a1b889b1c1b3b5580e699d7eb16b2702d24faa",
    "castDecision": "acabd3eb446a6644bf01ba987db2acf28dc3d7e693cf094052e6670eb8791180",
}


def sha_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def verify_pins(pins_path: str, red_source_path: str) -> dict:
    with open(pins_path, "rb") as handle:
        raw = handle.read()
    blocks = {}
    for name, digest in PINS.items():
        begin = ("===== BEGIN %s " % name).encode("ascii")
        end = ("===== END %s =====" % name).encode("ascii")
        lo = raw.find(begin)
        if lo < 0:
            raise SystemExit("PIN ERROR: no BEGIN marker for %s" % name)
        lo = raw.find(b"\n", lo) + 1
        hi = raw.find(end, lo)
        if hi < lo:
            raise SystemExit("PIN ERROR: no END marker for %s" % name)
        block = raw[lo:hi]
        if block.endswith(b"\n"):
            block = block[:-1]
        if sha_bytes(block + b"\n") != digest:
            raise SystemExit("PIN DRIFT: %s sha256=%s" % (name, sha_bytes(block + b"\n")))
        blocks[name] = block
    with open(red_source_path, "rb") as handle:
        red = handle.read()
    for name, block in blocks.items():
        if block not in red:
            raise SystemExit("PIN ERROR: RED source is not cmp-identical to pinned %s" % name)
    return {
        "jwtExpClaim_sha256": sha_bytes(blocks["jwtExpClaim"] + b"\n"),
        "castDecision_sha256": sha_bytes(blocks["castDecision"] + b"\n"),
        "red_source_contains_both_verbatim_blocks": True,
    }


def b64url(raw: bytes) -> str:
    return base64.urlsafe_b64encode(raw).decode("ascii").rstrip("=")


def jwt(payload: dict) -> str:
    part = b64url(json.dumps(payload, separators=(",", ":")).encode("utf-8"))
    return "hdr." + part + ".sig"


def make_cases():
    now = int(time.time())
    future = now + 7 * 86400
    # name, auth object, expected RED, expected GREEN, bad-input flag
    return [
        ("valid_future_epoch", {"auth_token": jwt({"exp": future}), "jwt_exp": future},
         "PROCEED", "PROCEED", False),
        ("past_epoch", {"auth_token": "hdr.sig.sig", "jwt_exp": 1000000000},
         "REFRESH", "REFRESH", False),
        ("exactly_24h_boundary", {"auth_token": "hdr.sig.sig", "jwt_exp": now + 86400},
         "REFRESH", "REFRESH", False),
        ("just_outside_24h", {"auth_token": "hdr.sig.sig", "jwt_exp": now + 86400 + 300},
         "PROCEED", "PROCEED", False),
        ("missing_exp_empty_token", {"auth_token": ""},
         "EARLY_RETURN", "EARLY_RETURN", False),
        ("empty_auth_object", {}, "EARLY_RETURN", "EARLY_RETURN", False),
        ("missing_exp_valid_jwt_future", {"auth_token": jwt({"exp": future})},
         "PROCEED", "PROCEED", False),
        ("missing_exp_malformed_jwt", {"auth_token": "not-a-jwt"},
         "REFRESH", "REFRESH", False),
        ("missing_exp_empty_jwt_payload", {"auth_token": "hdr." + b64url(b"not json") + ".sig"},
         "REFRESH", "REFRESH", False),
        ("non_double_string", {"auth_token": "hdr.sig.sig", "jwt_exp": "not-a-number"},
         "REFRESH", "REFRESH", False),
        ("fractional_in_range", {"auth_token": "hdr.sig.sig", "jwt_exp": 1700000000.5},
         "REFRESH", "REFRESH", False),
        ("negative_in_range", {"auth_token": "hdr.sig.sig", "jwt_exp": -100.0},
         "REFRESH", "REFRESH", False),
        ("out_of_range_positive", {"auth_token": "hdr.sig.sig", "jwt_exp": 1.7e308},
         "PROCEED", "REFRESH", True),
        ("out_of_range_negative", {"auth_token": "hdr.sig.sig", "jwt_exp": -1.7e308},
         "PROCEED", "REFRESH", True),
        ("jwt_exp_out_of_range", {"auth_token": jwt({"exp": 1.7e308})},
         "PROCEED", "REFRESH", True),
    ]


def handler_counts(binary: str) -> dict:
    nm = subprocess.run(["nm", binary], capture_output=True, text=True, check=True).stdout
    return {
        "float_cast": nm.count("float_cast"),
        "sub_overflow": nm.count("ubsan_handle_sub_overflow"),
    }


def case_checks(name: str, rp: dict, rs: dict, gs: dict,
                exp_red: str, exp_green: str, is_bad: bool) -> dict:
    checks = {
        "red_plain_decision": rp["decision"] == exp_red,
        "red_san_decision": rs["decision"] == exp_red,
        "green_san_decision": gs["decision"] == exp_green,
        "controls_identical": rp["decision"] == rs["decision"] == gs["decision"]
                              if not is_bad else True,
        "green_ubsan_clean": gs["ubsan_reports"] == 0,
        "all_rc_zero": all(arm["rc"] == 0 for arm in (rp, rs, gs)),
    }
    if is_bad:
        # Out-of-range double -> int saturates to INT64_MIN on some compilers
        # and INT64_MAX on others. Only the negative input is guaranteed to
        # overflow the following `- 86400`; require the float-cast report on
        # every bad input and the signed-overflow report on the negative one.
        # Both shapes still prove the defect (RED decides PROCEED) and both
        # UBSan handlers stay exercised.
        negative = name == "out_of_range_negative"
        checks.update({
            "red_plain_proceed": rp["decision"] == "PROCEED",
            "red_plain_no_ubsan": rp["ubsan_reports"] == 0,
            "red_san_only_cast_and_overflow": rs["ubsan_reports"] == (
                rs["ubsan_float_cast_reports"] + rs["ubsan_signed_overflow_reports"]),
            "red_san_float_cast": rs["ubsan_float_cast_reports"] == 1,
            "red_san_signed_overflow": (
                rs["ubsan_signed_overflow_reports"] == 1 if negative
                else rs["ubsan_signed_overflow_reports"] in (0, 1)),
            "red_san_overflow_at_int64_min_minus_86400": (
                rs["ubsan_signed_overflow_reports"] == 0 or any(
                    "-9223372036854775808 - 86400" in ln for ln in rs["ubsan_lines"])),
            "green_san_refresh": gs["decision"] == "REFRESH",
        })
    else:
        checks["red_san_no_ubsan"] = rs["ubsan_reports"] == 0
    return {key: bool(val) for key, val in checks.items()}


def run_probe(binary: str, fixture: str, sanitized: bool) -> dict:
    env = dict(os.environ)
    if sanitized:
        env["UBSAN_OPTIONS"] = "halt_on_error=0:print_stacktrace=0"
    else:
        env.pop("UBSAN_OPTIONS", None)
    proc = subprocess.run([binary, fixture], capture_output=True, text=True,
                          env=env, timeout=30)
    found = re.search(r"DECISION=(\w+)", proc.stdout)
    ub_lines = [ln.strip() for ln in proc.stderr.splitlines() if "runtime error:" in ln]
    float_cast = [ln for ln in ub_lines
                  if "outside the range of representable values of type" in ln]
    overflow = [ln for ln in ub_lines if "signed integer overflow" in ln]
    return {
        "rc": proc.returncode,
        "decision": found.group(1) if found else "NO_DECISION",
        "stdout": proc.stdout.strip(),
        "stderr": proc.stderr.strip(),
        "ubsan_reports": len(ub_lines),
        "ubsan_float_cast_reports": len(float_cast),
        "ubsan_signed_overflow_reports": len(overflow),
        "ubsan_lines": ub_lines,
    }


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--red-plain", required=True)
    ap.add_argument("--red-san", required=True)
    ap.add_argument("--green-san", required=True)
    ap.add_argument("--pins", required=True)
    ap.add_argument("--red-source", required=True)
    ap.add_argument("--evidence", required=True)
    args = ap.parse_args()

    os.makedirs(args.evidence, exist_ok=True)
    pin_evidence = verify_pins(args.pins, args.red_source)

    arms = {
        "red_plain": (args.red_plain, False),
        "red_san": (args.red_san, True),
        "green_san": (args.green_san, True),
    }
    nm = {name: handler_counts(path) for name, (path, _) in arms.items()}
    handler_ok = (nm["red_plain"]["float_cast"] == 0
                  and nm["red_san"]["float_cast"] == 1
                  and nm["green_san"]["float_cast"] == 1)

    results = []
    failures = []
    for name, auth, exp_red, exp_green, is_bad in make_cases():
        fixture = os.path.join(args.evidence, name + ".json")
        with open(fixture, "w", encoding="utf-8") as handle:
            json.dump(auth, handle)
        row = {"case": name, "known_bad": is_bad,
               "expected_red": exp_red, "expected_green": exp_green, "arms": {}}
        for arm, (path, sanitized) in arms.items():
            row["arms"][arm] = run_probe(path, fixture, sanitized)
        rp, rs, gs = (row["arms"][k] for k in ("red_plain", "red_san", "green_san"))
        checks = case_checks(name, rp, rs, gs, exp_red, exp_green, is_bad)
        row["checks"] = checks
        row["pass"] = all(row["checks"].values())
        if not row["pass"]:
            failures.append(name)
        results.append(row)
        print("[%s] %s known_bad=%s" % (name, "PASS" if row["pass"] else "FAIL", is_bad))
        for arm in arms:
            r = row["arms"][arm]
            print("    %-9s decision=%-12s ub=%d float_cast=%d overflow=%d"
                  % (arm, r["decision"], r["ubsan_reports"],
                     r["ubsan_float_cast_reports"], r["ubsan_signed_overflow_reports"]))
            for line in r["ubsan_lines"][:4]:
                print("      UBSAN:", line)

    report = {
        "scenario_id": "PLEX-JWT-EXP-CAST-UB-01",
        "pin_evidence": pin_evidence,
        "sanitizer_handler_proof": nm,
        "handler_proof_ok": handler_ok,
        "case_count": len(results),
        "control_count": sum(1 for row in results if not row["known_bad"]),
        "known_bad_count": sum(1 for row in results if row["known_bad"]),
        "failures": failures,
        "results": results,
    }
    with open(os.path.join(args.evidence, "results.json"), "w", encoding="utf-8") as handle:
        json.dump(report, handle, indent=2)
    passed = not failures and handler_ok
    with open(os.path.join(args.evidence, "gate-output.txt"), "w", encoding="utf-8") as handle:
        handle.write("SCENARIO=PLEX-JWT-EXP-CAST-UB-01\n")
        handle.write("GATE_VERDICT=%s\n" % ("PASS" if passed else "FAIL"))
        handle.write("pin_evidence=%s\n" % json.dumps(pin_evidence))
        handle.write("sanitizer_handler_proof=%s handler_proof_ok=%s\n"
                     % (json.dumps(nm), handler_ok))
        for row in results:
            handle.write("[%s] pass=%s known_bad=%s\n"
                         % (row["case"], row["pass"], row["known_bad"]))
            for arm, r in row["arms"].items():
                handle.write("  %s: decision=%s ub=%d float_cast=%d overflow=%d\n"
                             % (arm, r["decision"], r["ubsan_reports"],
                                r["ubsan_float_cast_reports"],
                                r["ubsan_signed_overflow_reports"]))
    if not handler_ok:
        print("HANDLER PROOF FAILED: expected float_cast 0/1/1 for red_plain/red_san/green_san")
    print("GATE VERDICT: %s (%d/%d cases) evidence=%s"
          % ("PASS" if passed else "FAIL", len(results) - len(failures), len(results),
             args.evidence))
    return 0 if passed else 1


if __name__ == "__main__":
    sys.exit(main())
