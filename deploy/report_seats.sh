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
"$python3" "$here/daily_report.py" "$@" || status=$?
if [ -f /etc/toyquant/seats ]; then
  for seat in $(sed -e 's/#.*//' -e 's/[[:space:]]//g' /etc/toyquant/seats | grep -v '^$'); do
    echo "report: seat $seat ($(date -u '+%H:%M:%SZ'))"
    "$python3" "$here/daily_report.py" --seat "$seat" "$@" || status=$?
  done
else
  echo "report: no /etc/toyquant/seats; seat 1 only"
fi
exit "$status"
