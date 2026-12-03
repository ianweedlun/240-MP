#!/usr/bin/env python3
"""Orchestrator for the checked-in mpvconf-include-shadow-guard CTest.

Two driver binaries are built from IDENTICAL driver.cpp:
  RED   = sha256-pinned verbatim pre-fix MpvBasicOptions.cpp/.h (7703a5e)
  GREEN = the shipped src/util/MpvBasicOptions.cpp/.h (the product)

Both arms exercise the real consumer pair, mpvopts::setUiValue() followed by
mpvopts::effectiveTokens() on the same fixture path. GREEN is the product
source, never a scratch patch: removing the re-assert-after-last-include fix
turns this test red. RED must keep reproducing the shadowed value so the gate
cannot pass by weakening the assertion.

Exit 0 only when every assertion holds; print every failure otherwise.
"""

import argparse
import hashlib
import json
import os
import shutil
import subprocess
import sys

EXPECTED_RED_CPP_SHA256 = "400f30de7b5ee666b8dcc8fb02716f6d219514b8c290e06f67ad6f0cb80ad3d6"
EXPECTED_RED_H_SHA256 = "bdd86aad1c9469b4e7d77cfe9464f4a9e37d9e3895da533ba2a4b039babec7f9"

SHADOW_CASES = ("audio_gain", "replaygain", "deinterlace", "audio_channels")
CONTROL_CASES = ("control_plain", "control_absent", "control_nokeys", "control_unknown")
EXPECTED_NAMES = tuple("shadow_" + k for k in SHADOW_CASES) + CONTROL_CASES


def parse_args():
    p = argparse.ArgumentParser()
    p.add_argument("--red-driver", required=True)
    p.add_argument("--green-driver", required=True)
    p.add_argument("--red-cpp", required=True)
    p.add_argument("--red-header", required=True)
    p.add_argument("--work-dir", required=True)
    return p.parse_args()


def sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as fh:
        for chunk in iter(lambda: fh.read(65536), b""):
            h.update(chunk)
    return h.hexdigest()


def main():
    args = parse_args()
    failures = []
    passed = []

    def check(cond, msg):
        if cond:
            return True
        failures.append(msg)
        return False

    # 1. PIN INTEGRITY — RED must really be the verbatim pre-fix source.
    # Without this a "RED" arm compiled from fixed text voids the gate.
    red_cpp_sha = sha256(args.red_cpp)
    red_h_sha = sha256(args.red_header)
    check(red_cpp_sha == EXPECTED_RED_CPP_SHA256,
          f"RED cpp sha256 {red_cpp_sha} != pinned {EXPECTED_RED_CPP_SHA256}")
    check(red_h_sha == EXPECTED_RED_H_SHA256,
          f"RED header sha256 {red_h_sha} != pinned {EXPECTED_RED_H_SHA256}")

    # 2. Run both drivers in a fresh work dir (no stale JSON can pass a case).
    if os.path.isdir(args.work_dir):
        shutil.rmtree(args.work_dir)
    os.makedirs(args.work_dir)

    arms = {}
    for arm, driver in (("red", args.red_driver), ("green", args.green_driver)):
        outdir = os.path.join(args.work_dir, arm)
        os.makedirs(outdir)
        proc = subprocess.run([driver, arm, outdir], capture_output=True, text=True)
        print(proc.stdout, end="")
        if proc.returncode != 0:
            failures.append(f"{arm} driver exited {proc.returncode}: "
                            f"{proc.stderr.strip() or proc.stdout.strip()}")
            continue
        json_path = os.path.join(outdir, f"{arm}_cases.json")
        try:
            with open(json_path, "r", encoding="utf-8") as fh:
                arms[arm] = json.load(fh)
        except (OSError, ValueError) as exc:
            failures.append(f"cannot read {json_path}: {exc}")

    if set(arms) != {"red", "green"}:
        print("mpvconf-include-shadow-guard: FAIL (one or both drivers produced no results)")
        for f in failures:
            print("  FAIL:", f)
        return 1

    red_cases = arms["red"].get("cases", [])
    green_cases = arms["green"].get("cases", [])
    red_by = {c.get("name"): c for c in red_cases}
    green_by = {c.get("name"): c for c in green_cases}

    for arm, cases in (("RED", red_cases), ("GREEN", green_cases)):
        names = [c.get("name") for c in cases]
        check(len(cases) == len(EXPECTED_NAMES),
              f"{arm} case count {len(cases)} != {len(EXPECTED_NAMES)}")
        check(names == list(EXPECTED_NAMES),
              f"{arm} case names/order differ from spec: {names}")

    # 3. SHADOW discriminators: for each of the four managed keys, RED must
    # keep returning the included (shadowed) token; GREEN must return the
    # token just written through setUiValue().
    for key in SHADOW_CASES:
        name = "shadow_" + key
        r = red_by.get(name)
        g = green_by.get(name)
        if r is None or g is None:
            continue
        before, expected = r.get("before"), r.get("expected")
        ok_r = True
        ok_r &= check(before == r.get("shadowToken"),
                      f"{name}: RED before={before!r} != shadow {r.get('shadowToken')!r} — "
                      "fixture no longer reproduces the shadowing precondition")
        ok_r &= check(r.get("ok") is True, f"{name}: RED setUiValue did not report success")
        ok_r &= check(r.get("after") == r.get("shadowToken") and r.get("invariant") is False,
                      f"{name}: RED did NOT reproduce the defect (after={r.get('after')!r}, "
                      f"invariant={r.get('invariant')!r}); gate lost discrimination")
        ok_r &= check(r.get("editRaw") in r.get("fileAfter", ""),
                      f"{name}: RED file lacks the written assignment {r.get('editRaw')!r}")
        # The main-file write must be the same shape on both arms at the
        # managed line; only the effective value may diverge.
        ok_r &= check(g.get("before") == before and g.get("expected") == expected,
                      f"{name}: GREEN case parameters differ from RED")
        if ok_r:
            passed.append(f"{name}: RED shadowed ({before}) as pinned")

        ok_g = True
        ok_g &= check(g.get("ok") is True, f"{name}: GREEN setUiValue did not report success")
        ok_g &= check(g.get("after") == expected and g.get("invariant") is True,
                      f"{name}: GREEN effective token {g.get('after')!r} != {expected!r} "
                      "-- re-assert after last include is missing")
        ok_g &= check(g.get("editRaw") in g.get("fileAfter", ""),
                      f"{name}: GREEN file lacks the written assignment {g.get('editRaw')!r}")
        if ok_g:
            passed.append(f"{name}: GREEN effective={expected}")

    # 4. Controls: identical byte shape and effective values on BOTH arms.
    # These lock the non-shadowing behavior the fix must not change.
    for name in CONTROL_CASES:
        r, g = red_by.get(name), green_by.get(name)
        if r is None or g is None:
            continue
        ok = True
        for arm, case in (("RED", r), ("GREEN", g)):
            ok &= check(case.get("pass") is True, f"{arm} control {name} failed: {case}")
            ok &= check(case.get("fileAfter") == case.get("expectedFile"),
                        f"{arm} control {name} file bytes differ: "
                        f"{case.get('fileAfter')!r} != {case.get('expectedFile')!r}")
        if name == "control_unknown":
            ok &= check(r.get("ok") is False and g.get("ok") is False,
                        "control_unknown: setUiValue must reject the unknown token on both arms")
        else:
            ok &= check(r.get("ok") is True and g.get("ok") is True,
                        f"{name}: setUiValue must succeed on both arms")
        ok &= check(r.get("fileAfter") == g.get("fileAfter"),
                    f"{name}: control file differs across arms")
        if name in ("control_nokeys", "control_unknown"):
            ok &= check(r.get("tokensBefore") == g.get("tokensBefore") and
                        r.get("tokensAfter") == g.get("tokensAfter") and
                        r.get("tokensBefore") == r.get("tokensAfter"),
                        f"{name}: effectiveTokens changed unexpectedly")
        else:
            ok &= check(r.get("after") == g.get("after") == "2",
                        f"{name}: expected effective token 2 on both arms, got "
                        f"{r.get('after')!r}/{g.get('after')!r}")
        if ok:
            passed.append(f"control {name}: byte-identical and gate-clean on both arms")

    # 5. include=<file> is recorded, never asserted: the audit card owns the
    # decision to support it or document it as a known limitation.
    eq_red = arms["red"].get("extra", {}).get("token")
    eq_green = arms["green"].get("extra", {}).get("token")
    print(f"mpvconf-include-shadow-guard: include=<file> informational token "
          f"RED={eq_red!r} GREEN={eq_green!r}")

    print(f"mpvconf-include-shadow-guard: work dir {args.work_dir}")
    for line in passed:
        print("  PASS:", line)
    for f in failures:
        print("  FAIL:", f)
    print(f"mpvconf-include-shadow-guard: {len(passed)} passed, {len(failures)} failed")
    return 0 if not failures else 1


if __name__ == "__main__":
    sys.exit(main())
