#!/usr/bin/env python3
"""Oracle for the checked-in YT-AUTH-EXPIRES-CAST-UB-01 two-sided gate.

Every verdict comes from observed driver output; source text is read only for
pin integrity. All paths are derived from this file's location, so the gate is
independent of any scratch directory or caller CWD.

  python3 check_gate.py --bindir <dir> --build --mode all
  python3 check_gate.py --bindir <dir> --mode all   # after CMake built the arms

--expect-red flips GREEN expectations so the same oracle proves discrimination
when the pinned pre-fix cast is substituted into the GREEN arm.
"""
import argparse
import hashlib
import os
import pathlib
import shutil
import subprocess
import sys

HERE = pathlib.Path(__file__).resolve().parent
REPO = HERE.parents[4]
PIN_SHA = "7703a5e9449113603af84848248f8e4b509b3127"

PIN_HASH = {
    "pin_cast.inc": "1b3f4d0a580baa01943e2cd4e19f9941d2da33c6f73ce67d327ec90bc898288d",
    "pin_access_expired.inc": "c9ce4c1e2464e57a3be20b581b44eb62d5a14252460d583f7830a3f12a77d91d",
    "YtAuthGate.h": "0a9e447a72c1a2dadefe100482612c544a37a41b3fd95271670af7759b5cc1de",
}
PIN_SOURCE = {
    "pin_cast.inc": ("src/modules/youtube/YouTubeBackend.cpp", 1886, 1886),
    "pin_access_expired.inc": ("src/util/YtAuthGate.h", 43, 48),
    "YtAuthGate.h": ("src/util/YtAuthGate.h", None, None),
}

I64_MIN = -9223372036854775808
NOW = 1770000000
CAP = 9000000000000000

KNOWN_BAD = ["pos_overflow", "neg_overflow", "above_i64"]
CONTROL = [
    "fractional", "string_type", "bool_type",
    "ctrl_future", "ctrl_past", "ctrl_zero", "ctrl_neg", "ctrl_missing",
    "ctrl_refresh_keeps_signed_in", "ctrl_reload", "ctrl_save_roundtrip",
    "boundary_cap", "boundary_over_cap", "boundary_under_cap",
]
CASES = KNOWN_BAD + CONTROL
FIELDS = ("epoch", "expired", "saved_has_expires", "signed_in_no_refresh",
          "signed_in_with_refresh", "accepted", "reload_same", "roundtrip_same")

UBSAN_MSG = "outside the range of representable values"
UBSAN_FLAGS = ["-fsanitize=float-cast-overflow", "-fsanitize=signed-integer-overflow",
               "-fno-sanitize-recover=all"]
ASAN_FLAGS = ["-fsanitize=address,undefined,float-cast-overflow,signed-integer-overflow",
              "-fno-sanitize-recover=all"]

ARMS = {
    "red_plain": ("-DARM_RED", []),
    "red_ubsan": ("-DARM_RED", UBSAN_FLAGS),
    "red_asan": ("-DARM_RED", ["-fsanitize=address"]),
    "green_plain": ("", []),
    "green_ubsan": ("", UBSAN_FLAGS),
    "green_asan": ("", ASAN_FLAGS),
    "discrim_plain": ("-DARM_GREEN -DUSE_PINNED_CAST_IN_GREEN", []),
    "discrim_san": ("-DARM_GREEN -DUSE_PINNED_CAST_IN_GREEN", UBSAN_FLAGS),
}

# Expected parsed values. *_no_refresh is the "garbage credential reported
# live without a refresh token" canary the checked-in gate must cover.
RED_KNOWN_BAD = {
    "epoch": I64_MIN, "expired": 0, "saved_has_expires": 0, "accepted": -1,
    "signed_in_no_refresh": 1, "signed_in_with_refresh": 1,
}
GREEN_KNOWN_BAD = {
    "epoch": 0, "expired": 1, "saved_has_expires": 0, "accepted": 0,
    "signed_in_no_refresh": 0, "signed_in_with_refresh": 0,
}
RED_CONTROL = {
    # 1.5 truncates to epoch 1 (1970), which is expired against the fixed clock.
    "fractional":                 {"epoch": 1, "expired": 1, "saved_has_expires": 1, "signed_in_no_refresh": 0, "accepted": -1},
    "string_type":                {"epoch": 0, "expired": 0, "accepted": -1},
    "bool_type":                  {"epoch": 0, "expired": 0, "accepted": -1},
    "ctrl_future":                {"epoch": NOW + 3600, "expired": 0, "saved_has_expires": 1, "signed_in_no_refresh": 1},
    "ctrl_past":                  {"epoch": NOW - 3600, "expired": 1, "saved_has_expires": 1, "signed_in_no_refresh": 0},
    "ctrl_zero":                  {"epoch": 0, "expired": 0, "saved_has_expires": 0, "signed_in_no_refresh": 1},
    "ctrl_neg":                   {"epoch": -5, "expired": 0, "saved_has_expires": 0, "signed_in_no_refresh": 1},
    "ctrl_missing":               {"epoch": 0, "expired": 0, "saved_has_expires": 0, "signed_in_no_refresh": 1},
    "ctrl_refresh_keeps_signed_in": {"expired": 1, "signed_in_no_refresh": 0, "signed_in_with_refresh": 1},
    "ctrl_reload":                {"reload_same": 1},
    "ctrl_save_roundtrip":        {"roundtrip_same": 1},
    "boundary_cap":               {"epoch": CAP, "expired": 0, "saved_has_expires": 1, "accepted": -1},
    "boundary_over_cap":          {"epoch": CAP + 1, "expired": 0, "saved_has_expires": 1, "signed_in_no_refresh": 1},
    "boundary_under_cap":         {"epoch": CAP - 1, "expired": 0, "saved_has_expires": 1, "accepted": -1},
}
GREEN_CONTROL = {
    "fractional":                 {"epoch": 1, "expired": 1, "saved_has_expires": 1, "signed_in_no_refresh": 0, "accepted": 1},
    "string_type":                {"epoch": 0, "expired": 0, "accepted": 0},
    "bool_type":                  {"epoch": 0, "expired": 0, "accepted": 0},
    "ctrl_future":                {"epoch": NOW + 3600, "expired": 0, "saved_has_expires": 1, "signed_in_no_refresh": 1, "accepted": 1},
    "ctrl_past":                  {"epoch": NOW - 3600, "expired": 1, "saved_has_expires": 1, "signed_in_no_refresh": 0, "accepted": 1},
    "ctrl_zero":                  {"epoch": 0, "expired": 0, "saved_has_expires": 0, "signed_in_no_refresh": 1, "accepted": 0},
    "ctrl_neg":                   {"epoch": 0, "expired": 0, "saved_has_expires": 0, "signed_in_no_refresh": 1, "accepted": 0},
    "ctrl_missing":               {"epoch": 0, "expired": 0, "saved_has_expires": 0, "signed_in_no_refresh": 1, "accepted": 0},
    "ctrl_refresh_keeps_signed_in": {"expired": 1, "signed_in_no_refresh": 0, "signed_in_with_refresh": 1},
    "ctrl_reload":                {"reload_same": 1},
    "ctrl_save_roundtrip":        {"roundtrip_same": 1},
    "boundary_cap":               {"epoch": CAP, "expired": 0, "saved_has_expires": 1, "accepted": 1},
    "boundary_over_cap":          {"epoch": 0, "expired": 1, "saved_has_expires": 0, "signed_in_no_refresh": 0, "accepted": 0},
    "boundary_under_cap":         {"epoch": CAP - 1, "expired": 0, "saved_has_expires": 1, "accepted": 1},
}


def sha(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def fail(errors, msg):
    errors.append(msg)
    print("FAIL:", msg)


def build_arms(bindir, verbose):
    """Fast local path: compile every arm with g++ + pkg-config Qt6Core."""
    bindir.mkdir(parents=True, exist_ok=True)
    qt_cflags = subprocess.check_output(["pkg-config", "--cflags", "Qt6Core"], text=True).split()
    qt_libs = subprocess.check_output(["pkg-config", "--libs", "Qt6Core"], text=True).split()
    for name, (define, extra) in ARMS.items():
        cmd = ["g++", "-std=c++17", "-O1", *(define.split() if define else []),
               *qt_cflags, str(HERE / "driver.cpp"), "-o", str(bindir / name),
               *extra, *qt_libs]
        p = subprocess.run(cmd, capture_output=True, text=True, timeout=180)
        if p.returncode != 0:
            print("BUILD FAILED:", name, "\n", p.stderr[-2500:])
            return 1
        if verbose:
            print("built", name)
    return 0


def check_pin(errors):
    for name, expect in PIN_HASH.items():
        got = sha((HERE / name).read_bytes())
        if got != expect:
            fail(errors, "%s sha256 %s != %s" % (name, got, expect))

    pin_cast = (HERE / "pin_cast.inc").read_text()
    if pin_cast.count("static_cast<qint64>") != 1:
        fail(errors, "pin_cast.inc has %d casts, want exactly 1"
             % pin_cast.count("static_cast<qint64>"))
    if "toDouble()" not in pin_cast:
        fail(errors, "pin_cast.inc lacks the unguarded toDouble() cast")

    gate_h = (HERE / "YtAuthGate.h").read_text()
    pin_exp = (HERE / "pin_access_expired.inc").read_text()
    if pin_exp.strip() not in gate_h:
        fail(errors, "pinned accessExpired block is not present in checked-in YtAuthGate.h")
    if "kAuthSlackS = 120" not in gate_h:
        fail(errors, "checked-in YtAuthGate.h lost kAuthSlackS = 120")

    driver = (HERE / "driver.cpp").read_text()
    if driver.count('#include "pin_cast.inc"') != 1:
        fail(errors, "driver.cpp does not include the pinned oracle exactly once")
    if "std::isfinite(d) && d > 0.0 && d <= 9e15" not in driver:
        fail(errors, "driver.cpp GREEN arm lost the guarded load")
    if "signed_in_no_refresh" not in driver or "sPoisoned" not in driver:
        fail(errors, "driver.cpp lost the no-refresh invalid-expires canary")

    # Best-effort provenance against the repo's own history (repo-relative,
    # never a scratch path). A missing shallow-clone object is skipped; a
    # present-but-mismatched object is a hard failure.
    try:
        git = shutil.which("git")
        if not git:
            return
        for name, (path, first, last) in PIN_SOURCE.items():
            raw = subprocess.check_output(
                [git, "-C", str(REPO), "show", "%s:%s" % (PIN_SHA, path)])
            if first is None:
                excerpt = raw
            else:
                lines = raw.splitlines(keepends=True)
                excerpt = b"".join(lines[first - 1:last])
            if excerpt != (HERE / name).read_bytes():
                fail(errors, "%s is not byte-identical to %s:%s" % (name, PIN_SHA, path))
    except (subprocess.CalledProcessError, OSError):
        pass  # shallow clone / no git object: the sha256 assertions remain authoritative


def drive(binary, case, verbose=False):
    env = dict(os.environ)
    env["QT_QPA_PLATFORM"] = "offscreen"
    env["ASAN_OPTIONS"] = "detect_leaks=1:halt_on_error=0:abort_on_error=0"
    env["UBSAN_OPTIONS"] = "print_stacktrace=1:halt_on_error=0"
    p = subprocess.run([str(binary), case], env=env, capture_output=True,
                       text=True, timeout=60)
    out = {}
    for tok in (p.stdout or "").strip().split():
        if "=" in tok:
            k, v = tok.split("=", 1)
            out[k] = v
    for k in FIELDS:
        try:
            out[k] = int(out[k])
        except (KeyError, ValueError):
            pass
    ub = [ln for ln in (p.stderr or "").splitlines() if "runtime error:" in ln]
    asan = [ln for ln in (p.stderr or "").splitlines()
            if "AddressSanitizer" in ln or "LeakSanitizer" in ln]
    if verbose:
        print("  %-26s rc=%d ub=%d asan=%d" % (case, p.returncode, len(ub), len(asan)))
    return {"rc": p.returncode, "v": out, "ub": ub, "asan": asan, "stderr": p.stderr or ""}


def run_arm(binary, cases=CASES, verbose=False):
    return {c: drive(binary, c, verbose) for c in cases}


def handler_counts(bindir):
    nm = shutil.which("nm")
    counts = {}
    if not nm:
        return counts
    for name in ARMS:
        b = pathlib.Path(bindir) / name
        if not b.exists():
            continue
        out = subprocess.run([nm, str(b)], capture_output=True, text=True).stdout
        counts[name] = sum(1 for ln in out.splitlines() if "float_cast" in ln)
    return counts


def check_handlers(bindir, errors):
    counts = handler_counts(bindir)
    print("nm float_cast handlers:", counts)
    for name in ("red_ubsan", "discrim_san"):
        if counts.get(name, 0) < 1:
            fail(errors, "%s has no float_cast handler; UB would be invisible" % name)
    # The guarded GREEN proves d <= 9e15, so no float-cast handler is emitted
    # at all: this is the "no __ubsan_handle_float_cast_overflow_abort in GREEN"
    # acceptance condition, checked both by symbol count and by runtime output.
    for name in ("red_plain", "green_plain", "green_ubsan", "green_asan", "discrim_plain"):
        if counts.get(name, -1) != 0:
            fail(errors, "%s unexpectedly carries a float_cast handler" % name)
    nm_bin = shutil.which("nm")
    if not nm_bin:
        fail(errors, "nm not found; cannot verify sanitizer handler symbols")
        return
    for name in ("green_ubsan", "green_asan"):
        b = pathlib.Path(bindir) / name
        if b.exists():
            out = subprocess.run([nm_bin, str(b)], capture_output=True, text=True).stdout
            if "__ubsan_handle_float_cast_overflow_abort" in out:
                fail(errors, "%s contains __ubsan_handle_float_cast_overflow_abort" % name)
    for name in ("red_ubsan", "discrim_san"):
        b = pathlib.Path(bindir) / name
        if b.exists():
            out = subprocess.run([nm_bin, str(b)], capture_output=True, text=True).stdout
            if "__ubsan_handle_float_cast_overflow_abort" not in out:
                fail(errors, "%s lacks __ubsan_handle_float_cast_overflow_abort" % name)


def check_fields(label, rec, expect, errors):
    for k, want in expect.items():
        got = rec["v"].get(k)
        if got != want:
            fail(errors, "%s %s=%r want %r" % (label, k, got, want))


def check_arm(label, recs, is_green, errors, abort_cases=()):
    for c in CASES:
        r = recs[c]
        if c in abort_cases:
            # -fno-sanitize-recover=all aborts at the cast, before the driver
            # can print its JSON line. The UBSan diagnostic is the assertion;
            # only require a nonzero exit here.
            if r["rc"] == 0:
                fail(errors, "%s/%s expected sanitizer abort, rc=0" % (label, c))
            continue
        if r["rc"] != 0:
            fail(errors, "%s/%s rc=%d" % (label, c, r["rc"]))
        for f in FIELDS:
            if f not in r["v"]:
                fail(errors, "%s/%s missing %s" % (label, c, f))
                break
        if c in KNOWN_BAD:
            check_fields("%s/%s" % (label, c), r,
                         GREEN_KNOWN_BAD if is_green else RED_KNOWN_BAD, errors)
        else:
            table = GREEN_CONTROL if is_green else RED_CONTROL
            check_fields("%s/%s" % (label, c), r, table.get(c, {}), errors)
        if r["asan"]:
            fail(errors, "%s/%s ASan/LSan: %s" % (label, c, r["asan"][:2]))


def check_ubsan(bindir, errors, verbose, expect_red=False):
    check_handlers(bindir, errors)
    arms = {
        "red_ubsan": run_arm(pathlib.Path(bindir) / "red_ubsan", verbose=verbose),
        "green_ubsan": run_arm(pathlib.Path(bindir) / "green_ubsan", verbose=verbose),
    }
    check_arm("red_ubsan", arms["red_ubsan"], False, errors, abort_cases=tuple(KNOWN_BAD))
    check_arm("green_ubsan", arms["green_ubsan"], not expect_red, errors)
    for c in CASES:
        nred = len(arms["red_ubsan"][c]["ub"])
        ngreen = len(arms["green_ubsan"][c]["ub"])
        want_red = 1 if c in KNOWN_BAD else 0
        want_green = 1 if (expect_red and c in KNOWN_BAD) else 0
        if nred != want_red:
            fail(errors, "red_ubsan/%s: %d diagnostics, want %d" % (c, nred, want_red))
        elif nred and UBSAN_MSG not in arms["red_ubsan"][c]["ub"][0]:
            fail(errors, "red_ubsan/%s unexpected diagnostic %r" % (c, arms["red_ubsan"][c]["ub"][0]))
        if ngreen != want_green:
            fail(errors, "green_ubsan/%s: %d diagnostics, want %d" % (c, ngreen, want_green))
        if not expect_red and arms["green_ubsan"][c]["stderr"]:
            fail(errors, "green_ubsan/%s: stderr not empty: %r"
                 % (c, arms["green_ubsan"][c]["stderr"][:160]))


def check_asan(bindir, errors, verbose, expect_red=False):
    for name, is_green in (("green_asan", True),):
        recs = run_arm(pathlib.Path(bindir) / name, verbose=verbose)
        check_arm(name, recs, not expect_red, errors)
        for c in CASES:
            if recs[c]["ub"]:
                fail(errors, "%s/%s unexpected UBSan: %s" % (name, c, recs[c]["ub"][:2]))
            if recs[c]["asan"]:
                fail(errors, "%s/%s ASan/LSan: %s" % (name, c, recs[c]["asan"][:2]))
            if not expect_red and recs[c]["stderr"]:
                fail(errors, "%s/%s stderr not empty: %r" % (name, c, recs[c]["stderr"][:160]))


def check_plain(bindir, errors, verbose):
    for name, is_green in (("red_plain", False), ("green_plain", True)):
        recs = run_arm(pathlib.Path(bindir) / name, verbose=verbose)
        check_arm(name, recs, is_green, errors)
        for c in CASES:
            if recs[c]["ub"] or recs[c]["asan"]:
                fail(errors, "%s/%s has sanitizer output" % (name, c))


def check_discrimination(bindir, errors, verbose):
    """Substituting the pinned pre-fix cast into GREEN must reproduce the defect."""
    check_handlers(bindir, errors)
    for name, abort_cases in (("discrim_plain", ()),
                              ("discrim_san", tuple(KNOWN_BAD))):
        recs = run_arm(pathlib.Path(bindir) / name, verbose=verbose)
        check_arm(name, recs, False, errors, abort_cases=abort_cases)
        if name == "discrim_san":
            for c in KNOWN_BAD:
                if len(recs[c]["ub"]) != 1 or UBSAN_MSG not in recs[c]["ub"][0]:
                    fail(errors, "discrim_san/%s did not reproduce the UBSan report" % c)


def check_rss(bindir, errors, verbose):
    red = drive(pathlib.Path(bindir) / "red_plain", "rss_loop", verbose)
    green = drive(pathlib.Path(bindir) / "green_plain", "rss_loop", verbose)
    print("RSS loop: red base=%s peak=%s | green base=%s peak=%s" %
          (red["v"].get("rss_kb"), red["v"].get("peak_rss_kb"),
           green["v"].get("rss_kb"), green["v"].get("peak_rss_kb")))
    for r, label in ((red, "red_plain"), (green, "green_plain")):
        if r["rc"] != 0 or str(r["v"].get("sink")) != "1":
            fail(errors, "%s rss_loop did not complete" % label)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bindir", required=True)
    ap.add_argument("--mode", default="all",
                    choices=["pin", "plain", "ubsan", "asan", "discrim", "all"])
    ap.add_argument("--build", action="store_true", help="compile arms locally with g++")
    ap.add_argument("--expect-red", action="store_true",
                    help="assert pre-fix GREEN verdicts (discrimination build)")
    ap.add_argument("--verbose", action="store_true")
    a = ap.parse_args()
    bindir = pathlib.Path(a.bindir).resolve()
    if a.build and build_arms(bindir, a.verbose) != 0:
        return 3
    errors = []
    if a.mode in ("pin", "all"):
        check_pin(errors)
    if a.mode in ("plain", "all"):
        check_plain(bindir, errors, a.verbose)
    if a.mode in ("ubsan", "all"):
        check_ubsan(bindir, errors, a.verbose, a.expect_red)
    if a.mode in ("asan", "all"):
        check_asan(bindir, errors, a.verbose, a.expect_red)
    if a.mode in ("discrim", "all"):
        check_discrimination(bindir, errors, a.verbose)
    if a.mode == "all":
        check_rss(bindir, errors, a.verbose)
    if errors:
        print("GATE FAILED: %d assertion(s)" % len(errors))
        return 1
    print("GATE PASSED (mode=%s, %d cases, expect_red=%s)" %
          (a.mode, len(CASES), a.expect_red))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
