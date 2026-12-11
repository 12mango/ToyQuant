#!/usr/bin/env bash
# The weekly regenerable-tree maintenance of the development host: the cuts prune (the guard's own tool), the aged
# order-log records, and the free-space report. The WSL virtual-disk half is the host's: `sparseVhd` in `.wslconfig`
# plus the one-time `wsl --manage Ubuntu --set-sparse true` return the freed space to Windows without a manual
# `Optimize-VHD`; this script only keeps the in-WSL footprint from growing without bound between compactions.
#
#   tools/ops/disk_maintenance.sh --dry-run   # what would go
#   tools/ops/disk_maintenance.sh --apply     # delete the regenerable trees
#   tools/ops/disk_maintenance.sh --self-test # a scratch root, no host tree touched
#
# A running replay or jobq job skips the maintenance: the cuts it would delete are the job's inputs.
set -u
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
. "$ROOT/tools/lib/roots.sh"
OUT=${TQ_OUT_DIR:-$HOME/tq-roots/out}
RECORDS_AGE_DAYS=${RECORDS_AGE_DAYS:-14}


busy() {
  pgrep -af "toy_quant (l2_replay|ws)|jobq.sh run|screening_stage[0-9]|ml_toxicity|up_full|market_screen" 2>/dev/null \
    | grep -v pgrep | head -1
}


free_gb() {
  df -BG "$1" 2>/dev/null | awk 'NR==2 { gsub("G", "", $4); print $4 }'
}


maintain() {
  local apply=$1 out=$2 age=${3:-14} before after freed count d sz
  before=$(free_gb "$out")
  echo "disk_maintenance: root $out, free ${before}G before"
  if busy=$(busy) && [ -n "${busy:-}" ]; then
    echo "disk_maintenance: a replay/job is running, skipped: ${busy}"
    return 0
  fi
  if [ "$apply" = 1 ]; then
    bash "$ROOT/tools/ops/disk_guard.sh" --prune --apply 2>&1 | tail -2
  else
    bash "$ROOT/tools/ops/disk_guard.sh" --prune 2>&1 | tail -2
  fi
  freed=0
  count=0
  while IFS= read -r d; do
    sz=$(du -sk "$d" 2>/dev/null | awk '{print $1}')
    freed=$((freed + sz))
    count=$((count + 1))
    if [ "$apply" = 1 ]; then rm -rf -- "$d"; fi
  done < <(find "$out/windows" -type d -name "records*" -mtime +"$age" 2>/dev/null)
  after=$(free_gb "$out")
  printf 'disk_maintenance: %s %d aged records tree(s) (%d MB), freed %d MB total; free %sG -> %sG\n' \
    "$([ "$apply" = 1 ] && echo removed || echo 'would remove')" "$count" \
    "$((freed / 1024))" "$freed" "$before" "$after"
  [ "$apply" = 1 ] || echo "disk_maintenance: dry run -- pass --apply to delete"
}


self_test() {
  local tmp out code
  tmp=$(mktemp -d)
  mkdir -p "$tmp/windows/lin/records" "$tmp/windows/lin/keep"
  : > "$tmp/windows/lin/records/day1.csv"
  touch -d "20 days ago" "$tmp/windows/lin/records"
  out=$(TQ_OUT_DIR="$tmp" bash "$0" --dry-run 2>&1); code=$?
  [ "$code" -eq 0 ] || { echo "disk_maintenance self-test: dry run failed: $out" >&2; return 1; }
  printf '%s' "$out" | grep -q "1 aged records" || { echo "disk_maintenance self-test: the dry run count: $out" >&2; return 1; }
  [ -d "$tmp/windows/lin/records" ] || { echo "disk_maintenance self-test: the dry run deleted" >&2; return 1; }
  out=$(TQ_OUT_DIR="$tmp" bash "$0" --apply 2>&1)
  [ -d "$tmp/windows/lin/records" ] && { echo "disk_maintenance self-test: --apply kept an aged tree" >&2; return 1; }
  [ -d "$tmp/windows/lin/keep" ] || { echo "disk_maintenance self-test: --apply removed a non-records tree" >&2; return 1; }
  rm -rf "$tmp"
  echo "disk_maintenance self-test OK (the dry run names; --apply removes only the aged records trees)"
}


case "${1:-}" in
  --self-test) self_test ;;
  --apply) maintain 1 "$OUT" "$RECORDS_AGE_DAYS" ;;
  --dry-run|"") maintain 0 "$OUT" "$RECORDS_AGE_DAYS" ;;
  *) echo "disk_maintenance: usage: $0 [--dry-run|--apply|--self-test]" >&2; exit 2 ;;
esac
