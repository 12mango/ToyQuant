#!/usr/bin/env bash
# One read for "is this seat healthy after a fill / a start / a restart": the units, the deploy's health verdict, the
# calendar, the runtime-vs-schedule check and the account inventory, in one dispatch, ending in one VERIFY line.
#
# Why it exists: the 2026-12-29 runbooks spent five to six separate read dispatches after every write to answer this
# (status, health, seats, tail-logs, orders, account), each paying a runner start, a queue wait and a predeploy. A
# composite that runs the same tracked tools in one SSH session costs one dispatch and keeps every verdict the same:
# nothing here is a new check, and any failing component (a unit not active, calenda closed, schedule mismatch,
# health red, inventory red, missing runtime) fails the composite and is named on the VERIFY line.
#
#   sudo bash /opt/toyquant/deploy/verify_seat.sh <seat>
#   bash deploy/verify_seat.sh --self-test
set -uo pipefail
python3=${PYTHON:-/usr/bin/python3}
seat=${1:-}

ETC_DIR=${ETC_DIR:-/etc/toyquant}
RUNTIME_DIR=${RUNTIME_DIR:-/var/lib/toyquant}
LOCK_DIR=${LOCK_DIR:-/var/lib/toyquant}
SYSTEMCTL=${SYSTEMCTL:-systemctl}
CHECK_HEALTH=${CHECK_HEALTH:-/opt/toyquant/deploy/check_health.sh}
SEAT_INVENTORY=${SEAT_INVENTORY:-/tmp/toyquant-seat-inventory.sh}
CALENDAR_GATE=${CALENDAR_GATE:-$(if [ -f /opt/toyquant/tools/live/calendar_gate.py ]; then echo /opt/toyquant/tools/live/calendar_gate.py; else echo /tmp/toyquant-calendar-gate.py; fi)}
CALENDAR_FILE=${CALENDAR_FILE:-/etc/toyquant/calendar.yaml}
HEALTH_SCHEDULE=${HEALTH_SCHEDULE:-/opt/toyquant/tools/live/health_schedule.py}

verify() {
  local seat=$1 overall=0 units_ok=1 health_ok=1 schedule_ok=1 calendar_ok=1 inventory_ok=1 runtime_ok=1
  local kind unit state restarts result out rc runtime yaml
  case "$seat" in ''|*[!a-z0-9]*) echo "verify_seat: '$seat' is not a seat name" >&2; return 2 ;; esac
  yaml="$ETC_DIR/live-$seat.yaml"
  runtime="$RUNTIME_DIR/runtime-$seat.json"
  echo "verify_seat: seat=$seat host=$(hostname) at=$(date -u +%FT%TZ)"
  echo "-- units"
  for kind in relay live; do
    unit="toyquant-$kind@$seat"
    state=$("$SYSTEMCTL" is-active "$unit" 2>/dev/null || true)
    restarts=$("$SYSTEMCTL" show -p NRestarts --value "$unit" 2>/dev/null || true)
    result=$("$SYSTEMCTL" show -p Result --value "$unit" 2>/dev/null || true)
    printf '  %-26s state=%-10s restarts=%-3s result=%s\n' "$unit" "${state:-unknown}" "${restarts:-?}" "${result:-?}"
    if [ "$state" != "active" ] || [ "${restarts:-0}" != "0" ]; then units_ok=0; overall=1; fi
  done
  # The deploy's own verdict: it enumerates the active seats, the relays, the sockets and the [Mode] line.
  echo "-- health (check_health.sh)"
  if [ -f "$CHECK_HEALTH" ]; then
    out=$(bash "$CHECK_HEALTH" 2>&1); rc=$?
    printf '%s\n' "$out"
    if [ "$rc" -ne 0 ]; then health_ok=0; overall=1; fi
  else
    echo "  check_health.sh missing: $CHECK_HEALTH"; health_ok=0; overall=1
  fi
  # The calendar precheck the restart/start actions use: a closed seat is a maintenance window, not a fault to retry.
  echo "-- calendar (restart precheck)"
  if [ -f "$CALENDAR_GATE" ] && [ -f "$CALENDAR_FILE" ]; then
    out=$("$python3" "$CALENDAR_GATE" --config "$yaml" --calendar "$CALENDAR_FILE" --status 2>&1); rc=$?
    echo "  $out"
    case "$rc" in
      0) ;;
      3) calendar_ok=0; overall=1 ;;
      *) calendar_ok=0; overall=1; echo "  calendar check refused (exit $rc)" ;;
    esac
  else
    echo "  calendar gate/calendar not on this host ($CALENDAR_GATE / $CALENDAR_FILE) -- skipped"
  fi
  # The runtime state against the schedule row in force (and the HALTED lock): the guard's own health check.
  echo "-- schedule (health_schedule)"
  if [ -f "$runtime" ] && [ -f "$yaml" ]; then
    out=$("$python3" "$HEALTH_SCHEDULE" --state "$runtime" --config "$yaml" --seat "$seat" \
            --lock-dir "$LOCK_DIR" --now "$(date -u +%H:%M)" 2>&1); rc=$?
    printf '%s\n' "$out"
    if [ "$rc" -ne 0 ]; then schedule_ok=0; overall=1; fi
    echo "-- runtime state"
    "$python3" - "$runtime" <<'PY' || true
import json, sys
try:
    data = json.load(open(sys.argv[1]))
except Exception as error:
    print(f"  runtime unreadable: {error}"); raise SystemExit(0)
for key in ("pid", "regime", "mode", "drain", "drain_reason", "order_size", "inventory_limit", "spread_ticks",
            "skew_bps", "position_units", "halted", "adapter_cap", "kill_switch",
            "target_notional_usd", "usd_cap_k", "kill_switch_loss_usd", "max_exposure_usd",
            "refresh_price_bps", "refresh_price_ticks", "as_skew_bps", "skew_limit", "linear_skew_off",
            "as_skew_steady", "as_skew_vol_scale_ref_bps", "as_skew_inward_round",
            "config_hash", "config_version", "last_reload_utc", "reload_refusals",
            # Phase 3 adoption markers: a carried window must show its basis, and a flat one shows mode=flat/zeros.
            "starting_position_mode", "adopted_position_units", "adoption_mark", "opening_equity_usd",
            "adopted_at_utc", "pending_at_start", "adopted_drain",
            "schedule_hash", "schedule_rows", "last_event_utc_ms"):
    if key in data:
        print(f"  {key}={data[key]}")
if data.get("starting_position_mode") == "venue-adopted":
    mode = "mode=adopt-drain" if data.get("adopted_drain") else "mode=adopt"
    print(f"  adoption=venue-adopted {mode} adopted_position_units={data.get('adopted_position_units')} "
          f"adoption_mark={data.get('adoption_mark')} opening_equity_usd={data.get('opening_equity_usd')} "
          f"adopted_at_utc={data.get('adopted_at_utc')} pending_at_start={data.get('pending_at_start')}")
PY
  else
    echo "  runtime or live yaml missing: $runtime / $yaml"; runtime_ok=0; schedule_ok=0; overall=1
  fi
  # The host inventory: every seat's ceiling and ports, the sum against the account's own equity.
  echo "-- inventory (seat_inventory.sh)"
  if [ -f "$SEAT_INVENTORY" ]; then
    out=$(bash "$SEAT_INVENTORY" 2>&1); rc=$?
    printf '%s\n' "$out"
    if [ "$rc" -ne 0 ]; then inventory_ok=0; overall=1; fi
  else
    echo "  seat_inventory.sh missing: $SEAT_INVENTORY"; inventory_ok=0; overall=1
  fi
  local verdict
  verdict="VERIFY: seat=$seat $([ "$overall" -eq 0 ] && echo OK || echo FAIL)"
  verdict="$verdict units=$([ "$units_ok" = 1 ] && echo ok || echo fail)"
  verdict="$verdict health=$([ "$health_ok" = 1 ] && echo ok || echo fail)"
  verdict="$verdict schedule=$([ "$schedule_ok" = 1 ] && echo ok || echo fail)"
  verdict="$verdict calendar=$([ "$calendar_ok" = 1 ] && echo open || echo closed)"
  verdict="$verdict inventory=$([ "$inventory_ok" = 1 ] && echo ok || echo fail)"
  verdict="$verdict runtime=$([ "$runtime_ok" = 1 ] && echo ok || echo missing)"
  echo "$verdict"
  return "$overall"
}

self_test() {
  # The orchestrator is pinned on stubs: every component is a file whose exit status and text the case sets, so the
  # VERIFY line and the fail-closed behaviour are tested without a host. Case 1 is the healthy post-start read;
  # then a maintenance-closed calendar (the 12-29 shape), an inactive unit, a schedule mismatch, and a missing runtime.
  local scratch status out
  scratch=$(mktemp -d)
  mkdir -p "$scratch/etc" "$scratch/runtime"
  printf 'engine:\n  symbol: UP-USDT-SWAP\n' > "$scratch/etc/live-testseat.yaml"
  printf '{"pid": 123, "regime": "active", "mode": "schedule", "drain": false, "drain_reason": "none", "order_size": 100000000, "inventory_limit": 500000000, "spread_ticks": 3.0, "skew_bps": 10.0, "position_units": 0, "halted": false, "target_notional_usd": 34.4, "usd_cap_k": 12, "kill_switch_loss_usd": 88.5, "max_exposure_usd": 619.2, "refresh_price_bps": 7, "refresh_price_ticks": 0, "as_skew_bps": 0, "skew_limit": 0, "linear_skew_off": true, "as_skew_steady": true, "as_skew_vol_scale_ref_bps": 32, "as_skew_inward_round": false, "config_hash": "abcdef1234567890", "config_version": 2, "last_reload_utc": "2026-12-31T01:05:00Z", "reload_refusals": 0, "starting_position_mode": "flat", "adopted_position_units": 0, "adoption_mark": 0.0, "opening_equity_usd": 0.0, "adopted_at_utc": "", "pending_at_start": 0, "adopted_drain": false, "schedule_hash": "abc", "last_event_utc_ms": 0}\n' > "$scratch/runtime/runtime-testseat.json"
  printf '#!/bin/sh\ncase "$1" in is-active) echo active ;; show) echo 0 ;; *) exit 0 ;; esac\n' > "$scratch/systemctl-ok.sh"
  printf '#!/bin/sh\necho "verify stub: check_health OK"; exit 0\n' > "$scratch/health-ok.sh"
  printf '#!/bin/sh\necho "sum: exposure 221.80 USD across 5 seat(s)"; echo "account: equity 1970.76"; exit 0\n' > "$scratch/inventory-ok.sh"
  cat > "$scratch/calendar-open.py" <<'PY'
print("calendar: status=open instrument=UP-USDT-SWAP window=2026-12-29T09:00Z..11:00Z")
PY
  cat > "$scratch/calendar-closed.py" <<'PY'
import sys
print("calendar: status=closed instrument=UP-USDT-SWAP until=2026-12-29T08:20Z reason=Copy trading maintenance")
sys.exit(3)
PY
  printf '#!/usr/bin/env python3\nimport sys\nprint("health_schedule: OK at 09:00 regime=active position=0 halted=False adapter_cap=False orders_sent=0 max_orders=200000")\n' > "$scratch/schedule-ok.py"
  printf '#!/usr/bin/env python3\nimport sys\nprint("health_schedule: MISMATCH at 09:00: skew_bps 10 != 0.0")\nsys.exit(1)\n' > "$scratch/schedule-bad.py"
  printf '#!/bin/sh\ncase "$1" in is-active) echo inactive ;; show) echo 0 ;; *) exit 0 ;; esac\n' > "$scratch/systemctl-dead.sh"
  chmod +x "$scratch"/*.sh "$scratch"/*.py
  run() {
    ETC_DIR="$scratch/etc" RUNTIME_DIR="$scratch/runtime" LOCK_DIR="$scratch" SYSTEMCTL="$1" \
    CHECK_HEALTH="$scratch/health-ok.sh" SEAT_INVENTORY="$scratch/inventory-ok.sh" \
    CALENDAR_GATE="$2" CALENDAR_FILE="$scratch/etc/live-testseat.yaml" HEALTH_SCHEDULE="$3" \
    bash "$0" testseat 2>&1
  }
  out=$(run "$scratch/systemctl-ok.sh" "$scratch/calendar-open.py" "$scratch/schedule-ok.py"); status=$?
  [ "$status" -eq 0 ] || { echo "self-test: the healthy read exited $status" >&2; printf '%s\n' "$out" >&2; rm -rf "$scratch"; return 1; }
  grep -q '^VERIFY: seat=testseat OK units=ok health=ok schedule=ok calendar=open inventory=ok runtime=ok$' <<< "$out" \
    || { echo "self-test: the healthy VERIFY line is wrong" >&2; printf '%s\n' "$out" >&2; rm -rf "$scratch"; return 1; }
  # Phase 2 (V2 §2.2): the runtime block prints the effective hot config and the reload audit, so a reload that
  # changed memory but not the runtime JSON is visible in one read.
  for field in 'target_notional_usd=34.4' 'config_hash=abcdef1234567890' 'config_version=2' \
               'last_reload_utc=2026-12-31T01:05:00Z' 'reload_refusals=0' 'mode=schedule' 'drain=False' \
               'drain_reason=none' 'refresh_price_bps=7' 'refresh_price_ticks=0' 'linear_skew_off=True'; do
    grep -qF "$field" <<< "$out" || { echo "self-test: the runtime block is missing $field" >&2; printf '%s\n' "$out" >&2; rm -rf "$scratch"; return 1; }
  done
  grep -q 'starting_position_mode=flat' <<< "$out" \
    || { echo "self-test: the runtime state did not print the starting_position_mode field" >&2; printf '%s\n' "$out" >&2; rm -rf "$scratch"; return 1; }
  if grep -q '^  adoption=' <<< "$out"; then
    echo "self-test: a flat runtime printed an adoption line" >&2; printf '%s\n' "$out" >&2; rm -rf "$scratch"; return 1
  fi
  # Phase 3: an adopted window prints its basis and mode; the adopted-drain hold is named as adopt-drain.
  cp "$scratch/runtime/runtime-testseat.json" "$scratch/runtime/runtime-flat.json"
  printf '{"pid": 123, "regime": "reduce_only", "order_size": 100000000, "inventory_limit": 500000000, "spread_ticks": 3.0, "skew_bps": 10.0, "position_units": 20000000, "halted": false, "schedule_hash": "abc", "last_event_utc_ms": 0, "starting_position_mode": "venue-adopted", "adopted_position_units": 20000000, "adoption_mark": 0.0413, "opening_equity_usd": 1970.76, "adopted_at_utc": "2026-12-31T00:00:05Z", "pending_at_start": 0, "adopted_drain": true}\n' > "$scratch/runtime/runtime-testseat.json"
  out=$(run "$scratch/systemctl-ok.sh" "$scratch/calendar-open.py" "$scratch/schedule-ok.py"); status=$?
  [ "$status" -eq 0 ] || { echo "self-test: the adopted read exited $status" >&2; printf '%s\n' "$out" >&2; rm -rf "$scratch"; return 1; }
  grep -q '^  adoption=venue-adopted mode=adopt-drain adopted_position_units=20000000 adoption_mark=0.0413 opening_equity_usd=1970.76 adopted_at_utc=2026-12-31T00:00:05Z pending_at_start=0$' <<< "$out" \
    || { echo "self-test: the adopted runtime adoption line is wrong" >&2; printf '%s\n' "$out" >&2; rm -rf "$scratch"; return 1; }
  cp "$scratch/runtime/runtime-flat.json" "$scratch/runtime/runtime-testseat.json"
  # 2026-12-29: the venue calendar closes the seat -> FAIL, the reopen hour is on the line, and the calendar is named.
  out=$(run "$scratch/systemctl-ok.sh" "$scratch/calendar-closed.py" "$scratch/schedule-ok.py"); status=$?
  [ "$status" -eq 1 ] || { echo "self-test: a calendar-closed read exited $status" >&2; printf '%s\n' "$out" >&2; rm -rf "$scratch"; return 1; }
  grep -q 'until=2026-12-29T08:20Z' <<< "$out" || { echo "self-test: the reopen hour was not printed" >&2; printf '%s\n' "$out" >&2; rm -rf "$scratch"; return 1; }
  grep -q 'VERIFY: seat=testseat FAIL units=ok health=ok schedule=ok calendar=closed inventory=ok runtime=ok' <<< "$out" \
    || { echo "self-test: the closed-calendar VERIFY line is wrong" >&2; printf '%s\n' "$out" >&2; rm -rf "$scratch"; return 1; }
  # An inactive unit fails units.
  out=$(run "$scratch/systemctl-dead.sh" "$scratch/calendar-open.py" "$scratch/schedule-ok.py"); status=$?
  [ "$status" -eq 1 ] || { echo "self-test: an inactive unit exited $status" >&2; printf '%s\n' "$out" >&2; rm -rf "$scratch"; return 1; }
  grep -q 'FAIL units=fail' <<< "$out" || { echo "self-test: an inactive unit was not named in the VERIFY line" >&2; printf '%s\n' "$out" >&2; rm -rf "$scratch"; return 1; }
  # A schedule mismatch fails schedule.
  out=$(run "$scratch/systemctl-ok.sh" "$scratch/calendar-open.py" "$scratch/schedule-bad.py"); status=$?
  [ "$status" -eq 1 ] || { echo "self-test: a schedule mismatch exited $status" >&2; printf '%s\n' "$out" >&2; rm -rf "$scratch"; return 1; }
  grep -q 'FAIL units=ok health=ok schedule=fail' <<< "$out" || { echo "self-test: a schedule mismatch was not named" >&2; printf '%s\n' "$out" >&2; rm -rf "$scratch"; return 1; }
  # A missing runtime fails runtime + schedule.
  rm -f "$scratch/runtime/runtime-testseat.json"
  out=$(run "$scratch/systemctl-ok.sh" "$scratch/calendar-open.py" "$scratch/schedule-ok.py"); status=$?
  [ "$status" -eq 1 ] || { echo "self-test: a missing runtime exited $status" >&2; printf '%s\n' "$out" >&2; rm -rf "$scratch"; return 1; }
  grep -q 'runtime=missing' <<< "$out" || { echo "self-test: a missing runtime was not named" >&2; printf '%s\n' "$out" >&2; rm -rf "$scratch"; return 1; }
  rm -rf "$scratch"
  echo "verify_seat self-test OK (healthy read OK; calendar-closed names the reopen hour and fails; inactive unit, schedule mismatch and missing runtime each fail their component on the VERIFY line)"
  return 0
}

if [ "${1:-}" = "--self-test" ]; then self_test; exit $?; fi
[ -n "$seat" ] || { echo "verify_seat: name a seat (or --self-test)" >&2; exit 2; }
verify "$seat"
