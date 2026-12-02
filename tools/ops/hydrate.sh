#!/usr/bin/env bash
# The pre-replay hydrate: pull the raw layer's archives this host is missing, so a replay reads local disk instead of
# listing the whole remote. `rclone copy` skips a file already here at the same size and mtime, so this is on-demand by
# construction; name a symbol to pull just it. `cloud_sync.sh` carries the pacer flags, so this names it, not rclone.
#
#   tools/ops/hydrate.sh                    # pull every symbol
#   tools/ops/hydrate.sh MOVE-USDT-SWAP     # pull one symbol
#   tools/ops/hydrate.sh --dry-run
#   tools/ops/hydrate.sh --self-test
set -u
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
. "$ROOT/tools/lib/roots.sh"

REMOTE=${REMOTE:-gdrive:ToyQuant/raw/crypto}

self_test() {
  local out
  out=$(bash "$0" --dry-run 2>&1)
  printf '%s' "$out" | grep -q "copy $REMOTE $TQ_DATA_DIR/v2/crypto" \
    || { echo "hydrate self-test: the pull is wrong: $out" >&2; return 1; }
  echo "hydrate self-test OK (the pull names the raw layer and the local data root)"
  return 0
}

if [ "${1:-}" = "--self-test" ]; then self_test; exit $?; fi
symbol=${1:-}
if [ "$symbol" = "--dry-run" ]; then
  echo "cloud_sync copy $REMOTE $TQ_DATA_DIR/v2/crypto"
  exit 0
fi
if [ -n "$symbol" ]; then
  bash "$ROOT/tools/ops/cloud_sync.sh" copy "$REMOTE/$symbol" "$TQ_DATA_DIR/v2/crypto/$symbol"
else
  bash "$ROOT/tools/ops/cloud_sync.sh" copy "$REMOTE" "$TQ_DATA_DIR/v2/crypto"
fi
