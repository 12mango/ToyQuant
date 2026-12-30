#!/usr/bin/env bash
# Phase 2 (lane B, V2 §3.1): one seat's hot reload -- the v2 complete snapshot written by `live_config.py --write-reload`,
# followed by the SIGHUP the engine validates and applies at its safe point.
#
# Why a tracked script rather than an inline ExecReload: the same sequence serves the unit's `ExecReload` (the operator's
# plain `--ops reload`, no approval token, `mode=schedule`/previous mode) and the operator's `--ops reload-config`, which
# may carry `--owner-go TOKEN` for an upsize and `--mode drain|active`. Two copies of the sequence would be two gates;
# the reader itself still applies every rule, this script only orders the two commands and signals the right PID.
#
#   /opt/toyquant/deploy/reload_config.sh <seat>                        # the unit's ExecReload
#   reload_config.sh --seat up --owner-go TOKEN --intent resize         # --ops reload-config (the same path)
#
# A refused reader leaves the sidecar and the running config alone and exits non-zero; the engine is never signalled
# then, so a refused reload cannot even be attempted.
set -uo pipefail

SEAT=""
OWNER_GO=""
INTENT=""
MODE=""
APPLY="now"
while [ $# -gt 0 ]; do
  case "$1" in
    --seat) SEAT=${2:-}; shift 2 ;;
    --owner-go) OWNER_GO=${2:-}; shift 2 ;;
    --intent) INTENT=${2:-}; shift 2 ;;
    --mode) MODE=${2:-}; shift 2 ;;
    --apply) APPLY=${2:-}; shift 2 ;;
    -*) echo "reload_config: unknown option $1" >&2; exit 2 ;;
    *) SEAT=$1; shift ;;
  esac
done
[ -n "$SEAT" ] || { echo "reload_config: name a seat" >&2; exit 2; }
case "$SEAT" in *[!a-z0-9]*) echo "reload_config: '$SEAT' is not a seat name" >&2; exit 2 ;; esac
case "$APPLY" in now|boundary) ;; *) echo "reload_config: --apply must be now or boundary" >&2; exit 2 ;; esac
if [ -n "$INTENT" ]; then
  case "$INTENT" in resize|mode|quote|rollback|none) ;; *) echo "reload_config: --intent must be resize|mode|quote|rollback|none" >&2; exit 2 ;; esac
fi
if [ -n "$MODE" ]; then
  case "$MODE" in schedule|active|drain) ;; *) echo "reload_config: --mode must be schedule|active|drain (standby is boundary-only)" >&2; exit 2 ;; esac
fi

ETC_DIR=${ETC_DIR:-/etc/toyquant}
STATE_DIR=${STATE_DIR:-/var/lib/toyquant}
# The reader the unit runs: the deployed copy by default; `--ops reload-config` points at the commit's /tmp copy and
# its schema, for the same reason `--ops set-key` does (an operator action must run the version of the commit).
LIVE_CONFIG=${LIVE_CONFIG:-/opt/toyquant/tools/live/live_config.py}
PYTHON=${PYTHON:-python3}
SYSTEMCTL=${SYSTEMCTL:-systemctl}

cfg="$ETC_DIR/live-$SEAT.yaml"
out="$STATE_DIR/schedule-$SEAT.txt"
runtime="$STATE_DIR/runtime-$SEAT.json"
[ -f "$cfg" ] || { echo "reload_config: $cfg is missing" >&2; exit 2; }

# The v2 sidecar is only for the Phase 2 engine. A pre-Phase-2 engine reads the same file as v1 (schedule only) and
# would silently ignore every hot key; the engine's runtime JSON carries `config_version` from the Phase 2 binary at
# every write. Refuse before writing/HUP when the runtime is missing or predates the field -- this is also what
# protects a seat still running the old binary (AEON) from an accidental reload in the activation window.
if [ ! -f "$runtime" ] || ! grep -q '"config_version"' "$runtime"; then
  echo "reload_config: $runtime is missing or has no config_version -- the running engine predates the v2 reload (or has not written its first runtime state); refusing to write a v2 sidecar it would read as schedule-only (deploy the combined release first)" >&2
  exit 1
fi

# The same pre-check the unit's ExecStartPre runs: a file that would not start is not a file to reload. `--now` is the
# UTC clock the engine applies at, so the window overrides and the opening-clip wall both use the row in force rather
# than minute 0.
now_hm=$(date -u +%H:%M)
"$PYTHON" "$LIVE_CONFIG" --check "$cfg" --resolve-window --now "$now_hm" || exit 1

args=(--check "$cfg" --write-reload "$out" --resolve-window --now "$now_hm" --apply "$APPLY")
[ -n "$OWNER_GO" ] && args+=(--owner-go "$OWNER_GO")
[ -n "$INTENT" ] && args+=(--intent "$INTENT")
[ -n "$MODE" ] && args+=(--mode "$MODE")
"$PYTHON" "$LIVE_CONFIG" "${args[@]}" || exit 1

mainpid=$("$SYSTEMCTL" show -p MainPID --value "toyquant-live@$SEAT" 2>/dev/null || true)
if [ -z "$mainpid" ] || [ "$mainpid" -le 0 ]; then
  echo "reload_config: toyquant-live@$SEAT has no main pid: the snapshot is written to $out but no SIGHUP was sent" >&2
  exit 1
fi
kill -HUP "$mainpid" || { echo "reload_config: kill -HUP $mainpid failed" >&2; exit 1; }
echo "reload_config: seat=$SEAT sidecar=$out hup_pid=$mainpid"
