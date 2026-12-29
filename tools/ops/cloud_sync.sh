#!/usr/bin/env bash
# The Google Drive lane's one rclone wrapper: copy and sync with the pacer flags that stop the rate limit.
#
# Measured 2026-12-02: a bare `rclone copy --transfers 4` to gdrive hit `rateLimitExceeded` and sat 3h25m on the depth
# backup. Google Drive's per-account quota needs a transaction cap and a minimum sleep between requests, so the flags
# live here rather than in every caller -- `jobq`'s `--post-hook` and the EOD sync both name this script, not rclone.
#
#   tools/ops/cloud_sync.sh copy ~/tq-roots/data/v2/crypto gdrive:ToyQuant/raw/crypto
#   tools/ops/cloud_sync.sh sync ~/tq-roots/out/runtime gdrive:ToyQuant/ops
#   tools/ops/cloud_sync.sh sync <src> <dst> --exclude 'space_guard*.log'   # repeatable; volatile files stay local
#   tools/ops/cloud_sync.sh --dry-run copy <src> <dst>    # print the command, copy nothing
#   tools/ops/cloud_sync.sh check
#   tools/ops/cloud_sync.sh --self-test
set -u
# The cwd guard every tools/*/*.sh carries (verify_l2.sh's loop checks it): the wrapper itself uses the caller's
# `src`/`dst`, but the root is resolved first so a relative path resolves the same from anywhere.
ROOT=$(cd "$(dirname "$0")/../.." && pwd)

RCLONE=${RCLONE:-rclone}
FLAGS=(--transfers 2 --checkers 4 --tpslimit 3 --drive-pacer-min-sleep 200ms --retries 5 --log-level ERROR)

usage() { sed -n '2,13p' "$0"; }

self_test() {
  local out
  out=$(bash "$0" --dry-run copy /a gdrive:b 2>&1) || { echo "cloud_sync self-test: dry-run failed" >&2; return 1; }
  for flag in --transfers 2 --checkers 4 --tpslimit 3 --drive-pacer-min-sleep 200ms --retries 5; do
    printf '%s' "$out" | grep -q -- "$flag" || { echo "cloud_sync self-test: '$flag' missing from $out" >&2; return 1; }
  done
  printf '%s' "$out" | grep -q 'copy /a gdrive:b' || { echo "cloud_sync self-test: the copy verb or paths are wrong: $out" >&2; return 1; }
  out=$(bash "$0" --dry-run sync /a gdrive:b 2>&1)
  printf '%s' "$out" | grep -q 'sync /a gdrive:b' || { echo "cloud_sync self-test: the sync verb is wrong: $out" >&2; return 1; }
  # A volatile file can be left out of a sync: the 2026-12-29 15:40Z eod_sync failed because rclone kept catching
  # space_guard.log mid-rewrite ("source file is being updated") and exhausted its five retries. The exclude flag
  # travels to rclone unchanged, repeatable.
  out=$(bash "$0" --dry-run sync /a gdrive:b --exclude 'space_guard*.log' --exclude 'space_guard.lock' 2>&1)
  printf '%s' "$out" | grep -q -- "--exclude space_guard\*.log --exclude space_guard.lock" \
    || { echo "cloud_sync self-test: --exclude was not passed to rclone: $out" >&2; return 1; }
  echo "cloud_sync self-test OK (the pacer flags, both verbs and the exclude passthrough are in the command)"
  return 0
}

if [ "${1:-}" = "--self-test" ]; then self_test; exit $?; fi
dry=0
if [ "${1:-}" = "--dry-run" ]; then dry=1; shift; fi
verb=${1:-}; src=${2:-}; dst=${3:-}
shift 3 2>/dev/null || true
EXCLUDES=()
while [ $# -gt 0 ]; do
  case "$1" in
    --exclude) EXCLUDES+=(--exclude "${2:-}"); shift 2 ;;
    *) echo "cloud_sync: unknown argument $1 (cloud_sync.sh [--dry-run] copy|sync <src> <dst> [--exclude PATTERN ...])" >&2; exit 2 ;;
  esac
done

if [ "$verb" = "check" ]; then
  command -v "$RCLONE" >/dev/null 2>&1 || { echo "cloud_sync: rclone not found on PATH" >&2; exit 1; }
  echo "cloud_sync: $RCLONE ok"
  exit 0
fi

case "$verb" in
  copy|sync) ;;
  -h|--help|help) usage; exit 0 ;;
  *) echo "cloud_sync: copy|sync <src> <dst> (or check, --dry-run, --self-test)" >&2; exit 2 ;;
esac
[ -n "$src" ] && [ -n "$dst" ] || { echo "cloud_sync: copy|sync needs <src> <dst>" >&2; exit 2; }

if [ "$dry" = "1" ]; then
  echo "$RCLONE $verb $src $dst ${FLAGS[*]} ${EXCLUDES[*]}"
  exit 0
fi
exec "$RCLONE" "$verb" "$src" "$dst" "${FLAGS[@]}" "${EXCLUDES[@]}"
