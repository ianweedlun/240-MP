#!/usr/bin/env python3
"""Oracle for the checked-in YT-SPONSOR-STAMP-CAST-UB-01 two-sided CTest gate.

Invoked by CTest with --mode pin|ubsan|asan|plain. Every verdict comes from
observed driver output; source text is read only for pin integrity.
--expect-red flips the GREEN expectations so the same oracle can prove
discrimination when GATE_GREEN_SOURCE points at a substituted pre-fix source.
"""
import argparse
import hashlib
import json
import os
import pathlib
import platform
import re
import shutil
import subprocess
import sys
import time

HERE = pathlib.Path(__file__).resolve().parent
SRC = HERE.parents[3]

PIN_FULL_SHA = "25535724a8efc6c515707caea890e0de37aa13c87b9c2b99c37e19726ced288a"
BLOCK_SHA = {
    "load-cast": "f884b8696b3111e2ec4cb55a9a906a822d99e1116d8d59b57b7e3c81b0822b01",
    "restamp": "6eff89b13082617480078b200cc8e3fc46d946c2121ec2643db4adaead2745d4",
    "save-roundtrip": "76cdce0b24227e6843ac8ab36eb4193be842994a816ecf29c9dabc105b4796bf",
}
ANCHORS = {
    "load-cast": ('m_sponsorFetchedAt.insert(vid, static_cast<qint64>(',
                  'o.value(QStringLiteral("fetchedAt")).toDouble(0)));'),
    "restamp": ('for (auto it = m_sponsorFetchedAt.begin(); it != m_sponsorFetchedAt.end(); ++it) {',
                '                    it.value() = now;\n            }'),
    "save-roundtrip": ('e.insert(QStringLiteral("fetchedAt"), double(m_sponsorFetchedAt.value(vid)));',
                       'e.insert(QStringLiteral("fetchedAt"), double(m_sponsorFetchedAt.value(vid)));'),
}

CASES = [
    "ub_huge_finite", "ub_max_int", "ttl_poison_future", "cap_over_9e15",
    "control_valid", "control_zero", "control_missing", "control_fractional",
    "control_boundary", "control_boundary_minus1", "control_boundary_plus1",
    "control_roundtrip", "control_negative", "control_negative_large",
    "cap_boundary_9e15",
]
UB_CASES = ["ub_huge_finite", "ub_max_int"]
POISON_CASES = ["ttl_poison_future", "cap_over_9e15"]
NEG_CASES = UB_CASES + POISON_CASES
DEFER_CASES = {"control_boundary", "control_boundary_minus1", "control_boundary_plus1"}
ACCEPTED_CASES = {
    "control_valid", "control_fractional", "control_boundary",
    "control_boundary_minus1", "control_boundary_plus1", "control_roundtrip",
    "cap_boundary_9e15",
}

# Post-fix / RED-common verdicts for the 11 controls.
CONTROL_VERDICT = {
    "control_valid":          (1, 0, 1, 1),
    "control_zero":           (1, 0, 1, 1),
    "control_missing":        (1, 0, 1, 1),
    "control_fractional":     (1, 0, 1, 1),
    "control_boundary":       (0, 0, 1, 1),
    "control_boundary_minus1":(0, 0, 1, 1),
    "control_boundary_plus1": (1, 0, 1, 1),
    "control_roundtrip":      (1, 0, 1, 1),
    "control_negative":       (1, 0, 1, 1),
    "control_negative_large": (1, 0, 1, 1),
    "cap_boundary_9e15":      (1, 1, 0, 1),
}
# Post-fix negative verdicts (rejected -> restamped -> stale 15 d on).
FIXED_NEG_VERDICT = {c: (1, 0, 1, 1) for c in NEG_CASES}
# Pre-fix poison survives: still "fresh" 15 d later, never refetched.
RED_POISON_VERDICT = {c: (1, 1, 0, 1) for c in POISON_CASES}
# UB cases on x86 wrap negative and are laundered by the restamp. On AArch64
# the cast saturates positive and is not laundered, so the verdict is gated on
# host architecture rather than asserted unconditionally.
RED_UB_VERDICT_X86 = {c: (1, 0, 1, 1) for c in UB_CASES}
IS_X86 = platform.machine() in ("x86_64", "AMD64", "i386", "i686")

RE = re.compile(r"^\{\"case\":\"([^\"]+)\".*\}$", re.M)
UBSAN_MSG = "outside the range of representable values"
FIELDS = ("parse_error", "loaded", "stamp", "fresh_now", "fresh_later",
          "idle_at_later", "round_trip", "ready_signals")


def sha(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def extract(text: str, start_anchor: str, end_anchor: str, name: str) -> str:
    start = text.find(start_anchor)
    if start < 0:
        raise AssertionError("%s: start anchor missing" % name)
    if text.find(start_anchor, start + 1) >= 0:
        raise AssertionError("%s: start anchor not unique" % name)
    end = text.find(end_anchor, start)
    if end < 0:
        raise AssertionError("%s: end anchor missing" % name)
    return text[start:end + len(end_anchor)]


def fail(errors, msg):
    errors.append(msg)
    print("FAIL:", msg)


def check_pin(errors):
    pin_path = HERE / "pinned_fragments.inc"
    pin = pin_path.read_bytes()
    if sha(pin) != PIN_FULL_SHA:
        fail(errors, "pinned_fragments.inc sha256 %s != %s" % (sha(pin), PIN_FULL_SHA))
    shim = (HERE / "gate_shim.cpp").read_text()
    if '#include "pinned_fragments.inc"' not in shim:
        fail(errors, "gate_shim.cpp does not compile the pinned oracle include")
    for name, (start, end) in ANCHORS.items():
        pin_block = extract(pin.decode(), start, end, name)
        got = sha(pin_block.encode())
        if got != BLOCK_SHA[name]:
            fail(errors, "%s pin sha256 %s != %s" % (name, got, BLOCK_SHA[name]))
        if start in shim or end in shim:
            fail(errors, "%s block is duplicated in gate_shim.cpp instead of the oracle" % name)
    load_block = extract(pin.decode(), *ANCHORS["load-cast"], "load-cast")
    if load_block.count("static_cast<qint64>") != 1:
        fail(errors, "pinned load block has %d casts, want 1"
             % load_block.count("static_cast<qint64>"))

    backend = SRC / "modules/youtube/YouTubeBackend.cpp"
    product = backend.read_text()
    if "std::isfinite(candidate)" not in product or "candidate <= 9e15" not in product:
        fail(errors, "product source lacks the guarded fetchedAt load")
    if 'o.value(QStringLiteral("fetchedAt")).toDouble(0)' in product:
        fail(errors, "product source still contains the unguarded fetchedAt cast")


def drive(binary, arg, verbose=False):
    env = dict(os.environ)
    env["QT_QPA_PLATFORM"] = "offscreen"
    env["UBSAN_OPTIONS"] = "print_stacktrace=1:halt_on_error=0"
    env["ASAN_OPTIONS"] = "detect_leaks=1:halt_on_error=0:abort_on_error=0"
    p = subprocess.run([str(binary), arg], env=env, capture_output=True,
                       text=True, timeout=40)
    rows, saved = {}, {}
    for line in (p.stdout or "").splitlines():
        if line.startswith("{"):
            row = json.loads(line)
            rows[row["case"]] = row
        elif line.startswith("SAVED "):
            parts = line.split(" ", 2)
            saved[parts[1]] = parts[2] if len(parts) > 2 else ""
    rec = {
        "rc": p.returncode,
        "rows": rows,
        "saved": saved,
        "ubsan": [ln for ln in (p.stderr or "").splitlines()
                  if "runtime error:" in ln],
        "asan": [ln for ln in (p.stderr or "").splitlines()
                 if "AddressSanitizer" in ln or "LeakSanitizer" in ln],
        "stderr": p.stderr or "",
        "nlines": sum(1 for ln in (p.stdout or "").splitlines() if ln.startswith("{")),
    }
    if verbose:
        print("  %-24s rc=%d rows=%d ub=%d asan=%d" %
              (arg, rec["rc"], rec["nlines"], len(rec["ubsan"]), len(rec["asan"])))
    return rec


def arm(binary, verbose=False, guard=False):
    out = {}
    for name in CASES:
        out[name] = drive(binary, name, verbose)
    if guard:
        g = drive(binary, "--guard", verbose)
        out["__guard"] = g
    return out


def handler_counts(bin_dir):
    nm = shutil.which("nm")
    counts = {}
    if not nm:
        return counts
    for name in ("red_plain", "red_ubsan", "red_asan", "green_ubsan", "green_asan"):
        b = pathlib.Path(bin_dir) / name
        if not b.exists():
            continue
        out = subprocess.run([nm, str(b)], capture_output=True, text=True).stdout
        counts[name] = sum(1 for ln in out.splitlines() if "float_cast" in ln)
    return counts


def check_handlers(bin_dir, errors):
    counts = handler_counts(bin_dir)
    print("nm float_cast handlers:", counts)
    for name in ("red_ubsan", "green_ubsan"):
        if counts.get(name, 0) < 1:
            fail(errors, "%s has no float_cast handler; UB would be invisible" % name)
    for name in ("red_plain", "red_asan", "green_asan"):
        if counts.get(name, -1) != 0:
            fail(errors, "%s unexpectedly carries a float_cast handler" % name)


def check_driver(arm_recs, label, errors):
    for c in CASES:
        r = arm_recs[c]
        if r["rc"] != 0:
            fail(errors, "%s/%s rc=%d" % (label, c, r["rc"]))
        if r["nlines"] != 1 or c not in r["rows"]:
            fail(errors, "%s/%s emitted %d JSON rows, want 1" % (label, c, r["nlines"]))
            continue
        row = r["rows"][c]
        if row.get("parse_error") != 0:
            fail(errors, "%s/%s parse_error=%s" % (label, c, row.get("parse_error")))
        for field in FIELDS:
            if field not in row:
                fail(errors, "%s/%s missing field %s" % (label, c, field))


def verdict(row):
    return (row["fresh_now"], row["fresh_later"],
            row["idle_at_later"], row["round_trip"])


def check_behavior(arm_recs, label, is_green, expect_red, errors):
    expected = dict(CONTROL_VERDICT)
    if is_green and not expect_red:
        expected.update(FIXED_NEG_VERDICT)
    else:
        expected.update(RED_POISON_VERDICT)
        if IS_X86:
            expected.update(RED_UB_VERDICT_X86)
    own_now = int(time.time() * 1000)
    for c in CASES:
        row = arm_recs[c]["rows"].get(c)
        if not row:
            continue
        if c in expected and verdict(row) != expected[c]:
            fail(errors, "%s/%s verdict %s want %s" %
                 (label, c, verdict(row), expected[c]))
        if row["idle_at_later"] != 1 - row["fresh_later"]:
            fail(errors, "%s/%s idle/fresh-later invariant broken" % (label, c))
        if row["round_trip"] != 1:
            fail(errors, "%s/%s round_trip=%d" % (label, c, row["round_trip"]))
        if row["stamp"] <= 0:
            fail(errors, "%s/%s stamp=%d not positive" % (label, c, row["stamp"]))

        accepted = c in ACCEPTED_CASES
        if (not is_green or expect_red) and c in RED_POISON_VERDICT:
            accepted = True  # poison survives the cast in range on the RED side
        if accepted:
            if row["loaded"] != row["stamp"]:
                fail(errors, "%s/%s accepted stamp changed loaded=%d stamp=%d" %
                     (label, c, row["loaded"], row["stamp"]))
        else:
            if is_green:
                if row["loaded"] != row["stamp"]:
                    fail(errors, "%s/%s GREEN observable changed across reload" %
                         (label, c))
            elif c in ("control_zero", "control_missing"):
                if row["loaded"] != 0:
                    fail(errors, "%s/%s loaded=%d want 0" % (label, c, row["loaded"]))
            elif c == "control_negative" and row["loaded"] != -1:
                fail(errors, "%s/%s loaded=%d want -1" % (label, c, row["loaded"]))
            elif c == "control_negative_large" and row["loaded"] != -9000000000000000000:
                fail(errors, "%s/%s loaded=%d want -9e18" % (label, c, row["loaded"]))
            elif c in POISON_CASES:
                want = 9000000000000000000 if c == "ttl_poison_future" else 9000000000000001
                if row["loaded"] != want:
                    fail(errors, "%s/%s poison loaded=%d want %d" % (label, c, row["loaded"], want))
            if abs(row["stamp"] - own_now) > 120000:
                fail(errors, "%s/%s restamp %d is not near wall clock" %
                     (label, c, row["stamp"]))

        if is_green:
            want_ready = -1 if c in DEFER_CASES else 1
            if row["ready_signals"] != want_ready:
                fail(errors, "%s/%s ready_signals=%d want %d" %
                     (label, c, row["ready_signals"], want_ready))


def check_ubsan(bin_dir, errors, verbose, expect_red=False):
    check_handlers(bin_dir, errors)
    red = arm(pathlib.Path(bin_dir) / "red_ubsan", verbose)
    green = arm(pathlib.Path(bin_dir) / "green_ubsan", verbose)
    print("[ubsan] RED")
    check_driver(red, "red_ubsan", errors)
    check_behavior(red, "red_ubsan", False, False, errors)
    print("[ubsan] GREEN")
    check_driver(green, "green_ubsan", errors)
    check_behavior(green, "green_ubsan", True, expect_red, errors)
    for c in CASES:
        nred, ngreen = len(red[c]["ubsan"]), len(green[c]["ubsan"])
        want_red = 1 if c in UB_CASES else 0
        want_green = 1 if (expect_red and c in UB_CASES) else 0
        if nred != want_red:
            fail(errors, "red_ubsan/%s: %d diagnostics, want %d" % (c, nred, want_red))
        elif nred and UBSAN_MSG not in red[c]["ubsan"][0]:
            fail(errors, "red_ubsan/%s: unexpected diagnostic %r" % (c, red[c]["ubsan"][0]))
        if ngreen != want_green:
            fail(errors, "green_ubsan/%s: %d diagnostics, want %d" % (c, ngreen, want_green))
        elif ngreen and UBSAN_MSG not in green[c]["ubsan"][0]:
            fail(errors, "green_ubsan/%s: unexpected diagnostic %r" % (c, green[c]["ubsan"][0]))
    check_saved(red, "red_ubsan", True, errors)
    check_saved(green, "green_ubsan", expect_red, errors)


def check_asan(bin_dir, errors, verbose, expect_red=False):
    for name, is_green in (("red_asan", False), ("green_asan", True)):
        recs = arm(pathlib.Path(bin_dir) / name, verbose)
        print("[asan]", name)
        check_driver(recs, name, errors)
        check_behavior(recs, name, is_green, expect_red, errors)
        for c in CASES:
            if recs[c]["asan"]:
                fail(errors, "%s/%s ASan/LSan: %s" % (name, c, recs[c]["asan"]))
            if recs[c]["ubsan"]:
                fail(errors, "%s/%s unexpected UBSan: %s" % (name, c, recs[c]["ubsan"]))
        check_saved(recs, name, (expect_red if is_green else True), errors)
        if is_green:
            for c in CASES:
                if "[Youtube] sponsor start" in recs[c]["stderr"]:
                    fail(errors, "green_asan/%s hit the network branch" % c)


def check_plain(bin_dir, errors, verbose):
    recs = arm(pathlib.Path(bin_dir) / "red_plain", verbose)
    print("[plain] red_plain")
    check_driver(recs, "red_plain", errors)
    check_behavior(recs, "red_plain", False, False, errors)
    for c in CASES:
        if recs[c]["ubsan"] or recs[c]["asan"]:
            fail(errors, "red_plain/%s has sanitizer output" % c)
    check_saved(recs, "red_plain", True, errors)


def check_saved(arm_recs, label, pre_fix, errors):
    for c in POISON_CASES:
        saved = arm_recs[c]["saved"].get(c)
        if saved is None:
            fail(errors, "%s/%s missing SAVED line" % (label, c))
            continue
        try:
            rows = json.loads(saved)
            v = rows[0].get("fetchedAt") if rows else None
        except (ValueError, IndexError, TypeError):
            v = None
        poisoned = isinstance(v, (int, float)) and v > 9e15
        if pre_fix and not poisoned:
            fail(errors, "%s/%s pre-fix poison not persisted: %s" % (label, c, saved))
        if not pre_fix and poisoned:
            fail(errors, "%s/%s post-fix still persists poison: %s" % (label, c, saved))


def check_guards(bin_dir, errors):
    for name in ("red_plain", "green_ubsan"):
        b = pathlib.Path(bin_dir) / name
        if not b.exists():
            continue
        g = drive(b, "--guard")
        for case in ("guard_nan", "guard_inf"):
            row = g["rows"].get(case)
            if not row or row.get("parse_error") != 7:
                fail(errors, "%s/%s: Qt accepted a non-finite literal: %s"
                     % (name, case, row))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bindir", required=True)
    ap.add_argument("--mode", default="all",
                    choices=["pin", "ubsan", "asan", "plain", "all"])
    ap.add_argument("--expect-red", action="store_true",
                    help="assert pre-fix GREEN verdicts (discrimination build)")
    ap.add_argument("--verbose", action="store_true")
    a = ap.parse_args()
    errors = []
    if a.mode in ("pin", "all"):
        check_pin(errors)
        check_guards(a.bindir, errors)
    if a.mode in ("ubsan", "all"):
        check_ubsan(a.bindir, errors, a.verbose, a.expect_red)
    if a.mode in ("asan", "all"):
        check_asan(a.bindir, errors, a.verbose, a.expect_red)
    if a.mode in ("plain", "all"):
        check_plain(a.bindir, errors, a.verbose)
    if errors:
        print("GATE FAILED: %d assertion(s)" % len(errors))
        return 1
    print("GATE PASSED (mode=%s, %d cases, expect_red=%s)" %
          (a.mode, len(CASES), a.expect_red))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
