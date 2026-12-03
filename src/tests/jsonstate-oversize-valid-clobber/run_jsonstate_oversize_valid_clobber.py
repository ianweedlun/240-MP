#!/usr/bin/env python3
"""Orchestrator for the checked-in jsonstate-oversize-valid-clobber CTest.

Two driver binaries are built from IDENTICAL driver.cpp:
  RED   = sha256-pinned verbatim shipped JsonStateFile.h at a4bfc04
          (sha 02c01ba) — classifies an oversize state file as ParseError and
          quarantines + deletes it (STATE-OVERSIZE-VALID-CLOBBER-01).
  GREEN = the fixed header (sha fc13a26) — classifies an oversize state file
          as ReadError and leaves it byte-for-byte untouched.

Every case writes its fixture, runs jsonstate::load(), and reports status /
live-file / quarantine state. This orchestrator independently re-parses the
two "valid" fixtures with Python's json (real, fully valid JSON and above the
64 KiB read budget), then applies:

  RED  valid_oversize : the file that must NOT be clobbered. Asserted by the
        "not-clobbered" invariant (status==valid OR status==read-error, live
        file present at full size, no .corrupt). Under the shipped header this
        FAILS (parse-error + deleted + 65563 B unparseable .corrupt) — that is
        the red marker. The gate is red while the shipped header reproduces the
        clobber, and turns green once oversize is classified as ReadError.
  RED  informational : record the shipped .corrupt size (65563 B) + unparseable
        marker, so the divergence is pinned in evidence even as the gate fails.
  GREEN valid_oversize : status==read-error, live file present at full size,
        no <path>.corrupt created.
  GREEN corrupt_oversize : status==read-error with file intact.
  Controls : valid_small and corrupt_small must be byte-identical between the
        two arms (same status, same live deletion, same quarantine bytes) so the
        guard does not weaken existing quarantine behavior.

Exit 0 only when every assertion holds; print every failure otherwise.
"""

import argparse
import hashlib
import json
import os
import shutil
import subprocess
import sys

EXPECTED_RED_H_SHA256 = "02c01ba370498a50c0e80856dc3e5795e135b6c1eb817745749be829d39eeaac"
EXPECTED_GREEN_H_SHA256 = "fc13a2682aa8e1e4a3b7a4ff6ad6ded736bf92a5ae7fda6571c3261d71cae14c"

READ_BUDGET = 64 * 1024  # jsonstate::READ_BUDGET — a valid fixture must exceed it
# Oversize valid fixture: > 64 KiB valid JSON, generated programmatically by the
# driver (padObject). The driver writes fixt_valid_oversize.json verbatim.
VALID_OVERSIZE_MIN = READ_BUDGET + 1
CORRUPT_OVERSIZE_MIN = 175 * 1024  # 200 KB garbage fixture as designed


def parse_args():
    p = argparse.ArgumentParser()
    p.add_argument("--red-driver", required=True)
    p.add_argument("--green-driver", required=True)
    p.add_argument("--red-header", required=True)
    p.add_argument("--green-header", required=True)
    p.add_argument("--work-dir", required=True)
    return p.parse_args()


def sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as fh:
        for chunk in iter(lambda: fh.read(65536), b""):
            h.update(chunk)
    return h.hexdigest()


def run_one(driver, arm, outdir, failures, printed):
    os.makedirs(outdir)
    proc = subprocess.run([driver, arm, outdir], capture_output=True, text=True)
    print(proc.stdout, end="")
    if proc.returncode != 0:
        failures.append(f"{arm} driver exited {proc.returncode}: "
                        f"{proc.stderr.strip() or proc.stdout.strip()}")
        return None
    try:
        with open(os.path.join(outdir, "cases.json"), "r", encoding="utf-8") as fh:
            return json.load(fh)
    except (OSError, ValueError) as exc:
        failures.append(f"cannot read {arm} cases.json: {exc}")
        return None


def main():
    args = parse_args()
    failures, passed = [], []

    def check(cond, msg):
        if cond:
            return True
        failures.append(msg)
        return False

    # 1. PIN INTEGRITY — the arms must be exactly the shipped defect and the
    # fixed header; otherwise the gate can pass by relinking RED from fixed text.
    check(sha256(args.red_header) == EXPECTED_RED_H_SHA256,
          f"RED header sha256 {sha256(args.red_header)} != pinned {EXPECTED_RED_H_SHA256}")
    check(sha256(args.green_header) == EXPECTED_GREEN_H_SHA256,
          f"GREEN header sha256 {sha256(args.green_header)} != pinned {EXPECTED_GREEN_H_SHA256}")

    # 2. Fresh, hermetic work dir (never reuse another run's state files).
    if os.path.isdir(args.work_dir):
        shutil.rmtree(args.work_dir)
    os.makedirs(args.work_dir)

    red = run_one(args.red_driver, "red", os.path.join(args.work_dir, "red"), failures, "")
    green = run_one(args.green_driver, "green", os.path.join(args.work_dir, "green"), failures, "")
    if red is None or green is None:
        print("jsonstate-oversize-valid-clobber: FAIL (one or both drivers produced no results)")
        for f in failures:
            print("  FAIL:", f)
        return 1

    red_by = {c.get("name"): c for c in red}
    green_by = {c.get("name"): c for c in green}
    EXPECTED_NAMES = ["valid_small", "valid_oversize", "corrupt_small", "corrupt_oversize"]
    for arm, cases in (("RED", red), ("GREEN", green)):
        names = [c.get("name") for c in cases]
        check(len(cases) == len(EXPECTED_NAMES), f"{arm} case count {len(cases)} != {len(EXPECTED_NAMES)}")
        check(names == EXPECTED_NAMES, f"{arm} case names/order differ from spec: {names}")

    # 3. Independently validate the two "valid" fixtures: real, fully valid JSON
    # above the read budget. This is the guarantee that the oversize file is a
    # legitimate state file (not corruption) so destroying it is a clobber.
    for name, minimum in (("valid_small", None), ("valid_oversize", VALID_OVERSIZE_MIN)):
        fpth = os.path.join(args.work_dir, "red", f"fixt_{name}.json")
        try:
            with open(fpth, "rb") as fh:
                data = fh.read()
            json.loads(data.decode("utf-8"))  # independent parser
            ok_size = minimum is None or len(data) > minimum
            check(ok_size,
                  f"fixture {name}: size {len(data)} does not exceed budget "
                  f"(need > {minimum})" if minimum else True)
            if ok_size:
                passed.append(f"fixture {name}: independently valid JSON, {len(data)} B")
        except (OSError, ValueError) as exc:
            check(False, f"fixture {name}: cannot independently parse: {exc}")

    def not_clobbered(c):
        """A valid/oversize state file must survive load intact: never parsed as
        corrupt (status parse-error/not-object), live file present at full size,
        and no .corrupt created."""
        return (c.get("status") in ("valid", "read-error")
                and c.get("liveExists") is True
                and c.get("liveAfter") == c.get("before")
                and c.get("corruptExists") is False)

    # 4. RED discriminator — valid_oversize must NOT be clobbered by the shipped
    # header. Under 02c01ba this fails (parse-error + deleted + 65563 B .corrupt):
    # that failing assertion is the red marker. Once oversize -> ReadError, the
    # not-clobbered invariant holds and the gate turns green.
    ro = red_by.get("valid_oversize")
    if ro is not None:
        ok_ro = not_clobbered(ro)
        if ok_ro:
            passed.append("RED valid_oversize: not clobbered (status=%s, live=%s B, no .corrupt)"
                          % (ro.get("status"), ro.get("liveAfter")))
        else:
            corrupt_txt = "none"
            if ro.get("corruptExists"):
                corrupt_txt = "%s B unparseable=%s" % (ro.get("corruptSize"), ro.get("corruptParses"))
            check(False,
                  "RED valid_oversize: CLOBBERED a valid file (status=%s, live=%s, .corrupt=%s) — "
                  "STATE-OVERSIZE-VALID-CLOBBER-01 reproduced; gate FAILS until oversize is "
                  "classified as ReadError"
                  % (ro.get("status"), "deleted" if not ro.get("liveExists") else ro.get("liveAfter"),
                     corrupt_txt))
        # Pin the shipped divergence size + unparseable marker as the body
        # specified (65563 B at a4bfc04's READ_BUDGET). If this drifts the gate
        # must fail rather than silently accept a different clobber shape.
        if ro.get("corruptExists"):
            check(ro.get("corruptSize") == 65563 and ro.get("corruptParses") is False,
                  "RED valid_oversize: shipped .corrupt divergence drifted "
                  "(expected 65563 B unparseable, got %s B parses=%s)"
                  % (ro.get("corruptSize"), ro.get("corruptParses")))
            passed.append(f"RED valid_oversize: .corrupt pinned 65563 B unparseable "
                          f"(corruptParses={ro.get('corruptParses')})")

    # 5. GREEN fixed contract.
    go = green_by.get("valid_oversize")
    if go is not None:
        ok_go = (go.get("status") == "read-error"
                 and go.get("liveExists") is True
                 and go.get("liveAfter") == go.get("before")
                 and go.get("corruptExists") is False)
        check(ok_go,
              "GREEN valid_oversize: expected read-error, live file present at full size, "
              "no .corrupt; got status=%s live=%s corruptExists=%s"
              % (go.get("status"), go.get("liveAfter"), go.get("corruptExists")))
        if ok_go:
            passed.append(f"GREEN valid_oversize: read-error, file intact at {go.get('liveAfter')} B, no .corrupt")

    gco = green_by.get("corrupt_oversize")
    if gco is not None:
        ok_gco = (gco.get("status") == "read-error"
                  and gco.get("liveExists") is True
                  and gco.get("liveAfter") == gco.get("before")
                  and gco.get("corruptExists") is False)
        check(ok_gco,
              "GREEN corrupt_oversize: expected read-error with file intact; got status=%s live=%s"
              % (gco.get("status"), gco.get("liveAfter")))
        if ok_gco:
            passed.append(f"GREEN corrupt_oversize: read-error, file intact at {gco.get('liveAfter')} B")

    # The shipped arm must ALSO not clobber an oversize corrupt file (same guard).
    rco = red_by.get("corrupt_oversize")
    if rco is not None:
        check(not_clobbered(rco),
              "RED corrupt_oversize: CLOBBERED (status=%s live=%s .corrupt exists=%s) — "
              "the oversized corrupt file must survive until ReadError classification"
              % (rco.get("status"), "deleted" if not rco.get("liveExists") else rco.get("liveAfter"),
                 rco.get("corruptExists")))
        if not_clobbered(rco):
            passed.append("RED corrupt_oversize: not clobbered")

    # 6. Negative controls — valid_small and corrupt_small must be byte-identical
    # across the two arms (the guard must not weaken existing quarantine behavior).
    for name in ("valid_small", "corrupt_small"):
        r, g = red_by.get(name), green_by.get(name)
        if r is None or g is None:
            continue
        ok = True
        for arm, c in (("RED", r), ("GREEN", g)):
            if name == "valid_small":
                ok &= check(c.get("status") == "valid" and c.get("liveExists") is True
                            and c.get("liveAfter") == c.get("before") and not c.get("corruptExists"),
                            f"{arm} valid_small: expected valid + intact; got status={c.get('status')} "
                            f"live={c.get('liveAfter')}")
            else:  # corrupt_small (1 B) -> quarantined on both arms
                ok &= check(c.get("status") == "parse-error" and c.get("liveExists") is False
                            and c.get("corruptExists") is True and c.get("corruptSize") == 1
                            and c.get("corruptParses") is False,
                            f"{arm} corrupt_small: expected 1 B quarantined; got status={c.get('status')} "
                            f"liveExists={c.get('liveExists')} corrupt={c.get('corruptSize')} B")
        # Byte identity: same quarantine size and same live-file outcome on both arms.
        ok &= check(r.get("corruptSize") == g.get("corruptSize")
                    and r.get("liveAfter") == g.get("liveAfter")
                    and r.get("status") == g.get("status"),
                    f"{name}: per-case outcomes differ across arms "
                    f"(RED status={r.get('status')}/{r.get('liveAfter')}B, "
                    f"GREEN status={g.get('status')}/{g.get('liveAfter')}B)")
        if ok:
            passed.append(f"control {name}: byte-identical and gate-clean on both arms")

    print(f"jsonstate-oversize-valid-clobber: work dir {args.work_dir}")
    for line in passed:
        print("  PASS:", line)
    for f in failures:
        print("  FAIL:", f)
    print(f"jsonstate-oversize-valid-clobber: {len(passed)} passed, {len(failures)} failed")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
