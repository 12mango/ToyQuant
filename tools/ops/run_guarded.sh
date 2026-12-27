#!/usr/bin/env bash
# Run one heavy command behind the project-wide C: floor.  The guard reclaims first when C: is below the reclaim trigger
# (80 GB; whole old closed windows are reclaimed oldest-first to the 100 GB target), then decides: OK >= 80 GB,
# WARN 60-80 GB (the command proceeds with caution), STOP HEAVY below 60 GB (C: is too close to the 40 GB heavy floor;
# the command is refused), EMERGENCY below 25 GB (refused).
#
#   bash tools/ops/run_guarded.sh --heavy -- python3 research/okx_archetypes/run_archetypes.py ...
#   bash tools/ops/run_guarded.sh --light -- make -C tools ...
#   TQ_GUARD_NO_RECLAIM=1 bash tools/ops/run_guarded.sh --heavy -- <command>   # check only, do not reclaim
#   TQ_GUARD_FORCE=1       bash tools/ops/run_guarded.sh --heavy -- <command>   # proceed even on STOP (loud)
#
# The automatic space management is silent (owner decision 2026-12-28): the verdict is printed here and logged in
# ~/tq-roots/out/runtime/space_guard.log; no mail, Desktop file or balloon is sent.  A heavy run should always use
# `--heavy` and leave C: above 70 GB; this wrapper's exit 75 is the guard refusing to start it.
#
# Exit codes: 0 the command was started and its own status is returned; 75 the guard refused (EX_TEMPFAIL);
# 2 the wrapper was called without a command.  The guard's message names C: free and the log path.
set -u
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
. "$ROOT/tools/lib/roots.sh"
HEAVY=1
NO_RECLAIM=${TQ_GUARD_NO_RECLAIM:-0}
FORCE=${TQ_GUARD_FORCE:-0}
STRICT_WARN=${TQ_GUARD_STRICT_WARN:-0}
[ "${TQ_GUARD_LIGHT:-0}" = 1 ] && HEAVY=0
while [ $# -gt 0 ]; do
  case "$1" in
    --heavy) HEAVY=1; shift ;;
    --light) HEAVY=0; shift ;;
    --no-reclaim) NO_RECLAIM=1; shift ;;
    --allow-warn|--force) FORCE=1; shift ;;
    --strict-warn) STRICT_WARN=1; shift ;;
    --) shift; break ;;
    -h|--help) sed -n '2,17p' "$0"; exit 0 ;;
    *) echo "run_guarded: unknown option '$1' (use -- before the command)" >&2; exit 2 ;;
  esac
done
[ $# -gt 0 ] || { echo "run_guarded: no command after --" >&2; exit 2; }
GUARD="$ROOT/tools/ops/space_guard.py"
[ -f "$GUARD" ] || { echo "run_guarded: missing $GUARD" >&2; exit 2; }

args=(ensure)
[ "$HEAVY" = 1 ] && args+=(--heavy) || args+=(--light)
[ "$NO_RECLAIM" = 1 ] && args+=(--no-reclaim)
[ -n "${SPACE_GUARD_C_FREE_OVERRIDE_GB:-}" ] && args+=(--c-free-override-gb "$SPACE_GUARD_C_FREE_OVERRIDE_GB")
msg=$(python3 "$GUARD" "${args[@]}" 2>&1)
rc=$?
printf '%s\n' "$msg"
mkdir -p "$TQ_OUT_DIR/runtime"
printf '%s wrapper rc=%s heavy=%s cmd=%s\n' "$(date -u +%FT%TZ)" "$rc" "$HEAVY" "$*" >> "$TQ_OUT_DIR/runtime/space_guard_wrapper.log" 2>/dev/null || true
case "$rc" in
  0) ;;
  10)
    if [ "$STRICT_WARN" = 1 ]; then
      echo "run_guarded: WARN treated as stop (--strict-warn); refusing heavy work" >&2
      exit 75
    fi
    echo "run_guarded: WARN -- proceeding with caution; free space soon" >&2 ;;
  20|30)
    if [ "$FORCE" = 1 ]; then
      echo "run_guarded: WARNING guard refused (rc=$rc) but --force/$TQ_GUARD_FORCE set; proceeding" >&2
    else
      echo "run_guarded: REFUSED (guard rc=$rc): free C: space or lower the batch; run 'python3 tools/ops/space_guard.py status --top' and see $TQ_OUT_DIR/runtime/space_guard.log" >&2
      exit 75
    fi ;;
  *) echo "run_guarded: guard failed (rc=$rc); refusing to guess" >&2; exit 75 ;;
esac
exec "$@"
