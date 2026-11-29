#!/usr/bin/env python3
"""Generate the PLEX-JWT-EXP-CAST-UB-01 RED/GREEN probe sources.

The RED arm must compile the sha256-pinned pre-fix blocks verbatim. The GREEN
arm is derived from the SAME bytes with exactly two guarded cast substitutions;
any other structural drift aborts generation.

Optional --source <PlexBackend.cpp> re-derives the two line ranges from a real
checkout and byte-compares (cmp-equivalent) them against the checked-in pins.
CMake does not pass it, because the product source now carries the fix; it is
the audit path for re-pinning at the recorded pre-fix revision.
"""
import argparse
import hashlib
import os
import sys

EXPECTED = {
    "jwtExpClaim": (
        418, 426,
        "51d974810c8d4174fb5cf9a7b8a1b889b1c1b3b5580e699d7eb16b2702d24faa",
    ),
    "castDecision": (
        570, 601,
        "acabd3eb446a6644bf01ba987db2acf28dc3d7e693cf094052e6670eb8791180",
    ),
}

# The only permitted GREEN deviation from the verbatim RED source.
GREEN_SUBSTITUTIONS = (
    ('    return static_cast<qint64>(obj["exp"].toDouble());',
     '    return guardExp(obj["exp"]);'),
    ('    qint64 exp = static_cast<qint64>(auth["jwt_exp"].toDouble());',
     '    qint64 exp = guardExp(auth["jwt_exp"]);'),
)


def sha(text: str) -> str:
    return hashlib.sha256(text.encode("utf-8")).hexdigest()


def parse_pins(path: str) -> dict:
    with open(path, "r", encoding="utf-8") as handle:
        lines = handle.read().splitlines()
    blocks = {}
    for name, (start, end, digest) in EXPECTED.items():
        begin = "===== BEGIN %s lines=%d-%d sha256=%s =====" % (
            name, start, end, digest)
        finish = "===== END %s =====" % name
        try:
            lo = lines.index(begin)
            hi = lines.index(finish, lo + 1)
        except ValueError as exc:
            raise SystemExit("PIN FORMAT ERROR: missing marker for %s: %s" % (name, exc))
        # Byte-exact block: every line terminated by '\n', no marker bytes.
        block = "\n".join(lines[lo + 1:hi])
        if sha(block + "\n") != digest:
            raise SystemExit(
                "PIN DRIFT: %s sha256=%s expected=%s"
                % (name, sha(block + "\n"), digest))
        blocks[name] = block
    return blocks


def cmp_against_source(blocks: dict, source: str) -> None:
    with open(source, "r", encoding="utf-8") as handle:
        src = handle.read().splitlines()
    for name, (start, end, _) in EXPECTED.items():
        fresh = "\n".join(src[start - 1:end])
        if fresh != blocks[name]:
            raise SystemExit(
                "PIN NOT CMP-IDENTICAL TO SOURCE: %s lines %d-%d differ"
                % (name, start, end))
        print("cmp-identical:", name, "lines %d-%d" % (start, end))


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--pins", required=True, help="checked-in pins text file")
    ap.add_argument("--template", required=True, help="driver .cpp.tmpl")
    ap.add_argument("--out-dir", required=True, help="generated sources directory")
    ap.add_argument("--source", default=None, help="optional real PlexBackend.cpp to cmp against")
    args = ap.parse_args()

    blocks = parse_pins(args.pins)
    if args.source:
        cmp_against_source(blocks, args.source)

    with open(args.template, "r", encoding="utf-8") as handle:
        template = handle.read()

    red = template.replace("@@JWTEXP@@", blocks["jwtExpClaim"])
    red = red.replace("@@CASTDEC@@", blocks["castDecision"])
    if "@@" in red:
        raise SystemExit("GENERATOR ERROR: unfilled placeholder in RED")

    green = red
    for old, new in GREEN_SUBSTITUTIONS:
        hits = green.count(old)
        if hits != 1:
            raise SystemExit(
                "GENERATOR ERROR: cast site count %d (expected 1): %r" % (hits, old))
        green = green.replace(old, new)

    # cmp-equivalence proofs: the bytes fed to the compiler are exactly the
    # pinned bytes, and GREEN is nothing but the two guarded substitutions.
    for name in ("jwtExpClaim", "castDecision"):
        if blocks[name] not in red:
            raise SystemExit("GENERATOR ERROR: RED does not contain verbatim %s" % name)
    rebuilt = green
    for old, new in reversed(GREEN_SUBSTITUTIONS):
        rebuilt = rebuilt.replace(new, old)
    if rebuilt != red:
        raise SystemExit("GENERATOR ERROR: GREEN differs from RED beyond the two cast sites")

    os.makedirs(args.out_dir, exist_ok=True)
    red_path = os.path.join(args.out_dir, "driver_red.cpp")
    green_path = os.path.join(args.out_dir, "driver_green.cpp")
    with open(red_path, "w", encoding="utf-8") as handle:
        handle.write(red)
    with open(green_path, "w", encoding="utf-8") as handle:
        handle.write(green)
    print("pin jwtExpClaim sha256 =", sha(blocks["jwtExpClaim"] + "\n"))
    print("pin castDecision  sha256 =", sha(blocks["castDecision"] + "\n"))
    print("RED   ->", red_path, "sha256", sha(red))
    print("GREEN ->", green_path, "sha256", sha(green))
    print("GENERATOR_OK")
    return 0


if __name__ == "__main__":
    sys.exit(main())
