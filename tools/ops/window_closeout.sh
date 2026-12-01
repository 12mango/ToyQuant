#!/usr/bin/env bash
# One live window's close-out: the ledger row, the order record, the end-of-window reconciliation and the seat
# inventory, fetched through the dispatcher and then read by `closeout_check.py` -- one command instead of the four
# ops actions a close-out used to be.
#
# The four reads are the ones A1's bar names: the ledger row (submissions, cancels, fees, net), the record's per-order
# answers (fills by role, the post-only split, the fee sum), the journal's `[RECON] at=end` against the venue, and the
# seat inventory after the close. The check is the decomposition: fees equal on both sides, fills add up,
# cancels add up, net = gross - fees, and the window's own label (seat 1 is 12:30-15:30 UTC).
#
# The artifact directory is under the out root and is generated output: it is what the next session reads, never a
# committed copy of the host's state.
#
#   tools/ops/window_closeout.sh --seat 1 --date 2026-12-01
#   tools/ops/window_closeout.sh --seat nes --date 2026-12-02 --out /tmp/tq/closeout
set -u
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
cd "$ROOT" || exit 1

SEAT=1
DATE=$(date -u '+%Y-%m-%d')
START=12:30
END=15:30
OUT=""
while [ $# -gt 0 ]; do
    case "$1" in
        --seat) SEAT=${2:-}; shift 2 ;;
        --date) DATE=${2:-}; shift 2 ;;
        --start) START=${2:-}; shift 2 ;;
        --end) END=${2:-}; shift 2 ;;
        --out) OUT=${2:-}; shift 2 ;;
        -h|--help) sed -n '2,20p' "$0"; exit 0 ;;
        *) echo "window_closeout: unknown argument $1" >&2; exit 2 ;;
    esac
done
. tools/lib/roots.sh
OUT=${OUT:-$TQ_OUT_DIR/runtime/closeout-$SEAT-$DATE}
mkdir -p "$OUT" || exit 1
LOG="$OUT/closeout.log"
exec >> "$LOG" 2>&1

echo "=== $(date -Is) window_closeout seat=$SEAT date=$DATE window=${START}-${END}Z out=$OUT"

# The dispatcher refuses a dirty tree, and its refusal arrives as a failed dispatch with the reason in a log. Name it
# here, where the close-out is starting, so a background run's log says why and stops.
if [ -n "$(git status --porcelain)" ]; then
    echo "FAIL: the working tree is dirty; a dispatch of this tree would be a deploy of something the gate has not seen"
    git status --porcelain | sed 's/^/  /'
    exit 1
fi

fetch() {  # fetch <name> <command...>
    local name=$1
    shift
    echo "--- $name"
    if ! "$@"; then
        echo "FAIL: the $name fetch failed; nothing below it was read"
        exit 1
    fi
}

# Seat 1 is the plain unit pair: its series is the shared `window_ledger.csv` and its record the shared
# `live_orders.csv`. A named seat is `@name`, with its own `window_ledger-<seat>.csv` and `live-<seat>_orders.csv`.
seat_args=()
case "$SEAT" in ""|1|01) ;; *) seat_args=(--seat "$SEAT") ;; esac

fetch "ledger" bash tools/ops/dispatch_deploy.sh window ${seat_args[@]+"${seat_args[@]}"} "$OUT/window_ledger.csv"
# The record runs to the session's own end, not the window's nominal one: the stop's final cancels and the fill it
# races land after 15:30:00 and the ledger counts them (measured 2026-11-30: a 15:30:00 bound lost one submission,
# one taker fill and 0.011275 of fees, and the decomposition refused). Only the start is bounded.
fetch "record" bash tools/ops/dispatch_deploy.sh record ${seat_args[@]+"${seat_args[@]}"} \
    "${DATE}T${START}:00Z" "" "$OUT/record.csv"
fetch "seat inventory" bash -c '
    set -e
    bash tools/ops/dispatch_deploy.sh run --ops seats
    bash tools/ops/dispatch_deploy.sh wait ops.yml
    TAIL_LINES=200 bash tools/ops/dispatch_deploy.sh logs ops.yml > "$1"
' _ "$OUT/seats.log"

# The journal is read last: its log download can answer `BlobNotFound` for a minute after the run completes, and a
# retry is cheaper than a close-out that reports its reconciliation as unknown for a race.
echo "--- journal"
# Two thousand lines, because the session's `[RECON] at=end` lines are behind the stop's steps and, on a host that
# has restarted the relay since, behind its startup lines too.
# The journal is the seat's own units: seat 1 is the plain pair, a named seat is `@name`, so the same seat argument
# the ledger and record fetches carry is carried here too -- otherwise a NES close-out reads the UP session's lines.
bash tools/ops/dispatch_deploy.sh run --ops tail-logs --lines 2000 ${seat_args[@]+"${seat_args[@]}"} || {
    echo "FAIL: the tail-logs dispatch failed"; exit 1; }
bash tools/ops/dispatch_deploy.sh wait ops.yml || { echo "FAIL: the tail-logs run did not finish"; exit 1; }
for attempt in 1 2 3 4 5; do
    TAIL_LINES=2000 bash tools/ops/dispatch_deploy.sh logs ops.yml > "$OUT/journal.log" 2>/dev/null || true
    # The equity line specifically: the seats table a previous dispatch prints also says `[RECON] at=end`, so the old
    # check accepted the wrong run's log (measured 2026-12-01 15:45Z). The equity line exists only in the engine's own
    # close, and the sleep is why the fetch is retried rather than trusted.
    if grep -q '\[RECON\] at=end venue_equity_usd=' "$OUT/journal.log"; then break; fi
    echo "  the log is not readable yet (attempt $attempt); waiting 20s"
    sleep 20
done
grep -q '\[RECON\] at=end' "$OUT/journal.log" || {
    echo "FAIL: no [RECON] at=end in the journal extract -- the reconciliation cannot be read"; exit 1; }

echo "--- check"
python3 tools/ops/closeout_check.py --ledger "$OUT/window_ledger.csv" --record "$OUT/record.csv" \
    --date "$DATE" --start "$START" --end "$END" --journal "$OUT/journal.log" | tee "$OUT/check.txt"
status=${PIPESTATUS[0]}
# A carried residual or a missing end-of-window recon locks the seat on the host: the next window does not start
# itself. The other failing clauses are reported (and mailed by the unit's OnFailure); they are not a dirty venue.
if grep -q '\[CLOSEOUT\] LOCK' "$OUT/check.txt"; then
    reason=$(grep '\[CLOSEOUT\] LOCK' "$OUT/check.txt" | tail -1 | sed 's/.*\[CLOSEOUT\] LOCK //')
    echo "--- lock: $reason"
    if bash tools/ops/dispatch_deploy.sh run --ops lock --seat "$SEAT" --value "$reason" \
        && bash tools/ops/dispatch_deploy.sh wait ops.yml; then
        echo "=== locked seat=$SEAT: the next window will skip until it is unlocked"
    else
        echo "FAIL: the lock dispatch failed; the seat is NOT locked" >&2
    fi
fi
echo "=== $(date -Is) closeout exit=$status artifacts=$OUT"
exit "$status"
