#!/usr/bin/env python3
"""Oracle for the checked-in WEATHER-NET-QROUND-UB-01 two-sided CTest gate.

CTest invokes this with --mode pin|plain|ubsan|debug|asan|all. Every verdict
comes from observed driver output; source text is read only for pin integrity
and to confirm the product still routes every network value through the guard.
--expect-red flips the GREEN expectations so the same oracle proves the gate
catches a build whose guards were removed (-DGATE_UNGUARDED=ON).
"""
import argparse
import hashlib
import json
import os
import pathlib
import shutil
import subprocess

HERE = pathlib.Path(__file__).resolve().parent
SRC = HERE.parents[3]  # .../src/modules/weather/tests/weather_qround_gate -> src

PIN_SHA = {
    "pin_current.inc": "d1868761cdaa1d459d8d11a3a5d081f6ed533b87ac555126f109766d80d66523",
    "pin_nws.inc": "09f80bbec39a2a01c4abc75224227fe95998a97eaa708c3aa0192a926867d3a6",
    "pin_cardinal.inc": "20c441889297fe29845a7e2424c8023fa92c9491d774f5d4decf58c3fb21ae64",
}

FIELDS = ("condition", "conditionCode", "iconName", "pressure", "temperature",
          "humidity", "dewPoint", "wind", "visibility", "uvIndex")

# case -> (block, field, pre-fix RED value, guarded GREEN value)
KNOWN_BAD = {
    "temperature-oob":    ("current", "temperature", "-2147483648°", "100°"),
    "humidity-oob":       ("current", "humidity",    "-2147483648%", "100%"),
    "dewpoint-oob":       ("current", "dewPoint",    "-2147483648°", "100°"),
    "winddir-oob":        ("current", "wind",        "N 14",         "SSE 14"),
    "windspeed-oob":      ("current", "wind",        "S -2147483648", "S 600"),
    "visibility-oob":     ("current", "visibility",  "-2147483648 KM", "200 KM"),
    "uv-oob":             ("current", "uvIndex",     "-2147483648 moderate", "20 moderate"),
    "nws-humidity-oob":   ("nws", "humidity",   "-2147483648%", "100%"),
    "nws-winddir-oob":    ("nws", "wind",       "N 14",         "SSE 14"),
    "nws-windspeed-oob":  ("nws", "wind",       "S -2147483648", "S 600"),
    "nws-visibility-oob": ("nws", "visibility", "-2147483648 KM", "200 KM"),
}

# Full displayed shape for each control; identical on both arms.
CONTROL_EXPECT = {
    "normal-current": {
        "temperature": "21°", "humidity": "58%", "dewPoint": "12°",
        "wind": "S 14", "visibility": "10 KM", "uvIndex": "4 moderate"},
    "normal-nws": {
        "temperature": "21°", "humidity": "58%", "dewPoint": "12°",
        "wind": "S 14", "visibility": "10 KM", "uvIndex": ""},
    "zero-current": {
        "temperature": "0°", "humidity": "0%", "dewPoint": "0°",
        "wind": "N 0", "visibility": "0 KM", "uvIndex": "0 moderate"},
    "zero-nws": {
        "temperature": "0°", "humidity": "0%", "dewPoint": "0°",
        "wind": "N 0", "visibility": "0 KM", "uvIndex": ""},
    "missing-current": {
        "temperature": "0°", "humidity": "0%", "dewPoint": "0°",
        "wind": "N 0", "visibility": "0 KM", "uvIndex": ""},
    "missing-nws": {k: "" for k in FIELDS},
    "empty-current": {
        "temperature": "0°", "humidity": "0%", "dewPoint": "0°",
        "wind": "N 0", "visibility": "0 KM", "uvIndex": ""},
    "empty-nws": {k: "" for k in FIELDS},
    "negative-bearing-current": {
        "temperature": "21°", "humidity": "58%", "dewPoint": "12°",
        "wind": "NW 14", "visibility": "10 KM", "uvIndex": "4 moderate"},
    "negative-bearing-nws": {
        "temperature": "21°", "humidity": "58%", "dewPoint": "12°",
        "wind": "NW 14", "visibility": "10 KM", "uvIndex": ""},
}

ALL_CASES = list(KNOWN_BAD) + list(CONTROL_EXPECT)
UBSAN_MSG = "outside the range of representable values"
ASSERT_MSG = "ASSERT"


def sha(data):
    return hashlib.sha256(data).hexdigest()


def fail(errors, msg):
    errors.append(msg)
    print("FAIL:", msg)


def check_pin(errors):
    for name, want in PIN_SHA.items():
        path = HERE / name
        if not path.exists():
            fail(errors, "missing pin file %s" % name)
            continue
        got = sha(path.read_bytes())
        if got != want:
            fail(errors, "%s sha256 %s != %s" % (name, got, want))

    backend = (SRC / "modules/weather/WeatherBackend.cpp").read_text()
    header = (SRC / "modules/weather/WeatherCodes.h").read_text()
    for token in ("netNumber(", "netRound(", "boundedRound("):
        if token not in backend:
            fail(errors, "product WeatherBackend.cpp lacks %r" % token)
    for token in ("inline int boundedRound", "inline double netNumber",
                  "std::fmod(degrees, 360.0)"):
        if token not in header:
            fail(errors, "product WeatherCodes.h lacks %r" % token)
    if "int(qRound(degrees / 22.5)) % 16" in header:
        fail(errors, "product cardinal() still has the unguarded cast shape")
    # The only qRound left in the product must be the local music-volume value.
    n = backend.count("qRound(")
    if n != 1:
        fail(errors, "product WeatherBackend.cpp has %d qRound sites, want 1 (local music value)" % n)
    raw = ('qRound(cur["temperature_2m"].toDouble())',
           'qRound(cur["relative_humidity_2m"].toDouble())',
           'qRound(visMetres / 1000.0)',
           'qRound(num("humidity"))')
    for token in raw:
        if token in backend:
            fail(errors, "product still contains unguarded %r" % token)
    for name, driver in (("red_driver.cpp", "pin_current.inc"),
                         ("red_driver.cpp", "pin_nws.inc"),
                         ("red_driver.cpp", "pin_cardinal.inc")):
        text = (HERE / name).read_text()
        if '#include "%s"' % driver not in text:
            fail(errors, "%s does not compile %s" % (name, driver))
    if '#include "guard.h"' not in (HERE / "green_driver.cpp").read_text():
        fail(errors, "green_driver.cpp does not compile the product guard seam")
    print("[pin] 3 pin files, product wiring, 1 local qRound site checked")


def drive(binary, block, case):
    env = dict(os.environ)
    env["QT_QPA_PLATFORM"] = "offscreen"
    env["UBSAN_OPTIONS"] = "print_stacktrace=1:halt_on_error=0"
    env["ASAN_OPTIONS"] = "detect_leaks=0:halt_on_error=0:abort_on_error=0"
    p = subprocess.run([str(binary), block, case], env=env,
                       capture_output=True, text=True, timeout=40)
    rows = {}
    for line in (p.stdout or "").splitlines():
        if line.startswith("{"):
            row = json.loads(line)
            rows[row["case"]] = row
    return {
        "rc": p.returncode,
        "rows": rows,
        "nlines": len(rows),
        "ubsan": [ln for ln in (p.stderr or "").splitlines()
                  if "runtime error:" in ln],
        "asan": [ln for ln in (p.stderr or "").splitlines()
                 if "AddressSanitizer" in ln or "LeakSanitizer" in ln],
        "stderr": p.stderr or "",
    }


def arm(binary):
    return {c: drive(binary, KNOWN_BAD[c][0] if c in KNOWN_BAD
                     else ("current" if c.endswith("-current") else "nws"), c)
            for c in ALL_CASES}


def check_driver(recs, label, errors, allow_abort=False):
    for c in ALL_CASES:
        r = recs[c]
        is_bad = c in KNOWN_BAD
        if is_bad and allow_abort:
            continue  # debug RED arm is expected to abort here
        if r["rc"] != 0:
            fail(errors, "%s/%s rc=%d" % (label, c, r["rc"]))
        if r["nlines"] != 1 or c not in r["rows"]:
            fail(errors, "%s/%s emitted %d JSON rows, want 1" % (label, c, r["nlines"]))
            continue
        for field in FIELDS:
            if field not in r["rows"][c]:
                fail(errors, "%s/%s missing field %s" % (label, c, field))


def check_behavior(recs, label, is_green, expect_red, errors):
    for c in ALL_CASES:
        row = recs[c]["rows"].get(c)
        if not row:
            continue
        if c in KNOWN_BAD:
            _, field, red, green = KNOWN_BAD[c]
            want = green if (is_green and not expect_red) else red
            got = row.get(field, "")
            if got != want:
                fail(errors, "%s/%s %s=%r, want %r" % (label, c, field, got, want))
        else:
            for field, want in CONTROL_EXPECT[c].items():
                got = row.get(field, "")
                if got != want:
                    fail(errors, "%s/%s %s=%r, want %r" % (label, c, field, got, want))


def control_parity(red, green, errors):
    for c in CONTROL_EXPECT:
        a = red[c]["rows"].get(c)
        b = green[c]["rows"].get(c)
        if not a or not b:
            continue
        for field in FIELDS:
            if a.get(field) != b.get(field):
                fail(errors, "control %s field %s differs: %r != %r"
                     % (c, field, a.get(field), b.get(field)))


def handler_counts(bin_dir):
    nm = shutil.which("nm")
    counts = {}
    if not nm:
        return counts
    names = ("weatherq_red_plain", "weatherq_red_ubsan", "weatherq_red_debug",
             "weatherq_green_plain", "weatherq_green_ubsan", "weatherq_green_asan")
    for name in names:
        b = pathlib.Path(bin_dir) / name
        if not b.exists():
            continue
        out = subprocess.run([nm, str(b)], capture_output=True, text=True).stdout
        counts[name] = {
            "float_cast": sum(1 for ln in out.splitlines() if "float_cast" in ln),
            "abort": sum(1 for ln in out.splitlines() if "float_cast_overflow_abort" in ln),
        }
    return counts


def check_handlers(bin_dir, errors):
    counts = handler_counts(bin_dir)
    print("nm handlers:", json.dumps(counts, sort_keys=True))
    if counts.get("weatherq_red_ubsan", {}).get("float_cast", 0) < 1:
        fail(errors, "red_ubsan has no float_cast handler; UB would be invisible")
    for name in ("weatherq_red_plain", "weatherq_green_plain", "weatherq_green_ubsan"):
        if counts.get(name, {}).get("abort", 0) != 0:
            fail(errors, "%s carries a float_cast_abort handler" % name)


def check_plain(bin_dir, errors, expect_red):
    red = arm(pathlib.Path(bin_dir) / "weatherq_red_plain")
    green = arm(pathlib.Path(bin_dir) / "weatherq_green_plain")
    print("[plain] RED")
    check_driver(red, "red_plain", errors)
    check_behavior(red, "red_plain", False, False, errors)
    print("[plain] GREEN")
    check_driver(green, "green_plain", errors)
    check_behavior(green, "green_plain", True, expect_red, errors)
    control_parity(red, green, errors)
    for c in ALL_CASES:
        if red[c]["ubsan"] or green[c]["ubsan"]:
            fail(errors, "plain arms emitted sanitizer output for %s" % c)


def check_ubsan(bin_dir, errors, expect_red):
    check_handlers(bin_dir, errors)
    red = arm(pathlib.Path(bin_dir) / "weatherq_red_ubsan")
    green = arm(pathlib.Path(bin_dir) / "weatherq_green_ubsan")
    print("[ubsan] RED")
    check_driver(red, "red_ubsan", errors)
    check_behavior(red, "red_ubsan", False, False, errors)
    print("[ubsan] GREEN")
    check_driver(green, "green_ubsan", errors)
    check_behavior(green, "green_ubsan", True, expect_red, errors)
    control_parity(red, green, errors)
    for c in ALL_CASES:
        nred = sum(1 for ln in red[c]["ubsan"] if UBSAN_MSG in ln)
        ngreen = sum(1 for ln in green[c]["ubsan"] if UBSAN_MSG in ln)
        want_red = 1 if c in KNOWN_BAD else 0
        want_green = 1 if (expect_red and c in KNOWN_BAD) else 0
        if nred != want_red:
            fail(errors, "red_ubsan/%s: %d float-cast diagnostics, want %d"
                 % (c, nred, want_red))
        if ngreen != want_green:
            fail(errors, "green_ubsan/%s: %d float-cast diagnostics, want %d"
                 % (c, ngreen, want_green))


def check_debug(bin_dir, errors):
    red = arm(pathlib.Path(bin_dir) / "weatherq_red_debug")
    print("[debug] RED (assert-enabled)")
    check_driver(red, "red_debug", errors, allow_abort=True)
    for c in KNOWN_BAD:
        r = red[c]
        if r["rc"] == 0 or ASSERT_MSG not in r["stderr"]:
            fail(errors, "red_debug/%s rc=%d, no Q_ASSERT abort (stderr=%r)"
                 % (c, r["rc"], r["stderr"][:160]))
    for c in CONTROL_EXPECT:
        r = red[c]
        if r["rc"] != 0 or c not in r["rows"]:
            fail(errors, "red_debug/%s control aborted or emitted no row" % c)
            continue
        for field, want in CONTROL_EXPECT[c].items():
            if r["rows"][c].get(field) != want:
                fail(errors, "red_debug/%s %s=%r want %r"
                     % (c, field, r["rows"][c].get(field), want))


def check_asan(bin_dir, errors):
    green = arm(pathlib.Path(bin_dir) / "weatherq_green_asan")
    print("[asan] GREEN")
    check_driver(green, "green_asan", errors)
    check_behavior(green, "green_asan", True, False, errors)
    for c in ALL_CASES:
        if green[c]["asan"]:
            fail(errors, "green_asan/%s ASan/LSan: %s" % (c, green[c]["asan"]))
        if green[c]["ubsan"]:
            fail(errors, "green_asan/%s unexpected UBSan: %s" % (c, green[c]["ubsan"]))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bindir", required=True)
    ap.add_argument("--mode", default="all",
                    choices=["pin", "plain", "ubsan", "debug", "asan", "all"])
    ap.add_argument("--expect-red", action="store_true")
    a = ap.parse_args()
    errors = []
    if a.mode in ("pin", "all"):
        check_pin(errors)
    if a.mode in ("plain", "all"):
        check_plain(a.bindir, errors, a.expect_red)
    if a.mode in ("ubsan", "all"):
        check_ubsan(a.bindir, errors, a.expect_red)
    if a.mode in ("debug", "all"):
        check_debug(a.bindir, errors)
    if a.mode in ("asan", "all"):
        check_asan(a.bindir, errors)
    if errors:
        print("GATE FAILED: %d assertion(s)" % len(errors))
        return 1
    print("GATE PASSED (mode=%s, %d cases, expect_red=%s)"
          % (a.mode, len(ALL_CASES), a.expect_red))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
