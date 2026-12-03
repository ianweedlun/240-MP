#!/usr/bin/env python3
"""Build-time extractor for the yt-rss-bounded-gate GREEN arm.

Reads the SHIPPED src/modules/youtube/YouTubeBackend.cpp and copies the two
static helpers that the gate exercises (watchUrlFor, parseRssFeed) into a
Qt6Core-only include for the driver. No scratch copy of the fix is used: when a
reviewer removes the entry cap from the product source, the next rebuild pulls
that uncapped function into GREEN and the orchestrator goes red.

Fails hard on a missing/ambiguous signature or an unbalanced body so a
structural regression breaks the build instead of silently compiling stale
text. The presence of the cap is recorded in --meta (not enforced here) so the
orchestrator can report it alongside the behavioral assertion.
"""

import argparse
import hashlib
import json
import os
import re
import sys

WATCH_SIG = "static QString watchUrlFor("
PARSE_SIG = "static bool parseRssFeed("


def extract_function(text, signature, label):
    count = text.count(signature)
    if count != 1:
        raise SystemExit(f"extract_rss_parse: expected exactly 1 {label} signature, found {count}")
    start = text.index(signature)
    brace = text.find("{", start)
    if brace < 0:
        raise SystemExit(f"extract_rss_parse: no opening brace for {label}")
    depth = 0
    for i in range(brace, len(text)):
        if text[i] == "{":
            depth += 1
        elif text[i] == "}":
            depth -= 1
            if depth == 0:
                end = i + 1
                while end < len(text) and text[end] != "\n":
                    end += 1
                if end < len(text):
                    end += 1
                return text[start:end]
    raise SystemExit(f"extract_rss_parse: unbalanced braces in {label}")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--source", required=True, help="product YouTubeBackend.cpp")
    ap.add_argument("--out", required=True, help="generated .rss_parse include")
    ap.add_argument("--meta", required=True, help="generated provenance JSON")
    args = ap.parse_args()

    with open(args.source, "r", encoding="utf-8") as fh:
        text = fh.read()

    watch = extract_function(text, WATCH_SIG, "watchUrlFor")
    parse = extract_function(text, PARSE_SIG, "parseRssFeed")

    # Structural guards: we extracted the real parser, not an unrelated helper.
    for needle, label in (("QXmlStreamReader", "QXmlStreamReader"),
                          ("videos->append", "row append"),
                          ("xml.readNext()", "reader loop")):
        if needle not in parse:
            raise SystemExit(f"extract_rss_parse: {label} missing from parseRssFeed block")

    include = watch + "\n" + parse
    if not include.endswith("\n"):
        include += "\n"

    out_dir = os.path.dirname(os.path.abspath(args.out))
    os.makedirs(out_dir, exist_ok=True)
    with open(args.out, "w", encoding="utf-8", newline="\n") as fh:
        fh.write(include)

    cap_hits = re.findall(r"kMax\w*", parse)
    meta = {
        "source": os.path.abspath(args.source),
        "source_sha256": hashlib.sha256(text.encode("utf-8")).hexdigest(),
        "watch_bytes": len(watch.encode("utf-8")),
        "parse_bytes": len(parse.encode("utf-8")),
        "include_sha256": hashlib.sha256(include.encode("utf-8")).hexdigest(),
        "cap_markers": sorted(set(cap_hits)),
        "cap_marker_present": bool(cap_hits),
    }
    with open(args.meta, "w", encoding="utf-8") as fh:
        json.dump(meta, fh, indent=2, sort_keys=True)
        fh.write("\n")

    print(f"extract_rss_parse: {args.source}")
    print(f"  watch={meta['watch_bytes']}B parse={meta['parse_bytes']}B "
          f"include_sha256={meta['include_sha256']}")
    print(f"  cap_markers={meta['cap_markers']}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
