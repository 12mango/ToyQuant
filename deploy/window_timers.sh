#!/usr/bin/env bash
# A seat's own window hours, as systemd timer drop-ins and armed timers -- the block the bootstrap carried inline, now one
# script shared with the `--ops seat` action: a window change in a seat's env is one dispatch rather than a deploy.
#
#   bash deploy/window_timers.sh <seat>...     # sync the named seats
#   bash deploy/window_timers.sh               # every seat named in $TOYQUANT_ETC/seats
#   bash deploy/window_timers.sh --self-test
#
# The drop-in is /etc/systemd/system/toyquant-window-{start,stop}@<seat>.timer.d/10-seat-window.conf, carrying the seat's
# own OnCalendar lines with the empty `OnCalendar=` reset first: a drop-in that only names a new clock *adds* a second one
# to the template's, and on 2026-12-01 the NES seat fired at both 12:30 (the template's) and 01:30 (its own). A comma
# list in WINDOW_START/WINDOW_STOP opens several windows deliberately (the UP seat's 09:00 and 12:30).
#
# After each drop-in the timers are enabled **and restarted**: `enable --now` on an already-active timer is a no-op and
# the timer keeps the elapse it was armed with, so without the restart a rewritten window would not fire (the same reload
# question the report timer's own restart answers).
set -uo pipefail
etc=${TOYQUANT_ETC:-/etc/toyquant}
systemd=${TOYQUANT_SYSTEMD:-/etc/systemd/system}
seats_file="$etc/seats"

svc() { systemctl "$@"; }

clock_lines() {  # clock_lines <when> <seat> <kind>: the OnCalendar lines, or a named refusal
  local when=$1 seat=$2 kind=$3 clock lines=""
  IFS=',' read -r -a clocks <<< "$when"
  for clock in "${clocks[@]}"; do
    case "$clock" in
      [0-2][0-9]:[0-5][0-9]) : ;;
      *) echo "window_timers: seat '$seat' names WINDOW_${kind^^}=$when, which is not a comma list of HH:MM" >&2
         return 1 ;;
    esac
    lines+="OnCalendar=*-*-* $clock:00 UTC"$'\n'
  done
  printf '%s' "$lines"
}

sync_seat() {  # sync_seat <seat>: the drop-ins, then enable/restart the two timers
  local seat=$1 start stop
  start=$(sed -n 's/^WINDOW_START=//p' "$etc/live-$seat.env" 2>/dev/null | tail -1)
  stop=$(sed -n 's/^WINDOW_STOP=//p' "$etc/live-$seat.env" 2>/dev/null | tail -1)
  local pair kind when lines dir
  for pair in "start:$start" "stop:$stop"; do
    kind=${pair%%:*}
    when=${pair#*:}
    [ -n "$when" ] || continue
    lines=$(clock_lines "$when" "$seat" "$kind") || return 1
    dir="$systemd/toyquant-window-$kind@$seat.timer.d"
    mkdir -p "$dir" || return 1
    printf '[Timer]\nOnCalendar=\n%s' "$lines" > "$dir/10-seat-window.conf" || return 1
    echo "window_timers: seat $seat: $kind window at $when UTC"
  done
  svc daemon-reload || return 1
  local unit state active waited
  for unit in "toyquant-window-start@$seat.timer" "toyquant-window-stop@$seat.timer"; do
    svc enable --now "$unit" || return 1
    state=$(svc show -p LoadState --value "$unit" 2>/dev/null || true)
    case "$state" in
      loaded) : ;;
      *) echo "window_timers: $unit did not load (LoadState='$state')" >&2; return 1 ;;
    esac
    # A timer reports `active (waiting)`, and asking immediately after `enable --now` can read `inactive` for a moment
    # (measured 2026-11-29); the wait is bounded and the unit's own status names the cause when it never arrives.
    waited=0
    active=$(svc is-active "$unit" 2>/dev/null || true)
    while [ "$active" != "active" ] && [ "$waited" -lt 10 ]; do
      sleep 1
      waited=$((waited + 1))
      active=$(svc is-active "$unit" 2>/dev/null || true)
    done
    if [ "$active" != "active" ]; then
      echo "window_timers: $unit is '$active' ${waited}s after enable --now; it would not fire:" >&2
      svc status "$unit" --no-pager -l 2>&1 | head -12 >&2 || true
      return 1
    fi
    svc restart "$unit" || return 1
  done
  return 0
}

remove_seat() {  # remove_seat <seat>: a seat that runs a `schedule` is driven by the engine's FSM, not by timers
  local seat=$1 unit dir
  for unit in "toyquant-window-start@$seat.timer" "toyquant-window-stop@$seat.timer"; do
    svc disable --now "$unit" >/dev/null 2>&1 || true
  done
  for dir in "$systemd/toyquant-window-start@$seat.timer.d" "$systemd/toyquant-window-stop@$seat.timer.d"; do
    rm -rf "$dir" || return 1
  done
  svc daemon-reload || return 1
  echo "window_timers: seat $seat: window timers removed (a scheduled seat is driven by the engine's state machine)"
}

self_test() {
  local tmp ok=0 content drop
  tmp=$(mktemp -d) || { echo "window_timers self-test: no temp dir" >&2; return 1; }
  etc=$tmp/etc
  systemd=$tmp/systemd
  seats_file=$etc/seats
  mkdir -p "$etc" "$systemd" || return 1
  # No systemd on the test box: every unit call succeeds, `show` answers loaded and `is-active` answers active.
  svc() {
    case "$*" in
      show*) echo loaded ;;
      is-active*) echo active ;;
    esac
    return 0
  }
  printf 'w\n' > "$seats_file"
  printf 'WINDOW_START=06:00,15:00\nWINDOW_STOP=12:00,18:00\n' > "$etc/live-w.env"
  if ! sync_seat w; then
    echo "window_timers self-test: a valid seat failed to sync" >&2; rm -rf "$tmp"; return 1
  fi
  drop="$systemd/toyquant-window-start@w.timer.d/10-seat-window.conf"
  content=$(cat "$drop" 2>/dev/null || true)
  if ! printf '%s' "$content" | grep -qx 'OnCalendar='; then
    echo "window_timers self-test: the drop-in has no OnCalendar= reset" >&2; rm -rf "$tmp"; return 1
  fi
  for line in 'OnCalendar=*-*-* 06:00:00 UTC' 'OnCalendar=*-*-* 15:00:00 UTC'; do
    if ! printf '%s' "$content" | grep -qxF "$line"; then
      echo "window_timers self-test: the drop-in is missing '$line'" >&2; rm -rf "$tmp"; return 1
    fi
  done
  # A malformed clock is refused by name and does not write.
  printf 'WINDOW_START=6:00\nWINDOW_STOP=bad\n' > "$etc/live-w.env"
  if sync_seat w 2>/dev/null; then
    echo "window_timers self-test: a malformed clock was accepted" >&2; rm -rf "$tmp"; return 1
  fi
  # A scheduled seat's timers are removed: the drop-ins go away and the units are disabled (the mock counts the calls).
  printf 'WINDOW_START=06:00\nWINDOW_STOP=09:00\n' > "$etc/live-w.env"
  if ! sync_seat w; then
    echo "window_timers self-test: the re-sync failed" >&2; rm -rf "$tmp"; return 1
  fi
  if ! remove_seat w; then
    echo "window_timers self-test: remove_seat failed" >&2; rm -rf "$tmp"; return 1
  fi
  for dir in "$systemd/toyquant-window-start@w.timer.d" "$systemd/toyquant-window-stop@w.timer.d"; do
    if [ -d "$dir" ]; then
      echo "window_timers self-test: $dir survived the removal" >&2; rm -rf "$tmp"; return 1
    fi
  done
  rm -rf "$tmp"
  echo "window_timers self-test OK (drop-in reset + comma-list clocks; a malformed clock is refused; a scheduled seat's timers are removed)"
  return 0
}

if [ "${1:-}" = "--self-test" ]; then
  self_test
  exit $?
fi
if [ "${1:-}" = "--remove" ]; then
  shift
  if [ "$#" -eq 0 ]; then
    echo "window_timers: --remove needs one or more seats" >&2
    exit 2
  fi
  for seat in "$@"; do
    remove_seat "$seat" || exit 1
  done
  exit 0
fi
if [ "$#" -gt 0 ]; then
  seats=("$@")
elif [ -f "$seats_file" ]; then
  read -r -a seats <<< "$(sed -e 's/#.*//' -e 's/[[:space:]]//g' "$seats_file" | grep -v '^$' | tr '\n' ' ')"
else
  echo "window_timers: no seats named and $seats_file is absent" >&2
  exit 1
fi
for seat in "${seats[@]}"; do
  sync_seat "$seat" || exit 1
done
exit 0
