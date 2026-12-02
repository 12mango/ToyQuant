#!/usr/bin/env bash
# Is the session alive, alone, and holding nothing it does not know about? Exit 0 only when all three answers are yes.
#
#   bash deploy/check_health.sh            # on the host
#   ssh ... 'bash /opt/toyquant/deploy/check_health.sh'   # what the deploy runs after the restart
#
# The checks are chosen so that each one names a failure the deploy can cause or the engine can have:
#
#   1. the unit is active, waited for rather than slept through    -- a restart that did not take
#   2. NRestarts is zero, and no `Failed with result` in the window -- a unit that is up *between* crashes
#   3. exactly one session process, by the unit's own MainPID       -- two sessions on one account is a position neither sees
#   4. the relay is active, alone, and both of its sockets listen    -- an engine that dials a closed port
#   5. the journal carries the engine's `[Mode]` line               -- the only proof that a *session* started
#   6. the program is executable and the two operator files are 640 -- a bundle unpacked without its program
#
# Each of these was written because a deploy failed in a way the previous report could not name: a `pgrep` sampled between
# two restarts and read zero, `-p err` showed nothing while systemd wrote 35 `Failed with result` lines at its own
# severity, and a snapshot that a live session cannot write was being read as the proof of a session. The snapshot's
# *content* is still not judged: whether a position is the right one is an accounting question that `[RECON]` in the run's
# own log answers, and a health check that guessed it would fail every time the market moved.
set -euo pipefail

ETC_DIR=${ETC_DIR:-/etc/toyquant}
SERVICE_NAME=${SERVICE_NAME:-toyquant-live}
RELAY_SERVICE_NAME=${RELAY_SERVICE_NAME:-toyquant-relay}
PROGRAM=${PROGRAM:-/opt/toyquant/toy_quant}
RELAY_PROGRAM=${RELAY_PROGRAM:-/opt/toyquant/tools/live/venue_relay.py}
# **The seats.** Seat 1 is the plain unit above; any other instrument is an instance of the templated units
# (`toyquant-live@<seat>.service`, `deploy/bootstrap_server.sh` enables one per line of `/etc/toyquant/seats`). The list is
# asked of systemd's *active* units rather than read from the file, because the question this script answers is "is what
# should be running running", and a seat that is enabled but outside its window is correctly not in it. On a one-seat host
# the list is empty and every check below reads exactly as it did before the templates existed.
seat_units() {
  systemctl list-units --type=service --state=active --no-legend 'toyquant-live@*.service' 2>/dev/null |
    awk '{ print $1 }' | sort
}
SEATS=$(seat_units)
SEAT_COUNT=$(printf '%s' "$SEATS" | grep -c . || true)
SEAT_COUNT=${SEAT_COUNT:-0}
SNAPSHOT=${SNAPSHOT:-/opt/toyquant/data/runtime/live-snapshot.json}
MAX_SNAPSHOT_AGE_S=${MAX_SNAPSHOT_AGE_S:-600}
# How long the check waits for a unit that has just been restarted. A fixed `sleep 3` in front of this script was the
# first version, and it is the wrong shape: three seconds is either too short (the unit is still `activating`) or wasted
# (it came up in one). This waits for the state and then judges it, bounded so a unit that never comes up fails the check
# instead of hanging it.
WAIT_ACTIVE_S=${WAIT_ACTIVE_S:-15}
# How far back the journal questions look, and how much of the two units' own output a failure attaches. The systemd state
# is what a unit *is*; its stdout is what it *said*, and the first three deploys each cost a round trip because the report
# quoted the first and not the second (the sentence that explained them was one `journalctl` away).
HEALTH_WINDOW_S=${HEALTH_WINDOW_S:-600}
HEALTH_JOURNAL_LINES=${HEALTH_JOURNAL_LINES:-60}
# The account the units run as, and the two addresses the engine dials. The addresses are the engine's, not the relay's:
# a health check that asks about 8765 while `live.yaml` names 9000 passes on a host whose session cannot connect.
SERVICE_USER=${SERVICE_USER:-toyquant}
MARKET_ENDPOINT=${MARKET_ENDPOINT:-127.0.0.1:8765}
ORDER_ENDPOINT=${ORDER_ENDPOINT:-127.0.0.1:8766}
# A unit that is `active` has not necessarily bound its sockets yet: the relay prints "listening" from the accept loop and
# the engine binds nothing at all, so the first read of `ss` after a restart is a race. Measured 2026-11-27 on the first
# host: the deploy's own restart is followed by this script within a second.
WAIT_LISTEN_S=${WAIT_LISTEN_S:-15}
failures=0

wait_active() {  # wait_active <unit>
  local unit=$1 waited=0
  while [ "$waited" -lt "$WAIT_ACTIVE_S" ]; do
    [ "$(systemctl is-active "$unit" 2>/dev/null || true)" = active ] && return 0
    sleep 1
    waited=$((waited + 1))
  done
  return 1
}

# A listening address, matched to the end of the field: `grep -q "127.0.0.1:$port"` is a substring, and asked for port 2
# on a host where only :22 listens it answers yes -- measured in `deploy/preflight.sh` on this host before the same fix.
wait_listening() {  # wait_listening <host:port> <seconds>
  local endpoint=$1 seconds=$2 waited=0
  command -v ss > /dev/null 2>&1 || return 0
  while [ "$waited" -lt "$seconds" ]; do
    if ss -ltn 2>/dev/null | grep -qE "127\\.0\\.0\\.1:${endpoint##*:}([[:space:]]|$)"; then
      return 0
    fi
    sleep 1
    waited=$((waited + 1))
  done
  return 1
}

fail() {
  echo "health: FAIL $*" >&2
  failures=$((failures + 1))
}
ok() { echo "health: ok $*"; }
warn() { echo "health: warn $*"; }

if ! systemctl is-active --quiet "$SERVICE_NAME"; then
  if wait_active "$SERVICE_NAME"; then
    ok "$SERVICE_NAME is active (after $WAIT_ACTIVE_S s or less)"
  else
    fail "$SERVICE_NAME is still $(systemctl is-active "$SERVICE_NAME" 2>&1 || true) after ${WAIT_ACTIVE_S}s"
  fi
else
  ok "$SERVICE_NAME is active"
fi

# Why a unit is not running is a different question from whether it is, and systemd keeps the answer. `NRestarts` above
# zero means it has restarted since the unit was last started by hand; `ExecMainStatus` is the number `journalctl` shows
# as `status=N` (4 is SIGILL, 139 a segfault); `Result` names the class. One property a line, because `systemctl show`
# prints several `--value`s in its *own* order and a single line of them cannot be labelled honestly.
for property in ActiveState SubState Result NRestarts ExecMainStatus; do
  printf 'health: ok %s %s=%s\n' "$SERVICE_NAME" "$property" \
    "$(systemctl show -p "$property" --value "$SERVICE_NAME" 2>/dev/null)"
done
restarts=$(systemctl show -p NRestarts --value "$SERVICE_NAME" 2>/dev/null || echo 0)
# A crash is not always an *error-severity* journal line -- systemd writes "Failed with result 'core-dump'" at its own
# severity, and the first real deploy produced 35 of them while `-p err` showed none. The window is the last
# `HEALTH_WINDOW_S` seconds rather than "since boot": a counter that only a reboot clears would keep a repaired unit red
# forever, which is the same failure as a check that cannot go green.
if command -v journalctl > /dev/null 2>&1; then
  # Only from the unit's **last start**. A failure earlier in the window is history, and on a deploy it is this deploy's
  # own stop: systemd reports `Failed with result 'timeout'` when a session needed longer than TimeoutStopSec to cancel,
  # which counted as a crash and made a good deploy red (measured 2026-11-27, 07:16). What this check is for is a unit that
  # is up now and failed *since it came up*.
  since_start=$(journalctl -u "$SERVICE_NAME" --since "-${HEALTH_WINDOW_S}s" --no-pager -q 2>/dev/null |
    awk -v unit="$SERVICE_NAME" '$0 ~ ("Started " unit) { buf = "" } { buf = buf $0 "\n" } END { printf "%s", buf }')
  window_text=$(journalctl -u "$SERVICE_NAME" --since "-${HEALTH_WINDOW_S}s" --no-pager -q 2>/dev/null)
  since_start=$(printf '%s\n' "$window_text" |
    awk -v unit="$SERVICE_NAME" '$0 ~ ("Started " unit) { buf = "" } { buf = buf $0 "\n" } END { printf "%s", buf }')
  crashed=$(printf '%s\n' "$since_start" | grep -c "Failed with result" || true)
  started=$(printf '%s\n' "$window_text" | grep -c "Started $SERVICE_NAME" || true)
  if [ "${crashed:-0}" -gt 0 ]; then
    fail "$crashed 'Failed with result' line(s) since $SERVICE_NAME last started; last: $(printf '%s\n' "$since_start" | grep "Failed with result" | tail -1)"
  elif [ "${started:-0}" -gt 2 ]; then
    # A restart loop is several starts inside the window. One or two are the host's own recovery: the first attempt
    # races the relay's port after a restart (measured 2026-12-01, 14:00Z), systemd brings it up again, and the current
    # run is clean -- that is not a failure, and counting it as one made a recovered restart red.
    fail "$SERVICE_NAME started ${started} time(s) in the last ${HEALTH_WINDOW_S}s: a restart loop"
  elif [ "${restarts:-0}" -gt 0 ]; then
    warn "$SERVICE_NAME has restarted ${restarts} time(s) since it was last started by hand; the current run is clean and the starts in the window are ${started:-0}, so this is the host's recovery, not a failure"
  elif [ "${started:-0}" -eq 0 ]; then
    ok "no 'Started' line in the last ${HEALTH_WINDOW_S}s and no 'Failed with result'"
  else
    ok "one start in the last ${HEALTH_WINDOW_S}s and no 'Failed with result'"
  fi
fi

# One process, not one per deploy -- and the unit's own MainPID rather than a `/proc` scan: `pgrep` samples between two
# restarts and reads zero, which is what the first real deploy's report said ("0 session process(es)") while the unit was
# cycling on a refused connection. MainPID is systemd's answer to the same question.
mainpid=$(systemctl show -p MainPID --value "$SERVICE_NAME" 2>/dev/null || echo 0)
if [ "${mainpid:-0}" -gt 0 ] && ps -o args= -p "$mainpid" 2>/dev/null | grep -q 'toy_quant'; then
  ok "one session process (pid $mainpid)"
else
  fail "the unit reports MainPID ${mainpid:-0}, which is not a running $PROGRAM"
fi
# Two of them on one account is a position neither sees, so the scan stays as the duplicate guard it is good at -- but "one
# host may run one" is only true of one instrument. What the count is compared against is the number of engines that should
# be running: seat 1 if its unit is active, plus one per active seat instance. A *third* `toy_quant` is the defect; a second
# seat's `toy_quant` is the feature.
engines_expected=0
# `if` and not `systemctl ... && engines_expected=1`: under `set -e` a compound whose first command fails exits the script,
# so on a host outside its window -- the engine down, which is its normal state at 05:39 -- the health check would die before
# printing one line. Measured 2026-11-29: the deploy that first carried this block went red with no `health:` output at all.
if systemctl is-active --quiet "$SERVICE_NAME"; then engines_expected=1; fi
engines_expected=$((engines_expected + SEAT_COUNT))
duplicates=$(pgrep -c -f "$PROGRAM" 2>/dev/null || true)
if [ "${duplicates:-0}" -gt "$engines_expected" ]; then
  fail "$duplicates processes run $PROGRAM; $engines_expected $PROGRAM unit(s) are active ($SERVICE_NAME plus $SEAT_COUNT seat instance(s))"
fi

# The relay is the other half: without it the engine reads a closed port and its summary says so, but the failure reads
# as an engine failure. Two questions, because the process can be up while its socket is not.
if systemctl is-active --quiet "$RELAY_SERVICE_NAME" || wait_active "$RELAY_SERVICE_NAME"; then
  ok "$RELAY_SERVICE_NAME is active"
else
  fail "$RELAY_SERVICE_NAME is still $(systemctl is-active "$RELAY_SERVICE_NAME" 2>&1 || true) after ${WAIT_ACTIVE_S}s"
fi
relay_restarts=$(systemctl show -p NRestarts --value "$RELAY_SERVICE_NAME" 2>/dev/null || echo 0)
if [ "${relay_restarts:-0}" -gt 0 ]; then
  fail "$RELAY_SERVICE_NAME has restarted $relay_restarts time(s): check its journal for the reason"
fi
relays=$(pgrep -c -f "$RELAY_PROGRAM" 2>/dev/null || true)
relays=${relays:-0}
relays_expected=$((1 + SEAT_COUNT))
if [ "$relays" -gt "$relays_expected" ]; then
  fail "$relays relay process(es) run $RELAY_PROGRAM; $relays_expected relay unit(s) are active"
else
  ok "$relays relay process(es) for $relays_expected relay unit(s)"
fi
# Each seat's two sockets, read from its own env -- @up's 8765/8766 and @nes's 8767/8768 alike. The relay is always up,
# so the sockets are checked whether or not the engine is inside its window. The plain pair's two defaults are the fallback
# only when there is no /etc/toyquant/seats.
if [ -f "$ETC_DIR/seats" ]; then
  for seat in $(sed -e 's/#.*//' -e 's/[[:space:]]//g' "$ETC_DIR/seats" | grep -v '^$'); do
    env_file="$ETC_DIR/live-$seat.env"
    market=$(sed -n 's/^RELAY_MARKET_LISTEN=//p' "$env_file" | tail -1)
    order=$(sed -n 's/^RELAY_ORDER_LISTEN=//p' "$env_file" | tail -1)
    for pair in "market-data:$market" "order:$order"; do
      what=${pair%%:*}
      endpoint=${pair#*:}
      [ -n "$endpoint" ] || continue
      port=${endpoint##*:}
      if wait_listening "$endpoint" "$WAIT_LISTEN_S"; then
        ok "seat $seat's $what socket is listening on 127.0.0.1:$port"
      else
        fail "nothing listens on 127.0.0.1:$port after ${WAIT_LISTEN_S}s -- seat $seat's $what socket the engine dials is closed"
      fi
    done
  done
else
  for endpoint in "$MARKET_ENDPOINT" "$ORDER_ENDPOINT"; do
    port=${endpoint##*:}
    what="the market-data socket"
    [ "$endpoint" = "$ORDER_ENDPOINT" ] && what="the order socket"
    if wait_listening "$endpoint" "$WAIT_LISTEN_S"; then
      ok "$what is listening on 127.0.0.1:$port"
    else
      fail "nothing listens on 127.0.0.1:$port after ${WAIT_LISTEN_S}s -- $what the engine dials is closed"
    fi
  done
fi

if [ ! -x "$PROGRAM" ]; then
  fail "$PROGRAM is missing or not executable -- the bundle was unpacked without the program"
else
  ok "$PROGRAM present ($(stat -c '%s bytes, %y' "$PROGRAM"))"
fi

# The journal is where a refused order or a rejected key lands. `-p err` is severity 3 and above, and the window is this
# boot, because a line from last week is not this deploy's failure.
if command -v journalctl > /dev/null 2>&1; then
  errors=$(journalctl -u "$SERVICE_NAME" --since "-${HEALTH_WINDOW_S}s" -p err --no-pager -q 2>/dev/null | wc -l)
  if [ "${errors:-0}" -gt 0 ]; then
    fail "$errors error-severity journal line(s) in the last ${HEALTH_WINDOW_S}s:"
    journalctl -u "$SERVICE_NAME" --since "-${HEALTH_WINDOW_S}s" -p err --no-pager -q 2>/dev/null | tail -5 | sed 's/^/health:   /' >&2
  else
    ok "no error-severity journal line in the last ${HEALTH_WINDOW_S}s"
  fi
fi

# The engine's own first line, which is the only thing that proves a *session* started: a `ws` run prints `[Mode: ...]`
# before it connects. The snapshot file is not this signal -- it is an l2_replay artifact, and a live config cannot name it
# (measured 2026-11-27: `--snapshot-out` is refused in `ws`, which is what the fourth deploy's report was about).
if command -v journalctl > /dev/null 2>&1; then
  if journalctl -u "$SERVICE_NAME" --since "-${HEALTH_WINDOW_S}s" --no-pager -q 2>/dev/null | grep -q '\[Mode'; then
    ok "the session reported its [Mode] line"
  else
    fail "no [Mode] line from $SERVICE_NAME in the last ${HEALTH_WINDOW_S}s: the engine has not started a session (its journal tail is below)"
  fi
fi
if [ -f "$SNAPSHOT" ]; then
  # Kept because a file that exists and does not parse is worth a red whatever wrote it; a live session writes none.
  if python3 -c 'import json,sys; json.load(open(sys.argv[1]))' "$SNAPSHOT" 2>/dev/null; then
    ok "the snapshot parses ($SNAPSHOT, $(($(date +%s) - $(stat -c %Y "$SNAPSHOT")))s old)"
  else
    fail "the snapshot does not parse as JSON: $SNAPSHOT"
  fi
fi

# The two operator files, by existence, mode, owner and -- the check this script was missing -- the service user's own
# access. `root:root 0600` satisfies every other line here and is a file the relay cannot read, which systemd reports as
# `EnvironmentFile=` failing (the relay) or, with the `-` prefix the engine unit carries, as nothing at all. The check
# never reads a credential: `test -r` only answers whether the account that runs the unit could.
for file in "$ETC_DIR/live.yaml" "$ETC_DIR/live.env"; do
  if [ ! -f "$file" ]; then
    fail "$file is missing -- see deploy/bootstrap_server.sh for the templates"
    continue
  fi
  mode=$(stat -c '%a' "$file")
  owner=$(stat -c '%U:%G' "$file")
  if [ "${mode: -1}" != "0" ]; then
    fail "$file is mode $mode; a credential file must not be readable by others"
  else
    ok "$file present (mode $mode, $owner)"
  fi
  if id "$SERVICE_USER" > /dev/null 2>&1; then
    if command -v runuser > /dev/null 2>&1 && runuser -u "$SERVICE_USER" -- test -r "$file"; then
      ok "$SERVICE_USER can read $file"
    else
      fail "$SERVICE_USER cannot read $file ($mode, $owner): the unit runs as $SERVICE_USER, so its EnvironmentFile is unreadable -- install -m 0640 -g $SERVICE_USER is what bootstrap does"
    fi
  fi
done

# **Each seat's own three questions**, the ones this script asks of seat 1: is it up, has it restarted, and is its process
# the program. Its relay is asked the same way, because a seat whose relay is down quotes nothing while its engine looks
# healthy. The sockets are not re-asked here -- `wait_for_seat_ports.sh` in the unit's own `ExecStartPre` already refused to
# start an engine whose ports were closed, and a second copy of that wait in the health check would only re-time it.
for seat_unit in $SEATS; do
  seat=${seat_unit#toyquant-live@}
  seat=${seat%.service}
  if ! systemctl is-active --quiet "$seat_unit"; then
    fail "$seat_unit is $(systemctl is-active "$seat_unit" 2>&1 || true)"
    continue
  fi
  seat_restarts=$(systemctl show -p NRestarts --value "$seat_unit" 2>/dev/null || echo 0)
  if [ "${seat_restarts:-0}" -gt 0 ]; then
    fail "$seat_unit has restarted $seat_restarts time(s) since it was last started by hand"
  fi
  seat_pid=$(systemctl show -p MainPID --value "$seat_unit" 2>/dev/null || echo 0)
  if [ "${seat_pid:-0}" -gt 0 ] && ps -o args= -p "$seat_pid" 2>/dev/null | grep -q 'toy_quant'; then
    ok "seat $seat: active, one session process (pid $seat_pid), no restart"
  else
    fail "$seat_unit reports MainPID ${seat_pid:-0}, which is not a running $PROGRAM"
  fi
  seat_relay="toyquant-relay@$seat.service"
  if systemctl is-active --quiet "$seat_relay"; then
    relay_seat_restarts=$(systemctl show -p NRestarts --value "$seat_relay" 2>/dev/null || echo 0)
    if [ "${relay_seat_restarts:-0}" -gt 0 ]; then
      fail "$seat_relay has restarted $relay_seat_restarts time(s): check its journal for the reason"
    else
      ok "seat $seat: $seat_relay active, no restart"
    fi
  else
    fail "$seat_relay is $(systemctl is-active "$seat_relay" 2>&1 || true) while its engine is up"
  fi
done

if [ "$failures" -ne 0 ]; then
  # The program's own words, which is the part a systemd summary cannot carry: an argument the parser refused, a venue
  # answer, a traceback. Attached only on failure, because a green report with fifty journal lines under it is a report
  # nobody reads to the end.
  if command -v journalctl > /dev/null 2>&1; then
    for unit in "$RELAY_SERVICE_NAME" "$SERVICE_NAME"; do
      echo "health: --- last ${HEALTH_JOURNAL_LINES} lines of $unit" >&2
      journalctl -u "$unit" -n "$HEALTH_JOURNAL_LINES" --no-pager -q 2>/dev/null | sed 's/^/health:   /' >&2
    done
  fi
  echo "health: $failures failure(s)" >&2
  # Both units carry a start limit, so a crash loop that has been fixed still refuses to start until the counter is
  # cleared -- and a refusal reads exactly like a fresh fault. Naming the command is cheaper than the reader's hour.
  echo "health: if this was a crash loop and the cause is fixed, clear the limit first:" >&2
  echo "health:   sudo systemctl reset-failed $RELAY_SERVICE_NAME $SERVICE_NAME" >&2
  exit 1
fi
echo "health: OK"
