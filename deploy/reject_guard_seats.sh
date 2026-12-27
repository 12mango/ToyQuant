#!/usr/bin/env bash
# The rejection guard, per seat, on a timer: a seat that quotes all window and never trades is a fault, not a quiet
# market (the NES's last session: 4,028 orders, 1,337 `venue:51006` refusals, zero fills).
#
# Reads the seats the host runs -- the plain seat 1 when its unit is active, plus every seat named in
# /etc/toyquant/seats whose live unit is active -- and runs `deploy/reject_guard.py` on that seat's order record. A flag
# is printed and the script exits 1; the unit's `OnFailure=` mails the journal tail, so one mail names the seat and the
# reasons. A seat with no record yet (the first minute of a window) is named and skipped, not alarmed; a seat whose unit
# is not active is skipped because yesterday's record is not a live session.
#
#   bash deploy/reject_guard_seats.sh --self-test
set -uo pipefail
here=$(dirname "$0")
python3=${PYTHON:-/usr/bin/python3}
seats_file=${TOYQUANT_SEATS_FILE:-/etc/toyquant/seats}
record_dir=${TOYQUANT_RECORD_DIR:-/var/lib/toyquant}
etc_dir=${TOYQUANT_ETC_DIR:-/etc/toyquant}
health_schedule=${HEALTH_SCHEDULE:-/opt/toyquant/tools/live/health_schedule.py}
stall_max_age_s=${STALL_MAX_AGE_S:-600}
guard_tail_rows=${GUARD_TAIL_ROWS:-200000}   # bounded scan for records >32 MiB; 2026-12-18 timeout fix

# The unit check is a function so the self-test can stub it: the guard is one file read and one `is-active` per seat.
seat_live() { systemctl is-active --quiet "$1"; }
unit_last_start() {  # unit_last_start <unit>: the unit's last activation as unix seconds, or 0 (never active)
  local v
  v=$(systemctl show --timestamp=unix -p ActiveEnterTimestamp --value "$1" 2>/dev/null | tr -d '@[:space:]' || true)
  case "$v" in ''|*[!0-9]*) echo 0 ;; *) echo "$v" ;; esac
}

guard_one() {  # guard_one <seat> <record>: 0 quiet or skipped, 1 alarm
  local seat=$1 record=$2 runtime="$record_dir/runtime-${seat}.json" out rc
  # The runtime half is what can see an adapter-cap exhaustion: an adapter refusal before the wire emits no report row,
  # so the record scan alone would read the NES loop as 0% rejected. The same call still scans the record when present.
  out=$("$python3" "$here/reject_guard.py" --file "$record" --runtime "$runtime" --seat "$seat" \
        --tail-rows "$guard_tail_rows" 2>&1); rc=$?
  case "$rc" in
    0) return 0 ;;
    2) echo "guard: $seat has no record at $record yet; skipped"; return 0 ;;
    *) echo "guard: $seat ALARM"; printf '%s\n' "$out"; return 1 ;;
  esac
}

run_pass() {
  local status=0 seat
  if seat_live toyquant-live; then
    guard_one 1 "$record_dir/live_orders.csv" || status=1
  fi
  if [ -f "$seats_file" ]; then
    for seat in $(sed -e 's/#.*//' -e 's/[[:space:]]//g' "$seats_file" | grep -v '^$' || true); do
      seat_live "toyquant-live@$seat" || continue
      guard_one "$seat" "$record_dir/live-${seat}_orders.csv" || status=1
    done
  fi
  return "$status"
}

stall_one() {  # stall_one <seat> <unit>: 0 quiet, 1 alarm -- the seat is scheduled to trade but is not quoting
  local seat=$1 unit=$2 yaml="$etc_dir/live-$1.yaml" envf="$etc_dir/live-$1.env" runtime out rc now_clock status=0
  runtime="$record_dir/runtime-${seat}.json"
  now_clock=$(date -u +%H:%M:%S)
  # **A deliberate stop is a persisted hold, not an absence.** `--ops stop --seat <s>` writes `$etc_dir/stopped-<s>`
  # as `<epoch> <UTC> <action>`; a held seat whose unit is down is a stop a person chose, not a dark seat. Measured
  # 2026-12-15: a scheduled seat stopped on a risk-off mailed the GUARD alarm every 10-minute tick while its schedule
  # still said ACTIVE. The hold excuses *inactivity* only: a held seat that is somehow active is still checked against
  # its schedule and runtime, and the hold is spent once the unit starts again (a window-start timer can bring a seat
  # up without an ops action, so a hold must not outlive that start and mask a later crash).
  local held=0 hold_note="" hold_epoch=0 last_start=0
  if [ -f "$etc_dir/stopped-$seat" ]; then
    hold_note=$(head -n 1 "$etc_dir/stopped-$seat" 2>/dev/null || true)
    hold_epoch=${hold_note%% *}
    case "$hold_epoch" in ''|*[!0-9]*) hold_epoch=0 ;; esac
    last_start=$(unit_last_start "$unit")
    if [ "$hold_epoch" -gt 0 ] && [ "$last_start" -gt "$hold_epoch" ]; then
      echo "stall: $seat's stop hold is spent -- the unit started at $last_start after the stop at $hold_epoch"
      held=0
    else
      held=1
    fi
  fi
  if grep -qE '^schedule:' "$yaml" 2>/dev/null; then
    # A scheduled seat is driven by the engine's FSM across its ACTIVE rows: it must be up, its state must be fresh and
    # the regime the schedule asks for must be the regime the runtime reports. The NES was alive in STANDBY for 21.5
    # hours while its schedule said ACTIVE, and nothing mailed (2026-12-11 review).
    if ! seat_live "$unit"; then
      if [ "$held" = 1 ]; then
        echo "stall: $seat is held stopped by the operator (${hold_note:-no note}) -- not alarmed"
        return 0
      fi
      # A restart's startup seconds are not a dark seat: retry once after the grace before alarming (see the windowed
      # branch's note; measured 2026-12-13 15:00:04Z on the DNA pair).
      sleep "${STALL_START_GRACE_S:-45}"
      if ! seat_live "$unit"; then
        echo "stall: $seat is scheduled to trade but $unit is not active -- the seat is dark" >&2
        return 1
      fi
    fi
    if [ ! -f "$runtime" ]; then
      echo "stall: $seat is active but has no runtime state at $runtime" >&2
      status=1
    else
      local age
      age=$(( $(date +%s) - $(stat -c %Y "$runtime") ))
      if [ "$age" -gt "$stall_max_age_s" ]; then
        echo "stall: $seat is active but its runtime state is ${age}s old (no heartbeat for over ${stall_max_age_s}s)" >&2
        status=1
      fi
      if [ -x "$health_schedule" ]; then
        out=$("$health_schedule" --config "$yaml" --state "$runtime" --seat "$seat" --now "$now_clock" \
                             --boundary-grace-s "${STALL_BOUNDARY_GRACE_S:-15}" 2>&1); rc=$?
      elif [ -f "$health_schedule" ]; then
        out=$("$python3" "$health_schedule" --config "$yaml" --state "$runtime" --seat "$seat" --now "$now_clock" \
                             --boundary-grace-s "${STALL_BOUNDARY_GRACE_S:-15}" 2>&1); rc=$?
      else
        rc=0; out=""
      fi
      if [ "$rc" -ne 0 ] && [ "$rc" -ne 2 ]; then
        # A schedule row turns at a minute boundary and the engine applies it at its next market view. Measured
        # 2026-12-12 09:00:18Z: the guard read the NES runtime 19 s before the engine's 09:00:37 [REGIME_TRANSITION] and
        # mailed an alarm for a seat that was never stalled. The check gets one grace, on a re-read clock, before the
        # row is called a stall; the check itself also allows a runtime matching the adjacent schedule row within
        # STALL_BOUNDARY_GRACE_S (default 15 s) of a row boundary -- the 2026-12-27 00:00:50Z UP read was 10 s before
        # the 00:01 return-to-active boundary while the engine's active->standby landed at 00:00:59.708Z. Outside that
        # grace (or on any mismatched parameter) health_schedule still fails closed.
        sleep "${STALL_GRACE_S:-45}"
        now_clock=$(date -u +%H:%M:%S)
        if [ -x "$health_schedule" ]; then
          out=$("$health_schedule" --config "$yaml" --state "$runtime" --seat "$seat" --now "$now_clock" \
                               --boundary-grace-s "${STALL_BOUNDARY_GRACE_S:-15}" 2>&1); rc=$?
        else
          out=$("$python3" "$health_schedule" --config "$yaml" --state "$runtime" --seat "$seat" --now "$now_clock" \
                               --boundary-grace-s "${STALL_BOUNDARY_GRACE_S:-15}" 2>&1); rc=$?
        fi
      fi
      case "$rc" in
        0) : ;;
        2) echo "stall: $seat has a schedule the health check cannot read (config $yaml / runtime $runtime):" >&2
           printf '%s\n' "$out" >&2; status=1 ;;
        *) echo "stall: $seat's runtime disagrees with the schedule row in force:" >&2
           printf '%s\n' "$out" >&2; status=1 ;;
      esac
    fi
  else
    # A windowed seat is opened by its timer: inside a window the unit must be up. Between windows it is correctly down.
    local start stop now_min in_window=0 starts stops i sm em
    start=$(sed -n 's/^WINDOW_START=//p' "$envf" 2>/dev/null | tail -1)
    stop=$(sed -n 's/^WINDOW_STOP=//p' "$envf" 2>/dev/null | tail -1)
    [ -n "$start" ] || return 0
    now_min=$((10#$(date -u +%H) * 60 + 10#$(date -u +%M)))
    IFS=',' read -r -a starts <<< "$start"
    IFS=',' read -r -a stops <<< "$stop"
    for i in "${!starts[@]}"; do
      sm=${starts[$i]}; em=${stops[$i]:-}
      case "$sm$em" in *[!0-9:]*) continue ;; esac
      sm=$((10#${sm%%:*} * 60 + 10#${sm##*:}))
      if [ "$em" = "24:00" ]; then em=1440; else em=$((10#${em%%:*} * 60 + 10#${em##*:})); fi
      if [ "$now_min" -ge "$sm" ] && [ "$now_min" -lt "$em" ]; then in_window=1; fi
    done
    if [ "$in_window" = 1 ] && ! seat_live "$unit"; then
      if [ "$held" = 1 ]; then
        echo "stall: $seat is held stopped by the operator (${hold_note:-no note}) -- not alarmed"
        return 0
      fi
      # The window timer starts the pair at the window's minute, and a guard tick can land inside the startup seconds:
      # measured 2026-12-13 15:00:04Z, the DNA pair was still starting, the guard mailed a dark-seat alarm, and the
      # pair was active by 15:00:12. A boundary is not a stall until the grace has passed -- the same rule the
      # schedule-health retry below already uses.
      sleep "${STALL_START_GRACE_S:-45}"
      if ! seat_live "$unit"; then
        echo "stall: $seat's window is open but $unit is not active -- the seat is dark" >&2
        status=1
      fi
    fi
  fi
  return "$status"
}

cap_pass() {  # cap_pass: warn when an active seat has spent at least 80% of its session order budget
  # The adapter's session cap latches the seat off for the rest of the process and there is no reset (`5d0720c`): at
  # 80% of the budget the journal gets a line before the latch, so the operator can raise the cap and restart at a
  # boundary. Owner decision 2026-12-19: a warning, not a cap change and not a mailed alarm -- the guard keeps no state
  # (the unit is `ProtectSystem=strict` and read-only by design), so a mail would repeat every cooldown for days.
  local seat runtime stats sent cap pct
  if [ -f "$seats_file" ]; then
    for seat in $(sed -e 's/#.*//' -e 's/[[:space:]]//g' "$seats_file" | grep -v '^$' || true); do
      seat_live "toyquant-live@$seat" || continue
      runtime="$record_dir/runtime-${seat}.json"
      [ -f "$runtime" ] || continue
      stats=$("$python3" -c 'import json, sys
try:
    d = json.load(open(sys.argv[1]))
    print(int(d.get("orders_sent", 0) or 0), int(d.get("max_orders", 0) or 0))
except Exception:
    print("")' "$runtime" 2>/dev/null) || stats=""
      read -r sent cap <<< "$stats" || true
      case "${sent:-}${cap:-}" in ''|*[!0-9]*) continue ;; esac
      [ "$cap" -gt 0 ] || continue
      pct=$(awk -v s="$sent" -v c="$cap" 'BEGIN { printf "%.1f", 100.0 * s / c }')
      if awk -v s="$sent" -v c="$cap" 'BEGIN { exit !(s >= 0.8 * c) }'; then
        echo "cap: $seat orders_sent=$sent/$cap (${pct}% of the session budget) -- the adapter cap latch is terminal for this process; raise the cap and restart at a boundary" >&2
      fi
    done
  fi
  return 0
}

stall_pass() {  # stall_pass: every seat the host runs, one alarm each
  local status=0 seat
  if [ -f "$seats_file" ]; then
    for seat in $(sed -e 's/#.*//' -e 's/[[:space:]]//g' "$seats_file" | grep -v '^$' || true); do
      stall_one "$seat" "toyquant-live@$seat" || status=1
    done
  fi
  return "$status"
}

write_record() {  # write_record <path> <orders> <rejects>
  local path=$1 orders=$2 rejects=$3 i
  {
    printf 'seq,kind,order_id,symbol,side,price,qty,ts,exec_type,cancel_reason,reject_reason,liquidity_role,fee,owner,tif,local_us,mid,clip,queue_ahead\n'
    for i in $(seq 1 "$orders"); do
      printf '%s,order,%s,X-USDT-SWAP,B,1,1,0,,,,,,,MarketMaker,gtc,0,1,1,\n' "$((2 * i))" "$i"
    done
    for i in $(seq 1 "$rejects"); do
      printf '%s,report,%s,X-USDT-SWAP,B,0,0,0,rejected,,venue:51006,,,,0,1,\n' "$((2 * i + 1))" "$i"
    done
  } > "$path"
}

self_test() {
  local tmp out rc
  STALL_START_GRACE_S=0   # the grace is logic, not a wait: the cases below complete instantly
  STALL_GRACE_S=0
  unit_last_start() { echo 0; }   # no unit has started after a hold unless a case says so
  tmp=$(mktemp -d) || { echo "reject_guard_seats self-test: no temp dir" >&2; return 1; }
  seats_file=$tmp/seats
  record_dir=$tmp
  write_record "$tmp/live-x_orders.csv" 60 60      # 100 % refused, a run of 60: both alarms
  write_record "$tmp/live-y_orders.csv" 60 1       # one refusal in 60: quiet
  seat_live() { case "$1" in toyquant-live@x|toyquant-live@y|toyquant-live@z) return 0 ;; *) return 1 ;; esac; }
  printf 'x\n' > "$tmp/seats"
  out=$(run_pass 2>&1); rc=$?
  if [ "$rc" != 1 ] || ! grep -q 'guard: x ALARM' <<< "$out"; then
    echo "reject_guard_seats self-test: the alarming seat did not alarm (rc=$rc): $out" >&2; rm -rf "$tmp"; return 1
  fi
  printf 'y\nz\n' > "$tmp/seats"
  out=$(run_pass 2>&1); rc=$?
  if [ "$rc" != 0 ] || grep -q 'ALARM' <<< "$out"; then
    echo "reject_guard_seats self-test: the quiet/missing pass did not stay quiet (rc=$rc): $out" >&2
    rm -rf "$tmp"; return 1
  fi
  if ! grep -q 'guard: z has no record' <<< "$out"; then
    echo "reject_guard_seats self-test: the missing record was not named: $out" >&2; rm -rf "$tmp"; return 1
  fi
  # The stall pass: a scheduled seat whose runtime disagrees with the row in force (the NES class) alarms; the same
  # seat with a matching runtime is quiet; a scheduled seat with no unit active alarms.
  etc_dir=$tmp/etc; mkdir -p "$etc_dir"
  printf 'schedule:\n  r1: "00:01-24:00 active 1 1 3 0"\n' > "$etc_dir/live-x.yaml"
  touch "$tmp/runtime-x.json"
  printf '#!/bin/sh\nexit 1\n' > "$tmp/fake_health.sh"; chmod +x "$tmp/fake_health.sh"
  health_schedule=$tmp/fake_health.sh
  seat_live() { case "$1" in toyquant-live@x) return 0 ;; *) return 1 ;; esac; }
  printf 'x\n' > "$tmp/seats"
  out=$(stall_pass 2>&1); rc=$?
  if [ "$rc" != 1 ] || ! grep -q 'runtime disagrees' <<< "$out"; then
    echo "reject_guard_seats self-test: the stalled seat did not alarm (rc=$rc): $out" >&2; rm -rf "$tmp"; return 1
  fi
  printf '#!/bin/sh\nexit 0\n' > "$tmp/fake_health.sh"
  out=$(stall_pass 2>&1); rc=$?
  if [ "$rc" != 0 ]; then
    echo "reject_guard_seats self-test: a matching runtime alarmed (rc=$rc): $out" >&2; rm -rf "$tmp"; return 1
  fi
  # The health check is called on a second-resolution clock and with the boundary grace (2026-12-27): the 00:00:50Z
  # read must be distinguishable from 00:00:00 and the ±15 s boundary allowance is the checker's, not a retry.
  printf '#!/bin/sh\nprintf "%%s\\n" "$@" > "%s/health_args"\nexit 0\n' "$tmp" > "$tmp/fake_health.sh"; chmod +x "$tmp/fake_health.sh"
  out=$(stall_pass 2>&1); rc=$?
  if [ "$rc" != 0 ] || ! grep -qx -- '--boundary-grace-s' "$tmp/health_args" || ! grep -qx -- '15' "$tmp/health_args" \
      || ! grep -qE '^[0-9]{2}:[0-9]{2}:[0-9]{2}$' "$tmp/health_args"; then
    echo "reject_guard_seats self-test: the health check was not called with --boundary-grace-s 15 and an HH:MM:SS clock (rc=$rc): $(tr '\n' ' ' < "$tmp/health_args" 2>/dev/null)" >&2
    rm -rf "$tmp"; return 1
  fi
  printf '#!/bin/sh\nexit 0\n' > "$tmp/fake_health.sh"; chmod +x "$tmp/fake_health.sh"
  seat_live() { return 1; }
  out=$(stall_pass 2>&1); rc=$?
  if [ "$rc" != 1 ] || ! grep -q 'the seat is dark' <<< "$out"; then
    echo "reject_guard_seats self-test: a dark scheduled seat did not alarm (rc=$rc): $out" >&2; rm -rf "$tmp"; return 1
  fi
  # A deliberate stop: the hold beside the seat config keeps a down scheduled seat quiet; the same seat active with a
  # disagreeing runtime still alarms (the hold excuses inactivity only); with the hold gone the dark alarm returns.
  printf '#!/bin/sh\nexit 1\n' > "$tmp/fake_health.sh"; chmod +x "$tmp/fake_health.sh"
  seat_live() { case "$1" in toyquant-live@x) return 0 ;; *) return 1 ;; esac; }
  printf '%s 2026-12-15T16:33:00Z operator stop\n' "$(date -u -d '2026-12-15T16:33:00Z' +%s)" > "$etc_dir/stopped-x"
  out=$(stall_pass 2>&1); rc=$?
  if [ "$rc" != 1 ] || ! grep -q 'runtime disagrees' <<< "$out"; then
    echo "reject_guard_seats self-test: a held but active seat with a disagreeing runtime did not alarm (rc=$rc): $out" >&2
    rm -rf "$tmp"; return 1
  fi
  seat_live() { return 1; }
  out=$(stall_pass 2>&1); rc=$?
  if [ "$rc" != 0 ] || ! grep -q 'held stopped by the operator' <<< "$out"; then
    echo "reject_guard_seats self-test: a held inactive scheduled seat alarmed (rc=$rc): $out" >&2; rm -rf "$tmp"; return 1
  fi
  # A hold is spent once the unit starts again: a later dark unit alarms even though the old hold file is still there.
  unit_last_start() { echo $(( $(printf '2026-12-15T16:33:00Z' >/dev/null; date -u -d '2026-12-15T16:33:00Z' +%s) + 10 )); }
  printf '%s 2026-12-15T16:33:00Z operator stop\n' "$(date -u -d '2026-12-15T16:33:00Z' +%s)" > "$etc_dir/stopped-x"
  out=$(stall_pass 2>&1); rc=$?
  if [ "$rc" != 1 ] || ! grep -q 'the seat is dark' <<< "$out"; then
    echo "reject_guard_seats self-test: a hold spent by a later unit start still quieted a dark seat (rc=$rc): $out" >&2
    rm -rf "$tmp"; return 1
  fi
  unit_last_start() { echo 0; }
  rm -f "$etc_dir/stopped-x"
  # The window-start race (the 2026-12-13 15:00:04Z DNA class): a windowed seat whose pair is still starting must not
  # alarm, and a permanently dark one must.
  rm -f "$etc_dir/live-x.yaml"
  printf 'WINDOW_START=00:00\nWINDOW_STOP=24:00\n' > "$etc_dir/live-x.env"
  calls=0
  seat_live() { calls=$((calls + 1)); [ "$calls" -ge 2 ]; }
  out=$(stall_pass 2>&1); rc=$?
  if [ "$rc" != 0 ] || grep -q 'the seat is dark' <<< "$out"; then
    echo "reject_guard_seats self-test: a starting windowed pair alarmed (rc=$rc): $out" >&2; rm -rf "$tmp"; return 1
  fi
  seat_live() { return 1; }
  printf '2026-12-15T16:33:00Z operator stop\n' > "$etc_dir/stopped-x"
  out=$(stall_pass 2>&1); rc=$?
  if [ "$rc" != 0 ] || ! grep -q 'held stopped by the operator' <<< "$out"; then
    echo "reject_guard_seats self-test: a held open-window seat alarmed (rc=$rc): $out" >&2; rm -rf "$tmp"; return 1
  fi
  rm -f "$etc_dir/stopped-x"
  out=$(stall_pass 2>&1); rc=$?
  if [ "$rc" != 1 ] || ! grep -q "window is open" <<< "$out"; then
    echo "reject_guard_seats self-test: a dark windowed seat did not alarm (rc=$rc): $out" >&2; rm -rf "$tmp"; return 1
  fi
  # The adapter-cap latch: an active seat whose runtime carries `adapter_cap` (or a spent order budget) alarms even
  # with a clean order record, because an adapter refusal emits no report row. A normal risk pause, a scheduled
  # standby beat and an inactive/held seat alarm nothing; a refusal storm is the new `refusing` signal, not `blocked`.
  seat_live() { case "$1" in toyquant-live@x) return 0 ;; *) return 1 ;; esac; }
  printf 'x\n' > "$tmp/seats"
  write_record "$tmp/live-x_orders.csv" 5 0
  rm -f "$tmp/runtime-x.json"
  out=$(run_pass 2>&1); rc=$?
  if [ "$rc" != 0 ] || grep -q 'ALARM' <<< "$out"; then
    echo "reject_guard_seats self-test: a clean record with no runtime alarmed (rc=$rc): $out" >&2
    rm -rf "$tmp"; return 1
  fi
  printf '{"regime":"active","halted":false,"adapter_cap":true,"orders_sent":4000,"max_orders":4000,"refused_by_adapter":0,"refused_delta":0,"risk_paused":false,"kill_switch":false,"position_units":0}\n' \
    > "$tmp/runtime-x.json"
  out=$(run_pass 2>&1); rc=$?
  if [ "$rc" != 1 ] || ! grep -q 'ADAPTER_CAP seat=x' <<< "$out"; then
    echo "reject_guard_seats self-test: a latched active seat did not alarm (rc=$rc): $out" >&2
    rm -rf "$tmp"; return 1
  fi
  # A latched seat that is inactive (stopped or held) is not checked: off-schedule seats never alarm.
  seat_live() { return 1; }
  out=$(run_pass 2>&1); rc=$?
  if [ "$rc" != 0 ] || grep -q 'ALARM' <<< "$out"; then
    echo "reject_guard_seats self-test: an inactive latched seat alarmed (rc=$rc): $out" >&2
    rm -rf "$tmp"; return 1
  fi
  seat_live() { case "$1" in toyquant-live@x) return 0 ;; *) return 1 ;; esac; }
  # A normal risk pause is `blocked`, not the cap latch or a storm: quiet.
  printf '{"regime":"active","halted":false,"adapter_cap":false,"orders_sent":5,"max_orders":4000,"refused_by_adapter":0,"refused_delta":0,"risk_paused":true,"kill_switch":false,"position_units":0}\n' \
    > "$tmp/runtime-x.json"
  out=$(run_pass 2>&1); rc=$?
  if [ "$rc" != 0 ] || grep -q 'ALARM' <<< "$out"; then
    echo "reject_guard_seats self-test: a risk pause alarmed (rc=$rc): $out" >&2
    rm -rf "$tmp"; return 1
  fi
  # A scheduled STANDBY beat is not a storm either.
  printf '{"regime":"standby","halted":false,"adapter_cap":false,"orders_sent":5,"max_orders":4000,"refused_by_adapter":0,"refused_delta":0,"risk_paused":false,"kill_switch":false,"position_units":0}\n' \
    > "$tmp/runtime-x.json"
  out=$(run_pass 2>&1); rc=$?
  if [ "$rc" != 0 ] || grep -q 'ALARM' <<< "$out"; then
    echo "reject_guard_seats self-test: a standby beat alarmed (rc=$rc): $out" >&2
    rm -rf "$tmp"; return 1
  fi
  # A refusal storm while active and not risk-paused is its own alarm; the same delta under a risk pause is quiet.
  printf '{"regime":"active","halted":false,"adapter_cap":false,"orders_sent":5,"max_orders":4000,"refused_by_adapter":40,"refused_delta":12,"risk_paused":false,"kill_switch":false,"position_units":0}\n' \
    > "$tmp/runtime-x.json"
  out=$(run_pass 2>&1); rc=$?
  if [ "$rc" != 1 ] || ! grep -q 'REFUSAL_STORM seat=x' <<< "$out"; then
    echo "reject_guard_seats self-test: a refusal storm did not alarm (rc=$rc): $out" >&2
    rm -rf "$tmp"; return 1
  fi
  printf '{"regime":"active","halted":false,"adapter_cap":false,"orders_sent":5,"max_orders":4000,"refused_by_adapter":40,"refused_delta":12,"risk_paused":true,"kill_switch":false,"position_units":0}\n' \
    > "$tmp/runtime-x.json"
  out=$(run_pass 2>&1); rc=$?
  if [ "$rc" != 0 ] || grep -q 'ALARM' <<< "$out"; then
    echo "reject_guard_seats self-test: a refusal delta under a risk pause alarmed (rc=$rc): $out" >&2
    rm -rf "$tmp"; return 1
  fi
  # The 80% cap-usage warning: a warn line at 160,000/200,000 on an active seat, nothing below it, and never a failure
  # of the pass (the cap-latch alarm stays reject_guard.py's ADAPTER_CAP once latched).
  seat_live() { case "$1" in toyquant-live@x) return 0 ;; *) return 1 ;; esac; }
  write_record "$tmp/live-x_orders.csv" 5 0
  printf '{"regime":"active","halted":false,"adapter_cap":false,"orders_sent":160000,"max_orders":200000,"refused_by_adapter":0,"refused_delta":0,"risk_paused":false,"kill_switch":false,"position_units":0}\n' \
    > "$tmp/runtime-x.json"
  out=$(cap_pass 2>&1); rc=$?
  if [ "$rc" != 0 ] || ! grep -q 'cap: x orders_sent=160000/200000 (80.0% of the session budget)' <<< "$out"; then
    echo "reject_guard_seats self-test: the 80% cap warning did not fire (rc=$rc): $out" >&2; rm -rf "$tmp"; return 1
  fi
  printf '{"regime":"active","halted":false,"adapter_cap":false,"orders_sent":159999,"max_orders":200000,"refused_by_adapter":0,"refused_delta":0,"risk_paused":false,"kill_switch":false,"position_units":0}\n' \
    > "$tmp/runtime-x.json"
  out=$(cap_pass 2>&1); rc=$?
  if [ "$rc" != 0 ] || grep -q 'cap: x' <<< "$out"; then
    echo "reject_guard_seats self-test: a 79.9995% cap warned (rc=$rc): $out" >&2; rm -rf "$tmp"; return 1
  fi
  rm -rf "$tmp"
  echo "reject_guard_seats self-test OK (an alarm names its seat and exits 1; a quiet pass exits 0; a missing record is named, not alarmed; a stalled/dark seat alarms and a matching one stays quiet; a window-start race waits for the grace; an operator hold quiets an inactive seat but not an active one; an adapter-cap latch alarms an active seat while a risk pause, a standby beat and an inactive seat stay quiet; a refusal storm is refusing, not blocked; an 80% session-cap usage warns without failing the pass)"
  return 0
}

if [ "${1:-}" = "--self-test" ]; then
  self_test
  exit $?
fi
guard_status=0
run_pass || guard_status=1
stall_status=0
stall_pass || stall_status=1
cap_pass
if [ "$guard_status" != 0 ] || [ "$stall_status" != 0 ]; then exit 1; fi
exit 0
