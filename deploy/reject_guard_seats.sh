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

# The unit check is a function so the self-test can stub it: the guard is one file read and one `is-active` per seat.
seat_live() { systemctl is-active --quiet "$1"; }

guard_one() {  # guard_one <seat> <record>: 0 quiet or skipped, 1 alarm
  local seat=$1 record=$2 out rc
  out=$("$python3" "$here/reject_guard.py" --file "$record" 2>&1); rc=$?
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
  tmp=$(mktemp -d) || { echo "reject_guard_seats self-test: no temp dir" >&2; return 1; }
  seats_file=$tmp/seats
  record_dir=$tmp
  write_record "$tmp/live-x_orders.csv" 60 60      # 100 % refused, a run of 60: both alarms
  write_record "$tmp/live-y_orders.csv" 60 1       # one refusal in 60: quiet
  seat_live() { case "$1" in toyquant-live@x|toyquant-live@y|toyquant-live@z) return 0 ;; *) return 1 ;; esac; }
  printf 'x\n' > "$tmp/seats"
  out=$(run_pass 2>&1); rc=$?
  if [ "$rc" != 1 ] || ! printf '%s' "$out" | grep -q 'guard: x ALARM'; then
    echo "reject_guard_seats self-test: the alarming seat did not alarm (rc=$rc): $out" >&2; rm -rf "$tmp"; return 1
  fi
  printf 'y\nz\n' > "$tmp/seats"
  out=$(run_pass 2>&1); rc=$?
  if [ "$rc" != 0 ] || printf '%s' "$out" | grep -q 'ALARM'; then
    echo "reject_guard_seats self-test: the quiet/missing pass did not stay quiet (rc=$rc): $out" >&2
    rm -rf "$tmp"; return 1
  fi
  if ! printf '%s' "$out" | grep -q 'guard: z has no record'; then
    echo "reject_guard_seats self-test: the missing record was not named: $out" >&2; rm -rf "$tmp"; return 1
  fi
  rm -rf "$tmp"
  echo "reject_guard_seats self-test OK (an alarm names its seat and exits 1; a quiet pass exits 0; a missing record is named, not alarmed)"
  return 0
}

if [ "${1:-}" = "--self-test" ]; then
  self_test
  exit $?
fi
run_pass
exit $?
