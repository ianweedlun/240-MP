#!/usr/bin/env bash
# 240-MP migration baseline: the facts a migration is measured against.
#
# Prints repo and device state in a stable, diffable form. Run it twice and diff
# the output -- a baseline that cannot be reproduced is a claim, not a baseline.
#
#   ./scripts/migration-baseline.sh            # repo + device
#   PI_HOST=ian@host ./scripts/migration-baseline.sh
#   ./scripts/migration-baseline.sh --repo-only
#
# Device reads are read-only: md5, markers, unit state, state-log size, disk.
# Nothing on the Pi is written, stopped or restarted.
set -uo pipefail

PI_HOST="${PI_HOST:-ian@execubot.weedlun.me}"
PI_BIN="${PI_BIN:-/opt/240mp/bin/240mp}"
REPO_ONLY=0
[ "${1:-}" = "--repo-only" ] && REPO_ONLY=1

cd "$(git rev-parse --show-toplevel)" || exit 1

echo "=== repo ==="
echo "head: $(git rev-parse --abbrev-ref HEAD) $(git rev-parse --short HEAD)"
git fetch -q origin 2>/dev/null || echo "fetch: FAILED (using local refs)"
for pair in "origin/main...upstream/main" "origin/dev...origin/main" "origin/dev...origin/beta"; do
    right=${pair##*...}
    if git rev-parse --verify -q "$right" >/dev/null; then
        counts=$(git rev-list --left-right --count "$pair" 2>/dev/null)
        printf 'rev-list %s -> %s\n' "$pair" "${counts:-unavailable}"
    else
        printf 'rev-list %s -> %s missing\n' "$pair" "$right"
    fi
done
echo "branches: $(git for-each-ref --format='%(refname:short)' refs/remotes/origin/ | wc -l)"
echo "worktrees: $(git worktree list | wc -l)"
echo "tags:"
git tag --list | sed 's/^/  /' || true

if [ "$REPO_ONLY" = "1" ]; then
    exit 0
fi

echo "=== device ($PI_HOST) ==="
if ! ssh -o ConnectTimeout=10 -o BatchMode=yes "$PI_HOST" true 2>/dev/null; then
    echo "device: UNREACHABLE"
    exit 0
fi

ssh -o ConnectTimeout=10 -o BatchMode=yes "$PI_HOST" "
    echo \"binary_md5: \$(md5sum $PI_BIN 2>/dev/null | cut -d' ' -f1)\"
    echo \"rev_marker: \$(cat ~/.240mp-last-deployed-rev 2>/dev/null)\"
    echo \"rc_rev: \$(cat ~/.240mp-rc-deployed-rev 2>/dev/null || echo none)\"
    echo \"rc_pr: \$(cat ~/.240mp-rc-deployed-pr 2>/dev/null || echo none)\"
    echo \"rc_restore: \$(cat ~/.240mp-rc-restore-rev 2>/dev/null || echo none)\"
    echo \"service: \$(systemctl is-active 240mp.service 2>/dev/null)\"
    echo \"state_log_bytes: \$(stat -c %s /tmp/240mp_state.log 2>/dev/null || echo none)\"
    echo \"prev_tree: \$(ls -d /opt/240mp/.prev 2>/dev/null || echo none)\"
    echo \"disk_opt: \$(df -h /opt | tail -1 | awk '{print \$4\" free\"}')\"
    echo \"disk_tmp: \$(df -h /tmp | tail -1 | awk '{print \$4\" free\"}')\"
"
