#!/usr/bin/env bash
# Contract rot check: the operating contract must stay checkable.
#
# Two failure modes it exists for, both of which happened for real:
#   1. the contract named entry points that no longer exist (pi-rc.yml,
#      mode=restore, a promotion ritual) and readers chased ghosts;
#   2. the contract described a mechanism that was never built, so "policy"
#      and "wish" read the same.
#
# It checks:
#   - no retired entry point is mentioned;
#   - every repo-relative path named in backticks exists.
#
# Usage: scripts/check-contract.sh [path-to-contract]
set -uo pipefail

CONTRACT="${1:-.hermes.md}"
[ -f "$CONTRACT" ] || { echo "FAIL: no contract at $CONTRACT"; exit 1; }

FAIL=0

# ── retired entry points ─────────────────────────────────────────────────────
RETIRED=(
    'pi-rc\.yml'
    'sync-hermes'
    'mode=restore'
    'burst/'
    'scripts/240mp'
    'trigger\.py'
    '240mp_key\.in'
)
for pat in "${RETIRED[@]}"; do
    if matches=$(grep -nE "$pat" "$CONTRACT" 2>/dev/null); then
        printf 'RETIRED ENTRY POINT "%s" still named in %s:\n%s\n' "$pat" "$CONTRACT" "$matches"
        FAIL=1
    fi
done

# ── every relative path in backticks must exist ──────────────────────────────
SCAN=$(mktemp)
trap 'rm -f "$SCAN"' EXIT
grep -oE '`[A-Za-z0-9_./-]+\.(yml|sh|md|json)`' "$CONTRACT" 2>/dev/null \
    | tr -d '`' | sort -u > "$SCAN"

COUNT=0
while read -r path; do
    [ -n "$path" ] || continue
    COUNT=$((COUNT + 1))
    case "$path" in
        /*) continue ;;   # absolute paths live on the device, not in the repo
    esac
    if [ ! -e "$path" ]; then
        echo "MISSING PATH named in $CONTRACT: $path"
        FAIL=1
    fi
done < "$SCAN"

if [ "$FAIL" -ne 0 ]; then
    echo "FAIL: $CONTRACT is out of step with the repository"
    exit 1
fi
echo "PASS: $CONTRACT — no retired entry points, $COUNT named paths all exist"
