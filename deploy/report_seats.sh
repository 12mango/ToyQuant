#!/usr/bin/env bash
# The 15:35 report for **every seat**: seat 1's journal first, then one per line of `/etc/toyquant/seats`.
#
# Why a wrapper rather than a report timer per seat: the report is a property of the account's day, not of an instrument, so
# it keeps one clock and loops over the seats inside. N seats then cost N rows and N mails instead of N timers to keep in
# step with the window pair -- the thing that made "four windows times three seats" twelve units to maintain.
#
# Each seat's row is read from its own journal (`toyquant-live@<seat>`) and appended to its own file
# (`window_ledger-<seat>.csv`), which is `daily_report.py --seat`; seat 1 is the plain unit and the plain file, unchanged.
# A seat that fails to report is named and the rest still run, and the script exits with the first failure so a red report
# is a red unit -- the same rule the cell driver follows.
set -uo pipefail
here=$(dirname "$0")
status=0
python3="/usr/bin/python3"
ETC_DIR=${ETC_DIR:-/etc/toyquant}
SYSTEMCTL=${SYSTEMCTL:-systemctl}
# How long after a close a window is still "the window that just closed". The timer fires 5 minutes after each possible
# close and systemd adds up to a 300 s randomized delay, so a just-closed window is minutes old; a window older than
# this was reported by an earlier firing and is skipped, which is what keeps one seat's two windows and three timer
# firings from mailing the same window again.
# A unit the manager does not load has no journal to read, and a seat with no window-start timer never opens a session --
# in both cases the report reads an empty journal and mails an ALERT about a window that never existed. Measured
# 2026-12-03: a host whose seats file still listed a seat that no longer runs and a seat that is not scheduled mailed
# three times, one of them an empty `[ALERT]` under the same label as the day's real report. The schedule is the timer:
# no timer, no seat; no unit, no journal.
unit_loaded() { [ "$("$SYSTEMCTL" show -p LoadState --value "$1" 2>/dev/null)" != "not-found" ]; }
# The report process inherits the report unit's EnvironmentFile -- seat 1's `live.env` -- so without this the venue
# context (turnover/OI/funding) and the account's position line are fetched for the default instrument rather than the
# seat's: measured 2026-12-07, the NES mail's L4 line read 10767.59M, which is exactly BTC's 24-hour volume, on a seat
# whose own turnover was ~3.4M. The instrument is the seat's own env (RELAY_INSTRUMENT), and the yaml's engine symbol is
# the fallback for a seat whose env does not carry it.
seat_instrument() {
  local seat=$1 value
  if [ -n "$seat" ]; then
    value=$(sed -n 's/^RELAY_INSTRUMENT=//p' "$ETC_DIR/live-$seat.env" 2>/dev/null | tail -1)
    [ -n "$value" ] || value=$(sed -n 's/^[[:space:]]*symbol:[[:space:]]*//p' "$ETC_DIR/live-$seat.yaml" 2>/dev/null | head -1)
  else
    value=$(sed -n 's/^RELAY_INSTRUMENT=//p' "$ETC_DIR/live.env" 2>/dev/null | tail -1)
    [ -n "$value" ] || value=$(sed -n 's/^[[:space:]]*symbol:[[:space:]]*//p' "$ETC_DIR/live.yaml" 2>/dev/null | head -1)
  fi
  printf '%s' "$value"
}
if unit_loaded toyquant-live.service; then
  seat1=$(seat_instrument "")
  if [ -n "$seat1" ]; then
    env INST_ID= RELAY_INSTRUMENT="$seat1" "$python3" "$here/daily_report.py" "$@" || status=$?
  else
    "$python3" "$here/daily_report.py" "$@" || status=$?
  fi
else
  echo "report: seat 1's plain unit is not deployed; skipped (no journal to read)"
fi
if [ -f "$ETC_DIR/seats" ]; then
  for seat in $(sed -e 's/#.*//' -e 's/[[:space:]]//g' "$ETC_DIR/seats" | grep -v '^$'); do
    if ! unit_loaded "toyquant-window-start@${seat}.timer"; then
      echo "report: seat $seat has no window-start timer; skipped (not scheduled)"
      continue
    fi
    # A seat may trade hours other than seat 1's, and more than one window a day: the hours are the comma lists the
    # bootstrap turns into timer drop-ins. Measured 2026-12-06: the whole list `09:00,12:30` was handed to
    # `--window-start`, `clock()` refused it, the report unit failed and the window's mail never arrived. Each pair is
    # now its own report, and only a pair that closed within the lookback is mailed: the timer fires after each possible
    # close, so this is what keeps the 18:05 firing from re-reporting the UP's 15:30 window (measured 2026-12-06: it
    # did, and the same window's row reached the ledger twice).
    seat_start=$(sed -n 's/^WINDOW_START=//p' "$ETC_DIR/live-$seat.env" 2>/dev/null | tail -1)
    seat_stop=$(sed -n 's/^WINDOW_STOP=//p' "$ETC_DIR/live-$seat.env" 2>/dev/null | tail -1)
    if [ -z "$seat_start" ] || [ -z "$seat_stop" ]; then
      echo "report: seat $seat names no WINDOW_START/WINDOW_STOP; skipped (not scheduled)"
      continue
    fi
    starts=(${seat_start//,/ })
    stops=(${seat_stop//,/ })
    if [ "${#starts[@]}" -ne "${#stops[@]}" ]; then
      echo "report: seat $seat names ${#starts[@]} window start(s) and ${#stops[@]} stop(s); cannot pair them" >&2
      status=1
      continue
    fi
    now=$(date -u +%s)
    reported=0
    for i in "${!starts[@]}"; do
      start=${starts[$i]}; stop=${stops[$i]}
      case "$start$stop" in *[!0-9:]*) echo "report: seat $seat window '$start-$stop' is not HH:MM" >&2; status=1; continue ;; esac
      end=$(date -u -d "$(date -u +%Y-%m-%d) $stop" +%s 2>/dev/null) || { echo "report: seat $seat window close '$stop' is not a clock" >&2; status=1; continue; }
      if [ "$end" -gt "$now" ]; then end=$((end - 86400)); fi
      age=$((now - end))
      if [ "$age" -lt 0 ] || [ "$age" -gt "${REPORT_LOOKBACK_S:-7200}" ]; then continue; fi
      at=$(date -u -d "@$((end + 180))" +%Y-%m-%dT%H:%M:%SZ)
      echo "report: seat $seat window ${start}-${stop} UTC (closed ${age}s ago, at=$at)"
      inst=$(seat_instrument "$seat")
      if [ -n "$inst" ]; then
        env INST_ID= RELAY_INSTRUMENT="$inst" "$python3" "$here/daily_report.py" --seat "$seat" \
          --window-start "$start" --window-end "$stop" --at "$at" "$@" || status=$?
      else
        "$python3" "$here/daily_report.py" --seat "$seat" --window-start "$start" --window-end "$stop" --at "$at" "$@" || status=$?
      fi
      reported=$((reported + 1))
    done
    if [ "$reported" -eq 0 ]; then
      echo "report: seat $seat has no window that closed within ${REPORT_LOOKBACK_S:-7200}s; skipped"
    fi
  done
else
  echo "report: no $ETC_DIR/seats; seat 1 only"
fi
exit "$status"
