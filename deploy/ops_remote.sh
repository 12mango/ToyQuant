#!/usr/bin/env bash
# The body of every `ops.yml` action: the remote half of the dispatch menu, in one tracked script.
#
# It is here rather than inline in the workflow because GitHub counts a step's script against a 21,000-character
# expression limit, and on 2026-12-01 the inline heredoc reached 24,901 characters: every dispatch answered
# `422 ... Exceeded max expression length 21000` and *nothing* ran, the 04:40Z checkpoint included. A branch added
# between windows was enough to push it over -- the failure is not the branch, it is the shape.
#
#   ACTION=... LINES=... KEY=... ... bash ops_remote.sh      # the ssh line carries the inputs, this file the branches
#
# The SSH account runs it, and every branch that needs root says `sudo` itself. Its exit status is the action's.
# `predeploy.sh` parses this file with `bash -n`; `check_deploy.py`'s ops-actions rule names it and refuses a workflow
# step that grows back past the ceiling.
set -uo pipefail
set -uo pipefail
echo "action=$ACTION host=$(hostname) $(date -u '+%Y-%m-%dT%H:%M:%SZ')"
# The tool is the workflow's own copy (the step above), not the host's: an action must be able to run the fix it
# was written with. `okx_probe.py` reads the credentials out of `/etc/toyquant/live.env` itself when the
# environment carries none, which is why `sudo` with no sourced file is the whole invocation.
TOOL=/tmp/toyquant-okx-probe.py
# Every action that names an instrument asks the seat, not the shared file: `live.env` carries seat 1's
# RELAY_INSTRUMENT, and reading it for another seat answered about the wrong instrument (measured 2026-12-01).
# `1` is seat 1, the same spelling `seat_inventory.sh` uses in its table. The read is before the first use of
# `$FACTS`: with `set -u`, a use above this assignment is an unbound-variable exit (measured 2026-12-01, the first
# dispatch after the body became a tracked script).
# The facts read is one seat's: a comma list (`--ops seat up,nes`) names several, and the inventory's `--facts` takes
# one name -- a list used to print `live-up,nes.env is missing` on every multi-seat dispatch (2026-12-09). The first
# name is the account's anchor instrument; the branch's own probes name each seat separately.
# The host's seats are the only place the session names are written down; the fold retired the plain seat 1, so a
# no-seat default of 1 read an absent `/etc/toyquant/live-1.env`, fell back to BTC and let a no-seat stop/flatten act on
# the retired plain units while reporting success (2026-12-11 audit). Reads default to the first listed seat; the
# destructive branches refuse without one and name the list.
SEAT_LIST=$(sudo sed -e 's/#.*//' -e 's/[[:space:]]//g' /etc/toyquant/seats 2>/dev/null | grep -v '^$' || true)
FIRST_SEAT=${SEAT:-$(printf '%s\n' "$SEAT_LIST" | head -1)}
FIRST_SEAT=${FIRST_SEAT:-1}
FIRST_SEAT=${FIRST_SEAT%%,*}
FACTS=$(sudo bash /tmp/toyquant-seat-inventory.sh --facts "$FIRST_SEAT" 2>&1) || true
INST=$(printf '%s\n' "$FACTS" | sed -n 's/^instrument=//p')
# The instrument is the relay's, read from the operator's file: the tool's own default is BTC, and a status
# that reports another instrument's position is a report about nothing. An empty answer is said out loud
# rather than silently defaulted.
printf '%s\n' "$FACTS" | sed 's/^/  /'
if [ -z "$INST" ]; then
  echo "ops: no RELAY_INSTRUMENT for seat '${FIRST_SEAT}'; the venue probes below will refuse rather than guess" >&2
fi
probe() {
  # The tool's own default is BTC-USDT-SWAP, and a position read that names another instrument is a report about
  # nothing (and a no-seat flatten that closes BTC's zero position is a green no-op on a live account).
  if [ -z "$INST" ]; then
    echo "probe: no instrument for seat '${FIRST_SEAT:-?}'; refusing to fall back to the tool's default" >&2
    return 1
  fi
  sudo env INST_ID="$INST" python3 "$TOOL" "$1" 2>&1 | tail -10 || true
}
# The seat instances too: the list the bootstrap reads is the only place their names are written down, and a
# seat whose unit failed has to be nameable from here -- otherwise the only way to see it is to already know
# what to look for. Built before the case so both `status` and `tail-logs` read the same list. The existence
# test is `sudo test -f`, not `[ -f ]`: `/etc/toyquant` is 0750 root:toyquant and the SSH account cannot
# traverse it unprivileged -- measured 2026-11-29, when the plain `-f` read the list as empty and a failed
# seat stayed invisible through the very action written to show it.
SEAT_UNITS=""
if sudo test -f /etc/toyquant/seats; then
  for seat in $(sudo sed -e 's/#.*//' -e 's/[[:space:]]//g' /etc/toyquant/seats 2>/dev/null | grep -v '^$'); do
    SEAT_UNITS="$SEAT_UNITS toyquant-relay@$seat toyquant-live@$seat"
  done
fi
# The venue calendar gate the live unit runs as its own ExecStartPre (`--config ... --calendar /etc/toyquant/calendar.yaml`).
# `--status` is the one-line precheck added for the 2026-12-29 copy-trading maintenance: at 07:09Z `--ops restart --seat up`
# restarted into the gate, the unit's ExecStartPre exited 3, the start limit tripped and UP stayed down until 12:31Z. A
# restart/start now refuses before touching a unit and names the hour the gate reopens; read actions print the same line.
CALENDAR_GATE=${CALENDAR_GATE:-$(if sudo test -f /opt/toyquant/tools/live/calendar_gate.py; then echo /opt/toyquant/tools/live/calendar_gate.py; else echo /tmp/toyquant-calendar-gate.py; fi)}
CALENDAR_FILE=${CALENDAR_FILE:-/etc/toyquant/calendar.yaml}
calendar_status() {  # calendar_status <seat>: the gate's one status line; exit 0 open, 3 closed, other = check refused
  local seat=$1
  if ! sudo test -f "$CALENDAR_GATE" || ! sudo test -f "$CALENDAR_FILE"; then
    echo "calendar: no gate/calendar on the host ($CALENDAR_GATE / $CALENDAR_FILE)"
    return 0
  fi
  sudo python3 "$CALENDAR_GATE" --config "/etc/toyquant/live-$seat.yaml" --calendar "$CALENDAR_FILE" --status 2>&1
}
calendar_precheck() {  # calendar_precheck <seat>: refuse a maintenance/start action while the calendar closes the seat
  local seat=$1 out rc
  out=$(calendar_status "$seat"); rc=$?
  case "$rc" in
    0) return 0 ;;
    3) echo "calendar closed for $seat: $out"
       echo "calendar: no unit touched -- retry after the until above"
       return 3 ;;
    *) echo "calendar check refused for $seat (rc=$rc): $out; no unit touched" >&2
       return "$rc" ;;
  esac
}

# ---- the restart open-state guard (2026-12-30 ledger-break incident; R4 Phase A fail-closed fix) -------------------
# `restart` may not run over a position or resting order: restarting an active seat on 2026-12-30 03:26 HKT orphaned
# fills and broke the UP/AEON ledgers. The 8bb3d7d guard refused only an ACTIVE seat, read pending through `grep -c`
# (a failed query read as 0), ignored non-active units, and parsed only the first name of a comma list. This version:
#   * always queries the venue for the target seat, whatever the unit state (no "inactive means skip");
#   * fails closed on ANY position/pending query error, unparseable answer, instrument mismatch or unknown instrument,
#     regardless of what the other query said;
#   * refuses when position != 0 or pending != 0 in any unit state;
#   * refuses a comma list / non-seat name before any probe (a restart is one seat);
#   * keeps exit 9 and the existing `restart: REFUSED <seat>: active with position='...' pending=...` message for an
#     active seat with open state;
#   * treats ALLOW_OPEN=1 as an audited override: it requires ALLOW_OPEN_REASON, appends a who/why/target/state/position/
#     pending record to $RG_OPEN_AUDIT_LOG (default /var/lib/toyquant/restart-allow-open.log), and prints it.
# The command paths are env-overridable so the R4 self-test harness can run this exact function with stubs; every
# default is the production path. `restart-check` runs the same function read-only and touches no unit.
RG_SUDO=${RG_SUDO-sudo}
RG_SYSTEMCTL=${RG_SYSTEMCTL:-systemctl}
RG_SEAT_INVENTORY=${RG_SEAT_INVENTORY:-/tmp/toyquant-seat-inventory.sh}
RG_OKX_PROBE=${RG_OKX_PROBE:-${TOOL:-/tmp/toyquant-okx-probe.py}}
RG_OPEN_AUDIT_LOG=${RG_OPEN_AUDIT_LOG:-/var/lib/toyquant/restart-allow-open.log}
# Phase 3 (stateless Exchange-SSOT start): the seat's live yaml is where `starting_position` is declared. Env-overridable
# so a self-test harness can pin the adopted policy without a host; absent/unreadable is `flat` (the engine's default).
RG_ETC_DIR=${RG_ETC_DIR:-/etc/toyquant}

rg_unit_state() {  # rg_unit_state <seat>: systemd's ActiveState for the seat's engine (never fails the caller)
  $RG_SUDO $RG_SYSTEMCTL is-active "toyquant-live@$1" 2>/dev/null || true
}

rg_instrument() {  # rg_instrument <seat>: the seat's RELAY_INSTRUMENT (or live yaml symbol), empty when unknown
  $RG_SUDO bash "$RG_SEAT_INVENTORY" --facts "$1" 2>/dev/null | sed -n 's/^instrument=//p' | head -1
}

rg_starting_position() {  # rg_starting_position <seat>: the live yaml's starting_position, `flat` when absent
  local seat=$1 yaml value
  yaml="$RG_ETC_DIR/live-$seat.yaml"
  if [ ! -f "$yaml" ] && [ "$seat" = "1" ] && [ -f "$RG_ETC_DIR/live.yaml" ]; then
    yaml="$RG_ETC_DIR/live.yaml"
  fi
  value=$($RG_SUDO sed -n 's/^[[:space:]]*starting_position:[[:space:]]*//p' "$yaml" 2>/dev/null | head -1 | tr -d '"\r')
  printf '%s' "${value:-flat}"
}

rg_audit_allow_open() {  # rg_audit_allow_open <seat> <mode> <state> <position> <pending> <reason>
  local seat=$1 mode=$2 state=$3 pos=$4 pend=$5 reason=$6 actor login host ssh run line
  actor=${ACTOR:-${GITHUB_ACTOR:-}}
  [ -n "$actor" ] || actor=${SUDO_USER:-${USER:-unknown}}
  login=${LOGNAME:-${USER:-unknown}}
  host=$(hostname 2>/dev/null || echo unknown)
  ssh=${SSH_CONNECTION:-none}
  run=${RUN_ID:-${GITHUB_RUN_ID:-none}}
  line=$(printf 'ts=%s event=allow_open mode=%s seat=%s state=%s position=%s pending=%s reason=%q actor=%s login=%s run=%s host=%s ssh=%q' \
    "$(date -u +%Y-%m-%dT%H:%M:%SZ)" "$mode" "$seat" "$state" "$pos" "$pend" "$reason" "$actor" "$login" "$run" "$host" "$ssh")
  $RG_SUDO mkdir -p "$(dirname "$RG_OPEN_AUDIT_LOG")" 2>/dev/null || true
  # Fail closed: an override that cannot be written to the audit log is not an audited override. The caller refuses.
  if ! printf '%s\n' "$line" | $RG_SUDO tee -a "$RG_OPEN_AUDIT_LOG" >/dev/null 2>&1; then
    echo "restart: ALLOW_OPEN audit could not be written: $RG_OPEN_AUDIT_LOG" >&2
    return 1
  fi
  $RG_SUDO chmod 0640 "$RG_OPEN_AUDIT_LOG" 2>/dev/null || true
  echo "restart: ALLOW_OPEN audited: $line"
  return 0
}

restart_open_guard() {  # restart_open_guard <raw-seat> <restart|check>: 0 = safe/overridden, 9 = refused (no unit touched)
  local raw=${1:-up} mode=${2:-restart} seat state inst tmp pos_rc pend_rc parsed rg_error rg_pos rg_pend
  local reason="" active=0 allow_open=${ALLOW_OPEN:-} allow_reason=${ALLOW_OPEN_REASON:-} who pos_disp pend_disp
  local rg_pos_mode="" rg_adopt_suffix="" rg_adopt_hint=""
  # One seat per restart. A comma list is the `--ops seat` renderer's input, never a restart's: the 8bb3d7d guard took
  # the first name and the branch then passed the whole list to systemctl. Refuse before any probe or unit call.
  case "$raw" in
    *[!a-z0-9]*)
      echo "restart: REFUSED ${raw}: a seat is lower-case letters and digits, and a restart takes ONE seat (comma lists are not accepted)." >&2
      echo "restart: no unit touched; dispatch each seat separately." >&2
      return 9
      ;;
  esac
  seat=$raw
  # Phase 3 adopted-start policy: the guard stays fail-closed on ANY open or unknown venue state (a restart over an
  # active seat is never the adopted path). What changes is the operator's route: when the seat's live yaml says
  # `starting_position: venue-adopted`, the way to start on the carried position is `--ops seat-start` from stopped
  # (the engine cancels only this instrument's pending, confirms pending 0, bounds q and adopts it), so the refusal
  # says so and names the mode; a flat seat keeps its exact old lines.
  rg_pos_mode=$(rg_starting_position "$seat")
  if [ "$rg_pos_mode" = "venue-adopted" ]; then
    rg_adopt_suffix=" starting_position=venue-adopted"
    rg_adopt_hint="this seat is starting_position=venue-adopted: use --ops seat-start from stopped (the engine adopts the venue position at start after cancelling only this instrument's pending and bounding q); restart over an active/open seat is not the adopted path."
  fi
  state=$(rg_unit_state "$seat")
  [ -n "$state" ] || state="unknown"
  [ "$state" = "active" ] && active=1
  inst=$(rg_instrument "$seat")
  rg_error=""; rg_pos=""; rg_pend=""
  if [ -z "$inst" ] || [ "$inst" = "?" ]; then
    rg_error="instrument-unknown"
  else
    tmp=$(mktemp -d 2>/dev/null) || { echo "restart: REFUSED $seat: cannot create a temp dir for the venue reads; fail-closed, no unit touched." >&2; return 9; }
    $RG_SUDO env INST_ID="$inst" python3 "$RG_OKX_PROBE" position > "$tmp/pos.json" 2>/dev/null; pos_rc=$?
    $RG_SUDO env INST_ID="$inst" python3 "$RG_OKX_PROBE" pending > "$tmp/pend.json" 2>/dev/null; pend_rc=$?
    parsed=$(python3 - "$tmp/pos.json" "$pos_rc" "$tmp/pend.json" "$pend_rc" "$inst" <<'RGPY'
import json
import sys

pos_path, pos_rc, pend_path, pend_rc, inst = sys.argv[1], int(sys.argv[2]), sys.argv[3], int(sys.argv[4]), sys.argv[5]


def load(path, rc, cmd):
    if rc != 0:
        return None, f"{cmd}-query-exit-{rc}"
    try:
        with open(path, encoding="utf-8") as handle:
            data = json.load(handle)
    except Exception:
        return None, f"{cmd}-query-unparseable"
    if not isinstance(data, dict) or data.get("cmd") != cmd:
        return None, f"{cmd}-query-unexpected-shape"
    if str(data.get("instId") or "") != inst:
        return None, f"{cmd}-query-instrument-mismatch"
    rows = data.get("rows")
    if not isinstance(rows, list):
        return None, f"{cmd}-query-missing-rows"
    return rows, ""


prows, perr = load(pos_path, pos_rc, "position")
drows, derr = load(pend_path, pend_rc, "pending")
errors = []
position = None
pending = None
if perr:
    errors.append(perr)
else:
    try:
        if any(not isinstance(row, dict) or "pos" not in row for row in prows):
            raise ValueError
        position = sum(float(row.get("pos") or 0) for row in prows)
    except (TypeError, ValueError):
        errors.append("position-query-bad-row")
if derr:
    errors.append(derr)
else:
    if any(not isinstance(row, dict) or not row.get("ordId") for row in drows):
        errors.append("pending-query-bad-row")
    else:
        pending = len(drows)
# A failed query still reports the other side when it was known, so the refusal names what was read and what was not
# (e.g. position=0 with pending unknown, or position unknown with pending=0); the guard refuses on any `error=`.
if errors:
    print("error=" + ",".join(errors))
if position is not None:
    print(f"position={position:g}")
if pending is not None:
    print(f"pending={pending}")
RGPY
)
    rm -rf "$tmp"
    while IFS='=' read -r k v; do
      case "$k" in
        error) rg_error=${rg_error:+$rg_error,}$v ;;
        position) rg_pos=$v ;;
        pending) rg_pend=$v ;;
      esac
    done <<< "$parsed"
  fi
  # Known, flat, order-free: the only state a restart may proceed on without an audited override.
  if [ -z "$rg_error" ] && [ "$rg_pos" = "0" ] && [ "$rg_pend" = "0" ]; then
    if [ -n "$allow_open" ]; then
      if [ -z "$allow_reason" ]; then
        echo "restart: REFUSED $seat: ALLOW_OPEN=1 requires ALLOW_OPEN_REASON=\"<who approved and why>\"; no unit touched." >&2
        [ "$mode" = "check" ] && echo "restart-check: REFUSED seat=$seat state=$state (ALLOW_OPEN without reason; no unit touched)" >&2
        return 9
      fi
      if ! rg_audit_allow_open "$seat" "$mode" "$state" "$rg_pos" "$rg_pend" "$allow_reason"; then
        echo "restart: REFUSED $seat: ALLOW_OPEN audit could not be written to $RG_OPEN_AUDIT_LOG; override refused (fail-closed)." >&2
        [ "$mode" = "check" ] && echo "restart-check: REFUSED seat=$seat state=$state (ALLOW_OPEN audit failed; no unit touched)" >&2
        return 9
      fi
    fi
    if [ "$mode" = "check" ]; then
      echo "restart-check: ALLOWED seat=$seat state=$state position=0 pending=0$rg_adopt_suffix"
    else
      echo "restart: guard OK $seat: state=$state position=0 pending=0$rg_adopt_suffix"
    fi
    return 0
  fi
  # Refused: everything unknown or open needs proof. An ALLOW_OPEN override is audited before it proceeds.
  if [ -n "$allow_open" ]; then
    if [ -z "$allow_reason" ]; then
      echo "restart: REFUSED $seat: ALLOW_OPEN=1 requires ALLOW_OPEN_REASON=\"<who approved and why>\"; no unit touched." >&2
      rg_audit_allow_open "$seat" "$mode" "$state" "${rg_pos:-?}" "${rg_pend:-?}" "denied:missing-ALLOW_OPEN_REASON" || true
      [ "$mode" = "check" ] && echo "restart-check: REFUSED seat=$seat state=$state position='${rg_pos:-?}' pending='${rg_pend:-?}' (ALLOW_OPEN without reason; no unit touched)" >&2
      return 9
    fi
    if ! rg_audit_allow_open "$seat" "$mode" "$state" "${rg_pos:-?}" "${rg_pend:-?}" "$allow_reason"; then
      echo "restart: REFUSED $seat: ALLOW_OPEN audit could not be written to $RG_OPEN_AUDIT_LOG; override refused (fail-closed)." >&2
      [ "$mode" = "check" ] && echo "restart-check: REFUSED seat=$seat state=$state (ALLOW_OPEN audit failed; no unit touched)" >&2
      return 9
    fi
    echo "restart: ALLOW_OPEN override $seat: state=$state position=${rg_pos:-?} pending=${rg_pend:-?}; proceeding because ALLOW_OPEN_REASON was given (unsafe; audited)." >&2
    [ "$mode" = "check" ] && echo "restart-check: ALLOWED seat=$seat state=$state by ALLOW_OPEN override (would restart; this check touches no unit)"
    return 0
  fi
  pos_disp=${rg_pos:-?}; pend_disp=${rg_pend:-?}
  if [ "$active" = 1 ]; then who="active"; else who="state=$state"; fi
  if [ -n "$rg_error" ]; then
    echo "restart: REFUSED $seat: $who ${rg_error}; position='${pos_disp}' pending='${pend_disp}'; a restart cannot be proved safe while a venue query is unknown (fail-closed)." >&2
    echo "restart: no unit touched; prove the venue read (--ops status --seat $seat) before retrying; or ALLOW_OPEN=1 ALLOW_OPEN_REASON=\"<who approved and why>\" to override (unsafe; audited)." >&2
  else
    echo "restart: REFUSED $seat: $who with position='${pos_disp}' pending=${pend_disp}; a restart over open state can orphan orders/fills and break the ledger." >&2
    echo "restart: flush first: --ops stop --seat $seat -> cancel -> flatten -> unlock -> seat-start; or ALLOW_OPEN=1 to override (unsafe)." >&2
    echo "restart: ALLOW_OPEN=1 now requires ALLOW_OPEN_REASON=\"<who approved and why>\"; the override is written to the audit log (unsafe)." >&2
  fi
  [ -n "$rg_adopt_hint" ] && echo "restart: $rg_adopt_hint" >&2
  [ "$mode" = "check" ] && echo "restart-check: REFUSED seat=$seat state=$state position='${pos_disp}' pending='${pend_disp}' (no unit touched)$rg_adopt_suffix" >&2
  return 9
}

case "$ACTION" in
  status)
    for unit in toyquant-relay toyquant-live toyquant-guard.timer toyquant-gate-patrol.timer toyquant-report.timer \
                 toyquant-calendar.timer $SEAT_UNITS; do
      printf '%s: %s\n' "$unit" "$(systemctl is-active "$unit" 2>&1 || true)"
      for prop in SubState Result NRestarts ExecMainStatus; do
        printf '  %s=%s\n' "$prop" "$(systemctl show -p "$prop" --value "$unit" 2>/dev/null || true)"
      done
    done
    echo '-- account'; probe position; probe pending; probe equity
    if [ -n "${SEAT:-}" ]; then
      # One seat's facts, including the engine shape a flag change armed: the question an arming-state check asks.
      echo "-- seat $SEAT facts"
      printf '%s\n' "$FACTS"
      # Phase 5a S5: the runtime state JSON against the schedule row the clock says is in force, with the day's HALTED
      # lock as the third input. The engine writes the file at every heartbeat, so its absence is named rather than read
      # as a healthy seat, and the tool's own exit is printed beside its verdict (a status action that failed the whole
      # dispatch on one sampled instant would be a check nobody could afford to run).
      if sudo test -f "/var/lib/toyquant/runtime-$SEAT.json"; then
        echo "-- seat $SEAT runtime state vs its schedule"
        # `--now` is the host's UTC clock: the state's own last-event field updates only on the events the session
        # records, and a health read asks what the row at *this* instant should be, not what the last recorded event's.
        sudo python3 /opt/toyquant/tools/live/health_schedule.py --state "/var/lib/toyquant/runtime-$SEAT.json" \
          --config "/etc/toyquant/live-$SEAT.yaml" --seat "$SEAT" --lock-dir /var/lib/toyquant --now "$(date -u +%H:%M)"
        echo "-- health_schedule exit=$?"
        echo "-- seat $SEAT calendar (restart precheck; exit 3 = closed until the until= hour)"
        calendar_status "$SEAT"; echo "-- calendar_gate exit=$?"
        # The state itself, one field per line: a mismatch names a field, and the next question is what the engine
        # actually wrote. It carries no secret (regime, sizes, position, pid), so it belongs in the action's answer.
        echo "-- seat $SEAT runtime state"
        sudo python3 -c 'import json, sys; data = json.load(open(sys.argv[1]));
[print(f"  {k}={v}") for k, v in data.items()]' "/var/lib/toyquant/runtime-$SEAT.json" || true
      else
        echo "-- seat $SEAT runtime state: /var/lib/toyquant/runtime-$SEAT.json is absent (the engine has not run)"
      fi
    fi
    echo '-- last five lines each'
    for unit in toyquant-live toyquant-relay $SEAT_UNITS; do
      echo "-- $unit"
      sudo journalctl -u "$unit" -n 5 --no-pager -q || true
    done
    ;;
  seats)
    # The host inventory (L2) in one answer: every seat, its ceiling and its two ports, the unit's state and its
    # last end-of-window reconciliation, then the ceiling sum against the account's own equity. The arithmetic
    # is the point -- one account carries every seat, and a ceiling that only exists per process is a limit
    # nobody holds. All of it is one tracked script so this branch is a line and `bash -n` can check it.
    sudo bash /tmp/toyquant-seat-inventory.sh
    ;;
  timers)
    # Read-only: the window timers with their OnCalendar lines, each seat's env switch (credentials masked), and the
    # relays' recent login answers. One answer for "which windows will open tonight".
    sudo bash /tmp/toyquant-seat-timers.sh
    ;;
  profile)
    # One seat's config from a profile the tree carries: the installer validates with the reader the unit's
    # ExecStartPre runs, keeps the replaced file as <name>.bak-profile and installs 0640.
    if [ -z "${SEAT:-}" ] || [ -z "${PROFILE:-}" ]; then
      echo "profile needs a seat and a profile" >&2
      exit 2
    fi
    sudo bash /tmp/toyquant-install-profile.sh "$SEAT" /tmp/toyquant-profile.yaml
    ;;
  arm-seat)
    # The arm-seat verb runs the preflight, whose seventh check needs the *relay listeners* up; between windows the pair
    # is down and the dispatch fails on `nothing listens on 127.0.0.1:8765` (measured 2026-12-06 12:24 and 12:29 UTC).
    # Dispatch it inside a live window, or start the relay first; the playbook is private/docs/research/ops-playbook.md.
    # One dispatch for a seat's whole launch: the profile installed (the shipped installer + the dispatch's profile),
    # the installed file checked by the unit's own reader, the six preflight checks, the dirty lock cleared, then the
    # window and the unit printed. The pieces are the same scripts the individual actions use; the combination is what
    # makes a launch one dispatch instead of ten (2026-12-06: a launch took ~20 dispatches and 35-45 minutes).
    if [ -z "${SEAT:-}" ] || [ -z "${PROFILE:-}" ]; then
      echo "arm-seat needs a seat and a profile" >&2
      exit 2
    fi
    case "$SEAT" in
      1) arm_cfg=/etc/toyquant/live.yaml; arm_env=/etc/toyquant/live.env ;;
      *) arm_cfg="/etc/toyquant/live-$SEAT.yaml"; arm_env="/etc/toyquant/live-$SEAT.env" ;;
    esac
    echo "arm-seat: seat=$SEAT profile=$PROFILE file=$arm_cfg"
    echo "-- 1/5 install the profile"
    sudo bash /tmp/toyquant-install-profile.sh "$SEAT" /tmp/toyquant-profile.yaml || exit 1
    echo "-- 2/5 the unit's reader on the installed file"
    sudo env TOYQUANT_LIVE_SCHEMA=/tmp/toyquant-params-schema.yaml python3 /tmp/toyquant-live-config.py --check "$arm_cfg" || exit 1
    echo "-- 3/6 seat ready (floors row, instrument vs relay, order instrument code)"
    case "$SEAT" in
      1) : ;;
      *)
        if [ -f /tmp/toyquant-seat-ready.py ]; then
          # The status is saved before the test: inside `if ! cmd; then` the `$?` is the negation's, so a 255 would
          # read as 0 and an inconsistency would pass as a warning.
          sudo python3 /tmp/toyquant-seat-ready.py --seat "$SEAT" --etc-dir /etc/toyquant --repo-dir /opt/toyquant
          rc=$?
          if [ "$rc" = 255 ]; then
            echo "arm-seat: seat '$SEAT' is inconsistent -- fix it before arming; arming it now would open a window" >&2
            echo "arm-seat: that trades the wrong instrument or fails its gate" >&2
            exit 1
          elif [ "$rc" -ne 0 ]; then
            echo "arm-seat: seat '$SEAT' could not be fully verified; the window's own check will decide" >&2
          fi
        else
          echo "arm-seat: /tmp/toyquant-seat-ready.py is absent; the pre-window checks did not run" >&2
        fi
        ;;
    esac
    echo "-- 4/6 preflight (the relay, the ports, the six checks)"
    case "$SEAT" in
      1) sudo systemctl start toyquant-relay 2>/dev/null || true ;;
      *) sudo systemctl start "toyquant-relay@$SEAT" 2>/dev/null || true ;;
    esac
    arm_market=$(sed -n 's/^RELAY_MARKET_LISTEN=//p' "$arm_env" 2>/dev/null | tail -1)
    arm_order=$(sed -n 's/^RELAY_ORDER_LISTEN=//p' "$arm_env" 2>/dev/null | tail -1)
    sudo bash /opt/toyquant/deploy/wait_for_ports.sh "${arm_market:-127.0.0.1:8765}" "${arm_order:-127.0.0.1:8766}"
    sudo bash /opt/toyquant/deploy/preflight.sh || exit 1
    echo "-- 5/6 clear the dirty lock"
    sudo rm -f "/var/lib/toyquant/locks/$SEAT.dirty"
    echo "arm-seat: /var/lib/toyquant/locks/$SEAT.dirty removed"
    echo "-- 6/6 the window and the unit"
    # The restart is the arming: an active timer whose OnCalendar was rewritten can keep an empty NextElapse (measured
    # 2026-12-06: active/enabled with NEXT "-", the 09:00 window would not have opened). Restarting recomputes it.
    sudo systemctl restart "toyquant-window-start@$SEAT.timer" "toyquant-window-stop@$SEAT.timer" || exit 1
    systemctl list-timers --all "toyquant-window-start@$SEAT.timer" --no-pager 2>/dev/null | head -2 || true
    echo "toyquant-live@$SEAT: $(systemctl is-active "toyquant-live@$SEAT" 2>&1 || true)"
    if sudo rm -f "/etc/toyquant/stopped-$SEAT" 2>/dev/null; then
      echo "arm-seat: cleared the stop hold /etc/toyquant/stopped-$SEAT"
    fi
    echo "arm-seat: armed"
    ;;
  seat-start)
    # One seat's pair, after the identity of its two files is repaired: `root:root 0640` is a window that
    # never opens, and the unit's own `ExecStartPre` is what discovers it at 13:30. The script is the tree's,
    # sent with the workflow, so this action can run the fix it was written with. It starts nothing else and
    # touches no other seat.
    if [ -z "${SEAT:-}" ]; then echo "seat-start needs a seat" >&2; exit 2; fi
    sudo bash /tmp/toyquant-start-seat.sh "$SEAT"
    ;;
  seat-probe)
    # The start, without the window: a few seconds of one seat's pair, off the clock, with its own order
    # record, and the output read back as `[START] step=...` lines. The refusal inside 13:25-15:35 is in the
    # script rather than here, so the rule and the action are one file.
    if [ -z "${SEAT:-}" ]; then echo "seat-probe needs a seat" >&2; exit 2; fi
    sudo bash /tmp/toyquant-seat-probe.sh "$SEAT" "${PROBE_SECONDS:-2}"
    ;;
  orders)
    # The order record, summarised where it lives: seat 1 writes `/var/lib/toyquant/live_orders.csv` and a seat
    # writes `live-<seat>_orders.csv` (seat_files.py gives each seat its own prefix), so `--seat` chooses the
    # file. Counts by kind and by cancel/reject reason first, then the rows -- the price beside its refusal is
    # what a post-only question is read from.
    RECORD=/var/lib/toyquant/live_orders.csv
    if [ -n "${SEAT:-}" ]; then RECORD="/var/lib/toyquant/live-${SEAT}_orders.csv"; fi
    if ! sudo test -f "$RECORD"; then
      echo "orders: no $RECORD yet -- the record starts with the first session that carries --record-orders"
      exit 1
    fi
    sudo /usr/bin/python3 /tmp/toyquant-order-summary.py --file "$RECORD" --tail "${LINES:-20}"
    ;;
  record)
    # The whole record for a window, row by row: the artifact the post-only split and the per-fill edge are
    # read from (Tier 2 #8). The body is a tracked script -- inlined here it pushed this remote heredoc past
    # GitHub's 21,000-character step limit and every dispatch answered 422 with nothing run (measured 2026-11-30).
    sudo bash /tmp/toyquant-record-window.sh "${SEAT:-}" "${SINCE:-}" "${UNTIL:-}"
    ;;
  fills)
    # Read-only: the venue's own fill records for this seat's instrument over [SINCE, UNTIL], one CSV row a fill and a
    # summary line with `net_contracts`. The engine's order record is truncated at every session start, so the venue is
    # the only party that still holds a past window's fills -- this is the forensics half of a reconciliation break
    # (`[RECON] at=end venue vs ledger`). It places nothing, needs no window, and may run beside a live session.
    if [ -z "${SINCE:-}" ] || [ -z "${UNTIL:-}" ]; then echo "fills needs --since and --until (ISO UTC)" >&2; exit 2; fi
    sudo env INST_ID="${INST:-BTC-USDT-SWAP}" python3 "$TOOL" fills "$SINCE" "$UNTIL" || exit $?
    ;;
  probe-venue)
    # Read-only by construction, so it may run beside a live window: DNS, the TCP connect, the TLS handshake and
    # one unauthenticated GET per name, from the host that trades -- the only machine whose numbers say what a
    # lever on the wire is worth.
    python3 /tmp/toyquant-venue-probe.py
    ;;
  market-scan)
    # One-off, read-only: the venue's full SWAP spec and the touch, fetched from the host (the API host is 403 from the
    # developer machine, the host's egress reaches it). Two raw JSON files the workflow copies back; the screen and the
    # shortlist run locally, and the L2/trade archives then come from static.okx.com.
    OUT_DIR=/tmp/toyquant-market-scan
    rm -rf "$OUT_DIR"
    mkdir -p "$OUT_DIR"
    curl -sS --max-time 90 "https://www.okx.com/api/v5/public/instruments?instType=SWAP" -o "$OUT_DIR/instruments.json" \
      || echo "market-scan: the instruments fetch failed" >&2
    curl -sS --max-time 90 "https://www.okx.com/api/v5/market/tickers?instType=SWAP" -o "$OUT_DIR/tickers.json" \
      || echo "market-scan: the tickers fetch failed" >&2
    ls -la "$OUT_DIR"
    python3 - "$OUT_DIR" <<'PYSCAN'
import json
import sys
from pathlib import Path
out = Path(sys.argv[1])
try:
    inst = json.loads((out / "instruments.json").read_text())["data"]
    tick = json.loads((out / "tickers.json").read_text())["data"]
except Exception as error:  # a partial fetch is named, not reported as a zero
    print(f"market-scan: parse failed: {error}")
    raise SystemExit(1)
by_id = {row["instId"]: row for row in tick}
# The screen's fields, one compact CSV line per instrument: the spec and the touch. The full JSONs stay on the host;
# this is what the runner copies and the local screen reads.
print("instId,tickSz,ctVal,state,listTime,last,bidPx,askPx,bidSz,askSz,volCcy24h")
for row in inst:
    t = by_id.get(row["instId"], {})
    print(",".join(str(x) for x in (
        row["instId"], row.get("tickSz", ""), row.get("ctVal", ""), row.get("state", ""), row.get("listTime", ""),
        t.get("last", ""), t.get("bidPx", ""), t.get("askPx", ""), t.get("bidSz", ""), t.get("askSz", ""),
        t.get("volCcy24h", ""))))
print(f"market-scan: instruments={len(inst)} tickers={len(tick)}")
PYSCAN
    ;;
  sync-report)
    # The report script alone, for a report-layer fix that must not change the live binary (owner 2026-12-08: the DNA
    # close's residual/equity fix). The payload travels with the dispatch; the installed copy's self-test proves the
    # file, and the report is a timer-run oneshot -- the next fire reads the new file, nothing live restarts.
    sudo install -m 0755 -o root -g toyquant /tmp/toyquant-daily-report.py /opt/toyquant/deploy/daily_report.py
    sha256sum /opt/toyquant/deploy/daily_report.py
    sudo -u toyquant python3 /opt/toyquant/deploy/daily_report.py --self-test
    ;;
  tail-logs)
    for unit in toyquant-live toyquant-relay toyquant-guard.service toyquant-gate-patrol.service toyquant-report.service $SEAT_UNITS; do
      echo "-- $unit, last $LINES"
      sudo journalctl -u "$unit" -n "$LINES" --no-pager -q || true
    done
    ;;
  journal)
    # Read-only: a journal slice for the alert and stop questions. `tail-logs` answers "what happened last" per fixed
    # unit; it has no time range, and it omits the notify instances, the calendar, the window timers and the
    # sudo/session rows, so "which mail fired at 06:25 and why" and "who cleanly stopped this unit" both cost a
    # 5000-line tail per unit and still miss the alert path. This action reads the requested window over the alert
    # path and the seat/control-plane units, and prints the notify cooldown state first (the only durable record of
    # which units mailed and when).
    since=${SINCE:-}; until=${UNTIL:-}; julines=${LINES:-2000}
    case "$julines" in ''|*[!0-9]*) echo "journal: LINES is not a number: '$julines'" >&2; exit 2 ;; esac
    [ -n "$since" ] || since=$(date -u -d '60 min ago' '+%Y-%m-%d %H:%M:%S')
    [ -n "$until" ] || until=$(date -u '+%Y-%m-%d %H:%M:%S')
    echo "journal: window $since .. $until UTC, up to $julines line(s) per section"
    echo '-- failed units now'
    sudo systemctl list-units --failed --plain --no-legend 'toyquant-*' 2>&1 || true
    echo '-- notify cooldown state (last mailed per unit; the epoch is the 900 s episode clock)'
    if sudo test -d /var/lib/toyquant/notify; then
      for f in /var/lib/toyquant/notify/*.last; do
        [ -e "$f" ] || continue
        epoch=$(sudo cat "$f" 2>/dev/null | tr -dc '0-9')
        [ -n "$epoch" ] || continue
        printf '  %s last=%s (%s UTC)\n' "$(basename "$f" .last)" "$epoch" \
          "$(date -u -d "@$epoch" '+%Y-%m-%dT%H:%M:%SZ')"
      done
    else
      echo '  (no /var/lib/toyquant/notify directory: no mail state written yet)'
    fi
    echo '-- the alert path (every toyquant-notify@ instance in the window)'
    sudo journalctl -u 'toyquant-notify@*' --since "$since" --until "$until" -n "$julines" \
      --no-pager -q --utc 2>&1 || true
    # The units whose rows answer an alert or a clean stop: the control plane, every seat's pair and window timers,
    # then the `notify: mailed|suppressed` lines the notifier itself prints.
    units="toyquant-guard.service toyquant-gate-patrol.service toyquant-report.service toyquant-calendar.service"
    # The host's automatic-update agents: they run as root in the same window as a clean stop, and their journal is
    # where `needrestart` says which services it restarted (the Ubuntu 24.04 default) and what was upgraded.
    units="$units apt-daily-upgrade.service apt-daily.service unattended-upgrades.service packagekit.service"
    if [ -n "${SEAT:-}" ]; then
      seats=$(printf '%s' "$SEAT" | tr ',' ' ')
    else
      seats=$(sudo sed -e 's/#.*//' -e 's/[[:space:]]//g' /etc/toyquant/seats 2>/dev/null | grep -v '^$' || true)
    fi
    for seat in $seats; do
      units="$units toyquant-relay@$seat.service toyquant-live@$seat.service toyquant-window-start@$seat.timer toyquant-window-stop@$seat.timer toyquant-window-stop@$seat.service"
    done
    for unit in $units; do
      [ -n "$unit" ] || continue
      state=$(sudo systemctl show -p LoadState --value "$unit" 2>/dev/null || true)
      case "$state" in not-found|'') continue ;; esac
      echo "-- $unit"
      sudo journalctl -u "$unit" --since "$since" --until "$until" -n "$julines" \
        --no-pager -q --utc 2>&1 || true
    done
    echo '-- sudo/sshd/logind rows in the window (who asked for a stop or restart)'
    # A journalctl match is an AND across one field; the three _COMM values are a disjunction, spelled with journalctl's
    # `+` separator. An empty answer says the host keeps no auth/session rows in the journal, not that nobody asked.
    sudo journalctl --since "$since" --until "$until" --no-pager -q --utc \
      _COMM=sudo + _COMM=sshd + _COMM=systemd-logind 2>&1 | tail -n "$julines" || true
    echo '-- system context: any toyquant mention outside the unit journals, and package/restart agents'
    # A clean stop whose unit journal names no requester is either a root command (no sudo row) or a host-level agent:
    # unattended-upgrades/needrestart restarting a service after a library upgrade. The grep over the whole journal
    # names the agent; the two log tails are the host's own record of what was upgraded and when.
    sudo journalctl --since "$since" --until "$until" --no-pager -q --utc 2>/dev/null |
      grep -Ei 'toyquant|needrestart|unattended|apt-daily|dpkg|Shutdown|Reboot|Stopping' |
      grep -Ev 'rsyslogd|\[HEARTBEAT\]|sshd\[' |
      tail -n "$julines" || true
    echo '-- upgrade agents: packages, restart policy and recent apt/dpkg tails'
    # Ubuntu 24.04's needrestart restarts affected services automatically after an apt upgrade; the override that
    # exempts the trading units lives in /etc/needrestart/conf.d, so its presence is printed with the agent state.
    sudo dpkg-query -W -f='${Package} ${Version} ${Status}\n' needrestart unattended-upgrades 2>&1 || true
    echo '  needrestart.conf policy lines (uncommented):'
    sudo grep -nE '^[^#].*(restart|override_rc|blacklist_rc)' /etc/needrestart/needrestart.conf 2>/dev/null |
      head -30 | sed 's/^/    /' || true
    echo '  /etc/needrestart/conf.d:'
    sudo ls -l /etc/needrestart/conf.d 2>/dev/null | sed 's/^/    /' || echo '    (no /etc/needrestart/conf.d)'
    sudo cat /etc/needrestart/conf.d/toyquant.conf 2>/dev/null | sed 's/^/    /' ||
      echo '    (no /etc/needrestart/conf.d/toyquant.conf: the trading units are NOT exempt)'
    sudo cat /etc/apt/apt.conf.d/99needrestart 2>/dev/null | sed 's/^/    /' || echo '  (no /etc/apt/apt.conf.d/99needrestart)'
    if command -v needrestart > /dev/null 2>&1; then
      echo '  needrestart list-only verdict (-r l; nothing is restarted and override_rc is applied):'
      # NOT `-b`: batch mode prints NEEDRESTART-SVC before override_rc is consulted, so it lists every service that
      # needs a restart even when the exemption forbids it (measured 2026-12-15: `-b` still listed all six toyquant
      # units after the drop-in worked). `-r l` is the mode that honours override_rc and restarts nothing; the exempt
      # units belong under "Service restarts being deferred", not "Services to be restarted".
      sudo needrestart -r l 2>&1 | grep -E 'Services to be restarted|Service restarts being deferred|systemctl restart|toyquant|ERROR|Error' |
        head -40 | sed 's/^/    /' || true
    fi
    echo '  unattended-upgrades log (tail 40):'
    sudo tail -n 40 /var/log/unattended-upgrades/unattended-upgrades.log 2>/dev/null | sed 's/^/    /' ||
      echo '    (no unattended-upgrades log)'
    echo '  apt history (tail 20):'
    sudo tail -n 20 /var/log/apt/history.log 2>/dev/null | sed 's/^/    /' || echo '    (no apt history)'
    echo '  apt term.log (tail 60; needrestart prints its restart block here, not in its own log):'
    sudo tail -n 60 /var/log/apt/term.log 2>/dev/null | sed 's/^/    /' || echo '    (no apt term.log)'
    echo '  unattended-upgrades dpkg log (tail 60; NEEDRESTART-SVC lines name the services):'
    sudo tail -n 60 /var/log/unattended-upgrades/unattended-upgrades-dpkg.log 2>/dev/null | sed 's/^/    /' ||
      echo '    (no unattended-upgrades dpkg log)'
    echo '  dpkg log (tail 40):'
    sudo tail -n 40 /var/log/dpkg.log 2>/dev/null | sed 's/^/    /' || echo '    (no dpkg.log)'
    ;;
  triage)
    # Read-only, one dispatch: the first command a session runs when an alert arrives. The reader is a tracked script
    # shipped by ops.yml (not the host's deploy tree) so its diagnosis is the one this commit carries; it reads the
    # alert archive, failed units, package-driven restarts, unit state, the needrestart exemption and the journal tails
    # for the units that alerted, then prints deterministic diagnosis bullets. `--since/--until` bound the window
    # (default 24 h); `--lines` caps each per-unit journal tail.
    triage_args=()
    [ -n "${SINCE:-}" ] && triage_args+=(--since "$SINCE")
    [ -n "${UNTIL:-}" ] && triage_args+=(--until "$UNTIL")
    [ -n "${LINES:-}" ] && triage_args+=(--lines "$LINES")
    sudo python3 /tmp/toyquant-alert-triage.py "${triage_args[@]}"
    # The calendar context an alert reader needs before acting: a seat closed by a venue maintenance window is expected
    # to sit standby/degraded (and a restart refused until the gate reopens); without this the standby skew mismatch of
    # 2026-12-29 read as an unexplained guard failure. Read-only and after the reader, so its exit status is unchanged.
    echo '-- calendar and gate maintenance (restart precheck)'
    for calendar_seat in $(printf '%s\n' "$SEAT_LIST" | tr ',' ' '); do
      [ -n "$calendar_seat" ] || continue
      cal_out=$(calendar_status "$calendar_seat"); cal_rc=$?
      printf '  %-6s exit=%s %s\n' "$calendar_seat" "$cal_rc" "$cal_out"
    done
    ;;
  restart)
    # 2026-12-30 03:26-04:28 HKT incident: restarting an active seat over an open position/resting orders orphaned
    # fills (UP/N1075 and AEON/$400 ledger breaks; cleaned by stop -> cancel -> flatten -> unlock -> seat-start).
    # `restart` is only safe on a flat, order-free seat. `restart_open_guard` enforces it fail-closed for every unit
    # state (non-active included), refuses comma lists, and audits ALLOW_OPEN; it exits 9 before any unit is touched.
    _rg_seat=${SEAT:-up}
    restart_open_guard "$_rg_seat" restart || exit $?
    # The relay first, for the same reason the deploy does it: the preflight's sixth check asks whether the two
    # sockets are open, and on a host that is stopped they are not -- so the order is restart the relay, wait for
    # its ports (`Type=simple` reports the unit started before it binds), run the preflight against that relay,
    # then restart the engine and check health. Measured 2026-11-27: the deploy ran the preflight first and a
    # stopped host could not be brought back up at all.
    if [ -n "${SEAT:-}" ]; then
      # A seat's pair, with its own ports from `--facts`. `preflight.sh` and `check_health.sh` read seat 1's
      # config, so running them here would check a file this seat does not use -- the seat's `ExecStartPre`
      # runs its own config check, which is the one that matters.
      calendar_precheck "$SEAT" || exit $?
      MKT=$(printf '%s\n' "$FACTS" | sed -n 's/^market_port=//p')
      ORD=$(printf '%s\n' "$FACTS" | sed -n 's/^order_port=//p')
      echo "restart: $SEAT on $MKT / $ORD; preflight and health are seat 1's, so the unit's own check is the judge"
      sudo systemctl reset-failed "toyquant-relay@$SEAT" "toyquant-live@$SEAT" || true
      sudo systemctl restart "toyquant-relay@$SEAT"
      sudo bash /opt/toyquant/deploy/wait_for_ports.sh "$MKT" "$ORD"
      sudo systemctl restart "toyquant-live@$SEAT"
    else
      # The folded seat: no --seat means @up, which replaced the plain pair. The plain units are retired.
      calendar_precheck up || exit $?
      sudo systemctl reset-failed toyquant-relay@up toyquant-live@up || true
      sudo systemctl restart toyquant-relay@up
      seat_market=$(sed -n 's/^RELAY_MARKET_LISTEN=//p' /etc/toyquant/live-up.env 2>/dev/null | tail -1)
      seat_order=$(sed -n 's/^RELAY_ORDER_LISTEN=//p' /etc/toyquant/live-up.env 2>/dev/null | tail -1)
      sudo bash /opt/toyquant/deploy/wait_for_ports.sh "${seat_market:-127.0.0.1:8765}" "${seat_order:-127.0.0.1:8766}"
      # The preflight starts the binary, gets the config's arguments, runs the engine to its [Mode] line as the
      # service user (against 127.0.0.1:1, so the relay's single-client order channel is untouched) and compares
      # the endpoints, so a broken artifact is a red action rather than a crash loop.
      # A red preflight is fatal: the engine is not restarted on an artifact the preflight could not run (the
      # 2026-11-27 "FAIL nothing listens" deploys reported success; the same guard as activate.sh).
      if ! sudo bash /opt/toyquant/deploy/preflight.sh; then echo "restart: preflight is red; not restarting the session" >&2; exit 1; fi
      sudo systemctl restart toyquant-live@up
      sudo bash /opt/toyquant/deploy/check_health.sh || exit 1
    fi
    ;;
  restart-check)
    # Read-only: run the same open-state guard the `restart` action runs and print its verdict; touches no unit, starts
    # nothing. Added 2026-12-30 so the guard can be drilled on a live host without risking a restart (R4 D2/D3).
    _rg_seat=${SEAT:-up}
    restart_open_guard "$_rg_seat" check || exit $?
    ;;
  reload)
    # One seat's hot reload -- the unit's ExecReload runs deploy/reload_config.sh: the reader's `--write-reload` (the v2
    # complete hot snapshot) and the SIGHUP. The engine validates it whole-file and applies the hot scalars and the row
    # in force at its safe point; the operator's `--ops reload-config` is the same path with an approval token and mode.
    # A window or size change is therefore a dispatch, not a deploy (the owner's 2026-12-07 delegation: window changes
    # are armed with the render). The seat is required: the reload is per-seat, and a reload of the wrong unit is a
    # table nobody asked for.
    [ -n "${SEAT:-}" ] || { echo "reload needs a seat (--seat 1|nes|up|dna|ol)" >&2; exit 2; }
    sudo systemctl reload "toyquant-live@${SEAT}" || exit 1
    sleep 2
    sudo journalctl -u "toyquant-live@${SEAT}" -n 8 --no-pager -q || true
    ;;
  reload-config)
    # Phase 2 (lane B, V2 §3.1): the operator's v2 hot reload with the owner's approval token and an optional operator
    # mode (`drain` arms the reduce-only latch; `active`/`schedule` releases it). The unit's ExecReload cannot carry a
    # token, so this branch runs the tracked reload_config.sh itself with the commit's reader and schema (the same
    # reason `--ops set-key` ships them): `--owner-go` is what the reader's upsize gate and the engine's require for
    # any increase of N0/K/stop/exposure/inventory_limit. The seat is required; the engine's `[CONFIG_RELOAD]` line and
    # the runtime JSON are the acceptance read.
    [ -n "${SEAT:-}" ] || { echo "reload-config needs a seat (--seat up|aeon)" >&2; exit 2; }
    rargs=(--seat "$SEAT" --apply "${APPLY:-now}")
    [ -n "${OWNER_GO:-}" ] && rargs+=(--owner-go "$OWNER_GO")
    [ -n "${INTENT:-}" ] && rargs+=(--intent "$INTENT")
    [ -n "${MODE:-}" ] && rargs+=(--mode "$MODE")
    sudo -u toyquant env LIVE_CONFIG="${LIVE_CONFIG:-/tmp/toyquant-live-config.py}" \
      TOYQUANT_LIVE_SCHEMA="${TOYQUANT_LIVE_SCHEMA:-/tmp/toyquant-params-schema.yaml}" \
      bash /tmp/toyquant-reload-config.sh "${rargs[@]}" || exit 1
    sleep 2
    sudo journalctl -u "toyquant-live@${SEAT}" -n 14 --no-pager -q || true
    ;;
  relay-restart-guarded)
    # The guarded relay restart: the relay only, and only when the guard's three checks pass -- off-window, no live
    # session, and a deploy landed after the relay's last start. It is a separate dispatch, never a merge, and it does
    # not touch the engine (the window timer runs that). The guard itself restarts the relay and waits for its ports.
    sudo python3 /tmp/toyquant-relay-restart-guard.py
    ;;
  retire-seat1)
    # The fold's first step: remove seat 1's facts from the shared env, keeping the credential, so `--ops seat --seat up`
    # no longer sees 8765/8766 held by live.env. It backs up first and prints what it removed.
    sudo bash /tmp/toyquant-retire-seat1.sh
    ;;
  fold-finish)
    # The fold's last step: enable @up's window timers and retire the plain unit's, so the next window opens the instance.
    sudo SEAT=${SEAT:-up} bash /tmp/toyquant-fold-finish.sh
    ;;
  retire-seat)
    # A seat retired as a command: the pair stopped, its two window timers disabled, and its line dropped from the
    # operator's seats file (with a backup). A seat whose line stays in the file keeps having its relay started by every
    # deploy and its stop timer fired at a window it cannot open.
    if [ -z "${SEAT:-}" ]; then echo "retire-seat: name the seat (--seat)" >&2; exit 2; fi
    sudo bash /tmp/toyquant-retire-seat.sh --seat "$SEAT"
    ;;
  stop)
    # A no-seat stop used to act on the retired plain pair / the tool's BTC default and report success while the
    # seats kept trading (2026-12-11 audit); the seat is required and the list names what can be stopped.
    if [ -z "${SEAT:-}" ]; then echo "stop needs a seat (--seat); the seats are: ${SEAT_LIST:-seat 1}" >&2; exit 2; fi
    # A graceful stop, not a kill: the engine answers SIGTERM by cancelling what it holds and confirming zero
    # (bounded by its 10 s shutdown deadline; the unit waits 25 s). With the default `close_out_on_stop=false` a clean
    # stop is **cancel-only** and leaves the position (Phase 1 split; the 2026-12-30 stop with the old close_out:true
    # flattened 65 residual contracts), so what is left afterwards is printed -- the decision to flatten is the
    # operator's. A profile that still sets `close_out_on_stop=true` closes after the sweep. A named seat stops **that
    # seat's** pair only, and the read afterwards is that seat's instrument: stopping the wrong seat, or reporting
    # another instrument's position after it, are the two ways this action could lie.
    if [ -n "${SEAT:-}" ]; then
      UNITS="toyquant-live@$SEAT toyquant-relay@$SEAT"
    else
      UNITS="toyquant-live toyquant-relay"
    fi
    sudo systemctl stop $UNITS
    # **A deliberate stop is a persisted hold, not an absence.** The guard's stall check reads a scheduled seat's live
    # yaml and a stopped unit as a dark seat; a stop a person chose is recorded where the guard reads it, so the next
    # timer tick does not mail a dark-seat alarm (measured 2026-12-15: a scheduled seat stopped on the hourly-funding
    # risk-off mailed `GUARD 异常退出` every 10-minute tick). `seat-start` and `arm-seat` clear the hold on a start.
    stop_hold="/etc/toyquant/stopped-$SEAT"
    printf '%s %s operator stop via --ops stop --seat %s\n' "$(date -u +%s)" "$(date -u +%FT%TZ)" "$SEAT" \
      | sudo tee "$stop_hold" >/dev/null || true
    sudo chown root:toyquant "$stop_hold" 2>/dev/null || true
    sudo chmod 0640 "$stop_hold" 2>/dev/null || true
    echo "-- hold written: $stop_hold (a held inactive seat is skipped by the guard; seat-start/arm-seat clear it)"
    echo "-- after the stop of $UNITS"; probe pending; probe position
    ;;
  flatten)
    # A no-seat flatten used to act on the retired plain pair / the tool's BTC default and report success while the
    # seats kept trading (2026-12-11 audit); the seat is required and the list names what can be flattened.
    if [ -z "${SEAT:-}" ]; then echo "flatten needs a seat (--seat); the seats are: ${SEAT_LIST:-seat 1}" >&2; exit 2; fi
    # The tool is the workflow's own copy (the `Send the account tool` step), so this action is versioned with
    # the repository rather than with whatever the last deploy left in `/opt/toyquant/tools`. `flatten` signs one
    # `reduceOnly` market order per open side and prints one answer per order; the two reads after it are the
    # verification, and a non-zero exit is the job's failure rather than a line in a green log.
    #
    # Why this is not an inline python any more: measured 2026-11-27, two flattens failed with the job's last
    # line `action=flatten` and no error at all. A `python3 - <<'PYFLAT'` heredoc sat inside the `<<'REMOTE'`
    # script that is ssh's stdin, indented past where its own delimiter had to start, so its body never reached
    # the interpreter -- a script inside a script is a command nobody can read back.
    if sudo env INST_ID="${INST:-BTC-USDT-SWAP}" python3 "$TOOL" flatten; then
      FLATTEN_STATUS=0
    else
      FLATTEN_STATUS=$?
    fi
    echo "-- after the flatten (flatten exit=$FLATTEN_STATUS)"
    probe position
    probe pending
    probe equity
    exit "$FLATTEN_STATUS"
    ;;
  cancel)
    # A no-seat cancel used to act on the retired plain pair / the tool's BTC default and report success while the
    # seats kept trading (2026-12-11 audit); the seat is required and the list names what can be cancelled.
    if [ -z "${SEAT:-}" ]; then echo "cancel needs a seat (--seat); the seats are: ${SEAT_LIST:-seat 1}" >&2; exit 2; fi
    # The venue's resting orders for this seat's instrument, cancelled: the ending after a `stop` that left a quote the
    # engine could not cancel before its shutdown deadline. `stop`'s own sweep and `flatten` are both bounded -- the
    # first by the 10 s deadline, the second is a position close and touches no resting order -- so a leftover order
    # survives both, and a session restarted on top of it carries a quote no process owns. Read-only besides the
    # cancels. The pending read after it is the verification, and a non-zero exit is the job's failure rather than a
    # line in a green log.
    if sudo env INST_ID="${INST:-BTC-USDT-SWAP}" python3 "$TOOL" cancel; then
      CANCEL_STATUS=0
    else
      CANCEL_STATUS=$?
    fi
    echo "-- after the cancel (cancel exit=$CANCEL_STATUS)"
    probe pending
    exit "$CANCEL_STATUS"
    ;;
  account)
    # The read-only half of the enablement: what the key may do, the account level and position mode, the USDT cushion
    # and the instrument's cross leverage. It places nothing, so it is safe to ask before a seat is switched on.
    seat=${SEAT:-1}
    if [ "$seat" = "1" ]; then envfile="/etc/toyquant/live.env"; else envfile="/etc/toyquant/live-$seat.env"; fi
    # These reads are `sudo`, for the same reason the sourcing below is: `/etc/toyquant` is 0750 root:toyquant and the
    # files are 0640, so the ssh user's own `sed` saw an empty line and the probe was told LIVE=0. Measured 2026-12-01
    # 18:32Z: `--ops account --seat nes` sent the production key with the demo header and answered 50105 (the
    # passphrase does not match the key), which reads as the operator's credential and was this branch's own read.
    instrument=$(sudo sed -n 's/^[[:space:]]*\(export[[:space:]]\{1,\}\)\{0,1\}RELAY_INSTRUMENT=//p' "$envfile" 2>/dev/null | tail -1)
    # The probe asks the account the seat will actually reach: the seat's own LIVE flag, falling back to the shared
    # file's. A demo key against the live flag answers 401 -- which is the answer the enablement wants, not a pass.
    live=$(sudo sed -n 's/^[[:space:]]*\(export[[:space:]]\{1,\}\)\{0,1\}RELAY_ORDER_LIVE=//p' "$envfile" 2>/dev/null | tail -1)
    [ -n "$live" ] || live=$(sudo sed -n 's/^[[:space:]]*\(export[[:space:]]\{1,\}\)\{0,1\}RELAY_ORDER_LIVE=//p' /etc/toyquant/live.env 2>/dev/null | tail -1)
    # The keys the seat's relay will actually load, in the unit's own order (the shared file first, the seat's second).
    # The probe used to run with only the LIVE flag, so it carried no key and fell back to its demo pair: the answer was
    # the demo account, or 401 once the seat's own flag said live -- an artifact of the probe, not of the seat. The
    # account the relay will reach is the account this reads only if the probe gets the same environment the unit does.
    # It reads the files itself rather than sourcing them: `set -a; . file` expands `$` and splits on spaces, while the
    # unit's EnvironmentFile= takes the value verbatim, so a passphrase the relay logs in with can arrive different.
    # Measured 2026-12-01 18:39Z: live=True and a 50105 against a key the same file authenticated with at 13:57Z.
    files=/etc/toyquant/live.env
    [ "$envfile" = "/etc/toyquant/live.env" ] || files="$files,$envfile"
    sudo env -i TOYQUANT_ENV_FILE="$files" RELAY_ORDER_LIVE="${live:-0}" PATH=/usr/bin:/bin \
        /usr/bin/python3 /tmp/toyquant-probe.py config "$instrument"
    ;;
  lock)
    # The close-out's dirty lock: the seat's next window skips itself until a human removes this file (the gate reads
    # it before the L4 check). The value is the reason the checker printed.
    [ -n "${SEAT:-}" ] || { echo "lock needs a seat (--seat 1|nes)" >&2; exit 2; }
    sudo install -d -m 0755 -o toyquant -g toyquant /var/lib/toyquant/locks || exit 1
    printf '%s\n' "${VALUE:-manual lock}" | sudo tee "/var/lib/toyquant/locks/$SEAT.dirty" >/dev/null || exit 1
    sudo chown toyquant:toyquant "/var/lib/toyquant/locks/$SEAT.dirty" || true
    echo "locked seat=$SEAT path=/var/lib/toyquant/locks/$SEAT.dirty reason=${VALUE:-manual lock}"
    ;;
  unlock)
    # Phase 5a S3's manual unlock: every HALTED lock's reason is archived before the lock goes, and the close-out dirty
    # lock is cleared in the same action. The script is tracked and self-tested (a lock deleted without its reason is a
    # kill with no record); a dispatch that cannot find it says so instead of printing a green unlock that did nothing.
    [ -n "${SEAT:-}" ] || { echo "unlock needs a seat (--seat 1|nes)" >&2; exit 2; }
    if [ -f /tmp/toyquant-unlock-seat.sh ]; then
      sudo bash /tmp/toyquant-unlock-seat.sh "$SEAT" || exit 1
    else
      echo "unlock: /tmp/toyquant-unlock-seat.sh is missing; the seat was NOT unlocked" >&2
      exit 1
    fi
    ;;
  report)
    # The report on demand: the same file the timer runs, for the window `at` names, with the mail printed
    # instead of sent (`--no-mail`). It writes the ledger row, which is how a window the timer missed is
    # backfilled, and it is how the row's path, the unit's `ReadWritePaths=` sandbox and the scan's grace are
    # checked without waiting for 15:35.
    #
    # The report reads the session's journal, and the service account is in `systemd-journal` because the
    # bootstrap adds it (`usermod -aG`), which is what makes this one-off run see what the timer sees. Measured
    # 2026-11-27: without the membership the scan came back empty and the row said `sessions=0` about a session
    # that traded twelve times.
    # A seat's report reads that seat's journal and writes that seat's file: `--seat` is the one flag that carries
    # both, so a dispatch cannot mail one seat's numbers under another's name.
    SEAT_ARGS=""
    SEAT_ENV=""
    if [ -n "${SEAT:-}" ]; then
      SEAT_ARGS="--seat $SEAT"
      # **The seat's own instrument, as report_seats.sh already passes it.** Without it the venue context and the
      # funding-bill read default to `okx_probe.INST`'s BTC-USDT-SWAP: measured 2026-12-19 on the 12-18 re-derive,
      # UP's row read 9.4B turnover (= BTC's) instead of 1.5M and funding 0 instead of its 4 bills, and NES read BTC's
      # cells too. `RELAY_INSTRUMENT` is the seat env's own name; the live yaml's symbol is the fallback.
      seat_inst=$(sudo sed -n 's/^RELAY_INSTRUMENT=//p' "/etc/toyquant/live-$SEAT.env" 2>/dev/null | tail -1)
      if [ -z "$seat_inst" ]; then
        seat_inst=$(sudo sed -n 's/^[[:space:]]*symbol:[[:space:]]*//p' "/etc/toyquant/live-$SEAT.yaml" 2>/dev/null | head -1)
      fi
      if [ -n "$seat_inst" ]; then SEAT_ENV="env INST_ID= RELAY_INSTRUMENT=$seat_inst"; fi
      # The seat's own hours: `daily_report.py`'s default is seat 1's 12:30-15:30, so a NES report without these names
      # the wrong window (measured 2026-12-01, the first NES close: the row for 01:30-04:30 was never written because
      # the report was aimed at seat 1's clock). The env file is the one the bootstrap turns into the drop-ins.
      # A scheduled (`schedule:` table) seat's report windows are its schedule's ACTIVE rows -- NES reports
      # 00:01-06:00, 06:00-09:00 and 09:00-24:00, UP 00:01-24:00 -- and `daily_report.py --seat` reads them from the
      # live yaml itself. The env's WINDOW_START/WINDOW_STOP is the all-day report clock and would name the wrong window
      # for a 06:05 or 09:05 report (read 2026-12-19: `--ops report --seat nes` would have reported 00:01-24:00);
      # the env pair is passed only to a windowed seat, whose windows really are those two clocks.
      if ! sudo grep -qE '^schedule:' "/etc/toyquant/live-$SEAT.yaml" 2>/dev/null; then
        SEAT_START=$(sudo sed -n 's/^WINDOW_START=//p' "/etc/toyquant/live-$SEAT.env" 2>/dev/null | tail -1)
        SEAT_STOP=$(sudo sed -n 's/^WINDOW_STOP=//p' "/etc/toyquant/live-$SEAT.env" 2>/dev/null | tail -1)
        if [ -n "$SEAT_START" ]; then SEAT_ARGS="$SEAT_ARGS --window-start $SEAT_START"; fi
        if [ -n "$SEAT_STOP" ]; then SEAT_ARGS="$SEAT_ARGS --window-end $SEAT_STOP"; fi
      fi
    fi
    if [ -n "${AT:-}" ]; then
      sudo -u toyquant $SEAT_ENV /usr/bin/python3 /opt/toyquant/deploy/daily_report.py --no-mail --at "$AT" $SEAT_ARGS
    else
      sudo -u toyquant $SEAT_ENV /usr/bin/python3 /opt/toyquant/deploy/daily_report.py --no-mail $SEAT_ARGS
    fi
    ;;
  ledger)
    # The window series, read from the host rather than remembered. `daily_report.py` appends one row per closed
    # window after it mails, so this is the only place the series exists between deploys; an empty cell is a
    # line the journal did not carry, never a zero, which is why the header travels with the rows.
    #
    # **A templated host's series are per seat, and the plain `window_ledger.csv` is seat 1's retired file.** With no
    # `--seat`, reading that file alone answered with a stale legacy row while the live seats' rows sat in
    # `window_ledger-<seat>.csv` (measured 2026-12-19: the last row read 2026-12-18T12:30Z FAIL, nine hours after UP/NES
    # wrote theirs). With no `--seat`, name the per-seat files and print each seat's header and last row; `--seat <s>`
    # reads one series. The legacy file is still listed, labelled legacy, and never presented as a live seat's series.
    if [ -z "${SEAT:-}" ]; then
      live_seats=$(sudo sed -e 's/#.*//' -e 's/[[:space:]]//g' /etc/toyquant/seats 2>/dev/null | grep -v '^$' || true)
      if [ -n "$live_seats" ] && sudo ls /opt/toyquant/data/runtime/window_ledger-*.csv >/dev/null 2>&1; then
        echo "ledger: no --seat; this host writes one series per seat (window_ledger-<seat>.csv)."
        echo "ledger: pass --seat <name> for one series; showing the header and last row of each seat's series:"
        for s in $live_seats; do
          f="/opt/toyquant/data/runtime/window_ledger-$s.csv"
          if sudo test -f "$f"; then
            echo "-- seat $s ($f, $(sudo wc -l < "$f") line(s) with the header)"
            sudo head -1 "$f"
            sudo tail -n 1 "$f"
          else
            echo "-- seat $s: no $f yet"
          fi
        done
        if sudo test -f /opt/toyquant/data/runtime/window_ledger.csv; then
          echo "-- legacy shared file /opt/toyquant/data/runtime/window_ledger.csv (seat 1, retired here; not a live seat's series)"
          sudo tail -n 1 /opt/toyquant/data/runtime/window_ledger.csv
        fi
        exit 0
      fi
    fi
    LEDGER=/opt/toyquant/data/runtime/window_ledger.csv
    if [ -n "${SEAT:-}" ]; then LEDGER="/opt/toyquant/data/runtime/window_ledger-$SEAT.csv"; fi
    if ! sudo test -f "$LEDGER"; then
      echo "ledger: no $LEDGER yet -- the report appends the first row after a closed window"
      echo '-- the ledgers this host carries'
      sudo ls -l /opt/toyquant/data/runtime/window_ledger*.csv 2>/dev/null || echo '   (none)'
      exit 0
    fi
    sudo head -1 "$LEDGER"
    echo '-- the last twenty windows'
    sudo tail -n 20 "$LEDGER"
    echo "ledger: $(sudo wc -l < "$LEDGER") line(s) with the header"
    ;;
  set-key)
    # The instrument's own parameters, changed from here rather than by hand in an editor. Three authorities do
    # the refusing: the tool's allowlist (`AGENT_KEYS` -- a size, a loss limit, the seat or an endpoint is the
    # operator's and is refused by name), its parser (a key the engine does not take), and its couplings (the
    # file the engine would start from). The previous file is kept beside the new one, and the flags are re-read
    # so the job log carries what the next session will actually run. A running session is untouched: the file
    # is read at `ExecStartPre`, so the change lands on the next start.
    if [ -z "${KEY:-}" ] || [ -z "${VALUE:-}" ]; then
      echo "set-key needs both key and value" >&2; exit 2
    fi
    # `key` and `value` may each be a comma-separated list, zipped in order, because the order-budget card's
    # values are one decision and half of them is a file that describes a session nobody registered. The tool
    # writes atomically: one backup, and no write at all if any assignment is refused. `add` decides whether a
    # key whose line is absent is appended -- without it the tool refuses, because a new key is a decision.
    IFS=',' read -r -a SET_KEYS <<< "$KEY"
    IFS=',' read -r -a SET_VALUES <<< "$VALUE"
    if [ "${#SET_KEYS[@]}" -ne "${#SET_VALUES[@]}" ]; then
      echo "set-key: ${#SET_KEYS[@]} key(s) against ${#SET_VALUES[@]} value(s) -- they are zipped, so they must match" >&2
      exit 2
    fi
    ASSIGNMENT=""
    for i in "${!SET_KEYS[@]}"; do
      ITEM="${SET_KEYS[$i]}=${SET_VALUES[$i]}"
      ASSIGNMENT="${ASSIGNMENT:+$ASSIGNMENT,}$ITEM"
    done
    # The seat's own file, by the same mapping the units and install_profile use: seat 1 is the plain live.yaml, every
    # other seat is live-<seat>.yaml. Measured 2026-12-06: the hard-coded live.yaml wrote seat 1's file for every seat.
    set_seat=${SEAT:-}
    if [ -z "$set_seat" ]; then echo "set-key needs a seat (--seat): a no-seat write went to the retired seat 1's live.yaml, which no unit reads (2026-12-11)" >&2; exit 2; fi
    case "$set_seat" in
      1) set_cfg=/etc/toyquant/live.yaml ;;
      *) set_cfg="/etc/toyquant/live-$set_seat.yaml" ;;
    esac
    echo "set-key: $ASSIGNMENT seat=$set_seat file=$set_cfg"
    if [ "${ADD:-false}" = "true" ]; then
      sudo env TOYQUANT_LIVE_SCHEMA=/tmp/toyquant-params-schema.yaml python3 /tmp/toyquant-live-config.py --set "$ASSIGNMENT" --add --file "$set_cfg"
    else
      sudo env TOYQUANT_LIVE_SCHEMA=/tmp/toyquant-params-schema.yaml python3 /tmp/toyquant-live-config.py --set "$ASSIGNMENT" --file "$set_cfg"
    fi
    SET_STATUS=$?
    echo "-- the file now says"
    sudo env TOYQUANT_LIVE_SCHEMA=/tmp/toyquant-params-schema.yaml python3 /tmp/toyquant-live-config.py --check "$set_cfg"
    echo "-- and the next session would run with"
    sudo env TOYQUANT_LIVE_SCHEMA=/tmp/toyquant-params-schema.yaml python3 /tmp/toyquant-live-config.py --flags "$set_cfg" 2>&1 | head -30
    exit "$SET_STATUS"
    ;;
  unset-key)
    # The seat's own env file may name a key the shared file already carries, and the later EnvironmentFile wins:
    # the NES seat's demo pair overrode the shared production key, so the relay and every probe answered 401 while
    # the UP seat (which reads only the shared file) filled through the same account. Removing the line restores the
    # fallback; the backup is kept and nothing else in the file is touched.
    seat=${SEAT:-1}
    if [ "$seat" = "1" ]; then envfile="/etc/toyquant/live.env"; else envfile="/etc/toyquant/live-$seat.env"; fi
    sudo test -f "$envfile" || { echo "unset-key: $envfile is absent" >&2; exit 1; }
    pattern=${KEY:-TOYQUANT_}
    removed=$(sudo grep -c "^[[:space:]]*\(export[[:space:]]\{1,\}\)\{0,1\}${pattern}" "$envfile" 2>/dev/null || true)
    sudo cp -a "$envfile" "$envfile.bak-unset-key"
    sudo sed -i "/^[[:space:]]*\(export[[:space:]]\{1,\}\)\{0,1\}${pattern}/d" "$envfile"
    echo "unset-key seat=$seat file=$envfile pattern=$pattern removed=${removed:-0} backup=$envfile.bak-unset-key"
    ;;
  set-env)
    # Set one env key to a value on a seat's own env file, so a seat can override the shared file's fallback (the NES
    # seat inherits `RELAY_ORDER_LIVE=1` from `live.env`; `set-env RELAY_ORDER_LIVE 0` overrides it to simulated). The
    # existing line is removed first and the new one appended, with a backup; nothing else in the file is touched.
    seat=${SEAT:-1}
    if [ "$seat" = "1" ]; then envfile="/etc/toyquant/live.env"; else envfile="/etc/toyquant/live-$seat.env"; fi
    [ -n "${KEY:-}" ] && [ -n "${VALUE:-}" ] || { echo "set-env needs both --key and --value" >&2; exit 2; }
    case "$KEY" in *[!0-9A-Za-z_]*) echo "set-env: --key takes an env key name, not '$KEY'" >&2; exit 2 ;; esac
    sudo test -f "$envfile" || { echo "set-env: $envfile is absent" >&2; exit 1; }
    sudo cp -a "$envfile" "$envfile.bak-set-env"
    sudo sed -i "/^[[:space:]]*\(export[[:space:]]\{1,\}\)\{0,1\}${KEY}=/d" "$envfile"
    printf '%s=%s\n' "$KEY" "$VALUE" | sudo tee -a "$envfile" >/dev/null
    echo "set-env seat=$seat file=$envfile $KEY=$VALUE backup=$envfile.bak-set-env"
    ;;
  seat)
    # A second seat's two files, written on the host rather than by hand. The writer is
    # `/opt/toyquant/deploy/seat_files.py`: it renders `live-<seat>.yaml` from the **shipped** template (so a seat
    # gets the shape a deploy proves), writes `live-<seat>.env` from the facts given, refuses seat 1's ports, a
    # ceiling above the template's, an instrument that is not a venue perpetual and a key it does not know,
    # checks the result with `live_config.py`, backs up what was there and only then moves it into place. It is
    # the seat-level half of `set-key`, and it exists because the guardrail used to be "the seat is the
    # operator's": the owner delegated that on 2026-11-29, so the decision is now a command with the same three
    # authorities (allowlist, parser, couplings) rather than a hand edit nobody can re-run.
    if [ -z "${SEAT:-}" ]; then
      echo "seat: name the seat (--seat)" >&2; exit 2
    fi
    if [ -n "${KEY:-}" ] || [ -n "${VALUE:-}" ]; then
      # The pre-manifest path: a --key/--value spec, rendered from the shipped template.
      [ -n "${KEY:-}" ] && [ -n "${VALUE:-}" ] || { echo "seat: --key and --value go together" >&2; exit 2; }
      case "$SEAT" in *,*) echo "seat: --key/--value writes one seat, not a list ('$SEAT')" >&2; exit 2 ;; esac
      sudo python3 /tmp/toyquant-seat-files.py --seat "$SEAT" --key "$KEY" --value "$VALUE" \
        --etc /etc/toyquant --repo /opt/toyquant
      SEAT_STATUS=$?
    else
      # Phase 1 Stage 2: the manifest is the spec -- config/seats/<seat>.yaml and its profile, scp'd per seat by the
      # workflow. `--seat a,b,c` renders each in one dispatch (2026-12-07: three single-seat dispatches for three seats).
      SEAT_STATUS=0
      for seat in $(printf '%s' "$SEAT" | tr ',' ' '); do
        manifest="/tmp/toyquant-seat-$seat-manifest.yaml"
        profile="/tmp/toyquant-seat-$seat-profile.yaml"
        if [ ! -f "$manifest" ] || [ ! -f "$profile" ]; then
          echo "seat: the manifest mode needs $manifest and $profile (scp'd by ops.yml for each seat in the list)" >&2
          exit 2
        fi
        sudo python3 /tmp/toyquant-seat-files.py --seat "$seat" \
          --manifest "$manifest" --profile "$profile" --etc /etc/toyquant --repo /opt/toyquant || SEAT_STATUS=$?
      done
    fi
    # A window change is armed with the render: the drop-ins come from the same env file, so the sync runs here and a
    # window change costs one dispatch, not a deploy (2026-12-07).
    if [ -f /tmp/toyquant-window-timers.sh ]; then
      sudo bash /tmp/toyquant-window-timers.sh $(printf '%s' "$SEAT" | tr ',' ' ') || SEAT_STATUS=$?
    else
      echo "seat: /tmp/toyquant-window-timers.sh is missing; the window timers were not synced" >&2
    fi
    echo "-- /etc/toyquant/seats now says"
    sudo cat /etc/toyquant/seats 2>&1 || true
    for seat in $(printf '%s' "$SEAT" | tr ',' ' '); do
      echo "-- $seat's next session would run with"
      sudo python3 /opt/toyquant/tools/live/live_config.py --flags "/etc/toyquant/live-$seat.yaml" 2>&1 | head -20
    done
    echo "-- one deploy enables the units for a seat named in that file (the bootstrap asks LoadState for each)"
    exit "$SEAT_STATUS"
    ;;
  preflight)
    # The six checks the deploy runs before it restarts anything, on their own: the binary starts, the
    # operator's file translates into the engine's arguments, the engine reaches its `[Mode]` line as the
    # service user (against 127.0.0.1:1, so it cannot take the relay's single order client), the credentials
    # are set, the service user can read both files, and each endpoint the engine dials is the relay's listener
    # and is listening. The relay is started for the sixth check (it only connects to the venue and waits for
    # an engine) and left running; **the engine is not started**, which is what makes this the one question
    # that can be asked all afternoon.
    sudo systemctl start toyquant-relay
    seat_market=$(sed -n 's/^RELAY_MARKET_LISTEN=//p' /etc/toyquant/live-up.env 2>/dev/null | tail -1)
    seat_order=$(sed -n 's/^RELAY_ORDER_LISTEN=//p' /etc/toyquant/live-up.env 2>/dev/null | tail -1)
    sudo bash /opt/toyquant/deploy/wait_for_ports.sh "${seat_market:-127.0.0.1:8765}" "${seat_order:-127.0.0.1:8766}"
    if sudo bash /opt/toyquant/deploy/preflight.sh; then
      echo "preflight: this host would start tonight's session (the relay is up for it)"
    else
      echo "preflight: the checks above say it would not" >&2
      exit 1
    fi
    ;;
  cleanup)
    # The host's dead-file cleanup, as an action rather than an ssh session (owner 2026-12-07). Two classes, both
    # already listed read-only by `seat_inventory.sh`: a `live*.yaml` with no `.env` beside it is a retired seat's
    # file, not a seat (`seat_files.py`'s own rule -- the 2026-12-07 fold left `/etc/toyquant/live-1.yaml` that way),
    # and the `live*.bak*` backups older than a day are the inventory's "a cleanup decision, not this script's".
    # A yaml that belongs to a *listed* seat but has lost its env is a fault, not an orphan: it is named and kept.
    # **The listing and every test is `sudo`, not the shell's own**: `/etc/toyquant` is 0750 root:toyquant and the
    # SSH account cannot traverse it unprivileged, so a plain `[ -e ]` reads every file as absent (measured on this
    # branch's first run, 2026-12-07: `removed_orphan_yaml=0` with `live-1.yaml` still on the host -- the same
    # 2026-11-29 failure the seat-list read above already paid for). Everything removed is printed first, so the
    # job log is the record of what the host carried.
    orphan=0
    while IFS= read -r cfg; do
      [ -n "$cfg" ] || continue
      sudo test -f "${cfg%.yaml}.env" && continue
      base=$(basename "$cfg" .yaml); name=${base#live-}
      if sudo test -f /etc/toyquant/seats &&
         sudo grep -qE "^[[:space:]]*${name}([[:space:]]|$)" /etc/toyquant/seats; then
        echo "SKIP $cfg: a listed seat whose ${name}.env is missing -- a fault, not an orphan"
        continue
      fi
      echo "removing $cfg"
      sudo rm -f -- "$cfg" || continue
      orphan=$((orphan + 1))
    done < <(sudo find /etc/toyquant -maxdepth 1 -name 'live*.yaml' 2>/dev/null | sort)
    echo "removed_orphan_yaml=$orphan"
    # Class 3 (owner 2026-12-09): the retired plain unit's config. The fold moved seat 1 to `toyquant-live@up` and
    # disabled the plain unit, but `/etc/toyquant/live.yaml` stays behind; it is not an orphan (its `live.env` is the
    # shared credential file), so class 1 cannot see it, and the deploy's bootstrap re-seeds it from the template
    # whenever it is missing. The conditions are the host's own: the fold is complete (`live-up.yaml` exists) and the
    # plain unit is disabled. `live.env` STAYS -- the templates load it first for the account's credentials.
    retired1=0
    if sudo test -f /etc/toyquant/live.yaml && sudo test -f /etc/toyquant/live-up.yaml        && ! sudo systemctl is-enabled --quiet toyquant-live 2>/dev/null; then
      echo "removing /etc/toyquant/live.yaml (the retired plain unit's config; live.env stays as the shared credential)"
      sudo rm -f -- /etc/toyquant/live.yaml && retired1=$((retired1 + 1))
    fi
    echo "removed_retired_seat1_yaml=$retired1"
    bak=0
    while IFS= read -r f; do
      [ -n "$f" ] || continue
      echo "removing $f"
      sudo rm -f -- "$f" || continue
      bak=$((bak + 1))
    done < <(sudo find /etc/toyquant -maxdepth 1 -name 'live*.bak*' -mtime +1 2>/dev/null | sort)
    echo "removed_old_backups=$bak"
    echo '-- after'; sudo bash /tmp/toyquant-seat-inventory.sh 2>&1 | tail -20 || true
    ;;
  health)
    # The deploy's health verdict, as an action: `check_health.sh` enumerates the active seats and the relays from the
    # seats file, so it answers for the templated layout too (2026-12-11 audit). Read-only; the exit status is the
    # verdict, which is what a dispatch's `wait` reports.
    sudo bash /opt/toyquant/deploy/check_health.sh
    ;;
  verify)
    # One read for "is this seat healthy after a fill / a start / a restart": units, check_health, calendar, the
    # runtime-vs-schedule check and the host inventory, ending in one VERIFY line. Read-only; the script is the tree's,
    # sent with the workflow (its own self-test runs in predeploy).
    if [ -z "${SEAT:-}" ]; then echo "verify needs a seat (--seat)" >&2; exit 2; fi
    sudo bash /tmp/toyquant-verify-seat.sh "$SEAT"
    ;;
  diagnose)
    # The question a deploy asks when bootstrap says "install toyquant-relay" and the next `systemctl restart`
    # says "Unit toyquant-relay.service not found" (measured 2026-11-27): is the file on disk, is it in the unit
    # search path, and does systemd list it? A unit that exists and is not loaded is a reload or namespace
    # question, and these lines answer it without another round trip.
    echo '-- what systemd knows'
    for unit in toyquant-relay toyquant-live; do
      for prop in LoadState UnitFileState FragmentPath ActiveState Result NRestarts TimeoutStopUSec; do
        printf '%-16s %-14s %s\n' "$unit" "$prop" "$(systemctl show -p "$prop" --value "$unit" 2>&1)"
      done
    done
    echo '-- what is on disk'
    ls -l /etc/systemd/system/toyquant-* 2>&1 | head -20
    echo '-- the search path and the manager'
    systemctl show -p UnitPath --value 2>&1
    systemctl --version 2>&1 | head -1
    systemd-detect-virt 2>&1 || true
    echo '-- what the file says (first eight lines)'
    head -8 /etc/systemd/system/toyquant-relay@up.service 2>&1
    echo '-- the report timer, and the zone it fires in'
    sudo systemctl list-timers --all toyquant-report.timer --no-pager 2>&1 | head -4
    timedatectl 2>&1 | head -4
    echo '-- the window timers'
    sudo systemctl list-timers --all toyquant-window-start@up.timer toyquant-window-stop@up.timer --no-pager 2>&1 | head -5
    # The seats: the list the bootstrap reads, and every instance it enabled for it. A seat named here with no
    # loaded unit is the question this action exists to answer, one line each.
    echo '-- the seats named in /etc/toyquant/seats'
    sudo cat /etc/toyquant/seats 2>&1 || echo '(no /etc/toyquant/seats: seat 1 only)'
    echo '-- every seat unit systemd knows, and its file state'
    # An instance of a template is not a unit *file*: `list-unit-files 'toyquant-*@*'` returns only the templates (and
    # this loop used to skip them), so the section was always empty. The seats are read from the list the bootstrap
    # reads, and each instance's UnitFileState is what answers "would a reboot start it" (2026-12-11).
    for seat in $(sudo cat /etc/toyquant/seats 2>/dev/null | sed -e 's/#.*//' -e 's/[[:space:]]//g' | grep -v '^$'); do
      for unit in "toyquant-relay@$seat.service" "toyquant-live@$seat.service"; do
        printf '%-40s %-12s %s\n' "$unit" \
          "$(systemctl show -p UnitFileState --value "$unit" 2>&1)" \
          "$(systemctl show -p LoadState --value "$unit" 2>&1)"
      done
    done
    echo '-- the seat timers and when they next fire'
    sudo systemctl list-timers --all 'toyquant-window-*@*' --no-pager 2>&1 | head -6
    echo '-- a seat config, if one exists'
    for cfg in /etc/toyquant/live-*.yaml; do
      [ -f "$cfg" ] || continue
      echo "   $cfg"
      sudo python3 /opt/toyquant/tools/live/live_config.py --flags "$cfg" 2>&1 | head -12
    done
    echo '-- what the session will run with'
    sudo python3 /opt/toyquant/tools/live/live_config.py --flags /etc/toyquant/live.yaml 2>&1 | head -30
    echo '-- the daily mail it would send now (a dry run, nothing is mailed)'
    # Same identity as the timer: the report reads the session's journal and the service account is in
    # `systemd-journal` (the bootstrap adds it), so this one-off run sees what the timer sees.
    sudo -u toyquant /usr/bin/python3 /opt/toyquant/deploy/daily_report.py --dry-run 2>&1 | head -40
    echo '-- who runs, and as whom'
    whoami; sudo whoami; hostname; date -u '+%Y-%m-%dT%H:%M:%SZ'
    echo '-- is there a manager at all, and can it be written to'
    ps -o comm= -p 1 2>&1
    systemctl is-system-running 2>&1 || true
    which -a systemctl 2>&1
    sudo systemctl reset-failed toyquant-relay 2>&1; echo "reset-failed exit=$?"
    sudo systemctl is-active toyquant-relay 2>&1; echo "is-active exit=$?"
    # `systemctl status` exits 3 for a stopped unit, and a stopped unit is a state this action is asked about,
    # not a failure of the asking: measured 2026-11-27, a diagnose run went red with exit 3 because the session
    # was (deliberately) stopped. The last line makes the branch's status say what actually happened.
    sudo systemctl status toyquant-relay --no-pager 2>&1 | head -5 || true
    echo "diagnose: done -- a stopped unit is a state, not a failure"
    ;;
  *)
    echo "unknown action '$ACTION'" >&2; exit 2
    ;;
esac
