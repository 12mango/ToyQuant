#!/usr/bin/env bash
# Start one seat's pair after repairing the identity of its two files: the unit's own `ExecStartPre` reads them as the
# service user, so `root:root 0640` is a window that never opens.
#
# Measured 2026-11-29, 13:30 UTC: the NES seat's `toyquant-live@nes` failed five times in thirty seconds and hit its
# start limit, and the journal's whole reason was `Error: [Errno 13] Permission denied: /etc/toyquant/live-nes.yaml`.
# `deploy/seat_files.py` had written the pair 0640 by `chmod` and never `chown`ed it to the service group, so every
# seat it installed was unreadable to the only account that reads it -- and the dispatcher had no verb to start a single
# seat, which is why the failure could not be answered with one command.
#
#   sudo bash /opt/toyquant/deploy/start_seat.sh nes
#   sudo bash /opt/toyquant/deploy/start_seat.sh nes --no-start     # repair the two files and report, start nothing
#   bash deploy/start_seat.sh --self-test
set -u

ETC_DIR=${ETC_DIR:-/etc/toyquant}
UNIT_PREFIX=${UNIT_PREFIX:-toyquant-live}
RELAY_PREFIX=${RELAY_PREFIX:-toyquant-relay}
SERVICE_USER=${SERVICE_USER:-toyquant}
# The group the file is given. It is the service account's group by default; a self-test on a machine without that
# account passes an empty value and checks the mode only.
OWNER_GROUP=${OWNER_GROUP-$SERVICE_USER}
SYSTEMCTL=${SYSTEMCTL:-systemctl}
JOURNALCTL=${JOURNALCTL:-journalctl}
RUNUSER=${RUNUSER-runuser}
SETTLE_S=${SETTLE_S:-5}

identity() {  # identity <file>: root:<service group>, 0640, then readable by the account that runs the unit
  local file=$1
  if [ -n "$OWNER_GROUP" ] && ! chown "root:$OWNER_GROUP" "$file" 2>/dev/null; then
    # A root run must be able to give the file away; anything else is the failure this script exists for. A test run
    # (no such group on the machine) continues to the mode and the readability check.
    if [ "$(id -u)" -eq 0 ]; then
      echo "start_seat: cannot give $file to group $OWNER_GROUP" >&2
      return 1
    fi
  fi
  chmod 0640 "$file" || return 1
  if [ -n "$RUNUSER" ] && ! "$RUNUSER" -u "$SERVICE_USER" -- test -r "$file" 2>/dev/null; then
    echo "start_seat: $SERVICE_USER still cannot read $file ($(stat -c '%a %U:%G' "$file" 2>/dev/null))" >&2
    return 1
  fi
}

start() {  # start <seat> <0|1 start>
  local seat=$1 do_start=$2 yaml envfile active
  yaml="$ETC_DIR/live-$seat.yaml"
  envfile="$ETC_DIR/live-$seat.env"
  for file in "$yaml" "$envfile"; do
    if [ ! -f "$file" ]; then
      echo "start_seat: $file is missing (write the seat with --ops seat first)" >&2
      return 1
    fi
    identity "$file" || return 1
  done
  echo "start_seat: identity repaired on $yaml and $envfile"
  [ "$do_start" = 1 ] || return 0
  "$SYSTEMCTL" reset-failed "$RELAY_PREFIX@$seat" "$UNIT_PREFIX@$seat" 2>/dev/null || true
  # Starting the instance pulls the relay through `Requires=`; the unit's own ExecStartPre then runs the config check
  # and the port wait, so this command cannot start an engine against a socket that is not open.
  "$SYSTEMCTL" start "$UNIT_PREFIX@$seat" || true
  sleep "$SETTLE_S"
  active=$("$SYSTEMCTL" is-active "$UNIT_PREFIX@$seat" 2>/dev/null || true)
  echo "start_seat: $UNIT_PREFIX@$seat is ${active:-unknown}"
  "$JOURNALCTL" -u "$UNIT_PREFIX@$seat" -n 10 --no-pager -q 2>/dev/null || true
  [ "$active" = "active" ]
}

self_test() {
  local scratch seat status
  scratch=$(mktemp -d)
  seat=testseat
  printf 'engine:\n  symbol: NES-USDT-SWAP\n  max_exposure_usd: 100\n' > "$scratch/live-$seat.yaml"
  printf 'RELAY_MARKET_LISTEN=127.0.0.1:8897\nRELAY_ORDER_LISTEN=127.0.0.1:8898\n' > "$scratch/live-$seat.env"
  chmod 0644 "$scratch/live-$seat.yaml" "$scratch/live-$seat.env"
  ETC_DIR=$scratch OWNER_GROUP= RUNUSER= SYSTEMCTL=/bin/echo JOURNALCTL=/bin/echo \
    bash "$0" "$seat" --no-start > "$scratch/out.txt" 2>&1
  status=$?
  [ "$status" -eq 0 ] || { echo "self-test: the repair exited $status" >&2; cat "$scratch/out.txt" >&2; rm -rf "$scratch"; return 1; }
  for file in "$scratch/live-$seat.yaml" "$scratch/live-$seat.env"; do
    [ "$(stat -c '%a' "$file")" = "640" ] || { echo "self-test: $file is not 0640" >&2; rm -rf "$scratch"; return 1; }
  done
  # A seat with no files is named and fails: a start that invents a config is worse than one that refuses.
  ETC_DIR=$scratch OWNER_GROUP= RUNUSER= SYSTEMCTL=/bin/echo JOURNALCTL=/bin/echo \
    bash "$0" nosuchseat --no-start > "$scratch/out2.txt" 2>&1
  [ $? -ne 0 ] || { echo "self-test: a missing seat exited 0" >&2; rm -rf "$scratch"; return 1; }
  grep -q 'nosuchseat.yaml is missing' "$scratch/out2.txt" || { echo "self-test: the missing file was not named" >&2; rm -rf "$scratch"; return 1; }
  rm -rf "$scratch"
  echo "start_seat self-test OK (0640 on both files, a missing seat refused by name)"
  return 0
}

if [ "${1:-}" = "--self-test" ]; then self_test; exit $?; fi

seat=${1:-}
[ -n "$seat" ] || { echo "start_seat: name a seat (or --self-test)" >&2; exit 2; }
case "$seat" in *[!a-z0-9]*) echo "start_seat: '$seat' is not a seat name" >&2; exit 2 ;; esac
do_start=1
for argument in "$@"; do [ "$argument" = "--no-start" ] && do_start=0; done
start "$seat" "$do_start"
