#!/usr/bin/env python3
"""Orchestrator for the checked-in yt-hls-scheme-guard CTest.

Runs two driver binaries built from IDENTICAL driver.cpp + cases.h:
  RED   = sha256-pinned verbatim pre-fix YtHlsSelect.h fixture
  GREEN = the shipped src/util/YtHlsSelect.h
and asserts the full two-sided contract. There is no scratch-only guard here:
GREEN is the product header, so deleting either guard path turns this test red.

Exit 0 only when every assertion holds; otherwise print every failure and exit 1.
"""

import argparse
import hashlib
import json
import os
import shutil
import subprocess
import sys

EXPECTED_FIXTURE_SHA256 = "cc23314dbb73b1d65f8b40265d3e75bb362a6b95417a87a70fd4d2b54e2d1178"

# 6 discriminators -> (expected leaked scheme, URI needle that must survive RED
# and disappear from GREEN). "sole" marks the case where GREEN must return the
# empty playlist rather than any local/non-http fallback.
DISCRIMINATORS = {
    "file-uri-rendition": ("file", "file:///etc/passwd", False),
    "data-uri-variant": ("data", "data:text/html,hello", False),
    "ftp-uri-rendition": ("ftp", "ftp://evil.example/pub/aac", False),
    "rtsp-uri-variant": ("rtsp", "rtsp://evil.example/live", False),
    "javascript-uri-rendition": ("javascript", "javascript:alert(1)", False),
    "only-variant-file-uri": ("file", "file:///etc/passwd", True),
}

# 10 healthy controls. Every control must be gate-clean on BOTH arms and have
# byte-identical shaped output. Needles additionally pin the shaping behavior
# so a regression shared by both arms cannot hide behind red==green.
CONTROLS = {
    "plain-https": ["https://good.example/720.m3u8"],
    "relative-variants": ["https://good.example/720.m3u8"],
    "relative-audio-uri": ['URI="https://good.example/audio/aac.m3u8"'],
    "no-resolution-fallback": ["https://good.example/lo.m3u8"],
    "no-audio-group": [],
    "empty-master": [],
    "malformed-no-header": [],
    "invalid-cap": [],
    "other-base-relative": ["https://cdn.example.tv/live/seg/chunk.m3u8"],
    "off-host-https": ["https://cdn.example.tv/live/v720.m3u8"],
}
EMPTY_CONTROLS = {"empty-master", "malformed-no-header", "invalid-cap"}
FORBIDDEN_CONTROL_NEEDLES = {
    "no-resolution-fallback": ["https://good.example/hi.m3u8"],
    "no-audio-group": ["#EXT-X-MEDIA:"],
}

EXPECTED_NAMES = list(DISCRIMINATORS) + list(CONTROLS)


def parse_args():
    p = argparse.ArgumentParser()
    p.add_argument("--red-driver", required=True)
    p.add_argument("--green-driver", required=True)
    p.add_argument("--fixture", required=True)
    p.add_argument("--expected-fixture-sha256", default=EXPECTED_FIXTURE_SHA256)
    p.add_argument("--work-dir", required=True)
    return p.parse_args()


def main():
    args = parse_args()
    failures = []
    passed = []

    def check(cond, msg):
        if cond:
            return True
        failures.append(msg)
        return False

    # 1. Fixture integrity: RED really is the pinned pre-fix header. Without
    # this, a "RED" arm quietly compiled from fixed text would invalidate the
    # whole gate.
    with open(args.fixture, "rb") as fh:
        fixture_sha = hashlib.sha256(fh.read()).hexdigest()
    check(fixture_sha == args.expected_fixture_sha256,
          f"RED fixture sha256 {fixture_sha} != pinned {args.expected_fixture_sha256}")

    # 2. Run both arms. Fresh work dir each run: no stale JSON can pass a case.
    if os.path.isdir(args.work_dir):
        shutil.rmtree(args.work_dir)
    os.makedirs(args.work_dir)

    arms = {}
    for arm, driver in (("red", args.red_driver), ("green", args.green_driver)):
        outdir = os.path.join(args.work_dir, arm)
        os.makedirs(outdir)
        proc = subprocess.run([driver, arm, outdir], capture_output=True, text=True)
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
        print("yt-hls-scheme-guard: FAIL (one or both drivers did not produce results)")
        for f in failures:
            print("  FAIL:", f)
        return 1

    red_cases = arms["red"].get("cases", [])
    green_cases = arms["green"].get("cases", [])
    red_by_name = {c.get("name"): c for c in red_cases}
    green_by_name = {c.get("name"): c for c in green_cases}

    check(len(red_cases) == len(EXPECTED_NAMES),
          f"RED case count {len(red_cases)} != {len(EXPECTED_NAMES)}")
    check(len(green_cases) == len(EXPECTED_NAMES),
          f"GREEN case count {len(green_cases)} != {len(EXPECTED_NAMES)}")
    check([c.get("name") for c in red_cases] == EXPECTED_NAMES,
          f"RED case names/order differ from spec: {[c.get('name') for c in red_cases]}")
    check([c.get("name") for c in green_cases] == EXPECTED_NAMES,
          f"GREEN case names/order differ from spec: {[c.get('name') for c in green_cases]}")

    def shaped(case):
        return case.get("shaped", "")

    def gate_ok(case):
        return case.get("gate", {}).get("gate_ok") is True

    def bad_uris(case):
        return case.get("gate", {}).get("bad_uris", [])

    # 3. Discriminators: RED must leak, GREEN must block.
    for name, (scheme, needle, sole) in DISCRIMINATORS.items():
        r = red_by_name.get(name)
        g = green_by_name.get(name)
        if r is None or g is None:
            continue  # count/name failure already recorded
        leaked = any(b.get("scheme") == scheme and
                     (needle in b.get("uri", "") or needle in b.get("resolved", ""))
                     for b in bad_uris(r))
        ok = True
        ok &= check(not gate_ok(r), f"{name}: RED gate_ok=true, expected a scheme leak")
        ok &= check(leaked, f"{name}: RED bad_uris lacks expected {scheme} URI {needle}")
        ok &= check(needle in shaped(r), f"{name}: RED shaped output lost the leak {needle}")
        ok &= check(gate_ok(g), f"{name}: GREEN still leaks a non-http(s) URI: "
                                f"{bad_uris(g)}")
        ok &= check(not bad_uris(g), f"{name}: GREEN bad_uris not empty: {bad_uris(g)}")
        ok &= check(needle not in shaped(g), f"{name}: GREEN shaped output still has {needle}")
        if sole:
            ok &= check(shaped(g) == "",
                        f"{name}: GREEN must return empty when the only variant is "
                        f"non-http(s), got {shaped(g)!r}")
        else:
            ok &= check(bool(shaped(g)), f"{name}: GREEN dropped every healthy line")
        if ok:
            passed.append(f"discriminator {name}: RED leaked {scheme}, GREEN blocked")

    # 4. Healthy controls: clean on both arms, byte-identical shaping.
    for name, needles in CONTROLS.items():
        r = red_by_name.get(name)
        g = green_by_name.get(name)
        if r is None or g is None:
            continue
        rb, gb = shaped(r).encode("utf-8"), shaped(g).encode("utf-8")
        ok = True
        ok &= check(gate_ok(r), f"{name}: RED control not gate-clean: {bad_uris(r)}")
        ok &= check(gate_ok(g), f"{name}: GREEN control not gate-clean: {bad_uris(g)}")
        ok &= check(rb == gb,
                    f"{name}: healthy control changed bytes: "
                    f"RED {shaped(r)!r} vs GREEN {shaped(g)!r}")
        if name in EMPTY_CONTROLS:
            ok &= check(not rb and not gb, f"{name}: expected empty shaped output on both arms")
        else:
            ok &= check(bool(rb) and rb.startswith(b"#EXTM3U\n"),
                        f"{name}: expected a shaped playlist on both arms, got {shaped(r)!r}")
        for needle in needles:
            ok &= check(needle in shaped(g),
                        f"{name}: GREEN lost expected shaping {needle!r}: {shaped(g)!r}")
        for needle in FORBIDDEN_CONTROL_NEEDLES.get(name, []):
            ok &= check(needle not in shaped(g),
                        f"{name}: GREEN unexpectedly kept {needle!r}: {shaped(g)!r}")
        if ok:
            passed.append(f"control {name}: byte-identical across arms")

    # 5. Binary-level discrimination when a helper is introduced. isHttpUrl is
    # absent from the pinned RED header and emitted as a weak symbol by GREEN.
    # nm is optional (skip, never fake a pass) so the gate stays portable.
    nm = shutil.which("nm")
    if nm:
        def symbol_count(binary):
            proc = subprocess.run([nm, binary], capture_output=True, text=True)
            if proc.returncode != 0:
                failures.append(f"nm failed on {binary}: {proc.stderr.strip()}")
                return None
            return sum(1 for line in proc.stdout.splitlines() if "isHttpUrl" in line)

        red_syms, green_syms = symbol_count(args.red_driver), symbol_count(args.green_driver)
        if red_syms is not None and green_syms is not None:
            ok = check(red_syms == 0, f"RED binary unexpectedly has {red_syms} isHttpUrl symbols")
            ok &= check(green_syms >= 1,
                        f"GREEN binary has no isHttpUrl symbol (guard helper missing)")
            if ok:
                passed.append(f"binaries differ: isHttpUrl symbols RED=0 GREEN={green_syms}")
    else:
        print("yt-hls-scheme-guard: NOTE nm unavailable; symbol discrimination skipped")

    print(f"yt-hls-scheme-guard: work dir {args.work_dir}")
    for line in passed:
        print("  PASS:", line)
    for f in failures:
        print("  FAIL:", f)
    print(f"yt-hls-scheme-guard: {len(passed)} passed, {len(failures)} failed")
    return 0 if not failures else 1


if __name__ == "__main__":
    sys.exit(main())
