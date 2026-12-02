#!/usr/bin/env bash
# The fold's last step: enable @up's window timers and retire the plain unit's, so tomorrow's 12:30Z window opens the
# instance and not the fact-less plain unit (`toyquant-live.service`, whose live.env now has no instrument or ports).
#
#   sudo bash deploy/fold_finish.sh --check   # print the commands, change nothing
#   sudo bash deploy/fold_finish.sh           # enable @up, disable the plain unit
#   sudo bash deploy/fold_finish.sh --self-test
set -u
# A failed enable must not proceed to the disable: with no timer at all, the next window would not open. The enable is the
# new source of truth, so it is the one a failure stops on.
set -e
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
SEAT=${SEAT:-up}
ENV_FILE=${ENV_FILE:-/etc/toyquant/live-up.env}

read_clocks() {
  local start stop
  start=$(sed -n 's/^WINDOW_START=//p' "$ENV_FILE" | tail -1)
  stop=$(sed -n 's/^WINDOW_STOP=//p' "$ENV_FILE" | tail -1)
  printf '%s %s\n' "${start:-}" "${stop:-}"
}

self_test() {
  local tmp clocks
  tmp=$(mktemp)
  printf 'WINDOW_START=12:30\nWINDOW_STOP=15:30\n' > "$tmp"
  clocks=$(ENV_FILE="$tmp" read_clocks)
  [ "$clocks" = "12:30 15:30" ] || { echo "fold_finish self-test: the clocks read $clocks" >&2; rm -f "$tmp"; return 1; }
  ENV_FILE="$tmp" bash "$0" --check > /dev/null 2>&1 || { echo "fold_finish self-test: --check failed" >&2; rm -f "$tmp"; return 1; }
  rm -f "$tmp"
  echo "fold_finish self-test OK (the seat's two clocks read, and --check names the enable and the disable)"
  return 0
}

if [ "${1:-}" = "--self-test" ]; then self_test; exit $?; fi

read -r start stop <<< "$(read_clocks)"
if [ -z "$start" ] || [ -z "$stop" ]; then
  echo "fold_finish: $ENV_FILE names no WINDOW_START/WINDOW_STOP -- the seat's hours are missing" >&2
  exit 1
fi

if [ "${1:-}" = "--check" ]; then
  echo "enable --now toyquant-window-start@$SEAT.timer (OnCalendar=$start) toyquant-window-stop@$SEAT.timer (OnCalendar=$stop)"
  echo "disable --now toyquant-window-start.timer toyquant-window-stop.timer toyquant-live.service toyquant-relay.service"
  exit 0
fi

# The seat's own hours as a drop-in: the empty OnCalendar= first is the reset, so the template's clock does not add a
# second window (the bootstrap's own logic).
for pair in "start:$start" "stop:$stop"; do
  kind=${pair%%:*}
  when=${pair#*:}
  dir="/etc/systemd/system/toyquant-window-$kind@$SEAT.timer.d"
  install -d "$dir"
  printf '[Timer]\nOnCalendar=\nOnCalendar=*-*-* %s:00 UTC\n' "$when" > "$dir/10-seat-window.conf"
done
systemctl daemon-reload
systemctl enable --now "toyquant-window-start@$SEAT.timer" "toyquant-window-stop@$SEAT.timer"
systemctl disable --now toyquant-window-start.timer toyquant-window-stop.timer toyquant-live.service toyquant-relay.service
echo "fold_finish: @$SEAT timers enabled; the plain unit's timers and services are disabled"
exit 0
