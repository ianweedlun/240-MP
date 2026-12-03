#!/usr/bin/env bash
# Resolve FACT 1's md5 anchor for .github/workflows/pi-probe.yml.
#
# WHY THIS EXISTS (card t_94a6d193): ci.yml runs `strip --strip-unneeded` on
# install/usr/local/bin/240mp and tars THAT up as the `tarball-linux-arm64`
# artifact, which is the file the deploy job ships and 240mp-ci-deploy.sh
# installs. The `240mp-linux-arm64` artifact still uploads build/240mp — the
# same build BEFORE the strip. The probe used to hash `240mp-linux-arm64`, so
# on every correct deploy the comparison read "installed (stripped) != CI
# artifact (unstripped)" and the canary reported state=DRIFT forever (run
# 47095653332: installed d6b32592… vs artifact 63bd788b…, both from the same
# run 47092157314).
#
# The deploy payload is the only artifact whose bytes the Pi actually installs,
# so that is the anchor. Both deploy lanes package the same way (`tar -czf …
# -C install .`), so one extractor serves the official and the RC tarball.
#
# Usage: pi-probe-anchor.sh <artifact-dir> [source-label]
#
#   <artifact-dir>/deploy.zip   artifact ZIP of a deploy-payload artifact —
#                               ci.yml's `tarball-linux-arm64`, or pi-rc.yml's
#                               `pi-rc-tarball-<sha12>`. GitHub wraps artifact
#                               uploads in a ZIP, so this ZIP holds one
#                               *.tar.gz whose ./usr/local/bin/240mp is the
#                               binary the deploy installs.
#   <artifact-dir>/build.zip    optional: artifact ZIP of ci.yml's
#                               `240mp-linux-arm64` (pre-strip build). It is
#                               never an anchor; it only names the reason when
#                               the payload artifact is gone.
#
# Emits exactly three GITHUB_ENV-shaped lines on stdout:
#   ANCHOR_MD5=<md5 of the installed binary, or empty>
#   ANCHOR_SRC=<source-label, or none>
#   ANCHOR_WHY=<one line: what was mined, or why an anchor does not exist>
#
# An empty ANCHOR_MD5 is a fact, not a verdict: the caller reports identity as
# SKIPPED with ANCHOR_WHY, never as DRIFT. Stripping the downloaded pre-strip
# build locally is deliberately NOT a fallback — a different binutils produces
# different bytes, which is the same false-DRIFT bug wearing a fake moustache.
#
# Regression: scripts/pi-probe-anchor-test.sh (CTest test "pi-probe-anchor").
set -u -o pipefail

DIR="${1:-}"
LABEL="${2:-deploy-payload}"
PAYLOAD_MEMBER='./usr/local/bin/240mp'

why() {
    printf 'ANCHOR_MD5=\nANCHOR_SRC=none\nANCHOR_WHY=%s\n' "$1"
    exit 0
}

if [ -z "$DIR" ] || [ ! -d "$DIR" ]; then
    printf 'usage: %s <artifact-dir> [source-label]\n' "$(basename "$0")" >&2
    exit 2
fi

if [ ! -f "$DIR/deploy.zip" ]; then
    if [ -f "$DIR/build.zip" ]; then
        why "no deploy payload for this run: only 240mp-linux-arm64 is live, and that artifact is build/240mp before ci.yml's 'Strip deploy binary', so it can never be byte-equal to the installed (stripped) binary. tarball-linux-arm64 is missing or expired."
    fi
    why "no deploy payload for this run: no live tarball-linux-arm64 artifact (expired, or the run failed before upload)."
fi

WORK=$(mktemp -d "${TMPDIR:-/tmp}/pi-anchor.XXXXXX") || why "could not create a scratch dir"
trap 'rm -rf "$WORK"' EXIT

unzip -o -q "$DIR/deploy.zip" -d "$WORK/unzip" >/dev/null 2>&1 \
    || why "deploy payload artifact archive is unreadable (unzip failed on deploy.zip)"

TGZ=$(find "$WORK/unzip" -maxdepth 2 -type f -name '*.tar.gz' | head -1)
[ -n "$TGZ" ] || why "deploy payload artifact archive contains no *.tar.gz (upload-artifact wraps the tarball in a ZIP)"

if ! tar -xzf "$TGZ" -O "$PAYLOAD_MEMBER" > "$WORK/payload" 2>/dev/null; then
    why "deploy payload tarball is unreadable, or it has no $PAYLOAD_MEMBER member"
fi
[ -s "$WORK/payload" ] || why "deploy payload tarball's $PAYLOAD_MEMBER member is empty"

MD5=$(md5sum "$WORK/payload" | awk '{print $1}')
printf 'ANCHOR_MD5=%s\nANCHOR_SRC=%s\nANCHOR_WHY=deploy payload %s from %s\n' \
    "$MD5" "$LABEL" "$PAYLOAD_MEMBER" "$LABEL"
