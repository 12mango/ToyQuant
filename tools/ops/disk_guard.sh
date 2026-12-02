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
