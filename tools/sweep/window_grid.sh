#!/usr/bin/env bash
# The schedule line's first cut: the same frozen cell at four windows of the same UTC day.
#
# What it answers, and why it is a line rather than a flag sweep: every closure in `docs/RETROSPECTIVE.md` was measured
# inside 13:30-15:30 UTC, and that window is a *restriction written before measurement* -- the account is available in
# those two hours. A restriction nobody priced is a cost the owner cannot trade against, so this moves the window and
# nothing else and asks whether the capture is a property of the strategy or of the hour.
#
# The bar, registered before the first run (2026-11-29): a window replaces 13:30-15:30 only if, on twenty-eight days,
#   (1) its closed median beats the recorded window's by more than the same-window day-to-day spread -- the gap between
#       the median and the leave-one-out median, which `sweep_summary.py` prints beside it; and
#   (2) its fill median holds the cell's floor (40 or more) and its worst net day is -120 bps or better.
# Anything else closes the row with "the schedule costs nothing measurable", which is a result and not a null: it says the
# two hours are free, and that the remaining cost of the account's availability is not the clock.
#
#   bash tools/sweep/window_grid.sh                     # the seven-day screen, four windows
#   bash tools/sweep/window_grid.sh --days <28 days>     # the resolution the row is judged on
#
# Each window is one call to `up_ten_contract_cell.sh` with `--start`/`--end` moved, so the cell's flags -- the ten-contract
# clip, the hundred-contract cap, post-only, the settle arm, the forty-second suppression -- are defined once and the window
# is the only variable. A window that fails is named and the rest still run; the script exits with the first failure it saw.
set -u
FAILED=0
cd "$(dirname "$0")/../.." || exit 1

DAYS=2026-11-16,2026-11-17,2026-11-18,2026-11-19,2026-11-20,2026-11-21,2026-11-22
OUT=${OUT:-/tmp/tq/wingrid}
ARM=${ARM:-f1_control}
# Four two-hour slots: the recorded window, the two Asian sessions and the European one. Equal length on purpose -- a
# shorter window would compare resolutions rather than hours.
WINDOWS=${WINDOWS:-"13:30-15:30 00:30-02:30 07:30-09:30 20:30-22:30"}
while [ $# -gt 0 ]; do
  case "$1" in
    --days) DAYS=$2; shift 2 ;;
    --out) OUT=$2; shift 2 ;;
    --arm) ARM=$2; shift 2 ;;
    --windows) WINDOWS=$2; shift 2 ;;
    -h|--help) sed -n '2,24p' "$0"; exit 0 ;;
    *) echo "window_grid: unknown argument $1" >&2; exit 2 ;;
  esac
done
mkdir -p "$OUT"

for window in $WINDOWS; do
  start=${window%%-*}
  end=${window##*-}
  name="w${start//:/-}"
  # Flushed as it goes: a grid of four windows over twenty-eight days is a long enough run that a reader watches a file.
  echo "== $window start $(date -u +%H:%M:%SZ)"
  status=0
  bash tools/sweep/up_ten_contract_cell.sh --arm "$ARM" --days "$DAYS" --start "$start" --end "$end" \
      --out "$OUT/$name" || status=$?
  echo "== $window exit=$status csv=$OUT/$name/$ARM.csv"
  [ "$status" -eq 0 ] || FAILED=1
done

# The comparison in the units the bar is written in: one summary line per window, with the spread beside each median.
echo "== summary"
python3 tools/study/sweep_summary.py --read "$OUT"/*/"$ARM".csv || FAILED=1
exit "$FAILED"
