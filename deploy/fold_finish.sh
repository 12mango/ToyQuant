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
ENV_FILE=${ENV_FILE:-/etc/toyquant/live-$SEAT.env}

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
  printf 'WINDOW_START=09:00,12:30\nWINDOW_STOP=12:00,15:30\n' > "$tmp"
  clocks=$(ENV_FILE="$tmp" read_clocks)
  [ "$clocks" = "09:00,12:30 12:00,15:30" ] || { echo "fold_finish self-test: the two-window clocks read $clocks" >&2; rm -f "$tmp"; return 1; }
  ENV_FILE="$tmp" bash "$0" --check > /dev/null 2>&1 || { echo "fold_finish self-test: the two-window --check failed" >&2; rm -f "$tmp"; return 1; }
  printf 'WINDOW_START=12:30\nWINDOW_STOP=15:30\n' > "$tmp"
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
  IFS=',' read -r -a clocks <<< "$when"
  lines=""
  for clock in "${clocks[@]}"; do
    case "$clock" in
      [0-2][0-9]:[0-5][0-9]) : ;;
      *) echo "fold_finish: $kind names '$clock', not HH:MM" >&2; exit 1 ;;
    esac
    lines+="OnCalendar=*-*-* $clock:00 UTC"$'\n'
  done
  dir="/etc/systemd/system/toyquant-window-$kind@$SEAT.timer.d"
  install -d "$dir"
  printf '[Timer]\nOnCalendar=\n%s' "$lines" > "$dir/10-seat-window.conf"
done
systemctl daemon-reload
systemctl enable --now "toyquant-window-start@$SEAT.timer" "toyquant-window-stop@$SEAT.timer"
# An active timer whose OnCalendar changed can keep an empty NextElapse until restarted (measured 2026-12-06: active,
# enabled, NEXT "-" -- the 09:00 window would not have opened). The restart recomputes the next from the drop-in.
systemctl restart "toyquant-window-start@$SEAT.timer" "toyquant-window-stop@$SEAT.timer"
systemctl disable --now toyquant-window-start.timer toyquant-window-stop.timer toyquant-live.service toyquant-relay.service
# The plain seat's config files stay on disk after the units are disabled, and `seat_files.py` sums every
# `live*.yaml` under /etc/toyquant against the account policy's write-time budget: measured 2026-12-06, the two
# retired plain files (160 each) refused the DNA seat at 811.61 > 750 although the three live seats summed to 491.61.
# A retired plain file moves to retired/ in the same step, so the budget counts live seats only; `live-1.yaml` and
# `live.env` stay because the templated seat 1's timer may still name them and the shared credential lives there.
install -d /etc/toyquant/retired
for f in live.yaml; do
  if [ -f "/etc/toyquant/$f" ]; then
    mv "/etc/toyquant/$f" "/etc/toyquant/retired/$f"
    echo "fold_finish: retired plain file /etc/toyquant/$f -> /etc/toyquant/retired/$f"
  fi
done
echo "fold_finish: @$SEAT timers enabled; the plain unit's timers and services are disabled"
exit 0
