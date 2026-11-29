#!/usr/bin/env python3
"""Oracle for the checked-in YT-AUTH-EXPIRES-CAST-UB-01 two-sided CTest gate.

CTest invokes this with --mode pin|ubsan|asan|plain. Every verdict comes from
observed driver output; source text is read only for pin integrity.
--expect-red flips GREEN expectations so the same oracle proves discrimination
when GATE_GREEN_SOURCE points at a substituted pre-fix source.
"""
import argparse
import hashlib
import json
import os
import pathlib
import shutil
import subprocess
import time

HERE = pathlib.Path(__file__).resolve().parent
SRC = HERE.parents[3]

PIN_FULL_SHA = "7d44be309335509f80bdc4dfd10c2c7086f64e68578c615e8b4ded0e0cb56bb3"
BLOCK_SHA = {
    "cast": "1b3f4d0a580baa01943e2cd4e19f9941d2da33c6f73ce67d327ec90bc898288d",
    "accessExpired": "c9ce4c1e2464e57a3be20b581b44eb62d5a14252460d583f7830a3f12a77d91d",
}
YTAUTH_H_SHA = "0a9e447a72c1a2dadefe100482612c544a37a41b3fd95271670af7759b5cc1de"

CASES = [
    "pos_overflow", "neg_overflow", "above_i64",
    "cap_boundary_9e15", "cap_over_9e15",
    "fractional", "string_type", "bool_type",
    "ctrl_future", "ctrl_past", "ctrl_zero", "ctrl_neg", "ctrl_missing",
    "ctrl_refresh_keeps_signed_in", "ctrl_invalid_arms_refresh",
    "ctrl_reload", "ctrl_save_roundtrip",
]
UB_CASES = ["pos_overflow", "neg_overflow", "above_i64"]
REJECT_CASES = UB_CASES + ["cap_over_9e15", "string_type", "bool_type", "ctrl_neg",
                           "ctrl_invalid_arms_refresh"]
REFRESH_CASES = {"ctrl_refresh_keeps_signed_in", "ctrl_invalid_arms_refresh"}
I64_MIN = -9223372036854775808
UBSAN_MSG = "outside the range of representable values"
FIELDS = ("epoch", "accepted", "invalid", "expired", "signed_in_no_refresh",
          "signed_in_with_refresh", "check_signin_no_refresh", "refresh_armed",
          "saved_has_expires", "reload_same", "roundtrip_same")


def sha(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def fail(errors, msg):
    errors.append(msg)
    print("FAIL:", msg)


def extract(text, start, end, name):
    i = text.find(start)
    if i < 0:
        raise AssertionError("%s: start anchor missing" % name)
    if text.find(start, i + 1) >= 0:
        raise AssertionError("%s: start anchor not unique" % name)
    j = text.find(end, i)
    if j < 0:
        raise AssertionError("%s: end anchor missing" % name)
    return text[i:j + len(end)]


def check_pin(errors):
    pin_path = HERE / "pinned_fragments.inc"
    pin = pin_path.read_bytes()
    if sha(pin) != PIN_FULL_SHA:
        fail(errors, "pinned_fragments.inc sha256 %s != %s" % (sha(pin), PIN_FULL_SHA))

    pin_text = pin.decode()
    cast = extract(pin_text,
                   "    m_accessExpiresEpoch  = static_cast<qint64>(",
                   "));\n", "cast")
    if sha(cast.encode()) != BLOCK_SHA["cast"]:
        fail(errors, "cast pin sha256 %s != %s" % (sha(cast.encode()), BLOCK_SHA["cast"]))
    if pin_text.count("static_cast<qint64>") != 1:
        fail(errors, "pinned oracle has %d casts, want 1" % pin_text.count("static_cast<qint64>"))

    acc = extract(pin_text, "// expiresEpoch 0 (or negative)", "\n}\n", "accessExpired")
    if sha(acc.encode()) != BLOCK_SHA["accessExpired"]:
        fail(errors, "accessExpired pin sha256 %s != %s"
             % (sha(acc.encode()), BLOCK_SHA["accessExpired"]))

    driver = (HERE / "red_driver.cpp").read_text()
    if '#include "pinned_fragments.inc"' not in driver:
        fail(errors, "red_driver.cpp does not compile the pinned oracle include")

    backend = SRC / "modules/youtube/YouTubeBackend.cpp"
    product = backend.read_text()
    for token in ("std::isfinite(candidate)", "candidate <= 9e15", "m_accessExpiresInvalid"):
        if token not in product:
            fail(errors, "product source lacks %r" % token)
    unguarded = 'm_accessExpiresEpoch  = static_cast<qint64>(doc.value(QStringLiteral("expires")).toDouble());'
    if unguarded in product:
        fail(errors, "product source still contains the unguarded expires cast")

    header = (SRC / "util/YtAuthGate.h").read_bytes()
    if sha(header) != YTAUTH_H_SHA:
        fail(errors, "YtAuthGate.h sha256 %s != %s (kAuthSlackS must stay single-sourced)"
             % (sha(header), YTAUTH_H_SHA))


def drive(binary, arg):
    env = dict(os.environ)
    env["QT_QPA_PLATFORM"] = "offscreen"
    env["UBSAN_OPTIONS"] = "print_stacktrace=1:halt_on_error=0"
    env["ASAN_OPTIONS"] = "detect_leaks=1:halt_on_error=0:abort_on_error=0"
    p = subprocess.run([str(binary), arg], env=env, capture_output=True,
                       text=True, timeout=40)
    rows = {}
    for line in (p.stdout or "").splitlines():
        if line.startswith("{"):
            row = json.loads(line)
            rows[row["case"]] = row
    return {
        "rc": p.returncode,
        "rows": rows,
        "nlines": len(rows),
        "ubsan": [ln for ln in (p.stderr or "").splitlines() if "runtime error:" in ln],
        "asan": [ln for ln in (p.stderr or "").splitlines()
                 if "AddressSanitizer" in ln or "LeakSanitizer" in ln],
        "stderr": p.stderr or "",
    }


def arm(binary):
    return {name: drive(binary, name) for name in CASES}


def handler_counts(bin_dir):
    nm = shutil.which("nm")
    counts = {}
    if not nm:
        return counts
    for name in ("authprod_red_plain", "authprod_red_ubsan", "authprod_red_asan", "authprod_green_ubsan", "authprod_green_asan"):
        b = pathlib.Path(bin_dir) / name
        if not b.exists():
            continue
        out = subprocess.run([nm, str(b)], capture_output=True, text=True).stdout
        counts[name] = {
            "float_cast": sum(1 for ln in out.splitlines() if "float_cast" in ln),
            "float_cast_abort": sum(1 for ln in out.splitlines()
                                    if "float_cast_overflow_abort" in ln),
        }
    return counts


def check_handlers(bin_dir, errors):
    counts = handler_counts(bin_dir)
    print("nm float_cast handlers:", json.dumps(counts, sort_keys=True))
    if counts.get("authprod_red_ubsan", {}).get("float_cast", 0) < 1:
        fail(errors, "red_ubsan has no float_cast handler; UB would be invisible")
    for name in ("authprod_red_plain", "authprod_red_asan"):
        if counts.get(name, {}).get("float_cast", 0) != 0:
            fail(errors, "%s unexpectedly carries a float_cast handler" % name)
    for name in ("authprod_green_ubsan", "authprod_green_asan"):
        if counts.get(name, {}).get("float_cast_abort", 0) != 0:
            fail(errors, "%s carries __ubsan_handle_float_cast_overflow_abort" % name)


def check_driver(recs, label, errors):
    for c in CASES:
        r = recs[c]
        if r["rc"] != 0:
            fail(errors, "%s/%s rc=%d" % (label, c, r["rc"]))
        if r["nlines"] != 1 or c not in r["rows"]:
            fail(errors, "%s/%s emitted %d JSON rows, want 1" % (label, c, r["nlines"]))
            continue
        for field in FIELDS:
            if field not in r["rows"][c]:
                fail(errors, "%s/%s missing field %s" % (label, c, field))


def near_epoch(got, want, tol=120):
    return isinstance(got, int) and abs(got - want) <= tol


def check_behavior(recs, label, is_green, expect_red, now, errors):
    for c in CASES:
        row = recs[c].get(c)
        if not row:
            continue
        e, invalid = row["epoch"], row["invalid"]
        signed = row["signed_in_no_refresh"]
        saved = row["saved_has_expires"]

        if is_green and not expect_red:
            if c in UB_CASES:
                if e != 0:
                    fail(errors, "%s/%s epoch=%d, want 0" % (label, c, e))
                if invalid != 1 or signed != 0 or saved != 0:
                    fail(errors, "%s/%s invalid/signed/saved = %d/%d/%d want 1/0/0"
                         % (label, c, invalid, signed, saved))
            elif c in REJECT_CASES:
                if e != 0 or invalid != 1 or signed != 0 or saved != 0:
                    fail(errors, "%s/%s reject shape epoch/invalid/signed/saved = "
                         "%d/%d/%d/%d" % (label, c, e, invalid, signed, saved))
            elif c == "cap_boundary_9e15":
                if e != 9000000000000000 or invalid != 0 or signed != 0 or saved != 1:
                    fail(errors, "%s/%s cap boundary shape %d/%d/%d/%d"
                         % (label, c, e, invalid, signed, saved))
            elif c == "fractional":
                if e != 1 or invalid != 0 or saved != 1 or signed != 0:
                    fail(errors, "%s/%s fractional shape %d/%d/%d/%d"
                         % (label, c, e, invalid, signed, saved))
            elif c in ("ctrl_zero", "ctrl_missing"):
                if e != 0 or invalid != 0 or signed != 1 or saved != 0:
                    fail(errors, "%s/%s legacy-unknown shape %d/%d/%d/%d"
                         % (label, c, e, invalid, signed, saved))
            elif c == "ctrl_future":
                if not near_epoch(e, now + 3600) or invalid != 0 or signed != 1 or saved != 1:
                    fail(errors, "%s/%s future shape %d/%d/%d/%d"
                         % (label, c, e, invalid, signed, saved))
            elif c in ("ctrl_past", "ctrl_refresh_keeps_signed_in"):
                if not near_epoch(e, now - 3600) or invalid != 0 or saved != 1:
                    fail(errors, "%s/%s past shape %d/%d/%d"
                         % (label, c, e, invalid, saved))
                if signed != (1 if c == "ctrl_refresh_keeps_signed_in" else 0):
                    fail(errors, "%s/%s signed_in_no_refresh=%d" % (label, c, signed))
            elif c == "ctrl_reload":
                if row["reload_same"] != 1:
                    fail(errors, "%s/%s reload_same=%d" % (label, c, row["reload_same"]))
            elif c == "ctrl_save_roundtrip":
                if row["roundtrip_same"] != 1:
                    fail(errors, "%s/%s roundtrip_same=%d" % (label, c, row["roundtrip_same"]))
            if c in REFRESH_CASES:
                if row["refresh_armed"] != 1:
                    fail(errors, "%s/%s refresh_armed=%d, want 1" % (label, c, row["refresh_armed"]))
                if row["signed_in_with_refresh"] != 1:
                    fail(errors, "%s/%s signed_in_with_refresh=%d" % (label, c, row["signed_in_with_refresh"]))
            elif row["refresh_armed"] not in (0, -1):
                fail(errors, "%s/%s refresh_armed=%d" % (label, c, row["refresh_armed"]))
            if row["check_signin_no_refresh"] != signed:
                fail(errors, "%s/%s check_signin=%d != signedIn=%d"
                     % (label, c, row["check_signin_no_refresh"], signed))
        else:
            # RED (or GREEN in --expect-red discrimination mode): pre-fix shapes.
            if not is_green:
                if row["accepted"] != -1 or row["invalid"] != 0:
                    fail(errors, "%s/%s accepted/invalid = %d/%d, want -1/0"
                         % (label, c, row["accepted"], row["invalid"]))
            elif row["invalid"] != 0 or row["accepted"] not in (0, -1):
                fail(errors, "%s/%s expect-red accepted/invalid = %d/%d"
                     % (label, c, row["accepted"], row["invalid"]))
            if c in UB_CASES:
                if e != I64_MIN:
                    fail(errors, "%s/%s epoch=%d, want INT64_MIN" % (label, c, e))
                if signed != 1 or saved != 0:
                    fail(errors, "%s/%s signed/saved = %d/%d, want 1/0" % (label, c, signed, saved))
            elif c == "cap_boundary_9e15":
                if e != 9000000000000000 or saved != 1:
                    fail(errors, "%s/%s cap boundary shape %d/%d" % (label, c, e, saved))
            elif c == "cap_over_9e15":
                if e != 9000000000000001 or saved != 1:
                    fail(errors, "%s/%s cap-over shape %d/%d" % (label, c, e, saved))
            elif c == "ctrl_invalid_arms_refresh":
                if e != 9000000000000001 or saved != 1:
                    fail(errors, "%s/%s invalid-refresh shape %d/%d" % (label, c, e, saved))
            elif c == "fractional":
                if e != 1 or saved != 1:
                    fail(errors, "%s/%s fractional shape %d/%d" % (label, c, e, saved))
            elif c in ("string_type", "bool_type", "ctrl_zero", "ctrl_missing"):
                if e != 0 or saved != 0:
                    fail(errors, "%s/%s zero shape %d/%d" % (label, c, e, saved))
            elif c == "ctrl_neg":
                if e != -5 or saved != 0:
                    fail(errors, "%s/%s neg shape %d/%d" % (label, c, e, saved))
            elif c == "ctrl_future":
                if not near_epoch(e, now + 3600) or saved != 1:
                    fail(errors, "%s/%s future shape %d/%d" % (label, c, e, saved))
            elif c in ("ctrl_past", "ctrl_refresh_keeps_signed_in"):
                if not near_epoch(e, now - 3600) or saved != 1:
                    fail(errors, "%s/%s past shape %d/%d" % (label, c, e, saved))
            elif c == "ctrl_reload" and row["reload_same"] != 1:
                fail(errors, "%s/%s reload_same=%d" % (label, c, row["reload_same"]))
            elif c == "ctrl_save_roundtrip" and row["roundtrip_same"] != 1:
                fail(errors, "%s/%s roundtrip_same=%d" % (label, c, row["roundtrip_same"]))
            if is_green and c == "ctrl_refresh_keeps_signed_in" and row["refresh_armed"] != 1:
                fail(errors, "%s/%s pre-fix refresh not armed" % (label, c))


def check_ubsan(bin_dir, errors, expect_red):
    check_handlers(bin_dir, errors)
    now = int(time.time())
    red = arm(pathlib.Path(bin_dir) / "authprod_red_ubsan")
    green = arm(pathlib.Path(bin_dir) / "authprod_green_ubsan")
    print("[ubsan] RED")
    check_driver(red, "authprod_red_ubsan", errors)
    check_behavior(red, "authprod_red_ubsan", False, False, now, errors)
    print("[ubsan] GREEN")
    check_driver(green, "authprod_green_ubsan", errors)
    check_behavior(green, "authprod_green_ubsan", True, expect_red, now, errors)
    for c in CASES:
        nred = sum(1 for ln in red[c]["ubsan"] if UBSAN_MSG in ln)
        ngreen = sum(1 for ln in green[c]["ubsan"] if UBSAN_MSG in ln)
        want_red = 1 if c in UB_CASES else 0
        want_green = 1 if (expect_red and c in UB_CASES) else 0
        if nred != want_red:
            fail(errors, "red_ubsan/%s: %d float-cast diagnostics, want %d" % (c, nred, want_red))
        if ngreen != want_green:
            fail(errors, "green_ubsan/%s: %d float-cast diagnostics, want %d" % (c, ngreen, want_green))
        if len(red[c]["ubsan"]) != nred and nred:
            fail(errors, "red_ubsan/%s: unexpected diagnostic %r" % (c, red[c]["ubsan"]))
        if green[c]["ubsan"] and not (expect_red and c in UB_CASES):
            fail(errors, "green_ubsan/%s: unexpected sanitizer stderr %r" % (c, green[c]["ubsan"]))


def check_asan(bin_dir, errors, expect_red):
    now = int(time.time())
    for name, is_green in (("authprod_red_asan", False), ("authprod_green_asan", True)):
        recs = arm(pathlib.Path(bin_dir) / name)
        print("[asan]", name)
        check_driver(recs, name, errors)
        check_behavior(recs, name, is_green, expect_red, now, errors)
        for c in CASES:
            if recs[c]["asan"]:
                fail(errors, "%s/%s ASan/LSan: %s" % (name, c, recs[c]["asan"]))
            if recs[c]["ubsan"]:
                fail(errors, "%s/%s unexpected UBSan: %s" % (name, c, recs[c]["ubsan"]))


def check_plain(bin_dir, errors):
    now = int(time.time())
    recs = arm(pathlib.Path(bin_dir) / "authprod_red_plain")
    print("[plain] red_plain")
    check_driver(recs, "authprod_red_plain", errors)
    check_behavior(recs, "authprod_red_plain", False, False, now, errors)
    for c in CASES:
        if recs[c]["ubsan"] or recs[c]["asan"]:
            fail(errors, "red_plain/%s has sanitizer output" % c)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bindir", required=True)
    ap.add_argument("--mode", default="all",
                    choices=["pin", "ubsan", "asan", "plain", "all"])
    ap.add_argument("--expect-red", action="store_true")
    a = ap.parse_args()
    errors = []
    if a.mode in ("pin", "all"):
        check_pin(errors)
    if a.mode in ("ubsan", "all"):
        check_ubsan(a.bindir, errors, a.expect_red)
    if a.mode in ("asan", "all"):
        check_asan(a.bindir, errors, a.expect_red)
    if a.mode in ("plain", "all"):
        check_plain(a.bindir, errors)
    if errors:
        print("GATE FAILED: %d assertion(s)" % len(errors))
        return 1
    print("GATE PASSED (mode=%s, %d cases, expect_red=%s)" %
          (a.mode, len(CASES), a.expect_red))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
