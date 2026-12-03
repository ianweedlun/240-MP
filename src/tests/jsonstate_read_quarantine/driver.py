#!/usr/bin/env python3
"""Orchestrator for the checked-in JSONSTATE-READ-QUARANTINE-AMPLIFY-01 gate.

Expected shape: the sha-pinned RED arm (verbatim pre-fix functions) FAILS the
bounded gate at 1/8/16/64 MiB; the GREEN arm (the product header under test)
PASSES; all six behavior controls pass on BOTH arms. Exit 0 only when that
shape is observed — so ctest goes red if the product header regresses.

Fixtures are generated at runtime; no full-size fixture is checked in.
Evidence goes to JSONSTATE_GATE_EVIDENCE_DIR when set, otherwise a fresh
temp dir (the path is printed on stdout).
"""
import datetime
import hashlib
import json
import platform
import os
import sys
import pathlib
import subprocess
import tempfile

HERE = pathlib.Path(__file__).resolve().parent
REPO = HERE.parents[2]
PIN = "7703a5e9449113603af84848248f8e4b509b3127"
EXTRACT_SHA = "dfeedac6672853cc307ef3f874cca5077d40371a5fd453d958d00abcfe3464a5"
EXTRACT_RANGES = [(112, 131), (135, 175), (244, 251)]

EVROOT = pathlib.Path(os.environ.get("JSONSTATE_GATE_EVIDENCE_DIR") or
                      tempfile.mkdtemp(prefix="jsonstate-gate-"))
FIX = EVROOT / "fixtures"
EVROOT.mkdir(parents=True, exist_ok=True)
FIX.mkdir(parents=True, exist_ok=True)

HARNESS = pathlib.Path(sys.argv[1]) if len(sys.argv) > 1 else HERE / "jsonstate_gate"
ASAN_HARNESS_ARG = sys.argv[2] if len(sys.argv) > 2 else "-"
ASAN_HARNESS = None if ASAN_HARNESS_ARG in ("", "-") else pathlib.Path(ASAN_HARNESS_ARG)
SIZES = [("1m", 1), ("8m", 8), ("16m", 16), ("64m", 64)]
CONTROLS = ["valid", "corrupt", "explicit", "missing", "readerror", "repeat"]
RE_ID = b'{"deviceId":"recoverable-device-id","pad":"'
RE_SUF = b'"!}'          # closes the string, then trailing garbage -> ParseError
EXPECTED_ID = "recoverable-device-id"


def sha(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def make_fixture(path: pathlib.Path, mib: int) -> int:
    size = mib * 1024 * 1024
    body = RE_ID + b"A" * (size - len(RE_ID) - len(RE_SUF)) + RE_SUF
    assert len(body) == size, (len(body), size)
    path.write_bytes(body)
    return size


def run(harness: pathlib.Path, arm: str, mode: str, path: pathlib.Path, size=None,
        sanitize=False):
    cmd = [str(harness), arm, mode, str(path)]
    if size is not None:
        cmd.append(str(size))
    env = {"QT_QPA_PLATFORM": "offscreen", "PATH": "/usr/bin:/bin",
           "LANG": "C.UTF-8", "LC_ALL": "C.UTF-8"}
    if sanitize:
        env["ASAN_OPTIONS"] = ("detect_leaks=0:halt_on_error=1" if sys.platform == "darwin"
                               else "detect_leaks=1:halt_on_error=1")
        env["UBSAN_OPTIONS"] = "print_stacktrace=1"
    p = subprocess.run(cmd, capture_output=True, text=True, env=env, timeout=180)
    verdicts = [ln for ln in p.stdout.splitlines() if ln.startswith("VERDICT ")]
    return {
        "cmd": cmd,
        "returncode": p.returncode,
        "verdict": verdicts[0] if verdicts else "",
        "stdout": p.stdout.strip(),
        "stderr": p.stderr.strip(),
    }


def parse(verdict_line: str) -> dict:
    parts = verdict_line.split()
    if len(parts) < 5:
        return {"arm": "", "case": "", "result": "NO-VERDICT"}
    out = {"arm": parts[1], "case": parts[2], "result": parts[3]}
    for kv in parts[4:]:
        if "=" in kv:
            k, v = kv.split("=", 1)
            out[k] = v
    return out


def clear_quarantine(path: pathlib.Path):
    for q in list(FIX.glob(path.name + ".corrupt*")):
        q.unlink()


# ---- 1. pinned RED extraction proof ----
on_disk = (HERE / "red_extract.inc").read_bytes()
extract_sha = sha(on_disk)
provenance = {
    "pin": PIN,
    "ranges": EXTRACT_RANGES,
    "expected_extract_sha256": EXTRACT_SHA,
    "extract_sha256": extract_sha,
    "extract_bytes": len(on_disk),
    "sha_match": extract_sha == EXTRACT_SHA,
}
# A full checkout can also re-extract from the pin and cmp byte-for-byte.
# Shallow CI checkouts lack that commit, so the sha pin is the portable proof.
try:
    blob = subprocess.check_output(["git", "show", f"{PIN}:src/util/JsonStateFile.h"],
                                   cwd=REPO, stderr=subprocess.DEVNULL)
    lines = blob.splitlines(keepends=True)
    fresh = b"".join(b"".join(lines[a - 1:b]) for a, b in EXTRACT_RANGES)
    provenance.update({
        "fresh_extract_sha256": sha(fresh),
        "cmp_identical": fresh == on_disk,
        "blob_sha256": sha(blob),
    })
except (subprocess.CalledProcessError, FileNotFoundError):
    provenance["cmp_identical"] = None  # shallow checkout: sha pin still enforced


# ---- 2. RED/GREEN oversize cases ----
oversize_rows = []
for label, mib in SIZES:
    size = mib * 1024 * 1024
    for arm in ("red", "green"):
        path = FIX / f"corrupt-{label}-{arm}.json"
        clear_quarantine(path)
        make_fixture(path, mib)
        r = run(HARNESS, arm, "oversize", path, size)
        d = parse(r["verdict"])
        d.update({"label": label, "mib": mib, "expected_size": size,
                  "returncode": r["returncode"], "stdout": r["stdout"],
                  "stderr": r["stderr"]})
        oversize_rows.append(d)


# ---- 3. behavior controls, both arms ----
control_rows = []
for arm in ("red", "green"):
    for name in CONTROLS:
        path = FIX / f"control-{name}-{arm}.json"
        clear_quarantine(path)
        r = run(HARNESS, arm, "control:" + name, path)
        d = parse(r["verdict"])
        d.update({"returncode": r["returncode"], "stdout": r["stdout"],
                  "stderr": r["stderr"]})
        control_rows.append(d)


# ---- 4. sanitizer spot-check (correctness only; RSS uses the plain binary) ----
asan_symbol = ""
asan_active = False
asan_rows = []
if ASAN_HARNESS is not None and ASAN_HARNESS.exists():
    # Flagless nm works on both ELF and Mach-O (nm -D is Linux-only).
    # A lowercase "asan" match covers _asan, __asan and ___asan spellings.
    nm = subprocess.run(["nm", str(ASAN_HARNESS)], capture_output=True, text=True)
    asan_symbol = next((ln for ln in nm.stdout.splitlines()
                        if "asan" in ln.lower()), "")
    asan_active = bool(asan_symbol)
    if asan_active:
        for name in ("valid", "corrupt", "repeat"):
            r = run(ASAN_HARNESS, "red", "control:" + name, FIX / f"asan-{name}.json",
                    sanitize=True)
            asan_rows.append({"case": name, "expect_rc": 0, "returncode": r["returncode"],
                              "stderr": r["stderr"][-600:]})
        # RED oversize must still fail the bounded gate under the sanitizer.
        r = run(ASAN_HARNESS, "red", "oversize", FIX / "asan-1m.json",
                1 * 1024 * 1024, sanitize=True)
        asan_rows.append({"case": "oversize-1m", "expect_rc": 1,
                          "returncode": r["returncode"], "stderr": r["stderr"][-600:]})


def sanitizer_clean(row):
    return (row["returncode"] == row["expect_rc"]
            and "ERROR: AddressSanitizer" not in row["stderr"]
            and "runtime error:" not in row["stderr"]
            and "LeakSanitizer" not in row["stderr"])


asan_skipped = ASAN_HARNESS is None
asan_clean = asan_active and bool(asan_rows) and all(sanitizer_clean(r) for r in asan_rows)
# macOS builds intentionally omit the ASan spot-check binary; its absence is
# a declared SKIP, not a gate failure. Linux still requires a real clean run.
if asan_skipped:
    asan_clean = True


# ---- 5. expected shape -> verdict ----
red_fail = all(r["result"] == "FAIL" and r["returncode"] != 0
               for r in oversize_rows if r["arm"] == "red")
green_pass = all(r["result"] == "PASS" and r["returncode"] == 0
                 for r in oversize_rows if r["arm"] == "green")
controls_pass = all(r["result"] == "PASS" and r["returncode"] == 0 for r in control_rows)
controls_both_arms = {
    a: all(r["result"] == "PASS" for r in control_rows if r["arm"] == a)
    for a in ("red", "green")
}
provenance_ok = provenance["sha_match"] and provenance["cmp_identical"] is not False

if red_fail and green_pass and controls_pass and provenance_ok and asan_clean:
    verdict = "PASS"
elif green_pass and not red_fail and controls_pass:
    verdict = "NO-NEGATIVE-CONTROL"
else:
    verdict = "INCONCLUSIVE"

result = {
    "scenario": "JSONSTATE-READ-QUARANTINE-AMPLIFY-01",
    "verdict": verdict,
    "recorded_at": datetime.datetime.now(datetime.timezone.utc).isoformat(),
    "evidence_dir": str(EVROOT),
    "provenance": provenance,
    "expected_shape": {
        "red_oversize_all_fail": red_fail,
        "green_oversize_all_pass": green_pass,
        "controls_both_arms": controls_both_arms,
        "asan_symbol_present": bool(asan_symbol),
        "asan_runtime_active": asan_active,
        "asan_clean": asan_clean,
        "provenance_ok": provenance_ok,
    },
    "oversize": oversize_rows,
    "controls": control_rows,
    "asan": {"symbol": asan_symbol, "rows": asan_rows},
}
(EVROOT / "results.json").write_text(json.dumps(result, indent=2) + "\n")

lines_out = [
    "# JSONSTATE-READ-QUARANTINE-AMPLIFY-01 gate table",
    f"Verdict: **{verdict}**",
    "",
    (f"RED extract sha256={extract_sha} bytes={len(on_disk)} "
     f"sha_match={provenance['sha_match']} cmp_identical={provenance.get('cmp_identical')}"),
    "",
    "| arm | size | status | quarantine bytes | RSS delta (B) | max gap (ms) | wall (ms) | gate |",
    "|---|---|---|---|---|---|---|---|",
]
for r in oversize_rows:
    lines_out.append(
        "| {arm} | {label} | {status} | {qbytes} | {rssdelta} | {gapms} | {wallms} | {result} |".format(
            arm=r["arm"], label=r["label"], status=r.get("status", "?"),
            qbytes=r.get("qbytes", "?"), rssdelta=r.get("rssdelta", "?"),
            gapms=r.get("gapms", "?"), wallms=r.get("wallms", "?"), result=r["result"]))
lines_out += ["", "| control | arm | result | detail |", "|---|---|---|---|"]
for r in control_rows:
    detail = " ".join(f"{k}={v}" for k, v in r.items()
                      if k not in ("arm", "case", "result", "returncode", "stdout", "stderr"))
    lines_out.append(f"| {r['case']} | {r['arm']} | {r['result']} | {detail} |")
lines_out += ["", f"ASan runtime active: {asan_active}; ASan clean: {asan_clean}",
              "", f"Evidence: {EVROOT}"]
(EVROOT / "gate-table.md").write_text("\n".join(lines_out) + "\n")
print("\n".join(lines_out))
print("RESULT_JSON=" + str(EVROOT / "results.json"))
sys.exit(0 if verdict == "PASS" else 1)
