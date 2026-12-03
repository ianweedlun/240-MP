#!/usr/bin/env bash
# Two-sided regression for pi-probe.yml's FACT 1 identity decision (card t_94a6d193).
#
# Pulls the two shipped steps straight out of .github/workflows/pi-probe.yml —
# "Resolve builds and deployed identity" and "Verdict and summary" — and runs them
# against a real probe capture plus a stub `curl` that replays the GitHub artifact
# API. Nothing is reimplemented here, so the gate goes red if the workflow (or
# scripts/pi-probe-anchor.sh) drifts away from it.
#
# Why: the probe used to hash ci.yml's PRE-STRIP `240mp-linux-arm64` artifact
# against the stripped installed binary, so a correct beta deploy read
# state=DRIFT (run 47095653332: installed d6b32592… vs artifact 63bd788b…, both
# from CI run 47092157314) and the scheduled canary always exited 1.
#
# Asserts:
#   1. known-good deploy          -> CANARY: state=OK, no CANARY-DRIFT, exit 0
#   2. installed binary differs   -> state=DRIFT binary_md5_mismatch, exit 1
#   3. payload artifact missing   -> state=OK + identity SKIPPED (never DRIFT)
#
# Plain bash + python3 (ZIP writing and the curl stub). No network, no Qt.
# Registered as CTest test "pi-probe-verdict".
set -u -o pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/.." && pwd)"
WF="$ROOT/.github/workflows/pi-probe.yml"
HELPER="$HERE/pi-probe-anchor.sh"
FACTS_FIXTURE="$HERE/pi-probe-fixtures/facts-00080e9-beta.txt"
pass=0
fail=0

WORK=$(mktemp -d "${TMPDIR:-/tmp}/pi-verdict-test.XXXXXX") || exit 1
trap 'rm -rf "$WORK"' EXIT

for f in "$WF" "$HELPER" "$FACTS_FIXTURE"; do
    [ -e "$f" ] || { echo "MISSING: $f"; exit 1; }
done

# ── step extraction: the shipped YAML is the system under test ────────────────
extract_step() { # <step-name-prefix> <out-file>
    local want="      - name: $1" out=$2
    awk -v want="$want" '
        index($0, want) == 1 { instep = 1; next }
        instep && /^      - name: / { instep = 0 }
        instep { print }
    ' "$WF" | awk '
        /^        run: \|/ { inrun = 1; next }
        inrun && /^        [^ ]/ { inrun = 0 }
        inrun { sub(/^          /, ""); print }
    ' > "$out"
    [ -s "$out" ] || { echo "FAIL could not extract step '$1' from $WF"; exit 1; }
    bash -n "$out" || { echo "FAIL extracted step '$1' is not valid bash"; exit 1; }
}

extract_step 'Resolve builds and deployed identity' "$WORK/identity.sh"
extract_step 'Verdict and summary' "$WORK/verdict.sh"

# Point the copies at scratch paths (the shipped steps hardcode /tmp) and pin the
# event to `schedule` — the lane that fails closed on DRIFT, i.e. the Monday canary.
# Rewrite through a temp file, not `sed -i`: BSD sed treats the suffix as the next
# argument, so `sed -i -e 's/x/y/'` eats the -e and dies on macOS runners.
for f in "$WORK/identity.sh" "$WORK/verdict.sh"; do
    sed -e "s#/tmp/pi_audio_facts.txt#$WORK/facts.txt#g" \
        -e "s#/tmp/expected_sha.txt#$WORK/expected_sha.txt#g" \
        -e 's/\${{ github\.event_name }}/schedule/g' \
        -e 's/\${{ inputs\.force_schedule }}/true/g' \
        "$f" > "$f.new" || { echo "FAIL could not rewrite $f"; exit 1; }
    mv "$f.new" "$f"
    bash -n "$f" || { echo "FAIL rewritten $f is not valid bash"; exit 1; }
done

# ── stub curl: replays the artifact API, serves the fixture ZIPs ──────────────
mkdir -p "$WORK/stub"
cat > "$WORK/stub/curl" <<'STUBCURL'
#!/usr/bin/env python3
import json, os, sys
args = sys.argv[1:]
url, out, i = None, None, 0
while i < len(args):
    if args[i] == '-o':
        i += 1
        out = args[i]
    elif args[i].startswith('http'):
        url = args[i]
    i += 1
if url is None:
    sys.exit('stub curl: no URL')
RUN = 47092157314

def emit(o):
    sys.stdout.write(json.dumps(o))
    sys.exit(0)

if '/actions/runs?head_sha=' in url:
    emit({'total_count': 1, 'workflow_runs': [{'id': RUN, 'name': 'CI', 'event': 'push'}]})
if '/actions/runs/%d/artifacts' % RUN in url:
    arts = [{'name': '240mp-linux-arm64', 'expired': False,
             'archive_download_url': 'https://stub.local/art/binary'}]
    if os.environ.get('STUB_NO_TARBALL') != '1':
        arts.insert(0, {'name': 'tarball-linux-arm64', 'expired': False,
                        'archive_download_url': 'https://stub.local/art/tarball'})
    emit({'total_count': len(arts), 'artifacts': arts})
if '/actions/artifacts?name=' in url:
    emit({'total_count': 0, 'artifacts': []})
if url.startswith('https://stub.local/art/'):
    name = 'tarball.zip' if url.endswith('tarball') else 'binary.zip'
    data = open(os.path.join(os.environ['STUB_FIXTURES'], name), 'rb').read()
    if out:
        open(out, 'wb').write(data)
    else:
        sys.stdout.buffer.write(data)
    sys.exit(0)
sys.exit('stub curl: unhandled URL %s' % url)
STUBCURL
chmod +x "$WORK/stub/curl"

# ── artifact fixtures: the shape upload-artifact produces ─────────────────────
mkzip() { python3 - "$@" <<'PY'
import sys, zipfile
with zipfile.ZipFile(sys.argv[1], 'w', zipfile.ZIP_STORED) as z:
    for p in sys.argv[2:]:
        z.write(p, p.rsplit('/', 1)[-1])
PY
}
PAYLOAD_BODY='synthetic-240mp-payload-what-the-deploy-installs'
mkdir -p "$WORK/fix/art" "$WORK/fix/stage/usr/local/bin" "$WORK/fix/pres"
printf '%s' "$PAYLOAD_BODY" > "$WORK/fix/stage/usr/local/bin/240mp"
tar -czf "$WORK/fix/art/deploy.tar.gz" -C "$WORK/fix/stage" .
mkzip "$WORK/fix/tarball.zip" "$WORK/fix/art/deploy.tar.gz"
# Artifact ZIPs carry the member as `240mp` (build/240mp), not a renamed copy —
# the pre-fix probe did `unzip` then `md5sum /tmp/ci/240mp`.
PRESTRIP_BODY='synthetic-unstripped-build-240mp-before-strip'
printf '%s' "$PRESTRIP_BODY" > "$WORK/fix/pres/240mp"
mkzip "$WORK/fix/binary.zip" "$WORK/fix/pres/240mp"
PAYLOAD_MD5=$(printf '%s' "$PAYLOAD_BODY" | md5sum | awk '{print $1}')
PRESTRIP_MD5=$(printf '%s' "$PRESTRIP_BODY" | md5sum | awk '{print $1}')

run_case() { # <name> <installed-md5> [STUB_NO_TARBALL]
    local name=$1 installed=$2
    sed -e "s/^C_BINARY_MD5=.*/C_BINARY_MD5=$installed/" \
        -e "s#^[0-9a-f]\{32\}  /opt/240mp/bin/240mp#$installed  /opt/240mp/bin/240mp#" \
        "$FACTS_FIXTURE" > "$WORK/facts.txt"
    rm -f "$WORK/expected_sha.txt" "$WORK/summary.md" "$WORK/env.txt" "$WORK/env.txt.parsed"
    echo '00080e964f1565ac2625b0b25a7a199a3c66d406' > "$WORK/expected_sha.txt"

    # The shipped step calls `bash scripts/pi-probe-anchor.sh`, exactly as it does on
    # a runner, so the cwd must be the repo root (CTest runs tests in the build dir).
    ( cd "$ROOT" && PATH="$WORK/stub:$PATH" STUB_FIXTURES="$WORK/fix" \
      GH_TOKEN=stub EXPECTED_SHA_INPUT=00080e964f1565ac2625b0b25a7a199a3c66d406 \
      DISPATCH_SHA=00080e964f1565ac2625b0b25a7a199a3c66d406 \
      GITHUB_ENV="$WORK/env.txt" bash "$WORK/identity.sh" ) > "$WORK/identity.out" 2>&1
    : > "$WORK/env.txt.parsed"
    local k v
    for k in ARTIFACT_MD5 ARTIFACT_SRC PREV_MD5 PREV_SRC PREV_REV; do
        v=$(sed -n "s/^$k=//p" "$WORK/env.txt" | head -1)
        printf '%s=%q\n' "$k" "$v" >> "$WORK/env.txt.parsed"
    done

    (
        set -a
        . "$WORK/env.txt.parsed"
        set +a
        export ARTIFACT_WHY='' PREV_WHY='' EXPECTED_SHA_SRC=input EXPECTED_CI_RUN=47092157314
        export RC_REV_ART_MD5='' RC_ART_WHY=''
        export GITHUB_STEP_SUMMARY="$WORK/summary.md"
        PATH="$WORK/stub:$PATH" bash "$WORK/verdict.sh"
    ) > "$WORK/verdict.out" 2>&1
    echo "$?" > "$WORK/verdict.rc"
    echo "  [$name] $(sed -n 's/^CANARY: /CANARY: /p' "$WORK/verdict.out" | head -1)"
}

expect_contains() { # <case> <name> <needle> <file>
    if grep -qF -- "$3" "$4"; then
        printf 'PASS %s: %s\n' "$1" "$2"
        pass=$((pass + 1))
    else
        printf 'FAIL %s: %s\n  missing [%s] in:\n' "$1" "$2" "$3"
        sed 's/^/    /' "$4"
        fail=$((fail + 1))
    fi
}

expect_absent() { # <case> <name> <needle> <file>
    if grep -qF -- "$3" "$4"; then
        printf 'FAIL %s: %s (found [%s])\n' "$1" "$2" "$3"
        fail=$((fail + 1))
    else
        printf 'PASS %s: %s\n' "$1" "$2"
        pass=$((pass + 1))
    fi
}

# 1. Known-good: the installed binary IS the deploy payload.
echo '# case 1: known-good deploy'
run_case known-good "$PAYLOAD_MD5"
expect_contains 'known-good' 'installed == payload => state=OK' \
    'CANARY: state=OK' "$WORK/verdict.out"
expect_absent 'known-good' 'no CANARY-DRIFT line' 'CANARY-DRIFT:' "$WORK/verdict.out"
expect_contains 'known-good' 'identity MATCH on the deploy payload' \
    'IDENTITY(self): MATCH' "$WORK/verdict.out"
expect_contains 'known-good' 'scheduled lane exits 0' '0' "$WORK/verdict.rc"

# 2. Real drift: /opt/240mp/bin/240mp holds ci.yml's PRE-STRIP build instead of
#    the deploy payload. Fixed code: DRIFT. Pre-fix code (which anchored on that
#    very build) called this a match — the bug, from the other side.
echo '# case 2: real drift (installed = the pre-strip build)'
run_case drift "$PRESTRIP_MD5"
expect_contains 'drift' 'installed != payload => state=DRIFT' \
    'CANARY: state=DRIFT' "$WORK/verdict.out"
expect_contains 'drift' 'drift reason is binary_md5_mismatch' \
    'CANARY-DRIFT: binary_md5_mismatch' "$WORK/verdict.out"
expect_contains 'drift' 'scheduled lane exits 1' '1' "$WORK/verdict.rc"

# 3. Payload artifact expired: no anchor is a SKIPPED fact, never a DRIFT.
echo '# case 3: payload artifact missing'
STUB_NO_TARBALL=1 run_case no-payload "$PAYLOAD_MD5"
expect_contains 'no-payload' 'missing payload => state=OK' \
    'CANARY: state=OK' "$WORK/verdict.out"
expect_contains 'no-payload' 'missing payload => identity SKIPPED' \
    'identity SKIPPED' "$WORK/verdict.out"
expect_absent 'no-payload' 'missing payload never reads as drift' \
    'CANARY-DRIFT:' "$WORK/verdict.out"

printf 'TOTAL: pass=%d fail=%d\n' "$pass" "$fail"
[ "$fail" -eq 0 ]
