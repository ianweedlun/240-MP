#!/usr/bin/env bash
# Two-sided gate for scripts/240mp-ci-deploy.sh.
#
# Runs the deploy wrapper against a mock systemctl and fake trees, so the
# revert path is proven without a Pi:
#   1. a build that dies is reverted on the Pi, and the device keeps the old one
#   2. a build that stays up swaps in, and the record is written
#   3. a corrupt tarball aborts BEFORE the service is stopped
#   4. the deploy window is opened, so a post-deploy crash cannot power off
#
# Usage: scripts/tests/240mp-ci-deploy-test.sh
set -uo pipefail

REPO=$(git rev-parse --show-toplevel)
WRAPPER="$REPO/scripts/240mp-ci-deploy.sh"
[ -x "$WRAPPER" ] || { echo "FAIL: wrapper not found at $WRAPPER"; exit 1; }

ROOT=$(mktemp -d "${TMPDIR:-/tmp}/240mp-deploy-test.XXXXXX")
trap 'rm -rf "$ROOT"' EXIT

PASS=0; FAIL=0
ok()   { PASS=$((PASS+1)); printf 'PASS  %s\n' "$1"; }
bad()  { FAIL=$((FAIL+1)); printf 'FAIL  %s\n' "$1"; }
check() { if [ "$2" = "$3" ]; then ok "$1"; else bad "$1 (expected '$3', got '$2')"; fi; }

# ── mock systemctl ───────────────────────────────────────────────────────────
mkdir -p "$ROOT/bin"
cat > "$ROOT/bin/systemctl" <<'FAKE'
#!/usr/bin/env bash
S="$FAKE_STATE"
cmd="${1:-}"; shift || true
case "$cmd" in
  stop)
    n=$(cat "$S/stops" 2>/dev/null || echo 0); echo $((n+1)) > "$S/stops"
    echo stopped > "$S/state"; echo 0 > "$S/pid" ;;
  start)
    mode=$(grep -o 'MODE=[a-z]*' "$INSTALL_DIR/bin/240mp" 2>/dev/null | head -1 | cut -d= -f2)
    if [ "$mode" = "crash" ]; then echo failed > "$S/state"; echo 0 > "$S/pid"
    else echo running > "$S/state"; echo 4242 > "$S/pid"; fi ;;
  is-active)
    if [ "$(cat "$S/state" 2>/dev/null)" = "running" ]; then echo active; exit 0; fi
    echo inactive; exit 3 ;;
  show)
    prop="$2"
    case "$prop" in
      MainPID) cat "$S/pid" 2>/dev/null || echo 0 ;;
      SubState) cat "$S/state" 2>/dev/null || echo unknown ;;
      *) echo unknown ;;
    esac ;;
  *) : ;;
esac
FAKE
chmod +x "$ROOT/bin/systemctl"

# ── fixtures ─────────────────────────────────────────────────────────────────
build_tarball() {  # $1=path $2=mode(ok|crash)
    local work="$ROOT/build.$2" out="$1"
    rm -rf "$work"; mkdir -p "$work/usr/local/bin" "$work/usr/local/share/240mp/qml"
    cat > "$work/usr/local/bin/240mp" <<EOF
#!/bin/sh
# MODE=$2
exit 0
EOF
    chmod +x "$work/usr/local/bin/240mp"
    echo 'Rectangle{}' > "$work/usr/local/share/240mp/qml/Main.qml"
    tar -czf "$out" -C "$work" .
}

fresh_env() {
    rm -rf "$ROOT/install" "$ROOT/install.prev" "$ROOT/install.failed" "$ROOT/state" "${ROOT:?}/home" "$ROOT/log"
    mkdir -p "$ROOT/install/bin" "$ROOT/install/share/240mp" "$ROOT/state" "$ROOT/home"
    printf '#!/bin/sh\n# MODE=ok\n# SEEDED-OLD-BUILD\nexit 0\n' > "$ROOT/install/bin/240mp"
    chmod +x "$ROOT/install/bin/240mp"
    echo 'Rectangle{}' > "$ROOT/install/share/240mp/placeholder.qml"
    : > "$ROOT/state/stops"; printf '0\n' > "$ROOT/state/stops"
    echo oldrev > "$ROOT/home/.240mp-last-deployed-rev"
    : > "$ROOT/log"
}

run_wrapper() {  # $1 = tarball
    PATH="$ROOT/bin:$PATH" \
    FAKE_STATE="$ROOT/state" \
    INSTALL_DIR="$ROOT/install" \
    HEALTH_SECS=1 WINDOW_SECS=5 \
    DEPLOY_WINDOW="$ROOT/deploy-window" \
    STATE_LOG="$ROOT/log" \
    HOME="$ROOT/home" RECORD_DIR="$ROOT/home" \
    SKIP_ARCH_CHECK=1 \
        bash "$WRAPPER" "$1" > "$ROOT/out.txt" 2>&1
    echo $?
}

md5_of() { md5sum "$1" 2>/dev/null | awk '{print $1}'; }

# ── case 1: good build deploys ───────────────────────────────────────────────
fresh_env
build_tarball "$ROOT/ok.tgz" ok
WANT=$(tar -xzf "$ROOT/ok.tgz" -O ./usr/local/bin/240mp | md5sum | awk '{print $1}')
OLD=$(md5_of "$ROOT/install/bin/240mp")
rc=$(run_wrapper "$ROOT/ok.tgz")
check "1a good build exits 0" "$rc" "0"
NEW=$(md5_of "$ROOT/install/bin/240mp")
check "1b live binary is the tarball binary" "$NEW" "$WANT"
check "1b2 the old tree really differed" "$([ "$NEW" != "$OLD" ] && echo yes)" "yes"
check "1c previous tree kept" "$([ -x "$ROOT/install.prev/bin/240mp" ] && echo yes)" "yes"
check "1d record md5 written" "$(cat "$ROOT/home/.240mp-deployed-md5" 2>/dev/null | head -1)" "$NEW"
check "1e previous rev recorded" "$(cat "$ROOT/home/.240mp-deployed-prev" 2>/dev/null | awk '{print $1}')" "oldrev"
check "1f deploy window opened" "$([ -f "$ROOT/deploy-window" ] && echo yes)" "yes"

# ── case 2: crashing build reverts ───────────────────────────────────────────
fresh_env
build_tarball "$ROOT/crash.tgz" crash
GOOD_MD5=$(md5_of "$ROOT/install/bin/240mp")
rc=$(run_wrapper "$ROOT/crash.tgz")
check "2a crash build exits 2" "$rc" "2"
AFTER_MD5=$(md5_of "$ROOT/install/bin/240mp")
check "2b live binary is still the old one" "$AFTER_MD5" "$GOOD_MD5"
check "2c bad tree kept for inspection" "$([ -x "$ROOT/install.failed/bin/240mp" ] && echo yes)" "yes"
check "2d no deploy record written on revert" "$([ -f "$ROOT/home/.240mp-deployed-md5" ] && echo present || echo absent)" "absent"
check "2e service was restarted after revert" "$([ "$(cat "$ROOT/state/stops")" -ge 2 ] && echo yes)" "yes"

# ── case 3: corrupt tarball aborts before stopping the service ───────────────
fresh_env
printf 'not a tarball' > "$ROOT/corrupt.tgz"
GOOD_MD5=$(md5_of "$ROOT/install/bin/240mp")
rc=$(run_wrapper "$ROOT/corrupt.tgz")
check "3a corrupt tarball exits non-zero" "$([ "$rc" != "0" ] && echo yes)" "yes"
check "3b live binary untouched" "$(md5_of "$ROOT/install/bin/240mp")" "$GOOD_MD5"
check "3c service never stopped" "$(cat "$ROOT/state/stops")" "0"

# ── case 4: staging failures leave the live tree alone ───────────────────────
fresh_env
mkdir -p "$ROOT/empty/usr/local"
tar -czf "$ROOT/nobin.tgz" -C "$ROOT/empty" .
GOOD_MD5=$(md5_of "$ROOT/install/bin/240mp")
rc=$(run_wrapper "$ROOT/nobin.tgz")
check "4a tarball without a binary exits non-zero" "$([ "$rc" != "0" ] && echo yes)" "yes"
check "4b live binary untouched" "$(md5_of "$ROOT/install/bin/240mp")" "$GOOD_MD5"
check "4c service never stopped" "$(cat "$ROOT/state/stops")" "0"

printf '\n%s passed, %s failed\n' "$PASS" "$FAIL"
[ "$FAIL" -eq 0 ]
