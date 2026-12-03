#!/usr/bin/env python3
"""Checker for the two-sided VC-DURATION-CAST-UB-01 CTest gate.

Invoked by CTest with --mode pin|ubsan|asan|plain|all. Every assertion is on
observed process output; source text is checked only for pin integrity.
"""
import argparse, hashlib, os, pathlib, re, shutil, subprocess, sys

PIN_PREFIX_SHA = "15159d4de6d82e08a12a54535479862c64b5eaa6d2d2446cae6d1cacd197fcc8"
PIN_FULL_SHA = "ec88fee03afe711bdf5c89e542398bd885bb06f9fb3a39ceed6927ee7035cd20"
UB_CASES = ["huge_pos_1e308", "huge_neg_1e308", "nan", "past_qint64_1_5e19"]
CAP_OVER = "cap_over_9e15"

# Expected (accepted, durMs) on the FIXED (GREEN) side.
GREEN_EXPECT = {
    "valid_90000":        (True,  90000),
    "fractional_1234_5":  (True,  1234),
    "zero":               (False, 0),
    "negative_one":       (False, 0),
    "missing_key":        (False, 0),
    "empty_id":           (False, 0),
    "string_90000":       (True,  90000),
    "string_abc":         (False, 0),
    "string_90000abc":    (False, 0),
    "int_90000":          (True,  90000),
    "qlonglong_90000":    (True,  90000),
    "huge_pos_1e308":     (False, 0),
    "huge_neg_1e308":     (False, 0),
    "nan":                (False, 0),
    "past_qint64_1_5e19": (False, 0),
    "cap_boundary_9e15":  (True,  9000000000000000),
    "cap_over_9e15":      (False, 0),
}
CASES = list(GREEN_EXPECT)
# RED differs from GREEN only on the over-cap policy case.
RED_EXPECT = dict(GREEN_EXPECT, **{CAP_OVER: (True, 9100000000000000)})

RE = re.compile(r"^CASE\s+(\S+)\s+RET\s+([01])\s+DUR\s+(-?\d+)$", re.M)
UBSAN_MSG = "outside the range of representable values"


def drive(binary, case, verbose=False):
    env = dict(os.environ)
    env["QT_QPA_PLATFORM"] = "offscreen"
    env["UBSAN_OPTIONS"] = "print_stacktrace=0:halt_on_error=0"
    env["ASAN_OPTIONS"] = "detect_leaks=1:halt_on_error=0:abort_on_error=0"
    p = subprocess.run([str(binary), case], env=env, capture_output=True,
                       text=True, timeout=30)
    m = RE.search(p.stdout or "")
    rec = {"rc": p.returncode,
           "case_lines": len(RE.findall(p.stdout or "")),
           "ret": bool(int(m.group(2))) if m else None,
           "dur": int(m.group(3)) if m else None,
           "ubsan": [ln for ln in (p.stderr or "").splitlines()
                     if "runtime error:" in ln],
           "asan": [ln for ln in (p.stderr or "").splitlines()
                    if "AddressSanitizer" in ln or "LeakSanitizer" in ln]}
    if verbose:
        print("  %-22s ret=%-5s dur=%-18s ub=%d asan=%d rc=%d" %
              (case, rec["ret"], rec["dur"], len(rec["ubsan"]), len(rec["asan"]), rec["rc"]))
    return rec


def arm(binary, verbose=False):
    return {c: drive(binary, c, verbose) for c in CASES}


def fail(msg, errors):
    errors.append(msg)
    print("FAIL:", msg)


def check_pin(pin_file, bin_dir, errors):
    pin = pathlib.Path(pin_file).read_bytes()
    full_sha = hashlib.sha256(pin).hexdigest()
    prefix = b"".join(pin.splitlines(keepends=True)[:23])
    prefix_sha = hashlib.sha256(prefix).hexdigest()
    print("pin sha256 (full body):", full_sha, " (first 23 lines):", prefix_sha)
    if full_sha != PIN_FULL_SHA:
        fail("pinned_fragment.inc sha256 %s != %s" % (full_sha, PIN_FULL_SHA), errors)
    if prefix_sha != PIN_PREFIX_SHA:
        fail("pinned prefix sha256 %s != torture pin %s" % (prefix_sha, PIN_PREFIX_SHA), errors)
    cast = b'static_cast<qint64>(m.value(QStringLiteral("duration")).toDouble())'
    if pin.count(cast) != 1:
        fail("verbatim unguarded cast occurs %d times in pinned fragment" % pin.count(cast), errors)
    nm = shutil.which("nm")
    if nm:
        counts = {}
        for name in ("red_ubsan", "green_ubsan", "red_asan", "green_asan", "red_plain"):
            b = pathlib.Path(bin_dir) / name
            if not b.exists():
                continue
            out = subprocess.run([nm, str(b)], capture_output=True, text=True).stdout
            counts[name] = sum(1 for ln in out.splitlines() if "float_cast" in ln)
        print("nm float_cast handlers:", counts)
        for name in ("red_ubsan", "green_ubsan"):
            if counts.get(name, 0) < 1:
                fail("%s has no float_cast handler: UB would not be detected" % name, errors)
        for name in ("red_plain", "red_asan", "green_asan"):
            if counts.get(name, -1) != 0:
                fail("%s unexpectedly carries a float_cast handler" % name, errors)


def check_behavior(name, recs, expect, errors):
    for c in CASES:
        r = recs[c]
        if r["rc"] != 0:
            fail("%s/%s rc=%d (sanitizer halt?)" % (name, c, r["rc"]), errors)
        if r["case_lines"] != 1:
            fail("%s/%s emitted %d CASE lines, want exactly 1" %
                 (name, c, r["case_lines"]), errors)
        if (r["ret"], r["dur"]) != expect[c]:
            fail("%s/%s got (%s,%s) want %s" % (name, c, r["ret"], r["dur"], expect[c]), errors)


def check_ubsan(bin_dir, errors, verbose):
    red = arm(pathlib.Path(bin_dir) / "red_ubsan", verbose)
    green = arm(pathlib.Path(bin_dir) / "green_ubsan", verbose)
    print("[ubsan] RED")
    check_behavior("red_ubsan", red, RED_EXPECT, errors)
    print("[ubsan] GREEN")
    check_behavior("green_ubsan", green, GREEN_EXPECT, errors)
    for c in CASES:
        nred, ngreen = len(red[c]["ubsan"]), len(green[c]["ubsan"])
        if c in UB_CASES:
            if nred != 1:
                fail("red_ubsan/%s: %d diagnostics, want exactly 1" % (c, nred), errors)
            elif UBSAN_MSG not in red[c]["ubsan"][0]:
                fail("red_ubsan/%s: unexpected diagnostic %r" % (c, red[c]["ubsan"][0]), errors)
        elif nred != 0:
            fail("red_ubsan/%s: unexpected diagnostic %s" % (c, red[c]["ubsan"]), errors)
        if ngreen != 0:
            fail("green_ubsan/%s: %d diagnostics, want 0" % (c, ngreen), errors)
    controls = [c for c in CASES if c != CAP_OVER]
    for c in controls:
        if (red[c]["ret"], red[c]["dur"]) != (green[c]["ret"], green[c]["dur"]):
            fail("control %s differs across RED/GREEN" % c, errors)
    if (red[CAP_OVER]["ret"], red[CAP_OVER]["dur"]) == (green[CAP_OVER]["ret"], green[CAP_OVER]["dur"]):
        fail("documented cap policy divergence %s disappeared" % CAP_OVER, errors)
    print("controls identical:", len(controls), "of", len(CASES),
          "; documented divergences: 1 (%s)" % CAP_OVER)


def check_asan(bin_dir, errors, verbose):
    for name, expect in (("red_asan", RED_EXPECT), ("green_asan", GREEN_EXPECT)):
        recs = arm(pathlib.Path(bin_dir) / name, verbose)
        print("[asan]", name)
        check_behavior(name, recs, expect, errors)
        for c in CASES:
            if recs[c]["asan"]:
                fail("%s/%s ASan/LSan output: %s" % (name, c, recs[c]["asan"]), errors)
            if recs[c]["ubsan"]:
                fail("%s/%s unexpected UBSan output: %s" % (name, c, recs[c]["ubsan"]), errors)


def check_plain(bin_dir, errors, verbose):
    recs = arm(pathlib.Path(bin_dir) / "red_plain", verbose)
    print("[plain] red_plain")
    check_behavior("red_plain", recs, RED_EXPECT, errors)
    for c in CASES:
        if recs[c]["ubsan"] or recs[c]["asan"]:
            fail("red_plain/%s has sanitizer output" % c, errors)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bindir", required=True)
    ap.add_argument("--pin", required=True)
    ap.add_argument("--mode", default="all", choices=["pin", "ubsan", "asan", "plain", "all"])
    ap.add_argument("--verbose", action="store_true")
    a = ap.parse_args()
    errors = []
    if a.mode in ("pin", "all"):
        check_pin(a.pin, a.bindir, errors)
    if a.mode in ("ubsan", "all"):
        check_ubsan(a.bindir, errors, a.verbose)
    if a.mode in ("asan", "all"):
        check_asan(a.bindir, errors, a.verbose)
    if a.mode in ("plain", "all"):
        check_plain(a.bindir, errors, a.verbose)
    if errors:
        print("GATE FAILED: %d assertion(s)" % len(errors))
        return 1
    print("GATE PASSED (mode=%s, %d cases)" % (a.mode, len(CASES)))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
