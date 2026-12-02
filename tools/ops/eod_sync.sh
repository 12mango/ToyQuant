#!/usr/bin/env bash
# The close's cloud tail: after each seat's window, sync the saved ledger, the journal extracts and the study reports
# to the ops layer of the Google Drive lake, so the next session reads the record from the cloud rather than this host.
#
# The tracked documents (ROADMAP, the change log) already ride the bundle sync; this moves the *generated* record -- the
# ledger a window appended, the close-out's verdict and its journal paste, the study CSVs -- which the bundle does not
# carry. `cloud_sync.sh` is the one place the pacer flags live, so this names it rather than rclone.
#
#   tools/ops/eod_sync.sh                # sync runtime and study
#   tools/ops/eod_sync.sh --dry-run      # print the commands, sync nothing
#   tools/ops/eod_sync.sh --self-test
set -u
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
. "$ROOT/tools/lib/roots.sh"

CLOUD=${CLOUD:-gdrive:ToyQuant/ops}
MANIFEST_CLOUD=${MANIFEST_CLOUD:-gdrive:ToyQuant/manifest}

self_test() {
  local out
  out=$(bash "$0" --dry-run 2>&1)
  printf '%s' "$out" | grep -q "sync $TQ_OUT_DIR/runtime $CLOUD/runtime" \
    || { echo "eod_sync self-test: the runtime sync is wrong: $out" >&2; return 1; }
  printf '%s' "$out" | grep -q "sync $TQ_OUT_DIR/study $CLOUD/study" \
    || { echo "eod_sync self-test: the study sync is wrong: $out" >&2; return 1; }
  printf '%s' "$out" | grep -q "write-manifest" \
    || { echo "eod_sync self-test: the manifest write is missing: $out" >&2; return 1; }
  printf '%s' "$out" | grep -q "copy $TQ_OUT_DIR/data_manifest.jsonl $MANIFEST_CLOUD/data_manifest.jsonl" \
    || { echo "eod_sync self-test: the manifest push is wrong: $out" >&2; return 1; }
  echo "eod_sync self-test OK (the runtime, study and manifest pushes all name their layer)"
  return 0
}

if [ "${1:-}" = "--self-test" ]; then self_test; exit $?; fi
dry=0
[ "${1:-}" = "--dry-run" ] && { dry=1; shift; }

for sub in runtime study; do
  src="$TQ_OUT_DIR/$sub"
  if [ "$dry" = "1" ]; then
    # The dry-run prints the command regardless of the directory -- the self-test checks the command, not this host's disk.
    echo "cloud_sync sync $src $CLOUD/$sub"
  elif [ -d "$src" ]; then
    bash "$ROOT/tools/ops/cloud_sync.sh" sync "$src" "$CLOUD/$sub" || echo "eod_sync: $sub sync failed" >&2
  fi
done

# The data manifest: a content-addressed listing of the raw layer, regenerated after the day's downloads so the hydrate
# step knows which archives to pull without listing the whole remote.
manifest="$TQ_OUT_DIR/data_manifest.jsonl"
if [ "$dry" = "1" ]; then
  echo "data_inventory $TQ_DATA_DIR/v2/crypto --write-manifest $manifest"
  echo "cloud_sync copy $manifest $MANIFEST_CLOUD/data_manifest.jsonl"
else
  python3 "$ROOT/tools/fetch/data_inventory.py" "$TQ_DATA_DIR/v2/crypto" --write-manifest "$manifest" >/dev/null \
    || echo "eod_sync: the manifest write failed" >&2
  bash "$ROOT/tools/ops/cloud_sync.sh" copy "$manifest" "$MANIFEST_CLOUD/data_manifest.jsonl" \
    || echo "eod_sync: the manifest push failed" >&2
fi
