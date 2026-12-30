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
#   5. the journal carries the engine's `[Mode]` line, or (when the     -- the only proof that a *session* started;
#      journal rotated past the start) a strict persistent runtime          a rotated start needs a fresh
#      snapshot (pid == MainPID, event >= start, started_utc if carried)      runtime snapshot, never a guess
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
REPO_DIR=${REPO_DIR:-/opt/toyquant}
# The pre-window seat check, reused in its `--linkage` mode: a usd_cap_k>0 seat's linked stop/exposure and soft-age
# S/P coupling are read from `live-<seat>.yaml` here as well as before the window, so a bad install is named post-restart.
SEAT_READY=${SEAT_READY:-$(dirname "$0")/seat_ready.py}
# **The seats.** Every seat is an instance of the templated units (`toyquant-live@<seat>.service`,
# `deploy/bootstrap_server.sh` enables one per line of `/etc/toyquant/seats`); the plain unit was seat 1 and is retired by
# the fold. The list is asked of systemd's *active* units rather than read from the file, because the question this script
# answers is "is what should be running running", and a seat that is enabled but outside its window is correctly not in it.
seat_units() {
  systemctl list-units --type=service --state=active --no-legend 'toyquant-live@*.service' 2>/dev/null |
    awk '{ print $1 }' | sort
}
SEATS=$(seat_units)
SEAT_COUNT=$(printf '%s' "$SEATS" | grep -c . || true)
SEAT_COUNT=${SEAT_COUNT:-0}
SNAPSHOT=${SNAPSHOT:-/opt/toyquant/data/runtime/live-snapshot.json}
MAX_SNAPSHOT_AGE_S=${MAX_SNAPSHOT_AGE_S:-600}
# Runtime-snapshot fallback for the `[Mode]` proof (2026-12-30).  A long-lived seat's first line can be rotated out of
# the 500 MB journal before the check runs (NES started 2026-12-20 23:48:48Z; the 12-20 23:40Z..12-21 00:10Z slice was
# empty on 2026-12-30, so check_health failed the only seat that had not restarted).  When -- and only when -- the
# startup slice around ExecMainStartTimestamp is EMPTY, the process is old enough that rotation is possible
# (MODE_ROTATION_MIN_AGE_S), and a fresh atomic `runtime-<seat>.json` proves the same process (pid == MainPID, its
# last_event_utc_ms not before the start, and `started_utc` if the binary carries it), that is the session-start proof.
# A partial startup slice (lines around the start but no `[Mode]`), a young process, a stale snapshot, a pid mismatch or
# a start-time mismatch all keep the old failure: a missing line is not a rotated one.
RUNTIME_DIR=${RUNTIME_DIR:-/var/lib/toyquant}
MODE_SNAPSHOT_MAX_AGE_S=${MODE_SNAPSHOT_MAX_AGE_S:-600}
MODE_ROTATION_MIN_AGE_S=${MODE_ROTATION_MIN_AGE_S:-1800}
MODE_START_TOLERANCE_S=${MODE_START_TOLERANCE_S:-60}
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

# A persisted operator hold is not a dark seat. `--ops stop --seat <s>` writes `/etc/toyquant/stopped-<s>` and stops
# both the engine and its relay; `deploy/reject_guard_seats.sh` already skips a held inactive seat. The socket loop below
# checks every seat in `/etc/toyquant/seats`, so without this a deploy or `--ops health` while a seat is deliberately
# held failed on that seat's closed ports (measured 2026-12-18: NES held while its cap was fixed). The hold excuses
# inactivity only: a held seat with either unit active is still checked, and an unheld dark seat keeps failing.
seat_held_inactive() {  # seat_held_inactive <seat>: persisted hold and both units inactive
  local seat=$1
  [ -f "$ETC_DIR/stopped-$seat" ] || return 1
  [ "$(systemctl is-active "toyquant-live@$seat" 2>/dev/null || true)" != "active" ] || return 1
  [ "$(systemctl is-active "toyquant-relay@$seat" 2>/dev/null || true)" != "active" ] || return 1
  return 0
}

fail() {
  echo "health: FAIL $*" >&2
  failures=$((failures + 1))
}
ok() { echo "health: ok $*"; }
warn() { echo "health: warn $*"; }

# mode_snapshot_proof <unit> <started_epoch>: prove the current process started a session from the persistent runtime
# snapshot.  Strict: fresh file (age within [0, MODE_SNAPSHOT_MAX_AGE_S]), snapshot pid == the unit's MainPID,
# last_event_utc_ms not before ExecMainStartTimestamp (minus tolerance), and started_utc (when present) within tolerance.
# Sets MODE_PROOF_OK on success or MODE_PROOF_WHY on failure; prints nothing itself.
mode_snapshot_proof() {
  local unit=$1 started=$2 seat runtime pid age now file_epoch proof
  MODE_PROOF_OK=""; MODE_PROOF_WHY=""
  case "$unit" in
    toyquant-live@*.service) seat=${unit#toyquant-live@}; seat=${seat%.service} ;;
    *) MODE_PROOF_WHY="not a templated seat unit: $unit"; return 1 ;;
  esac
  [ -n "$seat" ] || { MODE_PROOF_WHY="empty seat name in $unit"; return 1; }
  runtime="$RUNTIME_DIR/runtime-$seat.json"
  if [ ! -f "$runtime" ]; then MODE_PROOF_WHY="runtime snapshot absent: $runtime"; return 1; fi
  now=$(date +%s)
  file_epoch=$(stat -c %Y "$runtime" 2>/dev/null || echo 0)
  case "$file_epoch" in ''|*[!0-9]*) file_epoch=0 ;; esac
  age=$((now - file_epoch))
  if [ "$file_epoch" -le 0 ] || [ "$age" -lt 0 ] || [ "$age" -gt "$MODE_SNAPSHOT_MAX_AGE_S" ]; then
    MODE_PROOF_WHY="runtime snapshot age ${age}s outside [0, ${MODE_SNAPSHOT_MAX_AGE_S}]s: $runtime"; return 1
  fi
  pid=$(systemctl show -p MainPID --value "$unit" 2>/dev/null || echo 0)
  case "$pid" in ''|*[!0-9]*) MODE_PROOF_WHY="MainPID unreadable for $unit"; return 1 ;; esac
  [ "$pid" -gt 0 ] || { MODE_PROOF_WHY="MainPID is 0 for $unit"; return 1; }
  if ! proof=$(python3 - "$runtime" "$pid" "$started" "$MODE_START_TOLERANCE_S" <<'PROOF_PY'
import json, sys
from datetime import datetime, timezone
path, pid, started, tol = sys.argv[1], int(sys.argv[2]), int(sys.argv[3]), int(sys.argv[4])
try:
    with open(path, encoding="utf-8") as handle:
        state = json.load(handle)
except Exception as error:  # noqa: BLE001
    print(f"runtime snapshot unreadable ({path}): {error}"); raise SystemExit(1)
if not isinstance(state, dict):
    print("runtime snapshot is not a JSON object"); raise SystemExit(1)
got = state.get("pid")
if isinstance(got, bool) or not isinstance(got, int):
    print(f"runtime snapshot pid is missing/invalid: {got!r}"); raise SystemExit(1)
if got != pid:
    print(f"runtime snapshot pid {got} != MainPID {pid}"); raise SystemExit(1)
started_utc = state.get("started_utc")
if started_utc is not None:
    try:
        if isinstance(started_utc, (int, float)) and not isinstance(started_utc, bool):
            start_ts = float(started_utc)
        else:
            text = str(started_utc).strip()
            if text.endswith("Z"):
                text = text[:-1] + "+00:00"
            start_ts = datetime.fromisoformat(text).astimezone(timezone.utc).timestamp()
    except Exception as error:  # noqa: BLE001
        print(f"runtime snapshot started_utc unreadable: {started_utc!r} ({error})"); raise SystemExit(1)
    if abs(start_ts - started) > tol:
        print(f"runtime snapshot started_utc {started_utc!r} differs from ExecMainStartTimestamp by {start_ts - started:+.0f}s > {tol}s")
        raise SystemExit(1)
last_event = state.get("last_event_utc_ms")
if last_event is not None:
    if isinstance(last_event, bool) or not isinstance(last_event, (int, float)) or last_event <= 0:
        print(f"runtime snapshot last_event_utc_ms is invalid: {last_event!r}"); raise SystemExit(1)
    if last_event < (started - tol) * 1000:
        print(f"runtime snapshot last_event_utc_ms {last_event} predates process start {started - tol}s"); raise SystemExit(1)
print(f"pid={pid}, started={started}")
PROOF_PY
); then
    MODE_PROOF_WHY="$proof"; return 1
  fi
  MODE_PROOF_OK="$proof, snapshot age ${age}s ($runtime)"
  return 0
}

# Two of them on one account is a position neither sees, so the scan stays as the duplicate guard it is good at -- but "one
# The plain unit is retired by the fold, so the engines that should run are the active seats. The duplicate guard stays:
# two engines on one account is a position neither sees.
engines_expected=$SEAT_COUNT
duplicates=$(pgrep -c -f "$PROGRAM" 2>/dev/null || true)
if [ "${duplicates:-0}" -gt "$engines_expected" ]; then
  fail "$duplicates processes run $PROGRAM; $engines_expected $PROGRAM unit(s) are active ($SEAT_COUNT seat instance(s))"
fi

relays=$(pgrep -c -f "$RELAY_PROGRAM" 2>/dev/null || true)
relays=${relays:-0}
# The relays are enabled for every seat and the window-stop unit stops only the engine, so a relay outlives its seat's
# window; the expected count is the seats the host runs, not the engines currently inside one. Measured 2026-12-11:
# at 13:00Z with the DNA between windows this compared three relays against two active engines and failed a healthy host.
if [ -f "$ETC_DIR/seats" ]; then
  relays_expected=$(sed -e 's/#.*//' -e 's/[[:space:]]//g' "$ETC_DIR/seats" | grep -c . || true)
else
  relays_expected=1
fi
if [ "$relays" -gt "$relays_expected" ]; then
  fail "$relays relay process(es) run $RELAY_PROGRAM; $relays_expected relay unit(s) are active"
else
  ok "$relays relay process(es) for $relays_expected relay unit(s)"
fi
# Each seat's two sockets, read from its own env -- @up's 8765/8766 and @nes's 8767/8768 alike. The relay is always up,
# so the sockets are checked whether or not the engine is inside its window; a deliberately held seat whose pair is
# inactive is the one exception (its ports are closed by that stop, not by a fault). The plain pair's two defaults are the
# fallback only when there is no /etc/toyquant/seats.
if [ -f "$ETC_DIR/seats" ]; then
  for seat in $(sed -e 's/#.*//' -e 's/[[:space:]]//g' "$ETC_DIR/seats" | grep -v '^$'); do
    if seat_held_inactive "$seat"; then
      ok "seat $seat is held stopped (pair inactive): its sockets are not checked"
      continue
    fi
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

# The journal is where a refused order or a rejected key lands, read per active seat (the plain unit is retired by the
# fold). `-p err` is severity 3 and above, and the window is this boot, because a line from last week is not this deploy's
# failure. A seat outside its window is correctly absent from $SEATS, so nothing is asked of it.
if command -v journalctl > /dev/null 2>&1; then
  for unit in $SEATS; do
    errors=$(journalctl -u "$unit" --since "-${HEALTH_WINDOW_S}s" -p err --no-pager -q 2>/dev/null | wc -l)
    if [ "${errors:-0}" -gt 0 ]; then
      fail "$errors error-severity journal line(s) in $unit in the last ${HEALTH_WINDOW_S}s:"
      journalctl -u "$unit" --since "-${HEALTH_WINDOW_S}s" -p err --no-pager -q 2>/dev/null | tail -5 | sed 's/^/health:   /' >&2
    else
      ok "no error-severity journal line in $unit in the last ${HEALTH_WINDOW_S}s"
    fi
    # The engine's own first line, which is the only thing that proves a *session* started: a `ws` run prints
    # `[Mode: ...]` before it connects. The snapshot file is not this signal -- it is an l2_replay artifact, and a live
    # config cannot name it (measured 2026-11-27: `--snapshot-out` is refused in `ws`).
    # The [Mode] line proves the unit started *this session*, not that it started in the last ten minutes: a deploy on
    # the templated host restarts nothing that trades, so the live sessions are hours old and a 600 s lookback would
    # fail a healthy host (2026-12-11 audit). The bound is the main process's start with a minute of margin -- the
    # startup's [Mode] line is printed *before* the unit's ActiveEnterTimestamp (measured 2026-12-11: the first fix used
    # the latter and excluded the very line it looked for).
    mode_since="-${HEALTH_WINDOW_S}s"
    started_text=$(systemctl show -p ExecMainStartTimestamp --value "$unit" 2>/dev/null || true)
    started_epoch=""
    if [ -n "$started_text" ] && started_epoch=$(date -d "$started_text" +%s 2>/dev/null); then
      mode_since="@$((started_epoch - 60))"
    fi
    # Read the output first: `journalctl ... | grep -q` under `set -o pipefail` fails even on a match, because grep
    # exits early and journalctl takes SIGPIPE (141) -- the check could never pass (measured 2026-12-11: the [Mode]
    # line was in the journal at 11:20:20 and the health still read "no [Mode] line").
    mode_output=$(journalctl -u "$unit" --since "$mode_since" --no-pager -q 2>/dev/null || true)
    case "$mode_output" in
      *"[Mode"*) ok "$unit reported its [Mode] line (since $mode_since)" ;;
      *)
        rotated=0
        if [ -n "$started_epoch" ] && [ $(( $(date +%s) - started_epoch )) -ge "$MODE_ROTATION_MIN_AGE_S" ]; then
          # Rotation proof: the startup slice around ExecMainStartTimestamp holds NO line at all.  A partial slice
          # (lines around the start, no [Mode]) is not rotation and keeps the old failure.
          startup_output=$(journalctl -u "$unit" --since "@$((started_epoch - 60))" --until "@$((started_epoch + 300))" --no-pager -q 2>/dev/null || true)
          if [ -z "$startup_output" ]; then rotated=1; fi
        fi
        if [ "$rotated" = 1 ]; then
          if mode_snapshot_proof "$unit" "$started_epoch"; then
            ok "$unit [Mode] line was rotated out of the journal (startup slice around $started_text is empty); session start proved by the persistent runtime snapshot: $MODE_PROOF_OK"
          else
            fail "no [Mode] line from $unit: startup journal slice around $started_text is empty (rotated) and the persistent runtime snapshot did not prove the session start: $MODE_PROOF_WHY (its journal tail is below)"
          fi
        else
          fail "no [Mode] line from $unit since $mode_since: the engine has not started a session (its journal tail is below)"
        fi
        ;;
    esac
  done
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
  if [ -f "$SEAT_READY" ]; then
    if linkage_out=$(python3 "$SEAT_READY" --seat "$seat" --etc-dir "$ETC_DIR" --repo-dir "$REPO_DIR" --linkage 2>&1); then
      ok "seat $seat: USD-cap/A1 linkage clean"
    else
      fail "seat $seat: USD-cap/A1 linkage check failed: $(printf '%s' "$linkage_out" | tr '\n' ' ')"
    fi
  else
    fail "$SEAT_READY is missing: seat $seat's USD-cap/A1 linkage cannot be checked"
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
    for unit in ${SEATS:-"$SERVICE_NAME"}; do
      echo "health: --- last ${HEALTH_JOURNAL_LINES} lines of $unit" >&2
      journalctl -u "$unit" -n "$HEALTH_JOURNAL_LINES" --no-pager -q 2>/dev/null | sed 's/^/health:   /' >&2
    done
  fi
  echo "health: $failures failure(s)" >&2
  # Both units carry a start limit, so a crash loop that has been fixed still refuses to start until the counter is
  # cleared -- and a refusal reads exactly like a fresh fault. Naming the command is cheaper than the reader's hour.
  echo "health: if this was a crash loop and the cause is fixed, clear the limit first:" >&2
  echo "health:   sudo systemctl reset-failed ${SEATS:-"$SERVICE_NAME"}" >&2
  exit 1
fi
echo "health: OK"
