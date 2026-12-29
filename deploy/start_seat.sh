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
# The venue calendar gate the live unit runs as its own ExecStartPre, and the file the host's copy reads. The precheck
# below runs it before any unit is touched; a host without either (a self-test, an old image) skips it and the unit's
# own gate remains the judge. Overridable so the self-test can pin the refusal without a calendar file.
# Prefer the gate ops.yml ships with the dispatch (`/tmp/toyquant-calendar-gate.py`, the version this commit carries),
# else the deployed copy under /opt/toyquant; a host with neither (a self-test, an old image) skips the precheck and the
# unit's own ExecStartPre remains the judge.
CALENDAR_GATE=${CALENDAR_GATE:-$(if [ -f /opt/toyquant/tools/live/calendar_gate.py ]; then echo /opt/toyquant/tools/live/calendar_gate.py; else echo /tmp/toyquant-calendar-gate.py; fi)}
CALENDAR_FILE=${CALENDAR_FILE:-/etc/toyquant/calendar.yaml}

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

# --- the order leg's environment --------------------------------------------------------------------------------------
# A seat that inherits the wrong venue places orders in the wrong market, and that venue refuses them with its own price
# band -- which reads as a thin book rather than as a configuration fault. Measured 2026-12-01 01:30 UTC: the NES seat
# quoted production's book (0.3231) at the simulated venue, whose band was [0.2046, 0.213], and every placement came
# back `51006`. The seat's own env may name the venue trio (the units load it after `live.env`, so it wins); what this
# refuses is a seat whose effective leg is simulated -- a pair that would reject every order or, worse, fill nothing.

value_of() {  # value_of <file> <key>
  sed -n "s/^[[:space:]]*\(export[[:space:]]\{1,\}\)\{0,1\}$2=//p" "$1" 2>/dev/null | head -1 | tr -d '"\r'
}

set_line() {  # set_line <file> <key> <value>: replace the line, append when absent, touch nothing else
  local file=$1 key=$2 value=$3
  if grep -qE "^[[:space:]]*(export[[:space:]]+)?${key}=" "$file"; then
    sed -i "s|^[[:space:]]*\(export[[:space:]]\{1,\}\)\{0,1\}${key}=.*|${key}=${value}|" "$file" || return 1
  else
    printf '%s=%s\n' "$key" "$value" >> "$file" || return 1
  fi
}

venue() {  # venue <seat>: reconcile the two env files, and refuse a simulated order leg by name
  local seat=$1 live="$ETC_DIR/live.env" seat_env="$ETC_DIR/live-$seat.env" place flag
  if [ ! -f "$live" ]; then
    echo "start_seat: $live is missing, and it is where the account's venue and credentials live" >&2
    return 1
  fi
  # The seat's own file wins and the shared file is the fallback: the units load `live.env` first and `live-<seat>.env`
  # second, so a later file wins on a name both set. That is the per-seat isolation -- a production seat and a demo seat
  # on one host -- and the shared file is never rewritten here: rewriting it (the old behaviour) flipped every other
  # seat's order venue at once.
  place=$(value_of "$seat_env" RELAY_ORDER_VENUE)
  [ -n "$place" ] || place=$(value_of "$live" RELAY_ORDER_VENUE)
  flag=$(value_of "$seat_env" RELAY_ORDER_LIVE)
  [ -n "$flag" ] || flag=$(value_of "$live" RELAY_ORDER_LIVE)
  echo "start_seat: $seat effective venue=$place live=$flag (seat file, then live.env)"
  # The simulated venue cannot be started as live whatever the flag says: the demo pair is a different account.
  case "$place" in
    *wspap.okx.com*|*wssap.okx.com*|"") flag=0 ;;
  esac
  if [ "${flag,,}" != "1" ]; then
    echo "start_seat: refusing to start $seat -- its order leg would be simulated ($place, RELAY_ORDER_LIVE=$flag)" >&2
    return 1
  fi
  echo "start_seat: order leg is live on $place"
}

seat_endpoint() {  # seat_endpoint <envfile> <key>: the seat's own listener, then the shared file's
  local value
  value=$(value_of "$1" "$2")
  [ -n "$value" ] || value=$(value_of "$ETC_DIR/live.env" "$2")
  printf '%s' "$value"
}

# The waiter is the deployed one when it exists, not `dirname $0`: `--ops seat-start` runs this script from
# /tmp/toyquant-start-seat.sh, and a relative neighbour would be `/tmp/wait_for_ports.sh`, which the workflow never sends.
# The side-by-side copy is the fallback for a checkout run before a deploy.
wait_ports_bin() {
  if [ -n "${WAIT_PORTS_BIN:-}" ]; then
    printf '%s' "$WAIT_PORTS_BIN"
  elif [ -f /opt/toyquant/deploy/wait_for_ports.sh ]; then
    printf '%s' /opt/toyquant/deploy/wait_for_ports.sh
  else
    printf '%s' "$(cd "$(dirname "$0")" && pwd)/wait_for_ports.sh"
  fi
}

# Wait for the relay to be active and its two sockets to listen before the engine is started. The engine's own
# ExecStartPre also waits for the ports, but starting the engine while the relay's start transaction is still in flight
# is what produced the 2026-12-18 09:00:16Z false failure: `Requires=toyquant-relay@%i` made the relay restart stop the
# live unit, and `start_seat.sh`'s immediate live restart had its first start TERMed, which systemd reported as a unit
# failure and `OnFailure=` mailed. One deterministic order has no transaction for systemd to race:
#   stop engine (if active) -> stop relay -> start relay -> wait relay active and listening -> start engine.
wait_relay_ready() {  # wait_relay_ready <seat> <envfile>
  local seat=$1 envfile=$2 waited=0 limit=${RELAY_WAIT_S:-60} state="" market="" order=""
  while [ "$waited" -lt "$limit" ]; do
    state=$("$SYSTEMCTL" is-active "$RELAY_PREFIX@$seat" 2>/dev/null || true)
    [ "$state" = "active" ] && break
    sleep 1
    waited=$((waited + 1))
  done
  if [ "$state" != "active" ]; then
    echo "start_seat: $RELAY_PREFIX@$seat is ${state:-unknown} after ${waited}s; not starting $UNIT_PREFIX@$seat" >&2
    return 1
  fi
  market=$(seat_endpoint "$envfile" RELAY_MARKET_LISTEN)
  order=$(seat_endpoint "$envfile" RELAY_ORDER_LISTEN)
  if [ -n "$market" ] && [ -n "$order" ]; then
    if ! "$(wait_ports_bin)" "$market" "$order"; then
      echo "start_seat: $RELAY_PREFIX@$seat is active but $market/$order do not listen; not starting $UNIT_PREFIX@$seat" >&2
      return 1
    fi
  else
    echo "start_seat: $seat names no RELAY_MARKET_LISTEN/RELAY_ORDER_LISTEN; the unit's ExecStartPre will refuse" >&2
  fi
  return 0
}

calendar_precheck() {  # calendar_precheck <seat> <yaml>: 0 open, 3 the venue calendar closes the window
  # 2026-12-29 07:09Z: the copy-trading maintenance window (08:00-08:20Z, 120-min lead from 06:00Z) closed UP's
  # calendar; `--ops restart` went ahead, the unit's ExecStartPre=calendar_gate.py exited 3, the start limit tripped
  # and UP sat down until 12:31Z. Refusing here, before the engine is stopped and before the relay is touched, keeps
  # the old process running (or the seat's hold in place) and names the hour the gate reopens.
  local seat=$1 yaml=$2 out rc
  [ -f "$CALENDAR_GATE" ] && [ -f "$CALENDAR_FILE" ] || return 0
  out=$("${PYTHON:-python3}" "$CALENDAR_GATE" --config "$yaml" --calendar "$CALENDAR_FILE" --status 2>&1); rc=$?
  case "$rc" in
    0) return 0 ;;
    3) echo "start_seat: calendar closed for $seat: $out" >&2
       echo "start_seat: no unit touched and the stop hold is kept -- retry after the until above" >&2
       return 3 ;;
    *) echo "start_seat: calendar check refused for $seat (rc=$rc): $out; no unit touched" >&2
       return "$rc" ;;
  esac
}

start() {  # start <seat> <0|1 start>
  local seat=$1 do_start=$2 yaml envfile active relay_ready=1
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
  [ "$do_start" = 1 ] || { echo "start_seat: repair only; the order leg is not started"; return 0; }
  calendar_precheck "$seat" "$yaml" || return $?
  venue "$seat" || return 1
  "$SYSTEMCTL" reset-failed "$RELAY_PREFIX@$seat" "$UNIT_PREFIX@$seat" 2>/dev/null || true
  # One deterministic order, so no transaction races another: stop the engine first (a graceful wind-down, not a
  # restart), stop and start the relay, wait until it is active and listening, then start the engine. The old
  # `restart relay` then `restart live` pair raced: `Requires=toyquant-relay@%i` made the relay restart stop the live
  # unit, and the immediate live restart's first start was TERMed -- a unit failure `OnFailure=` mailed (measured
  # 2026-12-18 09:00:16Z on UP). A repaired environment is still re-read, because the engine is stopped and started again.
  if [ "$("$SYSTEMCTL" is-active "$UNIT_PREFIX@$seat" 2>/dev/null || true)" = "active" ]; then
    echo "start_seat: $UNIT_PREFIX@$seat was active; stopping it gracefully before the relay"
    "$SYSTEMCTL" stop "$UNIT_PREFIX@$seat" || true
  fi
  "$SYSTEMCTL" stop "$RELAY_PREFIX@$seat" 2>/dev/null || true
  "$SYSTEMCTL" start "$RELAY_PREFIX@$seat" || true
  wait_relay_ready "$seat" "$envfile" || relay_ready=0
  if [ "$relay_ready" = 1 ]; then
    "$SYSTEMCTL" start "$UNIT_PREFIX@$seat" || true
  else
    echo "start_seat: relay not ready; leaving $UNIT_PREFIX@$seat stopped" >&2
  fi
  sleep "$SETTLE_S"
  active=$("$SYSTEMCTL" is-active "$UNIT_PREFIX@$seat" 2>/dev/null || true)
  echo "start_seat: $UNIT_PREFIX@$seat is ${active:-unknown}"
  "$JOURNALCTL" -u "$UNIT_PREFIX@$seat" -n 10 --no-pager -q 2>/dev/null || true
  # A start that came up is the operator ending the deliberate stop: clear the hold `--ops stop` wrote so the guard
  # resumes checking this seat. A failed start leaves the hold in place -- the seat is still stopped on purpose.
  if [ "$active" = "active" ] && [ -f "$ETC_DIR/stopped-$seat" ]; then
    rm -f "$ETC_DIR/stopped-$seat" && echo "start_seat: cleared the stop hold $ETC_DIR/stopped-$seat"
  fi
  [ "$active" = "active" ]
}

self_test() {
  local scratch seat status
  scratch=$(mktemp -d)
  seat=testseat
  # The port wait is a real wait on a host; the self-test stubs it so the ordering, not a socket, is what the case pins.
  printf '#!/bin/sh\nexit 0\n' > "$scratch/fake-wait-ports.sh"
  chmod +x "$scratch/fake-wait-ports.sh"
  printf 'engine:\n  symbol: NES-USDT-SWAP\n  max_exposure_usd: 100\n' > "$scratch/live-$seat.yaml"
  # The seat names the demo venue and the shared file names the live one: a repair-only run keeps the seat's own trio
  # (the per-seat isolation) and never rewrites the shared file.
  printf 'RELAY_ORDER_VENUE=wss://wspap.okx.com:443/ws/v5/private?brokerId=9999\nRELAY_ORDER_LIVE=0\nRELAY_MARKET_LISTEN=127.0.0.1:8897\nRELAY_ORDER_LISTEN=127.0.0.1:8898\n' > "$scratch/live-$seat.env"
  printf 'TOYQUANT_API_KEY=test-key\nRELAY_ORDER_VENUE=wss://ws.okx.com:8443/ws/v5/private\nRELAY_ORDER_REST=https://www.okx.com\nRELAY_ORDER_LIVE=1\n' > "$scratch/live.env"
  chmod 0644 "$scratch/live-$seat.yaml" "$scratch/live-$seat.env" "$scratch/live.env"
  ETC_DIR=$scratch OWNER_GROUP= RUNUSER= SYSTEMCTL=/bin/echo JOURNALCTL=/bin/echo \
    bash "$0" "$seat" --no-start > "$scratch/out.txt" 2>&1
  status=$?
  [ "$status" -eq 0 ] || { echo "self-test: the repair exited $status" >&2; cat "$scratch/out.txt" >&2; rm -rf "$scratch"; return 1; }
  for file in "$scratch/live-$seat.yaml" "$scratch/live-$seat.env"; do
    [ "$(stat -c '%a' "$file")" = "640" ] || { echo "self-test: $file is not 0640" >&2; rm -rf "$scratch"; return 1; }
  done
  grep -q '^RELAY_ORDER_LIVE=0$' "$scratch/live-$seat.env" || { echo "self-test: the seat's own venue was dropped" >&2; rm -rf "$scratch"; return 1; }
  grep -q '^RELAY_ORDER_LIVE=1$' "$scratch/live.env" || { echo "self-test: the shared venue moved" >&2; rm -rf "$scratch"; return 1; }
  # A start with that seat refuses the simulated leg by name, and still does not rewrite the shared file: the seats are
  # independent, which is the whole point of the per-seat trio.
  ETC_DIR=$scratch OWNER_GROUP= RUNUSER= SYSTEMCTL=/bin/echo JOURNALCTL=/bin/echo \
    bash "$0" "$seat" > "$scratch/out2.txt" 2>&1
  [ $? -ne 0 ] || { echo "self-test: a simulated seat started" >&2; rm -rf "$scratch"; return 1; }
  grep -q 'refusing to start' "$scratch/out2.txt" || { echo "self-test: the simulated leg was not named" >&2; rm -rf "$scratch"; return 1; }
  grep -q '^RELAY_ORDER_LIVE=1$' "$scratch/live.env" || { echo "self-test: the shared venue moved on a refusal" >&2; rm -rf "$scratch"; return 1; }
  # A seat with no files is named and fails: a start that invents a config is worse than one that refuses.
  ETC_DIR=$scratch OWNER_GROUP= RUNUSER= SYSTEMCTL=/bin/echo JOURNALCTL=/bin/echo \
    bash "$0" nosuchseat --no-start > "$scratch/out3.txt" 2>&1
  [ $? -ne 0 ] || { echo "self-test: a missing seat exited 0" >&2; rm -rf "$scratch"; return 1; }
  grep -q 'nosuchseat.yaml is missing' "$scratch/out3.txt" || { echo "self-test: the missing file was not named" >&2; rm -rf "$scratch"; return 1; }
  # A successful start clears the operator-stop hold; a failed start leaves it (the seat is still stopped on purpose).
  printf '#!/bin/sh\ncase "$1" in is-active) echo active ;; *) exit 0 ;; esac\n' > "$scratch/fake-systemctl.sh"
  chmod +x "$scratch/fake-systemctl.sh"
  printf 'RELAY_ORDER_VENUE=wss://ws.okx.com:8443/ws/v5/private\nRELAY_ORDER_LIVE=1\nRELAY_MARKET_LISTEN=127.0.0.1:8897\nRELAY_ORDER_LISTEN=127.0.0.1:8898\n' > "$scratch/live-testseat.env"
  printf '2026-12-15T16:33:00Z operator stop\n' > "$scratch/stopped-testseat"
  ETC_DIR=$scratch OWNER_GROUP= RUNUSER= SETTLE_S=0 RELAY_WAIT_S=1 WAIT_PORTS_BIN="$scratch/fake-wait-ports.sh" \
    SYSTEMCTL=$scratch/fake-systemctl.sh JOURNALCTL=/bin/echo \
    bash "$0" testseat > "$scratch/out4.txt" 2>&1
  status=$?
  [ "$status" -eq 0 ] || { echo "self-test: a held seat did not start (rc=$status)" >&2; cat "$scratch/out4.txt" >&2; rm -rf "$scratch"; return 1; }
  [ ! -f "$scratch/stopped-testseat" ] || { echo "self-test: a successful start left the stop hold" >&2; rm -rf "$scratch"; return 1; }
  grep -q 'cleared the stop hold' "$scratch/out4.txt" || { echo "self-test: the hold clear was not named" >&2; rm -rf "$scratch"; return 1; }
  printf '2026-12-15T16:33:00Z operator stop\n' > "$scratch/stopped-testseat"
  printf 'RELAY_ORDER_VENUE=wss://wspap.okx.com:443/ws/v5/private?brokerId=9999\nRELAY_ORDER_LIVE=0\nRELAY_MARKET_LISTEN=127.0.0.1:8897\nRELAY_ORDER_LISTEN=127.0.0.1:8898\n' > "$scratch/live-testseat.env"
  ETC_DIR=$scratch OWNER_GROUP= RUNUSER= SETTLE_S=0 RELAY_WAIT_S=1 WAIT_PORTS_BIN="$scratch/fake-wait-ports.sh" \
    SYSTEMCTL=$scratch/fake-systemctl.sh JOURNALCTL=/bin/echo \
    bash "$0" testseat > "$scratch/out5.txt" 2>&1
  status=$?
  [ "$status" -ne 0 ] || { echo "self-test: a simulated seat started" >&2; rm -rf "$scratch"; return 1; }
  [ -f "$scratch/stopped-testseat" ] || { echo "self-test: a failed start cleared the stop hold" >&2; rm -rf "$scratch"; return 1; }
  # The restart order: an active engine is stopped before the relay is touched, the relay is stopped then started, the
  # script waits for the relay's ports, and only then is the engine started -- never a concurrent `restart` (the
  # 2026-12-18 09:00:16Z false OnFailure: relay restart stopped live, then the immediate live restart was TERMed).
  printf 'RELAY_ORDER_VENUE=wss://ws.okx.com:8443/ws/v5/private\nRELAY_ORDER_LIVE=1\nRELAY_MARKET_LISTEN=127.0.0.1:8897\nRELAY_ORDER_LISTEN=127.0.0.1:8898\n' > "$scratch/live-testseat.env"
  printf '#!/bin/sh\nprintf "systemctl %%s\\n" "$*" >> "$SYSTEMCTL_LOG"\ncase "$1" in is-active) echo active ;; *) exit 0 ;; esac\n' > "$scratch/fake-systemctl-log.sh"
  printf '#!/bin/sh\nprintf "wait-ports %%s\\n" "$*" >> "$SYSTEMCTL_LOG"\nexit 0\n' > "$scratch/fake-wait-ports-log.sh"
  chmod +x "$scratch/fake-systemctl-log.sh" "$scratch/fake-wait-ports-log.sh"
  : > "$scratch/calls.log"
  rm -f "$scratch/stopped-testseat"
  ETC_DIR=$scratch OWNER_GROUP= RUNUSER= SETTLE_S=0 RELAY_WAIT_S=1 WAIT_PORTS_BIN="$scratch/fake-wait-ports-log.sh" \
    SYSTEMCTL_LOG="$scratch/calls.log" SYSTEMCTL=$scratch/fake-systemctl-log.sh JOURNALCTL=/bin/echo \
    bash "$0" testseat > "$scratch/out6.txt" 2>&1
  status=$?
  [ "$status" -eq 0 ] || { echo "self-test: the ordered restart failed (rc=$status)" >&2; cat "$scratch/out6.txt" >&2; rm -rf "$scratch"; return 1; }
  line_of() { grep -n "$1" "$scratch/calls.log" | head -1 | cut -d: -f1; }
  a=$(line_of 'systemctl stop toyquant-live@testseat')
  b=$(line_of 'systemctl stop toyquant-relay@testseat')
  c=$(line_of 'systemctl start toyquant-relay@testseat')
  d=$(line_of 'wait-ports 127.0.0.1:8897 127.0.0.1:8898')
  e=$(line_of 'systemctl start toyquant-live@testseat')
  if [ -z "$a" ] || [ -z "$b" ] || [ -z "$c" ] || [ -z "$d" ] || [ -z "$e" ] || \
     [ "$a" -ge "$b" ] || [ "$b" -ge "$c" ] || [ "$c" -ge "$d" ] || [ "$d" -ge "$e" ]; then
    echo "self-test: the restart order is wrong (stop engine=$a stop relay=$b start relay=$c wait ports=$d start engine=$e):" >&2
    cat "$scratch/calls.log" >&2; rm -rf "$scratch"; return 1
  fi
  if grep -q 'systemctl restart' "$scratch/calls.log"; then
    echo "self-test: the restart still used a concurrent restart:" >&2; cat "$scratch/calls.log" >&2; rm -rf "$scratch"; return 1
  fi
  # 2026-12-29 07:09Z: the calendar closes the seat; the precheck refuses with the reopen hour and touches NO unit
  # (no systemctl call at all), keeping the engine that was running and the stop hold. An open calendar proceeds.
  printf '#!/usr/bin/env python3\nimport sys\nprint("calendar: status=closed instrument=UP-USDT-SWAP until=2026-12-29T08:20Z reason=Copy trading maintenance")\nsys.exit(3)\n' > "$scratch/fake-calendar-closed.py"
  printf '#!/usr/bin/env python3\nprint("calendar: status=open instrument=UP-USDT-SWAP window=2026-12-29T09:00Z..11:00Z")\n' > "$scratch/fake-calendar-open.py"
  chmod +x "$scratch/fake-calendar-closed.py" "$scratch/fake-calendar-open.py"
  printf 'maintenance: []\n' > "$scratch/calendar.yaml"
  printf '2026-12-29T07:09:00Z operator fill\n' > "$scratch/stopped-testseat"
  : > "$scratch/calls-closed.log"
  ETC_DIR=$scratch OWNER_GROUP= RUNUSER= SETTLE_S=0 RELAY_WAIT_S=1 WAIT_PORTS_BIN="$scratch/fake-wait-ports-log.sh" \
    SYSTEMCTL_LOG="$scratch/calls-closed.log" SYSTEMCTL=$scratch/fake-systemctl-log.sh JOURNALCTL=/bin/echo \
    CALENDAR_GATE="$scratch/fake-calendar-closed.py" CALENDAR_FILE="$scratch/calendar.yaml" \
    bash "$0" testseat > "$scratch/out7.txt" 2>&1
  status=$?
  [ "$status" -eq 3 ] || { echo "self-test: a calendar-closed start exited $status" >&2; cat "$scratch/out7.txt" >&2; rm -rf "$scratch"; return 1; }
  grep -q 'calendar closed for testseat' "$scratch/out7.txt" || { echo "self-test: the calendar refusal was not named" >&2; cat "$scratch/out7.txt" >&2; rm -rf "$scratch"; return 1; }
  grep -q 'until=2026-12-29T08:20Z' "$scratch/out7.txt" || { echo "self-test: the reopen hour was not named" >&2; cat "$scratch/out7.txt" >&2; rm -rf "$scratch"; return 1; }
  [ ! -s "$scratch/calls-closed.log" ] || { echo "self-test: a calendar-closed start touched a unit:" >&2; cat "$scratch/calls-closed.log" >&2; rm -rf "$scratch"; return 1; }
  [ -f "$scratch/stopped-testseat" ] || { echo "self-test: a calendar-closed start cleared the stop hold" >&2; rm -rf "$scratch"; return 1; }
  ETC_DIR=$scratch OWNER_GROUP= RUNUSER= SETTLE_S=0 RELAY_WAIT_S=1 WAIT_PORTS_BIN="$scratch/fake-wait-ports-log.sh" \
    SYSTEMCTL_LOG="$scratch/calls.log" SYSTEMCTL=$scratch/fake-systemctl-log.sh JOURNALCTL=/bin/echo \
    CALENDAR_GATE="$scratch/fake-calendar-open.py" CALENDAR_FILE="$scratch/calendar.yaml" \
    bash "$0" testseat > "$scratch/out8.txt" 2>&1
  status=$?
  [ "$status" -eq 0 ] || { echo "self-test: a calendar-open start exited $status" >&2; cat "$scratch/out8.txt" >&2; rm -rf "$scratch"; return 1; }
  grep -q 'systemctl start toyquant-live@testseat' "$scratch/calls.log" || { echo "self-test: a calendar-open start did not start the engine" >&2; cat "$scratch/calls.log" >&2; rm -rf "$scratch"; return 1; }
  rm -rf "$scratch"
  echo "start_seat self-test OK (0640 on both files, the seat's own venue kept, the shared file untouched, a simulated seat refused by name, a missing seat named, a start clears a stop hold and a failed start keeps it; an active seat stops its engine before stopping/starting the relay, waits for the relay's ports, then starts the engine with no concurrent restart; a calendar-closed start refuses with the reopen hour and touches no unit, an open one starts)"
  return 0
}

if [ "${1:-}" = "--self-test" ]; then self_test; exit $?; fi

seat=${1:-}
[ -n "$seat" ] || { echo "start_seat: name a seat (or --self-test)" >&2; exit 2; }
case "$seat" in *[!a-z0-9]*) echo "start_seat: '$seat' is not a seat name" >&2; exit 2 ;; esac
do_start=1
for argument in "$@"; do [ "$argument" = "--no-start" ] && do_start=0; done
start "$seat" "$do_start"
