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
# A unit the manager does not load has no journal to read, and a seat with no window-start timer never opens a session --
# in both cases the report reads an empty journal and mails an ALERT about a window that never existed. Measured
# 2026-12-03: a host whose seats file still listed a seat that no longer runs and a seat that is not scheduled mailed
# three times, one of them an empty `[ALERT]` under the same label as the day's real report. The schedule is the timer:
# no timer, no seat; no unit, no journal.
unit_loaded() { [ "$(systemctl show -p LoadState --value "$1" 2>/dev/null)" != "not-found" ]; }
if unit_loaded toyquant-live.service; then
  "$python3" "$here/daily_report.py" "$@" || status=$?
else
  echo "report: seat 1's plain unit is not deployed; skipped (no journal to read)"
fi
if [ -f /etc/toyquant/seats ]; then
  for seat in $(sed -e 's/#.*//' -e 's/[[:space:]]//g' /etc/toyquant/seats | grep -v '^$'); do
    if ! unit_loaded "toyquant-window-start@${seat}.timer"; then
      echo "report: seat $seat has no window-start timer; skipped (not scheduled)"
      continue
    fi
    # A seat may trade hours other than seat 1's, and more than one window a day: the hours are the comma lists the
    # bootstrap turns into timer drop-ins, and `daily_report.py` pairs them and picks the window that just closed.
    # Measured 2026-12-06: the whole list `09:00,12:30` was handed to `--window-start`, `clock()` refused it, the report
    # unit failed and the window's mail never arrived.
    seat_start=$(sed -n 's/^WINDOW_START=//p' "/etc/toyquant/live-$seat.env" 2>/dev/null | tail -1)
    seat_stop=$(sed -n 's/^WINDOW_STOP=//p' "/etc/toyquant/live-$seat.env" 2>/dev/null | tail -1)
    "$python3" "$here/daily_report.py" --seat "$seat" \
      ${seat_start:+--window-start "$seat_start"} ${seat_stop:+--window-end "$seat_stop"} "$@" || status=$?
  done
else
  echo "report: no /etc/toyquant/seats; seat 1 only"
fi
exit "$status"
