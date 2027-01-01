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

# --- self-test: the startup-config baseline recovery below, on a scratch ETC/STATE with a fake reader ---------------
self_test() {
  local start_epoch
  scratch=$(mktemp -d)
  mkdir -p "$scratch/etc" "$scratch/state"
  # A process that ignores SIGHUP: the script's final HUP in each case must not end the test (nor kill this shell),
  # and /proc/<pid> mtime is the "engine start" the recovery reads.
  bash -c 'trap "" HUP; sleep 120' &
  sleeper=$!
  trap 'kill "$sleeper" 2>/dev/null || true; rm -rf "$scratch"' EXIT
  printf 'engine:\n  symbol: AEON-USDT-SWAP\n' > "$scratch/etc/live-test.yaml"
  printf '{"config_version": 1, "mid": 0.013, "target_notional_usd": 40}\n' > "$scratch/state/runtime-test.json"
  cat > "$scratch/systemctl" <<'PY'
#!/usr/bin/env bash
[ "$1" = "show" ] && [ "$2" = "-p" ] && [ "$3" = "MainPID" ] && echo "${SELFTEST_PID:-0}" && exit 0
exit 0
PY
  cat > "$scratch/reader" <<'PYREADER'
#!/usr/bin/env python3
import os, sys
with open(os.environ["READER_LOG"], "a") as handle:
    handle.write(" ".join(sys.argv[1:]) + "\n")
sys.exit(int(os.environ.get("READER_EXIT", "0")))
PYREADER
  chmod +x "$scratch/systemctl"
  export SELFTEST_PID=$sleeper
  start_epoch=$(stat -c %Y "/proc/$sleeper")
  # A: baseline older than the running process and the live yaml unchanged since the start -> the live yaml IS the
  # startup config (it is passed as the previous config; the reader still decides the restart-required diff).
  touch -d "@$((start_epoch - 1000))" "$scratch/state/schedule-test.yaml"
  touch -d "@$((start_epoch - 500))" "$scratch/etc/live-test.yaml"
  : > "$scratch/args-a.log"
  ETC_DIR="$scratch/etc" STATE_DIR="$scratch/state" LIVE_CONFIG="$scratch/reader" SYSTEMCTL="$scratch/systemctl" \
    READER_LOG="$scratch/args-a.log" bash "$0" --seat test >/dev/null 2>&1 \
    || { echo "self-test: case A (unchanged live yaml) exited non-zero" >&2; cat "$scratch/args-a.log" >&2; return 1; }
  grep -q -- "--previous-config $scratch/etc/live-test.yaml" "$scratch/args-a.log" \
    || { echo "self-test: case A did not compare against the unchanged live yaml" >&2; cat "$scratch/args-a.log" >&2; return 1; }
  # B: baseline stale and the live yaml re-rendered after the start -> the oldest backup newer than the process is the
  # startup config (the pre-render live yaml); a later backup is not chosen.
  touch -d "@$((start_epoch + 10))" "$scratch/etc/live-test.yaml"
  touch -d "@$((start_epoch + 20))" "$scratch/etc/live-test.yaml.20270101T000000Z"
  touch -d "@$((start_epoch + 30))" "$scratch/etc/live-test.yaml.20270101T000100Z"
  : > "$scratch/args-b.log"
  ETC_DIR="$scratch/etc" STATE_DIR="$scratch/state" LIVE_CONFIG="$scratch/reader" SYSTEMCTL="$scratch/systemctl" \
    READER_LOG="$scratch/args-b.log" bash "$0" --seat test >/dev/null 2>&1 \
    || { echo "self-test: case B (re-rendered live yaml) exited non-zero" >&2; cat "$scratch/args-b.log" >&2; return 1; }
  grep -q -- "--previous-config $scratch/etc/live-test.yaml.20270101T000000Z" "$scratch/args-b.log" \
    || { echo "self-test: case B did not pick the oldest backup newer than the process" >&2; cat "$scratch/args-b.log" >&2; return 1; }
  # C: a baseline newer than the running process is the last applied config and is trusted as before (no override).
  touch -d "@$((start_epoch + 10))" "$scratch/state/schedule-test.yaml"
  : > "$scratch/args-c.log"
  ETC_DIR="$scratch/etc" STATE_DIR="$scratch/state" LIVE_CONFIG="$scratch/reader" SYSTEMCTL="$scratch/systemctl" \
    READER_LOG="$scratch/args-c.log" bash "$0" --seat test >/dev/null 2>&1 \
    || { echo "self-test: case C (fresh baseline) exited non-zero" >&2; cat "$scratch/args-c.log" >&2; return 1; }
  if grep -q -- "--previous-config" "$scratch/args-c.log"; then
    echo "self-test: case C passed --previous-config over a baseline newer than the process" >&2; cat "$scratch/args-c.log" >&2; return 1
  fi
  echo "reload_config self-test OK (unchanged live yaml -> its own startup config; re-rendered live yaml -> oldest backup after start; fresh baseline trusted)"
  return 0
}

if [ "${1:-}" = "--self-test" ]; then self_test; exit $?; fi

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

# --- startup-config baseline recovery (2027-01-01, AEON $600 K14 resize) --------------------------------------------
# The reader's restart-required diff compares the new live yaml with the rendered yaml saved beside the sidecar
# (`$STATE_DIR/schedule-<seat>.yaml`). That baseline advances only on a successful reload, so after a seat-start (or a
# restart) that loaded a NEW rendered yaml (e.g. the A2 venue-adopted keys, adopted 19:58Z), the saved baseline
# predates the running process and the first hot reload reports the keys that start introduced as restart-required
# changes. When the baseline is older than the running engine process, the config the engine started from is the live
# yaml as it stood before the first `--ops seat` render after that start: the oldest `live-<seat>.yaml.<stamp>` backup
# newer than the process (a render backs up the file it replaces), or the current live yaml itself when no render
# happened since the start. The reader still makes the decision -- a key that really differs from that startup config
# is refused -- this only names the comparison source. A baseline newer than the process is the last applied config
# and is trusted unchanged.
mainpid=$("$SYSTEMCTL" show -p MainPID --value "toyquant-live@$SEAT" 2>/dev/null || true)
startup_previous=""
baseline_yaml="$STATE_DIR/schedule-$SEAT.yaml"
case "${mainpid:-}" in
  ''|*[!0-9]*) start_epoch=0 ;;
  *) start_epoch=$(stat -c %Y "/proc/$mainpid" 2>/dev/null || echo 0) ;;
esac
baseline_mtime=$(stat -c %Y "$baseline_yaml" 2>/dev/null || echo 0)
if [ "${start_epoch:-0}" -gt 0 ] && [ "${baseline_mtime:-0}" -lt "$start_epoch" ]; then
  cfg_mtime=$(stat -c %Y "$cfg" 2>/dev/null || echo 0)
  if [ "${cfg_mtime:-0}" -lt "$start_epoch" ]; then
    startup_previous="$cfg"
  else
    # `--ops seat` copies the outgoing live yaml with copy2, which preserves its mtime; the backup's *change* time is
    # the render moment. Select by ctime (the copy) and take the oldest backup newer than the process -- the first
    # render after the start holds the startup yaml.
    for backup in $(ls -1tr "$ETC_DIR/live-$SEAT.yaml."* 2>/dev/null); do
      bm=$(stat -c %Z "$backup" 2>/dev/null || echo 0)
      if [ "${bm:-0}" -ge "$start_epoch" ]; then startup_previous="$backup"; break; fi
    done
  fi
  if [ -n "$startup_previous" ]; then
    echo "reload_config: baseline $baseline_yaml predates the running process (pid $mainpid); restart-required diff compares against the startup config $startup_previous"
  fi
fi
args=(--check "$cfg" --write-reload "$out" --resolve-window --now "$now_hm" --apply "$APPLY")
[ -n "$startup_previous" ] && args+=(--previous-config "$startup_previous")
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
