#!/usr/bin/env python3
"""Build-time extractor for the VC-TOPUP-SCAN-STALL-01 two-sided CTest gate.

Default mode verifies the sha256-pinned RED baseline slices and extracts the
real GREEN function bodies from the working tree. Missing or ambiguous anchors
are a hard error: the build must never silently compile stale text.

Bootstrap mode writes the checked-in baseline from the pinned git revision.
"""
import argparse
import hashlib
import json
import pathlib
import subprocess
import sys

PIN = "7703a5e9449113603af84848248f8e4b509b3127"
COMBINED_RED_SHA = "83e4ad9685e17f353e002368d8b87149ebc74b62fec30949d41b10dd160b0f26"

HERE = pathlib.Path(__file__).resolve().parent
BASE = HERE / "baseline"
BACKEND = "src/modules/virtual_channels/VirtualChannelsBackend.cpp"
SCHEDULE = "src/modules/virtual_channels/ChannelSchedule.cpp"
RUNNER_H = "src/modules/virtual_channels/TopUpScanRunner.h"
RUNNER_CPP = "src/modules/virtual_channels/TopUpScanRunner.cpp"

# (file name, source path, first line, last line, label) -- 1-indexed inclusive.
SLICES = [
    ("ChannelSchedule_enum_helpers.inc", SCHEDULE, 26, 66,
     "channel-schedule-enum-helpers"),
    ("ChannelSchedule_fromJson.inc", SCHEDULE, 72, 167,
     "ChannelSchedule::fromJson"),
    ("ChannelSchedule_load.inc", SCHEDULE, 169, 184,
     "ChannelSchedule::load"),
    ("VirtualChannelsBackend_scheduleFor.inc", BACKEND, 328, 349,
     "VirtualChannelsBackend::scheduleFor"),
    ("VirtualChannelsBackend_top_up_schedules.inc", BACKEND, 3692, 3738,
     "VirtualChannelsBackend::top_up_schedules"),
]

GREEN_ANCHORS = [
    (BACKEND, "const ChannelSchedule &VirtualChannelsBackend::scheduleFor(int channelNumber)"),
    (BACKEND, "void VirtualChannelsBackend::bumpSweepGeneration()"),
    (BACKEND, "void VirtualChannelsBackend::top_up_schedules()"),
    (BACKEND, "void VirtualChannelsBackend::onSweepFinished(quint64 generation)"),
]

# The runner/worker seam must exist as real source, not a harness model.
SEAM_REQUIRED = [
    (RUNNER_H, "class TopUpScanRunner : public QObject"),
    (RUNNER_H, "void submit(const ScanRequest &request);"),
    (RUNNER_H, "void cancel();"),
    (RUNNER_H, "bool takeResult(quint64 generation, ScanResult *out);"),
    (RUNNER_H, "void sweepFinished(quint64 generation);"),
    (RUNNER_H, "RowResult probeSchedule("),
    (RUNNER_H, "QJsonArray readChannelsJson("),
    (RUNNER_CPP, "class TopUpScanWorker : public QObject"),
    (RUNNER_CPP, "m_worker->moveToThread(m_thread);"),
]


def die(msg):
    print("vc-topup extract: " + msg, file=sys.stderr)
    sys.exit(2)


def sha(data):
    return hashlib.sha256(data.encode("utf-8")).hexdigest()


def slice_text(lines, lo, hi):
    return "".join(lines[lo - 1:hi])


def git_show(repo, rev, path):
    r = subprocess.run(["git", "-C", str(repo), "show", rev + ":" + path],
                       capture_output=True, text=True)
    if r.returncode != 0:
        die("cannot read %s at %s: %s" % (path, rev, r.stderr.strip()))
    return r.stdout.splitlines(keepends=True)


def bootstrap(args):
    BASE.mkdir(parents=True, exist_ok=True)
    manifest = {"pinned_commit": PIN, "combined_sha256": "", "slices": []}
    concat = []
    for fname, path, lo, hi, label in SLICES:
        chunk = slice_text(git_show(args.repo, PIN, path), lo, hi)
        (BASE / fname).write_text(chunk, encoding="utf-8")
        manifest["slices"].append({
            "label": label, "source": path, "lines": [lo, hi],
            "sha256": sha(chunk), "bytes": len(chunk.encode("utf-8")),
        })
        concat.append(chunk)
    combined = "".join(concat)
    manifest["combined_sha256"] = sha(combined)
    (BASE / "manifest.json").write_text(json.dumps(manifest, indent=2) + "\n")
    print("bootstrap: combined RED sha256 = %s" % manifest["combined_sha256"])
    if manifest["combined_sha256"] != COMBINED_RED_SHA:
        die("bootstrap hash mismatch against the design's pinned RED sha256")
    (HERE / "red_schedule.inc").write_text("".join(concat[:3]), encoding="utf-8")
    (HERE / "red_backend.inc").write_text("".join(concat[3:]), encoding="utf-8")


def extract_body(text, anchor):
    lines = text.splitlines(keepends=True)
    hits = [i for i, line in enumerate(lines) if line.startswith(anchor)]
    if not hits:
        die("missing anchor: %s" % anchor)
    if len(hits) != 1:
        die("ambiguous anchor (%d hits): %s" % (len(hits), anchor))
    start = hits[0]
    # Brace match from the first '{' at/after the anchor, skipping strings and
    # comments so a brace in a literal cannot close the function early.
    depth = 0
    opened = False
    state = "code"
    for i in range(start, len(lines)):
        line = lines[i]
        j = 0
        while j < len(line):
            c = line[j]
            nxt = line[j + 1] if j + 1 < len(line) else ""
            if state == "code":
                if c == "/" and nxt == "/":
                    state = "line_comment"; j += 2; continue
                if c == "/" and nxt == "*":
                    state = "block_comment"; j += 2; continue
                if c == '"':
                    state = "string"; j += 1; continue
                if c == "'":
                    state = "char"; j += 1; continue
                if c == "{":
                    depth += 1; opened = True
                elif c == "}":
                    depth -= 1
                    if opened and depth == 0:
                        return "".join(lines[start:i + 1])
            elif state == "line_comment":
                if c == "\n": state = "code"
            elif state == "block_comment":
                if c == "*" and nxt == "/":
                    state = "code"; j += 2; continue
            elif state in ("string", "char"):
                quote = '"' if state == "string" else "'"
                if c == "\\":
                    j += 2; continue
                if c == quote:
                    state = "code"
            j += 1
    die("unterminated function body at anchor: %s" % anchor)


def instrument(chunk, counter):
    """Insert one counter statement after the opening brace of a real body.

    The checked-in baseline stays byte-for-byte; only the build-time harness
    copy is instrumented, and the function body is otherwise untouched.
    """
    lines = chunk.splitlines(keepends=True)
    for i, line in enumerate(lines):
        if "{" in line:
            lines.insert(i + 1, "    ++::gate::g_c.%s;\n" % counter)
            return "".join(lines)
    die("no opening brace in instrumented slice")
    return ""


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--source-root", default=str(HERE.parent.parent.parent))
    ap.add_argument("--out-dir", default=str(HERE))
    ap.add_argument("--bootstrap-baseline", action="store_true")
    ap.add_argument("--repo", default=str(HERE.parent.parent.parent.parent))
    args = ap.parse_args()

    if args.bootstrap_baseline:
        bootstrap(args)
        return

    root = pathlib.Path(args.source_root)
    out = pathlib.Path(args.out_dir)
    out.mkdir(parents=True, exist_ok=True)

    # RED: byte-for-byte baseline, both hash checks are build-breaking.
    concat = []
    for fname, _, _, _, _ in SLICES:
        p = BASE / fname
        if not p.exists():
            die("missing baseline slice: %s" % p)
        chunk = p.read_text(encoding="utf-8")
        concat.append(chunk)
        if fname == "ChannelSchedule_fromJson.inc":
            (out / fname).write_text(instrument(chunk, "parses"), encoding="utf-8")
        elif fname == "ChannelSchedule_load.inc":
            (out / fname).write_text(instrument(chunk, "loads"), encoding="utf-8")
        else:
            (out / fname).write_text(chunk, encoding="utf-8")
    combined = "".join(concat)
    if sha(combined) != COMBINED_RED_SHA:
        die("RED baseline combined sha256 changed: %s" % sha(combined))
    manifest = json.loads((BASE / "manifest.json").read_text())
    for entry in manifest["slices"]:
        p = BASE / entry["source"].split("/")[-1]
        # The file name derives from the label; find it by recorded hash.
        match = [f for f, _, _, _, _ in SLICES
                 if sha((BASE / f).read_text(encoding="utf-8")) == entry["sha256"]]
        if not match:
            die("RED slice hash mismatch: %s" % entry["label"])
    (out / "red_schedule.inc").write_text("".join(concat[:3]), encoding="utf-8")
    (out / "red_backend.inc").write_text("".join(concat[3:]), encoding="utf-8")

    # GREEN: real bodies from the current tree, extracted by signature.
    bodies = []
    for rel, anchor in GREEN_ANCHORS:
        p = root / rel
        if not p.exists():
            die("missing current source: %s" % p)
        bodies.append(extract_body(p.read_text(encoding="utf-8"), anchor))
    (out / "green_backend.inc").write_text("\n\n".join(bodies) + "\n", encoding="utf-8")

    # Seam signatures must all be present in real source.
    for rel, needle in SEAM_REQUIRED:
        p = root / rel
        if not p.exists() or needle not in p.read_text(encoding="utf-8"):
            die("missing runner seam signature %r in %s" % (needle, rel))

    rev = subprocess.run(["git", "-C", str(root), "rev-parse", "HEAD"],
                         capture_output=True, text=True).stdout.strip() or "unknown"
    (out / "current_manifest.json").write_text(json.dumps({
        "source_root": str(root), "git_rev": rev,
        "green_slices": [a for _, a in GREEN_ANCHORS],
        "green_sha256": sha((out / "green_backend.inc").read_text()),
        "red_combined_sha256": sha(combined),
    }, indent=2) + "\n")
    print("extract: RED=%s GREEN=%s rev=%s" %
          (sha(combined)[:12], sha((out / "green_backend.inc").read_text())[:12], rev[:12]))


if __name__ == "__main__":
    main()
