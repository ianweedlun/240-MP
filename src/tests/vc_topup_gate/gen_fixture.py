#!/usr/bin/env python3
"""Generate a scratch dataRoot for the VC-TOPUP gate (all fixtures 0600)."""
import json
import os
import pathlib
import sys
import time


def main():
    args = sys.argv[1:]

    def val(flag, default=""):
        return args[args.index(flag) + 1] if flag in args else default

    def has(flag):
        return flag in args

    root = pathlib.Path(val("--data-root"))
    n = int(val("--n", "10"))
    malformed = has("--malformed")
    zero_byte = has("--zero-byte")
    missing = has("--missing")
    oversize = has("--oversize")

    chdir = root / "channels"
    schdir = chdir / "schedule"
    schdir.mkdir(parents=True, exist_ok=True)

    now = int(time.time() * 1000)
    rows = [{"number": i, "name": "CH %d" % i} for i in range(1, n + 1)]
    if oversize:
        rows[0]["pad"] = "x" * (4 * 1024 * 1024 + 1024)
    blob = json.dumps({"channels": rows}, separators=(",", ":")).encode()
    if malformed:
        blob = blob[:len(blob) // 3]
    if zero_byte:
        blob = b""
    cj = chdir / "channels.json"
    cj.write_bytes(blob)
    os.chmod(cj, 0o600)

    if not missing and not oversize and not malformed and not zero_byte:
        sched = {
            "channel": 0, "seed": 12345,
            "generated_at": float(now), "horizon_end": float(now),
            "rotation": 0.0,
            "slots": [{
                "start": float(now - 7_200_000), "dur": float(1_800_000),
                "ref": "local://fixture", "kind": "programme", "src": "local",
                "title": "Fixture",
            }],
        }
        for i in range(1, n + 1):
            sched["channel"] = i
            p = schdir / ("%d.json" % i)
            p.write_text(json.dumps(sched, separators=(",", ":")))
            os.chmod(p, 0o600)

    print("root=%s n=%d bytes=%d malformed=%s zero=%s missing=%s oversize=%s"
          % (root, n, len(blob), malformed, zero_byte, missing, oversize))


if __name__ == "__main__":
    main()
