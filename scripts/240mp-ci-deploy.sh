#!/usr/bin/env bash
# ──────────────────────────────────────────────────────────────────────────────
# 240mp-ci-deploy — the deploy dance, run AS ROOT on the Pi by the CI user.
#
# Installed at /usr/local/bin/240mp-ci-deploy; sudoers grants ghdeploy
# exactly this one command (see /etc/sudoers.d/240mp-ci). The GitHub runner
# calls: sudo /usr/local/bin/240mp-ci-deploy /tmp/<tarball>.tar.gz
#
# v3 — crash-safe, atomic, self-reverting. The contract it keeps:
#
#   1. A tarball is extracted and verified in .new; the live tree is not
#      written to. A tarball that fails validation aborts before the service
#      is stopped.
#   2. The swap is a directory rename. The previous tree survives at
#      <install>.prev, so a revert is another rename.
#   3. A deploy window (/tmp/240mp-deploy-window) tells 240mp-stop that an app
#      exit during the next 15 minutes is a deploy, not a shutdown. Without it
#      a build that starts and then crashes powers the Pi off, and no automatic
#      rollback can reach a device that is dark and off-network.
#   4. A build that does not stay up for HEALTH_SECS (no restart, MainPID
#      stable) is reverted on the Pi, by the Pi. The runner may be gone.
#   5. The Pi writes the deploy record (.240mp-last-deployed-rev,
#      .240mp-deployed-md5, .240mp-deployed-prev): the installer is the only
#      component that knows what actually got installed.
#
# Exit codes: 0 deployed and healthy, 2 reverted (device healthy on the previous
# build), anything else = aborted with the live tree untouched.
#
# INSTALL_DIR / OWNER / HEALTH_SECS / WINDOW_SECS / UNIT are env-overridable for
# the lab mock harness. SKIP_ARCH_CHECK is honored only when INSTALL_DIR is not
# the Pi path, so it cannot weaken a real deploy.
# ──────────────────────────────────────────────────────────────────────────────
set -euo pipefail

INSTALL_DIR="${INSTALL_DIR:-/opt/240mp}"
# Default to whoever owns the installed tree: under sudo, id -un is root, and
# chowning the app tree to root breaks the service user.
OWNER="${OWNER:-$(stat -c %U "${INSTALL_DIR:-/opt/240mp}" 2>/dev/null || echo ian)}"
HEALTH_SECS="${HEALTH_SECS:-45}"
WINDOW_SECS="${WINDOW_SECS:-900}"
UNIT="${UNIT:-240mp.service}"
DEPLOY_WINDOW="${DEPLOY_WINDOW:-/tmp/240mp-deploy-window}"
STATE_LOG="${STATE_LOG:-/tmp/240mp_state.log}"
# The deploy records belong to the service owner, not to root's HOME.
RECORD_DIR="${RECORD_DIR:-$(getent passwd "$OWNER" 2>/dev/null | cut -d: -f6)}"
RECORD_DIR="${RECORD_DIR:-$HOME}"
mkdir -p "$RECORD_DIR" 2>/dev/null || true
TARBALL="${1:?Usage: 240mp-ci-deploy <tarball-path-on-pi>}"

say() { printf '[240mp-ci-deploy] %s\n' "$*"; }
die() { say "ERROR: $*"; exit 1; }

PREV_DIR="${INSTALL_DIR}.prev"
FAILED_DIR="${INSTALL_DIR}.failed"

[ -f "$TARBALL" ] || die "no tarball at $TARBALL"
mkdir -p "$INSTALL_DIR"

# ── 1. Validate before touching anything ─────────────────────────────────────
if [ "${SKIP_ARCH_CHECK:-0}" = "1" ] && [ "$INSTALL_DIR" != "/opt/240mp" ]; then
    say "arch guard skipped (lab harness, INSTALL_DIR=$INSTALL_DIR)"
else
    ARCH=$(tar -xzf "$TARBALL" -O ./usr/local/bin/240mp 2>/dev/null | file - | grep -o 'ARM aarch64' || true)
    [ "$ARCH" = "ARM aarch64" ] || die "tarball binary is not ARM aarch64 — refusing to deploy."
fi

NEW_MD5=$(tar -xzf "$TARBALL" -O ./usr/local/bin/240mp 2>/dev/null | md5sum | awk '{print $1}')
[ -n "$NEW_MD5" ] || die "tarball has no ./usr/local/bin/240mp"
OLD_MD5=$(md5sum "$INSTALL_DIR/bin/240mp" 2>/dev/null | awk '{print $1}' || true)
OLD_REV=$(cat "$RECORD_DIR/.240mp-last-deployed-rev" 2>/dev/null || echo none)

# ── 2. Stage into .new ───────────────────────────────────────────────────────
STAGE="$INSTALL_DIR.new"
rm -rf "$STAGE"
mkdir -p "$STAGE"
if ! tar -xzf "$TARBALL" --strip-components=3 -C "$STAGE"; then
    rm -rf "$STAGE"
    die "extract failed — live tree untouched"
fi
[ -x "$STAGE/bin/240mp" ] || { rm -rf "$STAGE"; die "staged tree has no executable bin/240mp"; }
STAGED_MD5=$(md5sum "$STAGE/bin/240mp" | awk '{print $1}')
[ "$STAGED_MD5" = "$NEW_MD5" ] || { rm -rf "$STAGE"; die "staged binary md5 $STAGED_MD5 != tarball $NEW_MD5"; }
if [ -d "$STAGE/share/240mp" ] && [ -z "$(ls -A "$STAGE/share/240mp" 2>/dev/null)" ]; then
    rm -rf "$STAGE"
    die "staged share/240mp is empty — refusing to install an assets-less tree"
fi
chown -R "${OWNER}:" "$STAGE" 2>/dev/null || true

# ── 3. Deploy window ─────────────────────────────────────────────────────────
date +%s > "$DEPLOY_WINDOW"
say "deploy window opened (${WINDOW_SECS}s) — app exits will not power off the Pi"

# ── 4. Swap by rename ────────────────────────────────────────────────────────
systemctl stop "$UNIT" 2>/dev/null || true
STAT_BEFORE=$(stat -c %s "$STATE_LOG" 2>/dev/null || echo 0)

rm -rf "$PREV_DIR"
if [ -d "$INSTALL_DIR" ]; then
    mv "$INSTALL_DIR" "$PREV_DIR" || die "could not move the live tree aside — live tree untouched"
fi
mkdir -p "$INSTALL_DIR"
mv "$STAGE"/* "$INSTALL_DIR"/ || die "could not move the staged tree into place (previous build is at $PREV_DIR)"
rmdir "$STAGE" 2>/dev/null || true
chown -R "${OWNER}:" "$INSTALL_DIR" 2>/dev/null || true

INSTALLED_MD5=$(md5sum "$INSTALL_DIR/bin/240mp" 2>/dev/null | awk '{print $1}' || echo none)
[ "$INSTALLED_MD5" = "$NEW_MD5" ] || say "WARNING: installed md5 $INSTALLED_MD5 != expected $NEW_MD5"

# ── 5. Start, and watch it stay up ───────────────────────────────────────────
systemctl start "$UNIT" 2>/dev/null || true
PID1=$(systemctl show -p MainPID --value "$UNIT" 2>/dev/null || echo 0)
say "started; health window ${HEALTH_SECS}s (MainPID=${PID1:-0})"
sleep "$HEALTH_SECS"
ACTIVE=$(systemctl is-active "$UNIT" 2>/dev/null || echo unknown)
SUB=$(systemctl show -p SubState --value "$UNIT" 2>/dev/null || echo unknown)
PID2=$(systemctl show -p MainPID --value "$UNIT" 2>/dev/null || echo 0)
STAT_AFTER=$(stat -c %s "$STATE_LOG" 2>/dev/null || echo 0)

HEALTHY=1
[ "$ACTIVE" = "active" ] || HEALTHY=0
[ "$SUB" = "running" ] || HEALTHY=0
case "${PID2:-0}" in ''|0|*[!0-9]*) HEALTHY=0 ;; esac
[ "${PID1:-0}" = "${PID2:-0}" ] || HEALTHY=0   # a restart means it died at least once

# ── 6. Revert on the Pi ──────────────────────────────────────────────────────
if [ "$HEALTHY" = "0" ]; then
    say "HEALTH FAILED (active=$ACTIVE sub=$SUB pid=${PID1:-?}->${PID2:-?}) — reverting"
    systemctl stop "$UNIT" 2>/dev/null || true
    rm -rf "$FAILED_DIR"
    mv "$INSTALL_DIR" "$FAILED_DIR" 2>/dev/null || true
    if [ -d "$PREV_DIR" ]; then
        mv "$PREV_DIR" "$INSTALL_DIR" 2>/dev/null || true
    fi
    systemctl start "$UNIT" 2>/dev/null || true
    sleep 5
    say "reverted; unit is $(systemctl is-active "$UNIT" 2>/dev/null || echo unknown) on md5 ${OLD_MD5:-none}"
    exit 2
fi

# ── 7. Record what is installed ──────────────────────────────────────────────
# The runner drops the intended sha here: sudo strips the environment, and a
# record that names the previous build while a new one is installed is worse
# than no record at all.
REV="${REV_SHA:-$(cat /tmp/240mp-deploy-sha 2>/dev/null || echo "$OLD_REV")}"
rm -f /tmp/240mp-deploy-sha 2>/dev/null || true
printf '%s\n' "$REV" > "$RECORD_DIR/.240mp-last-deployed-rev" 2>/dev/null || true
printf '%s\n' "$NEW_MD5" > "$RECORD_DIR/.240mp-deployed-md5" 2>/dev/null || true
printf '%s %s\n' "${OLD_REV:-none}" "${OLD_MD5:-none}" > "$RECORD_DIR/.240mp-deployed-prev" 2>/dev/null || true
chown "${OWNER}:" "$RECORD_DIR"/.240mp-* 2>/dev/null || true

rm -f "$TARBALL"
say "DEPLOYED+HEALTHY md5=$NEW_MD5 prev=${OLD_MD5:-none} state_log=${STAT_BEFORE}->${STAT_AFTER}"
exit 0
