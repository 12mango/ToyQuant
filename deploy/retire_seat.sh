#!/usr/bin/env bash
# Retire a seat: stop its pair, disable its two window timers, and drop it from `/etc/toyquant/seats`.
#
#   sudo bash deploy/retire_seat.sh --seat nes --check   # print the commands, change nothing
#   sudo bash deploy/retire_seat.sh --seat nes           # stop, disable, and remove the line (with a backup)
#   sudo bash deploy/retire_seat.sh --self-test
#
# The pair is stopped before the timers are disabled: a disabled timer does not stop what is already running, and the
# relay holds the venue key until it exits. The seats file is the operator's, so it is edited in place only after a
# timestamped backup, and the seat's own config files are kept -- re-creating a seat is the `seat` action's job.
# Measured 2026-12-04: a retired seat whose line stayed in the file kept having its relay started by every deploy, and
# its stop timer kept firing at a window it could not open.
set -u
SEAT=""
CHECK=0
SEATS_FILE=${SEATS_FILE:-/etc/toyquant/seats}
ETC_DIR=${ETC_DIR:-$(dirname "$SEATS_FILE")}

self_test() {
  local tmp out
  tmp=$(mktemp)
  printf '# the seats\nup\nnes\nnes2 # a comment\n' > "$tmp"
  out=$(mktemp)
  drop_seat "$tmp" nes > "$out"
  grep -qx 'nes' "$out" && { echo "retire_seat self-test: the seat survived" >&2; rm -f "$tmp" "$out"; return 1; }
  # The prefix match must not eat `nes2` or a comment.
  grep -q '^nes2 # a comment$' "$out" || { echo "retire_seat self-test: a similar name was removed" >&2; rm -f "$tmp" "$out"; return 1; }
  grep -q '^up$' "$out" || { echo "retire_seat self-test: another seat was removed" >&2; rm -f "$tmp" "$out"; return 1; }
  # A retired seat's operator-stop hold goes with it, and a different seat's hold stays.
  local hold_dir
  hold_dir=$(mktemp -d)
  ETC_DIR=$hold_dir; touch "$hold_dir/stopped-nes" "$hold_dir/stopped-up"
  drop_hold nes
  [ ! -f "$hold_dir/stopped-nes" ] || { echo "retire_seat self-test: the retired seat's hold survived" >&2; rm -rf "$hold_dir"; rm -f "$tmp" "$out"; return 1; }
  [ -f "$hold_dir/stopped-up" ] || { echo "retire_seat self-test: another seat's hold was removed" >&2; rm -rf "$hold_dir"; rm -f "$tmp" "$out"; return 1; }
  rm -rf "$hold_dir"; rm -f "$tmp" "$out"
  echo "retire_seat self-test OK (the named seat drops, a prefix-similar seat and a comment survive, its stop hold goes and another's stays)"
  return 0
}

drop_hold() {  # drop_hold <seat>: a retired seat carries no operator-stop hold into a later re-creation
  rm -f "$ETC_DIR/stopped-$1" 2>/dev/null || true
}

drop_seat() {  # file, seat: the first field is the seat name; comments and other seats stay
  awk -v seat="$2" '$1 != seat' "$1"
}

while [ $# -gt 0 ]; do
  case "$1" in
    --seat) SEAT=${2:?retire_seat: --seat needs a name}; shift 2 ;;
    --check) CHECK=1; shift ;;
    --self-test) self_test; exit $? ;;
    *) echo "retire_seat: unknown argument $1" >&2; exit 2 ;;
  esac
done
[ -n "$SEAT" ] || { echo "retire_seat: name the seat (--seat)" >&2; exit 2; }
[ "$SEAT" != "1" ] || { echo "retire_seat: seat 1 is the plain pair; retire it with the fold's own steps" >&2; exit 2; }

if [ "$CHECK" = 1 ]; then
  echo "would stop:   systemctl stop toyquant-live@$SEAT toyquant-relay@$SEAT"
  echo "would disable: systemctl disable --now toyquant-window-start@$SEAT.timer toyquant-window-stop@$SEAT.timer"
  echo "would drop:   '$SEAT' from $SEATS_FILE (backup first)"
  exit 0
fi

systemctl stop "toyquant-live@$SEAT" "toyquant-relay@$SEAT" || true
systemctl disable --now "toyquant-window-start@$SEAT.timer" "toyquant-window-stop@$SEAT.timer" || true
systemctl reset-failed "toyquant-live@$SEAT" "toyquant-relay@$SEAT" 2>/dev/null || true

drop_hold "$SEAT"
if [ -f "$SEATS_FILE" ] && grep -qE "^[[:space:]]*${SEAT}([[:space:]]|$)" "$SEATS_FILE"; then
  backup="$SEATS_FILE.bak-$(date -u +%Y%m%dT%H%M%SZ)"
  cp -a "$SEATS_FILE" "$backup"
  drop_seat "$SEATS_FILE" "$SEAT" > "$SEATS_FILE.tmp" && mv "$SEATS_FILE.tmp" "$SEATS_FILE"
  echo "retire_seat: $SEAT dropped from $SEATS_FILE (backup $backup)"
else
  echo "retire_seat: $SEAT was not in $SEATS_FILE; nothing to drop"
fi
echo "-- $SEATS_FILE now says"
cat "$SEATS_FILE" 2>/dev/null || true
echo "-- units and timers"
systemctl is-active "toyquant-live@$SEAT" "toyquant-relay@$SEAT" 2>/dev/null || true
systemctl is-enabled "toyquant-window-start@$SEAT.timer" "toyquant-window-stop@$SEAT.timer" 2>/dev/null || true
