#!/usr/bin/env bash
# Regression tests for scripts/pi-probe-anchor.sh (card t_94a6d193).
#
# The bug these pin: pi-probe.yml hashed ci.yml's `240mp-linux-arm64` artifact
# (build/240mp, uploaded BEFORE `strip --strip-unneeded`) and compared it with
# the installed binary, which comes from the stripped `tarball-linux-arm64`
# payload. Every correct beta deploy therefore read state=DRIFT (run
# 47095653332: 63bd788b… artifact vs d6b32592… installed, same run). Case 2
# below fails if the anchor ever goes back to the pre-strip build.
#
# Plain bash + tar/unzip + python3 (ZIP writing only). No network, no Qt.
# Registered as CTest test "pi-probe-anchor" beside pi-rc-decide.
set -u -o pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
HELPER="$HERE/pi-probe-anchor.sh"
pass=0
fail=0

WORK=$(mktemp -d "${TMPDIR:-/tmp}/pi-anchor-test.XXXXXX") || exit 1
trap 'rm -rf "$WORK"' EXIT

mkzip() { # <out.zip> <file>... — GitHub wraps artifact uploads in a ZIP
    python3 - "$@" <<'PY'
import sys, zipfile
with zipfile.ZipFile(sys.argv[1], 'w', zipfile.ZIP_STORED) as z:
    for p in sys.argv[2:]:
        z.write(p, p.rsplit('/', 1)[-1])
PY
}

# mkdeploy <dir> <body>: <dir>/deploy.zip = a deploy-payload artifact, i.e. a
# ZIP holding one tarball whose ./usr/local/bin/240mp is the installed binary.
mkdeploy() {
    local d=$1 body=$2
    mkdir -p "$d/stage/usr/local/bin" "$d/stage/scripts" "$d/art"
    printf '%s' "$body" > "$d/stage/usr/local/bin/240mp"
    printf '#!/bin/sh\ntrue\n' > "$d/stage/scripts/240mp-ci-deploy.sh"
    tar -czf "$d/art/240-MP-beta-linux-arm64-deadbeef.tar.gz" -C "$d/stage" .
    mkzip "$d/deploy.zip" "$d/art/240-MP-beta-linux-arm64-deadbeef.tar.gz"
}

# mkbuild <dir> <body>: <dir>/build.zip = ci.yml's 240mp-linux-arm64 artifact
# (build/240mp, pre-strip — never a valid anchor).
mkbuild() {
    local d=$1 body=$2
    mkdir -p "$d/build"
    printf '%s' "$body" > "$d/build/240mp"
    mkzip "$d/build.zip" "$d/build/240mp"
}

field() { printf '%s\n' "$1" | sed -n "s/^$2=//p" | head -1; }

expect() { # <name> <condition-description> <got> <want>
    local name=$1 what=$2 got=$3 want=$4
    if [ "$got" = "$want" ]; then
        printf 'PASS %s\n' "$name"
        pass=$((pass + 1))
    else
        printf 'FAIL %s\n  %s\n  want: [%s]\n  got:  [%s]\n' "$name" "$what" "$want" "$got"
        fail=$((fail + 1))
    fi
}

contains() { # <name> <haystack> <needle>
    case "$2" in
        *"$3"*) expect "$1" "expected the reason to name the cause" "contains" "contains" ;;
        *)      expect "$1" "reason did not mention [$3]: [$2]" "$2" "<contains $3>" ;;
    esac
}

BODY_INSTALLED='stripped-deploy-bytes-the-pi-actually-runs'
BODY_PRESTRIP='unstripped-build-240mp-with-symbols-and-debug-info'
MD5_INSTALLED=$(printf '%s' "$BODY_INSTALLED" | md5sum | awk '{print $1}')
MD5_PRESTRIP=$(printf '%s' "$BODY_PRESTRIP" | md5sum | awk '{print $1}')

# 1. Payload present: the anchor is the payload's installed binary.
mkdeploy "$WORK/t1" "$BODY_INSTALLED"
OUT=$(bash "$HELPER" "$WORK/t1" 'ci-push run 47092157314 tarball-linux-arm64' 2>&1)
expect 'payload only => payload md5' 'anchor md5' "$(field "$OUT" ANCHOR_MD5)" "$MD5_INSTALLED"
expect 'payload only => source label' 'source label' "$(field "$OUT" ANCHOR_SRC)" \
    'ci-push run 47092157314 tarball-linux-arm64'

# 2. THE REGRESSION. Both artifacts live (the real CI shape): the anchor must
#    stay on the deploy payload. Anchoring on build.zip is exactly the bug that
#    turned every official beta deploy into state=DRIFT.
mkdeploy "$WORK/t2" "$BODY_INSTALLED"
mkbuild "$WORK/t2" "$BODY_PRESTRIP"
OUT=$(bash "$HELPER" "$WORK/t2" 'ci-push run 47092157314 tarball-linux-arm64' 2>&1)
expect 'payload + pre-strip build => payload md5 (never the pre-strip build)' \
    'anchor md5' "$(field "$OUT" ANCHOR_MD5)" "$MD5_INSTALLED"
if [ "$(field "$OUT" ANCHOR_MD5)" = "$MD5_PRESTRIP" ]; then
    printf 'FAIL pre-strip build leaked into the anchor — the false-DRIFT bug is back\n'
    fail=$((fail + 1))
else
    printf 'PASS pre-strip build is never the anchor\n'
    pass=$((pass + 1))
fi

# 3. Only the pre-strip build is live (payload expired): no anchor, and the
#    reason must say why hashing it would be wrong.
mkbuild "$WORK/t3" "$BODY_PRESTRIP"
OUT=$(bash "$HELPER" "$WORK/t3" 2>&1)
expect 'pre-strip build only => no anchor' 'anchor md5' "$(field "$OUT" ANCHOR_MD5)" ''
expect 'pre-strip build only => src=none' 'source' "$(field "$OUT" ANCHOR_SRC)" 'none'
contains 'pre-strip build only => reason names the strip' "$(field "$OUT" ANCHOR_WHY)" 'Strip deploy binary'

# 4. Nothing live for the run.
mkdir -p "$WORK/t4"
OUT=$(bash "$HELPER" "$WORK/t4" 2>&1)
expect 'no artifacts => no anchor' 'anchor md5' "$(field "$OUT" ANCHOR_MD5)" ''
contains 'no artifacts => reason names the payload artifact' "$(field "$OUT" ANCHOR_WHY)" 'tarball-linux-arm64'

# 5. A truncated/corrupt artifact download must not become an md5.
mkdir -p "$WORK/t5"
printf 'not a zip' > "$WORK/t5/deploy.zip"
OUT=$(bash "$HELPER" "$WORK/t5" 2>&1)
expect 'corrupt payload zip => no anchor' 'anchor md5' "$(field "$OUT" ANCHOR_MD5)" ''
contains 'corrupt payload zip => reason says unreadable' "$(field "$OUT" ANCHOR_WHY)" 'unreadable'

# 6. A tarball that does not carry ./usr/local/bin/240mp is not a payload.
mkdir -p "$WORK/t6/stage/usr/local/share" "$WORK/t6/art"
printf 'x' > "$WORK/t6/stage/usr/local/share/README"
tar -czf "$WORK/t6/art/240-MP-beta-linux-arm64-deadbeef.tar.gz" -C "$WORK/t6/stage" .
mkzip "$WORK/t6/deploy.zip" "$WORK/t6/art/240-MP-beta-linux-arm64-deadbeef.tar.gz"
OUT=$(bash "$HELPER" "$WORK/t6" 2>&1)
expect 'payload without the binary => no anchor' 'anchor md5' "$(field "$OUT" ANCHOR_MD5)" ''
contains 'payload without the binary => reason names the member' \
    "$(field "$OUT" ANCHOR_WHY)" './usr/local/bin/240mp'

# 7. The RC lane: a sha whose only artifact is pi-rc-tarball-<sha12> (no CI
#    build.zip at all) must still anchor on the binary inside the tarball, and
#    the source label round-trips verbatim (rc labels contain a space+sha12).
mkdeploy "$WORK/t7" "$BODY_INSTALLED"
OUT=$(bash "$HELPER" "$WORK/t7" 'rc-tarball pi-rc-tarball-00080e964f15' 2>&1)
expect 'rc tarball only => payload md5' 'anchor md5' "$(field "$OUT" ANCHOR_MD5)" "$MD5_INSTALLED"
expect 'rc label round-trips' 'source label' "$(field "$OUT" ANCHOR_SRC)" \
    'rc-tarball pi-rc-tarball-00080e964f15'

# 8. No artifact dir is a usage error, not a bogus empty anchor.
bash "$HELPER" >/dev/null 2>&1
expect 'missing dir => exit 2' 'exit code' "$?" '2'

printf 'TOTAL: pass=%d fail=%d\n' "$pass" "$fail"
[ "$fail" -eq 0 ]
