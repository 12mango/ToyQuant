#!/usr/bin/env bash
# One window of the order record, printed row by row -- the body of the `--ops record` action.
#
# It is a tracked script rather than fifteen lines inside the workflow's remote heredoc for the reason the deploy's own
# actions are: measured 2026-11-30, the remote script had reached GitHub's 21,000-character limit for a step, and a
# `record)` branch inlined into it answered `422 ... Exceeded max expression length 21000` at dispatch -- so *nothing*
# ran, every other action included. Here it is parsed by `bash -n` in the local preflight and named by
# `check_deploy.py`'s ops-actions rule.
#
#   sudo bash record_window.sh [seat] [since-iso] [until-iso]
#
# The seat's file is `live-<seat>_orders.csv`, the prefix `seat_files.py` renders; `--since`/`--until` reach the reader
# untouched, because the reader is the one place that converts an instant into the record's own clock unit (measured from
# the file), and a second conversion is how a bound silently selects the wrong window.
set -uo pipefail
seat=${1:-}
since=${2:-}
until=${3:-}
record=/var/lib/toyquant/live_orders.csv
if [ -n "$seat" ]; then record="/var/lib/toyquant/live-${seat}_orders.csv"; fi
if [ ! -f "$record" ]; then
  echo "record: no $record yet -- the record starts with the first session that carries --record-orders" >&2
  exit 1
fi
echo "record: $record since=${since:-first} until=${until:-last}"
set -- --file "$record" --rows
[ -n "$since" ] && set -- "$@" --since "$since"
[ -n "$until" ] && set -- "$@" --until "$until"
exec /usr/bin/python3 /tmp/toyquant-order-summary.py "$@"
