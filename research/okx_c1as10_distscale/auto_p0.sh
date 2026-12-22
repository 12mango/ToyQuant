#!/usr/bin/env bash
# P0 auto-run for the 0.034 frames when the 12-21 / 12-22 tapes land (task-58).
#
# What it does (research-only; no live / no tracked / no profile edits; skip-existing; guard; lockfile):
#   for each target frame [12-20_stepA, 12-21_02_16, 12-22_00_16]:
#     * archive: fetch 400lv archive if missing (fetch_okx_depth.py; expected ~01:00Z, day+1)
#     * tape:    fetch HKT-day tape if missing (fetch_okx_trades.py --date 2026-12-21|2026-12-22; expected ~16:05Z)
#     * build full cut from archive when archive is present (up_live_cap100_full.full_day_cut)
#     * when cut + tape are ready, run in order (each stage idempotent via done markers):
#         matrix  -> run_matrix.py --segment <frame> --arms grid  (out-root repo out/runtime/okx-p0/adv-jump)
#         readout -> read_adv_jump.py --segment <frame> --tag <stepA1220|day1221|day1222a>
#         fillclass -> run_live.sh stepA1220 | day1221 --record <full 12-21 record> | fill_class live for 12-22
#         append  -> run_append_034.py --frame <frame> --workers 4 --tag <tag>  (6 arms)
#         ev      -> run_frames.sh stepA1220 | day1221 | day1222a --bin out/build/linux-debug/toy_quant
#                    (+ analyze refresh with live fill-class once fill-class produced its allocs csv)
#         pilot   -> run_pilot034.py --frame <frame> --workers 4 --tag <tag>  (R1/R2/R3 + controls, aging-distscale bin)
#   Only frames with cut+tape ready are run; missing skips/records are logged. A frame is ALL.done when the core
#   stages and fill-class are done (or the horizon is reached with fill-class still deferred: recorded in status).
#
# Logs/state: ~/tq-roots/out/runtime/okx-p0/auto_p0/{auto.log,status.txt,state.json,done/<frame>/<stage>.done,readiness_*.json}
# Manual resume: rerun this script (skip-existing; done markers keep finished stages); or run the commands in
#   research/okx_c1as10_distscale/RESUME.md (section "auto P0 / manual resume").
# Dry-run (no fetch/build/run): bash research/okx_c1as10_distscale/auto_p0.sh --dry-run
# Daemon:  setsid nohup bash research/okx_c1as10_distscale/auto_p0.sh --daemon >> /dev/null 2>&1 &
set -u
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"; cd "$ROOT" || exit 1
DIST="$ROOT/research/okx_c1as10_distscale"
LOGDIR="$HOME/tq-roots/out/runtime/okx-p0/auto_p0"
DONE="$LOGDIR/done"
TQ_OUT_DIR="$HOME/tq-roots/out"; TQ_DATA_DIR="$HOME/tq-roots/data"; export TQ_OUT_DIR TQ_DATA_DIR
ARCHIVE_DIR="$TQ_DATA_DIR/v2/crypto/UP-USDT-SWAP"
FC_OUT="$HOME/tq-roots/out/windows/okx-fill-class"
BIN_MAIN="out/build/linux-debug/toy_quant"
BIN_R="out/agingdistwork/out/build/linux-debug/toy_quant"
LOCK="$LOGDIR/auto_p0.lock"; PIDFILE="$LOGDIR/auto_p0.pid"; LOG="$LOGDIR/auto.log"; STATUS="$LOGDIR/status.txt"
HORIZON_DEFAULT="2026-12-24T02:00:00Z"   # ~10:00 HKT 12-24: after the 12-22 16:05Z tape + chain
FRAMES_DEFAULT="12-20_stepA,12-21_02_16,12-22_00_16"
MODE="daemon"; FRAMES="$FRAMES_DEFAULT"; LOOP_SEC=60; MAX_HOURS=""; NO_FETCH=0; ONCE=0; DRY=0
FLOOR_GB=40

for a in "$@"; do :; done
while [ $# -gt 0 ]; do
  case "$1" in
    --dry-run) DRY=1 ;;
    --once) ONCE=1; MODE="once" ;;
    --daemon) MODE="daemon" ;;
    --frames) FRAMES="$2"; shift ;;
    --loop-sec) LOOP_SEC="$2"; shift ;;
    --max-hours) MAX_HOURS="$2"; shift ;;
    --horizon) HORIZON_DEFAULT="$2"; shift ;;
    --no-fetch) NO_FETCH=1 ;;
    -h|--help) sed -n '2,30p' "$0"; exit 0 ;;
    *) echo "auto_p0: unknown arg $1" >&2; exit 2 ;;
  esac
  shift
done
mkdir -p "$LOGDIR" "$DONE"
HORIZON=$(date -u -d "$HORIZON_DEFAULT" +%s)
if [ -n "$MAX_HOURS" ]; then HORIZON=$(( $(date -u +%s) + MAX_HOURS*3600 )); fi
log() { echo "[$(date -u +%Y-%m-%dT%H:%M:%SZ)] $*"; }

# frame -> day|start|end|tag|tape_hkt_date|archive_eta|tape_eta|evcmd|fc_label|fc_allocs
frame_info() {
  case "$1" in
    12-20_stepA)  echo "2026-12-20|17:30|23:46|stepA1220|2026-12-21|2026-12-21T01:00:00Z|2026-12-22T16:05:00Z|stepA1220|stepA1220|live_1220_stepA_allocs.csv" ;;
    12-21_02_16)  echo "2026-12-21|02:50|16:00|day1221|2026-12-21|2026-12-22T01:00:00Z|2026-12-22T16:05:00Z|day1221|day1221|live_1221_allocs.csv" ;;
    12-22_00_16)  echo "2026-12-22|00:00|16:00|day1222a|2026-12-22|2026-12-23T01:00:00Z|2026-12-23T16:05:00Z|day1222a||" ;;
    *) return 1 ;;
  esac
}

# find a full-day live record for HKT date YYYYMMDD (echo path or empty)
find_record() {
  local d="$1" p
  for p in "out/runtime/record-up-${d}-full.csv" "out/runtime/record-up-${d}-combined.csv" "out/runtime/record-up-${d}.csv" \
           "out/runtime/okx-p0/record-up-${d}-full.csv" "out/runtime/okx-p0/record-up-${d}-combined.csv" "out/runtime/okx-p0/record-up-${d}.csv" \
           "out/runtime/okx-p0/record-up-${d}T*-full.csv"; do
    [ -s "$p" ] && { echo "$p"; return 0; }
  done
  find out/runtime -maxdepth 2 -type f -name "*${d}*.csv" 2>/dev/null \
    | grep -vE 'adv5s|adv10|pre_adv|p420|pre_c1as10|post_c1as10|interim|coverage|seatstatus|journal|status|health|restart|dispatch|snapshot' \
    | grep -E '/record-up-|/(full|combined)_' \
    | xargs -r ls -S 2>/dev/null | head -1
}

# readiness -> sets ARCHIVE_OK CUT_READY CUT_BUILDABLE TAPE_OK READY
# `ready_to_build_cut` in the readiness JSON is true for both cut_state=ready and cut_state=buildable, so the
# shell gate must key on cut_state: CUT_READY=1 only when the full cut exists; CUT_BUILDABLE=1 when the archive
# is on disk and the cut still has to be built.
readiness() {
  local f="$1" jf="$LOGDIR/readiness_$1.json"
  python3 "$DIST/auto_p0_readiness.py" --frame "$f" --json > "$jf" 2>>"$LOG" || true
  eval "$(python3 - "$jf" <<'PY'
import json, sys
try:
    d = json.load(open(sys.argv[1])); v = d[list(d)[0]]
    cut_state = v.get("cut_state", "err")
    print("ARCHIVE_OK=%d CUT_READY=%d CUT_BUILDABLE=%d TAPE_OK=%d READY=%d ARCHIVE_ETA_TS=%s TAPE_ETA_TS=%s CUT_STATE=%s TAPE_STATE=%s" % (
        int(v["archive_exists"]), int(cut_state == "ready"), int(cut_state == "buildable"),
        int(v["tape_covers"]), int(v["ready_to_run"]),
        "0", "0", cut_state, v["tape_state"]))
except Exception:
    print("ARCHIVE_OK=0 CUT_READY=0 CUT_BUILDABLE=0 TAPE_OK=0 READY=0 ARCHIVE_ETA_TS=0 TAPE_ETA_TS=0 CUT_STATE=err TAPE_STATE=err")
PY
)"
}

fetch_archive() { # day
  local day="$1" stamp="$DONE/try_archive_$1" now; now=$(date -u +%s)
  [ -s "$ARCHIVE_DIR/UP-USDT-SWAP-L2orderbook-400lv-${day}.tar.gz" ] && return 0
  if [ -f "$stamp" ] && [ $(( now - $(stat -c %Y "$stamp") )) -lt 600 ]; then return 1; fi
  touch "$stamp"
  log "fetch archive day=$day -> $ARCHIVE_DIR"
  timeout 900 python3 tools/fetch/fetch_okx_depth.py --symbol UP-USDT-SWAP --date "$day" --output-dir "$ARCHIVE_DIR" --skip-existing >> "$LOG" 2>&1
  local rc=$?; log "fetch archive day=$day rc=$rc"
  return $rc
}

fetch_tape() { # hkt_date
  local date="$1" stamp="$DONE/try_tape_$1" now; now=$(date -u +%s)
  if ls data/v2/crypto/*2026-12-2* 2>/dev/null | grep -q "okx_trades_${date}_UP-USDT-SWAP.csv"; then return 0; fi
  if [ -f "$stamp" ] && [ $(( now - $(stat -c %Y "$stamp") )) -lt 600 ]; then return 1; fi
  touch "$stamp"
  log "fetch tape date=$date (manual fallback; expected ~16:05Z $date)"
  timeout 1200 python3 tools/fetch/fetch_okx_trades.py --date "$date" --symbol UP-USDT-SWAP --skip-existing >> "$LOG" 2>&1
  local rc=$?; log "fetch tape date=$date rc=$rc"
  return $rc
}

build_full_cut() { # day
  bash tools/ops/run_guarded.sh --heavy -- \
    env TQ_OUT_DIR="$TQ_OUT_DIR" TQ_DATA_DIR="$TQ_DATA_DIR" timeout 600 python3 -c "
import sys
sys.path.insert(0, 'research/okx_execution')
import up_live_cap100_full as f
print(f.full_day_cut('$1'))
" >> "$LOG" 2>&1
}

run_stage() { # frame stage cmd...
  local f="$1" st="$2"; shift 2
  local mk="$DONE/$f/$st.done"
  [ -f "$mk" ] && return 0
  log "STAGE $f $st: $*"
  "$@"
  local rc=$?
  if [ $rc -eq 0 ]; then touch "$mk"; log "STAGE $f $st OK"; else log "STAGE $f $st FAIL rc=$rc"; fi
  return $rc
}

run_frame_stages() { # frame info fields...
  local f="$1" day="$2" start="$3" end="$4" tag="$5" tape_date="$6" a_eta="$7" t_eta="$8" evcmd="$9" fc_label="${10}" fc_allocs="${11}"
  local fd="$DONE/$f"; mkdir -p "$fd"
  # matrix + readout
  if [ ! -f "$fd/matrix.done" ]; then
    run_stage "$f" matrix bash tools/ops/run_guarded.sh --heavy -- \
      env TQ_OUT_DIR="$TQ_OUT_DIR" TQ_DATA_DIR="$TQ_DATA_DIR" nice -n 10 python3 research/okx_adv_jump/run_matrix.py --segment "$f" --arms grid --workers 4
    if [ $? -ne 0 ]; then return 1; fi
  fi
  if [ ! -f "$fd/readout.done" ]; then
    run_stage "$f" readout env TQ_OUT_DIR="$TQ_OUT_DIR" TQ_DATA_DIR="$TQ_DATA_DIR" nice -n 10 python3 research/okx_adv_jump/read_adv_jump.py --segment "$f" --tag "$tag" || return 1
  fi
  # append (6-arm)
  if [ ! -f "$fd/append.done" ]; then
    run_stage "$f" append bash tools/ops/run_guarded.sh --heavy -- \
      env TQ_OUT_DIR="$TQ_OUT_DIR" TQ_DATA_DIR="$TQ_DATA_DIR" nice -n 10 python3 research/okx_archetypes/run_append_034.py --frame "$f" --workers 4 --tag "$tag" || return 1
  fi
  # fill-class (may defer when record missing)
  if [ ! -f "$fd/fillclass.done" ]; then
    local ok=0
    case "$f" in
      12-20_stepA)
        run_stage "$f" fillclass env TQ_OUT_DIR="$TQ_OUT_DIR" TQ_DATA_DIR="$TQ_DATA_DIR" nice -n 10 bash research/okx_fill_class/run_live.sh stepA1220 && ok=1 ;;
      12-21_02_16)
        local rec; rec=$(find_record 20261221)
        if [ -n "$rec" ]; then
          run_stage "$f" fillclass env TQ_OUT_DIR="$TQ_OUT_DIR" TQ_DATA_DIR="$TQ_DATA_DIR" nice -n 10 bash research/okx_fill_class/run_live.sh day1221 --record "$rec" && ok=1
        else
          log "INFO $f fillclass deferred: no full 12-21 record found yet (search out/runtime/**/*20261221*.csv)"; touch "$fd/fillclass.deferred"
        fi ;;
      12-22_00_16)
        local rec; rec=$(find_record 20261222)
        if [ -n "$rec" ]; then
          run_stage "$f" fillclass bash tools/ops/run_guarded.sh --heavy -- \
            env TQ_OUT_DIR="$TQ_OUT_DIR" TQ_DATA_DIR="$TQ_DATA_DIR" nice -n 10 python3 research/okx_fill_class/fill_class.py live --record "$rec" \
            --start 2026-12-22T00:00:00Z --end 2026-12-22T16:05:00Z --day 2026-12-22 --buckets price --out-prefix "$FC_OUT/live_1222_0016" && ok=1
        else
          log "INFO $f fillclass deferred: no full 12-22 record found yet (search out/runtime/**/*20261222*.csv)"; touch "$fd/fillclass.deferred"
        fi ;;
    esac
    if [ "$ok" = 1 ] && [ -f "$fd/fillclass.deferred" ]; then rm -f "$fd/fillclass.deferred"; fi
  fi
  # EV (matrix + analyze; analyzer warns if live fill-class missing)
  if [ ! -f "$fd/ev.done" ]; then
    if [ -f "$fd/fillclass.done" ] || [ ! -f "$fd/fillclass.deferred" ]; then :; fi
    run_stage "$f" ev env TQ_OUT_DIR="$TQ_OUT_DIR" TQ_DATA_DIR="$TQ_DATA_DIR" nice -n 10 bash research/okx_ev034/run_frames.sh "$evcmd" --bin "$BIN_MAIN" || return 1
  fi
  # EV analyze refresh with live fill-class once fill-class has produced allocs
  if [ ! -f "$fd/ev_lfc.done" ] && [ -f "$fd/fillclass.done" ] && [ -n "$fc_allocs" ] && [ -s "$FC_OUT/$fc_allocs" ]; then
    run_stage "$f" ev_lfc env TQ_OUT_DIR="$TQ_OUT_DIR" TQ_DATA_DIR="$TQ_DATA_DIR" nice -n 10 bash research/okx_ev034/run_frames.sh analyze --frames "$f" --live-fill-class "${fc_label}=$FC_OUT/${fc_allocs}" || true
  fi
  # R pilot (R1/R2/R3 + controls; aging-distscale bin)
  if [ ! -f "$fd/pilot.done" ]; then
    if [ ! -x "$ROOT/$BIN_R" ]; then log "WARN $f pilot: aging-distscale binary missing ($BIN_R); deferring pilot"; return 1; fi
    run_stage "$f" pilot bash tools/ops/run_guarded.sh --heavy -- \
      env TQ_OUT_DIR="$TQ_OUT_DIR" TQ_DATA_DIR="$TQ_DATA_DIR" nice -n 10 python3 "$DIST/run_pilot034.py" --frame "$f" --workers 4 --tag "$tag" || return 1
  fi
  # core done?
  if [ -f "$fd/matrix.done" ] && [ -f "$fd/readout.done" ] && [ -f "$fd/append.done" ] && [ -f "$fd/ev.done" ] && [ -f "$fd/pilot.done" ]; then
    touch "$fd/CORE.done"
  fi
  if [ -f "$fd/CORE.done" ] && [ -f "$fd/fillclass.done" ]; then
    touch "$fd/ALL.done"
  fi
  return 0
}

write_status() {
  local now; now=$(date -u +%Y-%m-%dT%H:%M:%SZ)
  {
    echo "# auto_p0 status — $now (horizon $(date -u -d "@$HORIZON" +%Y-%m-%dT%H:%M:%SZ))"
    echo "frames: $FRAMES | mode: $MODE | no-fetch: $NO_FETCH"
    echo "bins: main=$(sha256sum "$ROOT/$BIN_MAIN" 2>/dev/null | cut -c1-12) R=$(sha256sum "$ROOT/$BIN_R" 2>/dev/null | cut -c1-12)"
    echo "tape files: $(ls -1 data/v2/crypto/okx_trades_2026-12-2*_UP-USDT-SWAP.csv 2>/dev/null | xargs -r -n1 basename | tr '\n' ' ')"
    echo "archives: $(ls -1 "$ARCHIVE_DIR"/*400lv-2026-12-2*.tar.gz 2>/dev/null | xargs -r -n1 basename | tr '\n' ' ')"
    for f in ${FRAMES//,/ }; do
      IFS='|' read -r day start end tag tape_date a_eta t_eta evcmd fc_label fc_allocs <<< "$(frame_info "$f")"
      readiness "$f" 2>/dev/null || true
      local st=""
      for s in matrix readout append fillclass ev ev_lfc pilot; do
        if [ -f "$DONE/$f/$s.done" ]; then st+="$s:ok "; elif [ -f "$DONE/$f/$s.deferred" ]; then st+="$s:DEFERRED "; else st+="$s:- "; fi
      done
      echo "$f (day=$day $start-$end, tag=$tag): READY=$READY archive=$ARCHIVE_OK cut=$CUT_STATE($CUT_READY) tape=$TAPE_STATE($TAPE_OK) | $st| core=$( [ -f "$DONE/$f/CORE.done" ] && echo yes || echo no) all=$( [ -f "$DONE/$f/ALL.done" ] && echo yes || echo no)"
    done
  } > "$STATUS.tmp" && mv "$STATUS.tmp" "$STATUS"
}

print_state_json() {
  python3 - "$DONE" "$FRAMES" "$LOGDIR" <<'PY' > "$LOGDIR/state.json"
import json, sys, time
from pathlib import Path
done = Path(sys.argv[1]); frames = [x for x in sys.argv[2].split(',') if x]
out = {"updated_utc": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()), "frames": {}}
for f in frames:
    d = done / f
    out["frames"][f] = {s: ("done" if (d / f"{s}.done").exists() else ("deferred" if (d / f"{s}.deferred").exists() else "pending"))
                        for s in ["matrix", "readout", "append", "fillclass", "ev", "ev_lfc", "pilot"]}
    out["frames"][f]["core"] = (d / "CORE.done").exists(); out["frames"][f]["all"] = (d / "ALL.done").exists()
print(json.dumps(out, indent=1))
PY
}

do_pass() {
  local now; now=$(date -u +%s)
  local any_pending=0
  for f in ${FRAMES//,/ }; do
    IFS='|' read -r day start end tag tape_date a_eta t_eta evcmd fc_label fc_allocs <<< "$(frame_info "$f")"
    [ -f "$DONE/$f/ALL.done" ] && continue
    any_pending=1
    readiness "$f"
    local a_ts t_ts; a_ts=$(date -u -d "$a_eta" +%s); t_ts=$(date -u -d "$t_eta" +%s)
    if [ "$ARCHIVE_OK" = 0 ] && [ "$NO_FETCH" = 0 ] && [ "$now" -ge "$a_ts" ]; then fetch_archive "$day" || true; timeout 1 true; readiness "$f"; fi
    if [ "$TAPE_OK" = 0 ] && [ "$NO_FETCH" = 0 ] && [ "$now" -ge $(( t_ts - 120 )) ]; then fetch_tape "$tape_date" || true; readiness "$f"; fi
    # build full cut as soon as the archive is on disk and the cut is still buildable, before the tape/READY
    # stage gate; serial loop + flock + skip-existing inside full_day_cut, same heavy-disk guard as matrix.
    if [ "$ARCHIVE_OK" = 1 ] && [ "$CUT_BUILDABLE" = 1 ] && [ "$CUT_READY" = 0 ]; then
      log "BUILD $f: archive=$ARCHIVE_OK cut=$CUT_STATE (ready=$CUT_READY buildable=$CUT_BUILDABLE) -> build_full_cut day=$day"
      build_full_cut "$day" || true
      readiness "$f"
    fi
    log "check $f: archive=$ARCHIVE_OK cut=$CUT_STATE($CUT_READY) tape=$TAPE_STATE($TAPE_OK) ready=$READY"
    if [ "$READY" = 1 ]; then
      log "READY $f -> running stages"
      run_frame_stages "$f" "$day" "$start" "$end" "$tag" "$tape_date" "$a_eta" "$t_eta" "$evcmd" "$fc_label" "$fc_allocs" || log "frame $f stage error (will retry)"
    fi
    # fillclass deferred but record appeared later: next pass retries automatically (stage not done)
  done
  write_status; print_state_json
  return $any_pending
}

if [ "$DRY" = 1 ]; then
  echo "== auto_p0 dry-run (no fetch / no build / no run) =="
  echo "root: $ROOT"
  echo "logdir: $LOGDIR"; echo "horizon: $(date -u -d "@$HORIZON" +%Y-%m-%dT%H:%M:%SZ) (default $HORIZON_DEFAULT)"
  echo "bins: main=$BIN_MAIN sha=$(sha256sum "$ROOT/$BIN_MAIN" 2>/dev/null | cut -c1-12) | R=$BIN_R exists=$([ -x "$ROOT/$BIN_R" ] && echo yes || echo NO) sha=$(sha256sum "$ROOT/$BIN_R" 2>/dev/null | cut -c1-12)"
  echo "tape files: $(ls -1 data/v2/crypto/okx_trades_2026-12-2*_UP-USDT-SWAP.csv 2>/dev/null | xargs -r -n1 basename | tr '\n' ' ')"
  echo "archives: $(ls -1 "$ARCHIVE_DIR"/*400lv-2026-12-2*.tar.gz 2>/dev/null | xargs -r -n1 basename | tr '\n' ' ')"
  echo "tools: $(for t in tools/fetch/fetch_okx_depth.py tools/fetch/fetch_okx_trades.py research/okx_adv_jump/run_matrix.py research/okx_adv_jump/read_adv_jump.py research/okx_archetypes/run_append_034.py research/okx_fill_class/run_live.sh research/okx_ev034/run_frames.sh research/okx_c1as10_distscale/run_pilot034.py tools/ops/run_guarded.sh; do [ -e "$t" ] && printf 'ok:%s ' "$(basename "$t")" || printf 'MISSING:%s ' "$t"; done)"
  echo "existing done markers:"; find "$DONE" -name '*.done' 2>/dev/null | sort | sed 's/^/  /'
  for f in ${FRAMES//,/ }; do
    IFS='|' read -r day start end tag tape_date a_eta t_eta evcmd fc_label fc_allocs <<< "$(frame_info "$f")"
    echo "-- frame $f: day=$day $start-$end tag=$tag | archive_eta=$a_eta tape_eta=$t_eta (HKT tape date $tape_date) | ev=$evcmd"
    python3 "$DIST/auto_p0_readiness.py" --frame "$f" --json > "$LOGDIR/readiness_$f.json" 2>/dev/null || true
    python3 - "$LOGDIR/readiness_$f.json" <<'PY'
import json, sys
d = json.load(open(sys.argv[1])); v = d[list(d)[0]]
print(f"   archive_exists={v['archive_exists']} cut={v['cut_state']} tape={v['tape_state']} tape_covers={v['tape_covers']} ready={v['ready_to_run']}")
print(f"   archive_expected={v.get('expected_archive')} tape_expected={v.get('expected_tape')}")
PY
    echo "   would run (once ready): matrix -> readout --tag $tag -> append --frame $f --tag $tag -> fillclass($f) -> ev($evcmd) -> pilot($f)"
    echo "   fillclass record: $( [ "$f" = 12-20_stepA ] && echo 'stepA T1944Z (present)' || { r=$(find_record $([ "$f" = 12-21_02_16 ] && echo 20261221 || echo 20261222)); echo "${r:-MISSING (record search in out/runtime; will defer if absent)}"; } )"
  done
  echo "== dry-run complete: nothing fetched/built/run =="
  exit 0
fi

# ---- lock (only for real runs) ----
exec 9>"$LOCK"
if ! flock -n 9; then echo "auto_p0: another instance holds $LOCK; exiting"; exit 0; fi
echo $$ > "$PIDFILE"
if [ "$MODE" = "daemon" ]; then
  exec >> "$LOG" 2>&1
  trap 'log "auto_p0 stopping (signal)"; write_status; print_state_json; exit 0' TERM INT
fi
log "auto_p0 start mode=$MODE frames=$FRAMES loop=${LOOP_SEC}s horizon=$(date -u -d "@$HORIZON" +%Y-%m-%dT%H:%M:%SZ) pid=$$"
log "bins: main=$(sha256sum "$ROOT/$BIN_MAIN" | cut -c1-12) R=$(sha256sum "$ROOT/$BIN_R" 2>/dev/null | cut -c1-12) | C_free=$(df -BG /mnt/c 2>/dev/null | awk 'NR==2{gsub("G","",$4); print $4}')GB"
while :; do
  now=$(date -u +%s)
  do_pass || true
  # all done?
  pending=0; for f in ${FRAMES//,/ }; do [ -f "$DONE/$f/ALL.done" ] || pending=1; done
  if [ "$pending" = 0 ]; then log "ALL frames ALL.done"; break; fi
  if [ "$now" -ge "$HORIZON" ]; then log "horizon reached; exiting with pending frames"; break; fi
  if [ "$ONCE" = 1 ]; then break; fi
  sleep "$LOOP_SEC"
done
write_status; print_state_json
log "auto_p0 exit (pid=$$)"; touch "$LOGDIR/auto_p0.exit"
exit 0
