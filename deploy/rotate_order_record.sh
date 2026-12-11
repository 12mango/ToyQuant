#!/usr/bin/env bash
# Rotate one seat's order record before the engine truncates it: the unit's LAST ExecStartPre.
#
# The C++ recorder opens `<prefix>_orders.csv` with `std::ios::out | std::ios::trunc` (src/lines/order_recorder.cpp), so
# every session start destroys the previous session's fills. On 2026-12-09 the 12-08 row backfills lost their fills for
# exactly that reason: the 15:00Z session had truncated the record before a report could read it. The owner's decision
# (2026-12-09) keeps the frozen binary and rotates from the outside: this script moves the old record aside, the engine
# then truncates a fresh one, and the archive keeps the fills a later read (a backfill, a break's forensics) needs.
#
#   bash deploy/rotate_order_record.sh <seat>          # the unit's ExecStartPre (seat from %i)
#   bash deploy/rotate_order_record.sh --self-test     # the fixture, in a temp state dir
#
# The archive is `<state>/record-archive/live[-<seat>]_orders.<UTCstamp>.csv`, an atomic rename on the same filesystem.
# The seat keeps its 30 most recent sessions and the set is held under 2 GB; older files are pruned oldest-first, and the
# just-rotated file is never the one pruned. **Every failure exits 0**: an archive that could not be taken must never
# cost a live window -- the engine will truncate the record as it always did, and the failure is named on stderr.
set -u

STATE_DIR=${STATE_DIR:-/var/lib/toyquant}
ARCHIVE=${ARCHIVE:-$STATE_DIR/record-archive}
KEEP=${KEEP:-30}
MAX_BYTES=${MAX_BYTES:-2147483648}

record_name() {  # record_name <seat>: the prefix the recorder uses (seat 1 has no suffix, a named seat has -<seat>)
  if [ -z "${1:-}" ] || [ "$1" = "1" ]; then printf 'live'; else printf 'live-%s' "$1"; fi
}

rotate() {  # rotate <seat>
  local seat=$1 prefix record stamp target count total kept
  prefix=$(record_name "$seat")
  record="$STATE_DIR/${prefix}_orders.csv"
  if [ ! -s "$record" ]; then
    echo "rotate_order_record: no $record to rotate (a first start, or already rotated)"
    return 0
  fi
  if ! mkdir -p "$ARCHIVE" 2>/dev/null; then
    echo "rotate_order_record: cannot create $ARCHIVE; $record is left for the engine to truncate" >&2
    return 0
  fi
  # The millisecond suffix is part of the name, not decoration: two rotations in one second (a restart loop, a
  # self-test) would otherwise write the same target and the second `mv` would overwrite the first archive.
  stamp=$(date -u +%Y%m%dT%H%M%S.%3NZ)
  target="$ARCHIVE/${prefix}_orders.${stamp}.csv"
  if ! mv -- "$record" "$target" 2>/dev/null; then
    echo "rotate_order_record: could not move $record to $target; the engine will truncate it" >&2
    return 0
  fi
  echo "rotate_order_record: $record -> $target"
  # The session count: keep the newest KEEP, prune the rest oldest-first. `ls -1t` is the mtime order the rename gives.
  count=0
  while IFS= read -r kept; do
    [ -n "$kept" ] || continue
    count=$((count + 1))
    if [ "$count" -gt "$KEEP" ]; then
      rm -f -- "$kept" && echo "rotate_order_record: pruned $kept (over $KEEP sessions)"
    fi
  done < <(ls -1t "$ARCHIVE"/"${prefix}"_orders.*.csv 2>/dev/null)
  # The stop-time copy the unit's ExecStopPost writes to `records/` has no other keeper (logrotate covers only the
  # logs): hold it to the same KEEP and MAX_BYTES ceilings, oldest first (2026-12-11 audit).
  count=0
  while IFS= read -r kept; do
    [ -n "$kept" ] || continue
    count=$((count + 1))
    if [ "$count" -gt "$KEEP" ]; then
      rm -f -- "$kept" && echo "rotate_order_record: pruned $kept (records over $KEEP sessions)"
    fi
  done < <(ls -1t "$STATE_DIR/records"/"${prefix}"_orders-*.csv 2>/dev/null)
  total=$(du -cb "$STATE_DIR/records"/"${prefix}"_orders-*.csv 2>/dev/null | tail -1 | cut -f1)
  while [ -n "${total:-}" ] && [ "$total" -gt "$MAX_BYTES" ]; do
    kept=""
    while IFS= read -r candidate; do kept=$candidate; done < <(ls -1t "$STATE_DIR/records"/"${prefix}"_orders-*.csv 2>/dev/null)
    [ -n "$kept" ] || break
    rm -f -- "$kept" && echo "rotate_order_record: pruned $kept (records over the size ceiling)"
    total=$(du -cb "$STATE_DIR/records"/"${prefix}"_orders-*.csv 2>/dev/null | tail -1 | cut -f1)
  done
  # The archive's size ceiling: prune the oldest, never the file just rotated.
  total=$(du -cb "$ARCHIVE"/"${prefix}"_orders.*.csv 2>/dev/null | tail -1 | cut -f1)
  while [ -n "${total:-}" ] && [ "$total" -gt "$MAX_BYTES" ]; do
    kept=""
    while IFS= read -r candidate; do kept=$candidate; done < <(ls -1t "$ARCHIVE"/"${prefix}"_orders.*.csv 2>/dev/null)
    [ -n "$kept" ] || break
    [ "$kept" = "$target" ] && break
    rm -f -- "$kept" && echo "rotate_order_record: pruned $kept (over the size ceiling)"
    total=$(du -cb "$ARCHIVE"/"${prefix}"_orders.*.csv 2>/dev/null | tail -1 | cut -f1)
  done
  return 0
}

self_test() {
  local scratch rc
  scratch=$(mktemp -d)
  # 1) the first start: no record, a clean pass, no archive.
  STATE_DIR=$scratch ARCHIVE=$scratch/record-archive bash "$0" up > "$scratch/one.log" 2>&1
  rc=$?
  [ "$rc" -eq 0 ] || { echo "self-test: a missing record exited $rc" >&2; rm -rf "$scratch"; return 1; }
  if [ -e "$scratch/record-archive/live-up_orders."* ] 2>/dev/null; then
    echo "self-test: a rotation happened with no record" >&2; rm -rf "$scratch"; return 1
  fi
  # 2) a real record: it is moved aside with a UTC stamp and the live path is empty for the engine's trunc.
  printf 'seq,kind\n1,order\n' > "$scratch/live-up_orders.csv"
  STATE_DIR=$scratch ARCHIVE=$scratch/record-archive bash "$0" up > "$scratch/two.log" 2>&1
  [ ! -e "$scratch/live-up_orders.csv" ] || { echo "self-test: the record was not moved" >&2; rm -rf "$scratch"; return 1; }
  ls "$scratch/record-archive"/live-up_orders.*.csv >/dev/null 2>&1 || {
    echo "self-test: no archive was written" >&2; rm -rf "$scratch"; return 1; }
  # 3) the session count: KEEP=3 over five archives keeps the three newest.
  for n in 1 2 3 4 5; do
    printf 'seq,kind\n%s,order\n' "$n" > "$scratch/live-up_orders.csv"
    STATE_DIR=$scratch ARCHIVE=$scratch/record-archive KEEP=3 bash "$0" up > /dev/null 2>&1
    sleep 0.01
  done
  found=$(ls -1 "$scratch/record-archive"/live-up_orders.*.csv 2>/dev/null | wc -l)
  [ "$found" -eq 3 ] || { echo "self-test: KEEP=3 kept $found archives" >&2; rm -rf "$scratch"; return 1; }
  # 3b) the stop-time copies in records/ obey the same KEEP.
  mkdir -p "$scratch/records"
  for n in 1 2 3 4 5; do
    printf 'seq,kind\n%s,order\n' "$n" > "$scratch/records/live-up_orders-2026010${n}T000000Z.csv"
    touch -d "2026-01-0${n} 00:00:00 UTC" "$scratch/records/live-up_orders-2026010${n}T000000Z.csv"
  done
  printf 'seq,kind\n1,order\n' > "$scratch/live-up_orders.csv"
  STATE_DIR=$scratch ARCHIVE=$scratch/record-archive KEEP=3 bash "$0" up > /dev/null 2>&1
  found=$(ls -1 "$scratch/records"/live-up_orders-*.csv 2>/dev/null | wc -l)
  [ "$found" -eq 3 ] || { echo "self-test: KEEP=3 kept $found records copies" >&2; rm -rf "$scratch"; return 1; }
  # 4) an unwritable archive: still exit 0, and the record is left in place. The log goes outside the chmod'd dir
  #    (a shell redirection into it would fail before the script even starts, which is a test artefact, not the case).
  printf 'seq,kind\n9,order\n' > "$scratch/live-up_orders.csv"
  four_log=$(mktemp)
  chmod 0500 "$scratch"
  if [ "$(id -u)" -ne 0 ]; then  # root ignores the directory mode; the case is only meaningful unprivileged
    rc=0
    STATE_DIR=$scratch ARCHIVE=$scratch/record-archive bash "$0" up > "$four_log" 2>&1 || rc=$?
    chmod 0700 "$scratch"
    [ "$rc" -eq 0 ] || { echo "self-test: an unwritable archive exited $rc" >&2; rm -rf "$scratch"; return 1; }
    [ -s "$scratch/live-up_orders.csv" ] || { echo "self-test: the record was lost with the archive unwritable" >&2; rm -rf "$scratch"; return 1; }
  fi
  chmod 0700 "$scratch"
  rm -rf "$scratch"
  echo "rotate_order_record self-test OK (missing record, a rotation, the 3-session cap, the unwritable-archive pass)"
  return 0
}

if [ "${1:-}" = "--self-test" ]; then self_test; exit $?; fi
rotate "${1:-}"
exit 0
