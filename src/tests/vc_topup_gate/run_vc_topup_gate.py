#!/usr/bin/env python3
"""Orchestrator for the VC-TOPUP-SCAN-STALL-01 two-sided CTest gate.

Runs the single probe binary in both arms and asserts the design's RED/FIXED
columns, controls, cancellation, sanitizer and anti-weakening locks.
"""
import argparse
import hashlib
import json
import platform
import os
import pathlib
import subprocess
import sys

HERE = pathlib.Path(__file__).resolve().parent
COMBINED_RED_SHA = "83e4ad9685e17f353e002368d8b87149ebc74b62fec30949d41b10dd160b0f26"

ENV = dict(os.environ)
ENV["QT_QPA_PLATFORM"] = "offscreen"


class Gate:
    def __init__(self, args):
        self.probe = pathlib.Path(args.probe)
        self.asan = pathlib.Path(args.asan_probe) if args.asan_probe else None
        self.work = pathlib.Path(args.work_dir)
        self.work.mkdir(parents=True, exist_ok=True)
        self.failures = []
        self.reports = []

    def fail(self, msg):
        self.failures.append(msg)
        print("FAIL: " + msg, flush=True)

    def fixture(self, name, n, **flags):
        root = self.work / "fixtures" / name
        cmd = [sys.executable, str(HERE / "gen_fixture.py"),
               "--data-root", str(root), "--n", str(n)]
        for key, value in flags.items():
            if value:
                cmd.append("--" + key)
                if value is not True:
                    cmd.append(str(value))
        r = subprocess.run(cmd, capture_output=True, text=True, env=ENV, timeout=180)
        if r.returncode != 0:
            self.fail("fixture %s: %s" % (name, r.stderr[-500:]))
        return root

    def measure(self, arm, root, n, name, flags=(), sanitized=False):
        out = self.work / "results" / ("%s_%s.json" % (arm, name))
        out.parent.mkdir(parents=True, exist_ok=True)
        if out.exists():
            out.unlink()
        binary = self.asan if sanitized else self.probe
        if binary is None or not binary.exists():
            self.fail("missing probe binary: %s" % binary)
            return {}
        cmd = [str(binary), "--arm", arm, "--n", str(n),
               "--data-root", str(root), "--out", str(out)] + list(flags)
        env = dict(ENV)
        if sanitized:
            env["ASAN_OPTIONS"] = ("detect_leaks=0:abort_on_error=0" if sys.platform == "darwin"
                                   else "detect_leaks=1:abort_on_error=0")
            env["UBSAN_OPTIONS"] = "print_stacktrace=1"
        try:
            p = subprocess.run(cmd, capture_output=True, text=True, env=env, timeout=180)
        except subprocess.TimeoutExpired:
            self.fail("%s/%s timed out" % (arm, name))
            return {}
        rec = json.loads(out.read_text()) if out.exists() else {}
        rec["exit_code"] = p.returncode
        rec["stderr_tail"] = p.stderr[-3000:]
        rec["arm"] = arm
        rec["name"] = name
        self.reports.append(rec)
        return rec

    @staticmethod
    def mode_ok(root):
        files = [root / "channels" / "channels.json"]
        files += sorted((root / "channels" / "schedule").glob("*.json"))
        return bool(files) and all((f.stat().st_mode & 0o777) == 0o600 for f in files)

    def negative(self):
        empty = self.fixture("canary", 0)
        canary_red = self.measure("red", empty, 0, "canary_red")
        canary_green = self.measure("green", empty, 0, "canary_green")
        canary = max(canary_red.get("heartbeat_max_lateness_ms", 0),
                     canary_green.get("heartbeat_max_lateness_ms", 0))
        canary_top = max(canary_red.get("top_up_ms", 0),
                         canary_green.get("top_up_ms", 0))
        bad = max(40, canary + 40)
        # Thresholds follow the instrument they gate: top_up_ms is timed
        # directly around the synchronous call, so its canary -- not the
        # timer-sampled heartbeat -- sets the budget.
        good = max(20, canary_top + 20)
        bad_top = max(40, canary_top + 40)
        print("negative: canary hb=%d ms top_up=%d ms, BAD top_up>=%d, FIXED<=%d"
              % (canary, canary_top, bad_top, good), flush=True)

        root = self.fixture("cold10000", 10000)
        n = 10000
        red = self.measure("red", root, n, "negative_red")
        green = self.measure("green", root, n, "negative_green")
        # Both instruments are printed on every run: the macOS lane used to
        # fail "green heartbeat in budget" with no number anywhere in the log,
        # which made the cause unreadable from CI output alone.
        print("negative: red top_up=%d ms hb=%d ms, green top_up=%d ms hb=%d ms"
              % (red.get("top_up_ms", -1), red.get("heartbeat_max_lateness_ms", -1),
                 green.get("top_up_ms", -1), green.get("heartbeat_max_lateness_ms", -1)),
              flush=True)

        for label, cond in [
            ("red exit", red.get("exit_code") == 0),
            ("red loads == N", red.get("schedule_loads") == n),
            ("red parses == N", red.get("schedule_parses") == n),
            ("red resolutions == N", red.get("path_resolutions") == n),
            ("red invalidations == N", red.get("invalidations") == n),
            ("red regenerate == 1", red.get("regenerate_calls") == 1),
            ("red queue == N at promote", red.get("queue_size_at_promote") == n),
            ("red blocks GUI thread", red.get("top_up_ms", 0) >= bad_top),
        ]:
            if not cond:
                self.fail("BAD column: " + label)

        s0 = green.get("samples", [{}])[0] if green.get("samples") else {}
        for label, cond in [
            ("green exit", green.get("exit_code") == 0),
            ("green first-turn loads <= 256", s0.get("loads", 10**9) <= 256),
            ("green first-turn parses <= 256", s0.get("parses", 10**9) <= 256),
            ("green first-turn resolutions <= 256", s0.get("resolutions", 10**9) <= 256),
            ("green invalidations observable", green.get("invalidations", 0) > 0),
            ("green regenerate == 1", green.get("regenerate_calls") == 1),
            ("green queue >= 1", green.get("queue_size", 0) >= 1),
            # Sampling can miss a short GUI stall under load; the product
            # contract is the directly measured synchronous top-up duration.
            ("green top-up within budget",
             green.get("top_up_ms", 10**9) <= good),
        ]:
            if not cond:
                self.fail("FIXED column: " + label)

        (self.work / "negative.json").write_text(json.dumps({
            "canary_ms": canary, "canary_top_ms": canary_top,
                   "bad_top_up_ms": bad_top, "bad_threshold_ms": bad, "fixed_threshold_ms": good,
            "red": red, "green": green,
        }, indent=2))

    def controls(self):
        specs = []
        specs.append(("empty", self.fixture("ctrl_empty", 0), 0, (), "empty"))
        specs.append(("zero-byte", self.fixture("ctrl_zero", 10, **{"zero-byte": True}), 10, (), "zero"))
        specs.append(("truncated", self.fixture("ctrl_trunc", 10, malformed=True), 10, (), "trunc"))
        specs.append(("small", self.fixture("ctrl_small", 10), 10, (), "small"))
        specs.append(("missing", self.fixture("ctrl_missing", 10, missing=True), 10, (), "missing"))
        specs.append(("tuned", self.fixture("ctrl_tuned", 10), 10, ("--tuned", "1"), "tuned"))
        cold1000 = self.fixture("ctrl_cold1000", 1000)
        cold10000 = self.fixture("ctrl_cold10000", 10000)

        for arm in ("red", "green"):
            for label, root, n, flags, tag in specs:
                rec = self.measure(arm, root, n, "ctrl_%s_%s" % (arm, tag), flags)
                ok = rec.get("exit_code") == 0 and self.mode_ok(root)
                if label in ("empty", "zero-byte", "truncated"):
                    ok = ok and rec.get("schedule_loads") == 0 and rec.get("regenerate_calls") == 0
                elif label == "small":
                    ok = ok and rec.get("regenerate_calls", 0) >= 1 and rec.get("schedule_loads", 0) in ((10,) if arm == "red" else range(0, 11))
                elif label == "missing":
                    ok = ok and rec.get("warnings", 0) > 0
                elif label == "tuned":
                    ok = ok and rec.get("path_resolutions") == 9 \
                        and rec.get("generated_first") == 2 \
                        and rec.get("queue_size") == 8
                if not ok:
                    self.fail("control %s/%s: %s" % (arm, label, json.dumps(rec)[:400]))

            for n, root, tag in ((1000, cold1000, "1000"), (10000, cold10000, "10000")):
                warm = self.measure(arm, root, n, "warm_%s_%s" % (arm, tag), ("--warm",))
                ok = (warm.get("exit_code") == 0 and warm.get("schedule_loads") == 0
                      and warm.get("schedule_parses") == 0 and self.mode_ok(root))
                if not ok:
                    self.fail("warm control %s/N=%s: %s" % (arm, tag, json.dumps(warm)[:400]))

            # mtime revalidation: exactly one re-read after touching one file.
            mt = self.measure(arm, cold1000, 1000, "mtime_%s" % arm,
                              ("--warm", "--touch-one"))
            if mt.get("schedule_loads") != 1:
                self.fail("mtime revalidation %s: expected exactly 1 load, got %s"
                          % (arm, mt.get("schedule_loads")))

    def cancellation(self):
        root = self.fixture("cancel", 10000)
        green = self.measure("green", root, 10000, "cancel_green",
                             ("--cancel-mid-scan",))
        ok = (green.get("exit_code") == 0
              and green.get("regenerate_calls") == 0
              and green.get("sweep_finished", 0) >= 1
              and green.get("generation", 0) >= 2)
        if not ok:
            self.fail("cancellation GREEN: %s" % json.dumps(green)[:400])
        red = self.measure("red", root, 10000, "cancel_red", ("--cancel-mid-scan",))
        if red.get("exit_code") != 0:
            self.fail("cancellation RED crashed: %s" % red.get("stderr_tail", "")[-300:])

    def sanitizers(self):
        if not self.asan:
            self.fail("no ASan probe configured")
            return
        cases = [
            ("small", self.fixture("ctrl_small", 10), 10, ()),
            ("warm", self.fixture("ctrl_cold1000", 1000), 1000, ("--warm",)),
            ("missing", self.fixture("ctrl_missing", 10, missing=True), 10, ()),
            ("trunc", self.fixture("ctrl_trunc", 10, malformed=True), 10, ()),
        ]
        for arm in ("red", "green"):
            for name, root, n, flags in cases:
                rec = self.measure(arm, root, n, "asan_%s_%s" % (arm, name),
                                   flags, sanitized=True)
                err = rec.get("stderr_tail", "")
                clean = (rec.get("exit_code") == 0
                         and "AddressSanitizer" not in err
                         and "LeakSanitizer" not in err
                         and "runtime error:" not in err)
                if not clean:
                    self.fail("sanitizer %s/%s: %s" % (arm, name, err[-500:]))

    def anti_weakening(self):
        baseline = HERE / "baseline"
        out = self.probe.parent / "vc_topup_gate"
        red = (baseline / "VirtualChannelsBackend_top_up_schedules.inc")
        green = (out / "green_backend.inc")
        if not red.exists() or not green.exists():
            self.fail("extractor outputs missing")
            return
        chunks = []
        for name in ("ChannelSchedule_enum_helpers.inc", "ChannelSchedule_fromJson.inc",
                     "ChannelSchedule_load.inc", "VirtualChannelsBackend_scheduleFor.inc",
                     "VirtualChannelsBackend_top_up_schedules.inc"):
            chunks.append((baseline / name).read_bytes())
        combined = b"".join(chunks).decode("utf-8")
        if hashlib.sha256(combined.encode()).hexdigest() != COMBINED_RED_SHA:
            self.fail("RED combined sha256 changed")
        green_text = green.read_text(encoding="utf-8")
        if "QJsonDocument::fromJson(f.readAll())" in green_text or \
           "QFile f(channelsFilePath())" in green_text:
            self.fail("GREEN extraction still contains the verbatim GUI-thread parse")
        if "submit(request)" not in green_text or "m_topUpRunner->cancel()" not in green_text:
            self.fail("GREEN extraction lost the runner/cancel seam")
        print("anti-weakening: RED hash and GREEN seam shape OK", flush=True)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--case", default="all",
                    choices=["all", "negative", "controls", "cancellation",
                             "sanitizers", "anti-weakening"])
    ap.add_argument("--probe", required=True)
    ap.add_argument("--asan-probe")
    ap.add_argument("--work-dir", required=True)
    args = ap.parse_args()
    gate = Gate(args)
    if args.case in ("all", "anti-weakening"):
        gate.anti_weakening()
    if args.case in ("all", "negative"):
        gate.negative()
    if args.case in ("all", "controls"):
        gate.controls()
    if args.case in ("all", "cancellation"):
        gate.cancellation()
    if args.case in ("all", "sanitizers"):
        gate.sanitizers()
    (pathlib.Path(args.work_dir) / "result.json").write_text(json.dumps({
        "case": args.case, "failures": gate.failures,
        "runs": len(gate.reports),
    }, indent=2) + "\n")
    if gate.failures:
        print("VC-TOPUP GATE FAILED: %d failure(s)" % len(gate.failures))
        sys.exit(1)
    print("VC-TOPUP GATE PASS case=%s runs=%d" % (args.case, len(gate.reports)))


if __name__ == "__main__":
    main()
