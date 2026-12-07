#!/usr/bin/env bash
# The manual unlock for one seat: archive every HALTED lock's reason, then remove the lock; clear the close-out dirty
# lock the same way. The reason is copied before the file is removed, because a kill whose reason was deleted is a kill
# with no record -- the S3 line's "the manual unlock archived".
#
# The HALTED lock (`<state>/halted-<seat>-<YYYYMMDD>.lock`) is read by the session at construction: while it stands the
# seat quotes nothing (the kill switch's latch; the daily STANDBY clears it in the live path, and this is the operator's
# way out when a human has verified the flatten and the close-out). The dirty lock (`<state>/locks/<seat>.dirty`) is the
# close-out gate's own skip marker. Both are cleared here so one action answers "unlock this seat".
#
#   sudo bash /opt/toyquant/deploy/unlock_seat.sh nes
#   TOYQUANT_STATE_DIR=/tmp/x bash deploy/unlock_seat.sh up
#   bash deploy/unlock_seat.sh --self-test
set -uo pipefail
STATE=${TOYQUANT_STATE_DIR:-/var/lib/toyquant}
STAMP=$(date -u +%Y%m%dT%H%M%SZ)
ARCHIVE="$STATE/halted-archive"

archive_and_remove() {  # archive_and_remove <file>: the reason kept beside the lock it came from, then the lock gone
    local file=$1
    mkdir -p "$ARCHIVE" || return 1
    local dest="$ARCHIVE/$(basename "$file").$STAMP.reason"
    cp "$file" "$dest" || return 1
    local reason
    reason=$(tr '\n' ' ' < "$file" | cut -c1-160)
    rm -f "$file" || return 1
    printf 'unlock_seat: archived %s reason=%s -> %s\n' "$(basename "$file")" "${reason:-<empty>}" "$dest"
}

unlock_seat() {
    local seat=$1 found=0 lock dirty
    for lock in "$STATE"/halted-"$seat"-*.lock; do
        [ -e "$lock" ] || continue
        archive_and_remove "$lock" || return 1
        found=1
    done
    dirty="$STATE/locks/$seat.dirty"
    if [ -e "$dirty" ]; then
        archive_and_remove "$dirty" || return 1
        found=1
    fi
    if [ "$found" -eq 0 ]; then
        echo "unlock_seat: seat $seat: no lock stood"
    fi
    return 0
}

self_test() {
    local tmp rc=0
    tmp=$(mktemp -d) || { echo "unlock_seat self-test: no temp dir" >&2; return 1; }
    mkdir -p "$tmp/locks" || return 1
    printf 'kill switch: loss_limit_usd=24.9 tripped at 2026-12-07T18:00:00Z\n' > "$tmp/halted-nes-20261208.lock"
    printf 'stale lock from a previous day\n' > "$tmp/halted-nes-20261207.lock"
    printf 'close-out dirty: reduce-only sweep incomplete\n' > "$tmp/locks/nes.dirty"
    TOYQUANT_STATE_DIR="$tmp" bash "$0" nes > "$tmp/out.log" 2>&1 || rc=1
    for f in "$tmp/halted-nes-20261208.lock" "$tmp/halted-nes-20261207.lock" "$tmp/locks/nes.dirty"; do
        [ -e "$f" ] && { echo "unlock_seat self-test: $f survived the unlock" >&2; rc=1; }
    done
    local n
    n=$(find "$tmp/halted-archive" -type f 2>/dev/null | wc -l)
    [ "$n" = 3 ] || { echo "unlock_seat self-test: $n archived reason(s), expected 3" >&2; rc=1; }
    grep -q 'loss_limit_usd=24.9' "$tmp"/halted-archive/*.reason 2>/dev/null ||
        { echo "unlock_seat self-test: the kill-switch reason was not archived" >&2; rc=1; }
    # A second run is the idempotent case: nothing stands, the action still succeeds and says so.
    TOYQUANT_STATE_DIR="$tmp" bash "$0" nes > "$tmp/second.log" 2>&1 || rc=1
    grep -q 'no lock stood' "$tmp/second.log" || { echo "unlock_seat self-test: the second run did not report an idle seat" >&2; rc=1; }
    # No seat is a local refusal, not a silent no-op.
    TOYQUANT_STATE_DIR="$tmp" bash "$0" > /dev/null 2>&1
    [ $? -eq 2 ] || { echo "unlock_seat self-test: a call without a seat was not refused" >&2; rc=1; }
    rm -rf "$tmp"
    [ "$rc" -eq 0 ] && echo "unlock_seat self-test OK (the reasons archived before the locks go, the dirty lock too, idempotent, a missing seat refused)"
    return "$rc"
}

if [ "${1:-}" = "--self-test" ]; then
    self_test
    exit $?
fi
if [ $# -ne 1 ] || [ -z "$1" ]; then
    echo "unlock_seat: name the seat (one name, or --self-test)" >&2
    exit 2
fi
unlock_seat "$1"
