#!/usr/bin/env bash
# The data disk's floor: warn when the SSD that holds the data root has less than the floor free, and name the eviction
# that frees it. The lake keeps the raw layer on the cloud, so old local archives are the first thing to drop --
# `data_inventory --prune old --keep-days N` removes them audited, and `hydrate.sh` pulls them back before a replay.
#
#   tools/ops/disk_guard.sh               # check the data disk against the floor
#   tools/ops/disk_guard.sh --free-gb 20  # simulate a nearly-full disk (the self-test's path)
#   tools/ops/disk_guard.sh --self-test
set -u
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
. "$ROOT/tools/lib/roots.sh"

FLOOR_GB=${FLOOR_GB:-30}

free_gb() {
  df -BG "$TQ_DATA_DIR" 2>/dev/null | awk 'NR==2 { gsub("G", "", $4); print $4 }'
}

self_test() {
  local out code
  out=$(bash "$0" --free-gb 20 2>&1); code=$?
  [ "$code" -ne 0 ] || { echo "disk_guard self-test: 20 GB below the floor did not exit nonzero" >&2; return 1; }
  printf '%s' "$out" | grep -q "prune old" || { echo "disk_guard self-test: the eviction is not named: $out" >&2; return 1; }
  out=$(bash "$0" --free-gb 100 2>&1); code=$?
  [ "$code" -eq 0 ] || { echo "disk_guard self-test: 100 GB above the floor warned: $out" >&2; return 1; }
  echo "disk_guard self-test OK (below the floor warns and names the eviction; above it is quiet)"
  return 0
}

if [ "${1:-}" = "--self-test" ]; then self_test; exit $?; fi

# The maintenance half: the cuts cache and the run records are the two regenerable trees that grow with every batch
# (measured 2026-12-09: out/cuts 86 GB, of which 56 GB was the stale `continuous` set and 29 GB was closed lines'
# symbols). `--prune` is a dry run; `--apply` deletes. The allowlist is the live seats' instruments plus the symbols a
# current line still uses (KEEP_SYMBOLS overrides it).
prune() {
  local apply=${1:-0} OUT=${PRUNE_ROOT:-$HOME/tq-roots/out}
  local KEEP=${KEEP_SYMBOLS:-UP-USDT-SWAP,DNA-USDT-SWAP,NES-USDT-SWAP,HMSTR-USDT-SWAP,TRB-USDT-SWAP,AEON-USDT-SWAP,XIAOMI-USDT-SWAP,JELLYJELLY-USDT-SWAP,SOFTBANK-USDT-SWAP}
  local freed_kb=0 kept=0 removed=0 d sym
  for d in "$OUT"/cuts/rebuilt/*/; do
    [ -d "$d" ] || continue
    sym=$(basename "$d")
    if printf '%s' ",$KEEP," | grep -q ",$sym,"; then
      kept=$((kept + 1))
      continue
    fi
    removed=$((removed + 1))
    freed_kb=$((freed_kb + $(du -sk "$d" 2>/dev/null | awk '{print $1}')))
    [ "$apply" = 1 ] && rm -rf "$d"
  done
  for d in "$OUT"/cuts/continuous "$OUT"/cuts/rebuilt/*.jsonl; do
    [ -e "$d" ] || continue
    removed=$((removed + 1))
    freed_kb=$((freed_kb + $(du -sk "$d" 2>/dev/null | awk '{print $1}')))
    [ "$apply" = 1 ] && rm -rf "$d"
  done
  # `du -sk` is KB; the total is printed in MB and GB from that same KB sum (the 2026-12-11 defect: the KB total was
  # labelled MB, so an ~8 GB prune printed as "8983952 MB (8773 GB)").
  printf 'disk_guard prune: %s %d tree(s), kept %d symbol(s), %d MB (%d GB)\n' \
    "$([ "$apply" = 1 ] && echo removed || echo 'would remove')" "$removed" "$kept" \
    "$((freed_kb / 1024))" "$((freed_kb / 1024 / 1024))"
  [ "$apply" = 1 ] || echo "disk_guard prune: dry run -- pass --apply to delete"
}

prune_self_test() {
  local tmp out code
  tmp=$(mktemp -d)
  mkdir -p "$tmp/cuts/rebuilt/AAA-USDT-SWAP" "$tmp/cuts/rebuilt/HMSTR-USDT-SWAP" "$tmp/cuts/continuous"
  : > "$tmp/cuts/rebuilt/AAA-USDT-SWAP/x.jsonl"
  : > "$tmp/cuts/rebuilt/HMSTR-USDT-SWAP/x.jsonl"
  : > "$tmp/cuts/continuous/x.jsonl"
  out=$(PRUNE_ROOT="$tmp" KEEP_SYMBOLS=HMSTR-USDT-SWAP bash "$0" --prune 2>&1); code=$?
  [ "$code" -eq 0 ] || { echo "disk_guard prune self-test: dry run failed: $out" >&2; return 1; }
  printf '%s' "$out" | grep -q "would remove 2 tree" || { echo "disk_guard prune self-test: dry run count: $out" >&2; return 1; }
  [ -d "$tmp/cuts/rebuilt/AAA-USDT-SWAP" ] || { echo "disk_guard prune self-test: the dry run deleted" >&2; return 1; }
  out=$(PRUNE_ROOT="$tmp" KEEP_SYMBOLS=HMSTR-USDT-SWAP bash "$0" --prune --apply 2>&1)
  [ -d "$tmp/cuts/rebuilt/AAA-USDT-SWAP" ] && { echo "disk_guard prune self-test: --apply kept a closed tree" >&2; return 1; }
  [ -d "$tmp/cuts/rebuilt/HMSTR-USDT-SWAP" ] || { echo "disk_guard prune self-test: --apply removed an allowed tree" >&2; return 1; }
  rm -rf "$tmp"
  echo "disk_guard prune self-test OK (dry run names and keeps; --apply removes only the closed trees)"
}

if [ "${1:-}" = "--self-test-prune" ]; then prune_self_test; exit $?; fi
if [ "${1:-}" = "--prune" ]; then prune "${2:+$([ "${2:-}" = "--apply" ] && echo 1 || echo 0)}" ; exit $?; fi

if [ "${1:-}" = "--free-gb" ]; then
  free=$2
else
  free=$(free_gb)
fi

if [ -z "$free" ]; then
  echo "disk_guard: could not read the free space of $TQ_DATA_DIR" >&2
  exit 1
fi
if [ "$free" -lt "$FLOOR_GB" ]; then
  echo "disk_guard: $TQ_DATA_DIR has ${free}GB free, below the ${FLOOR_GB}GB floor -- evict with:" \
    "python3 tools/fetch/data_inventory.py '$TQ_DATA_DIR/v2/crypto' --prune old --keep-days 60"
  exit 1
fi
echo "disk_guard: $TQ_DATA_DIR has ${free}GB free (floor ${FLOOR_GB}GB)"
exit 0
