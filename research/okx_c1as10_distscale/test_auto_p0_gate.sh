#!/usr/bin/env bash
# Test the auto_p0 early cut-build gate with a temp root + temp HOME (no fetch, no real cut, no live/host access).
#   - cut_state=buildable (archive on disk, full cut missing) must build the full cut once, before the tape/READY
#     stage gate; a second pass must not rebuild (skip-existing);
#   - cut_state=ready must not build; cut_state=missing must not build;
#   - READY + run_frame_stages + done-marker protocol stay intact: with done markers present the stage chain skips
#     them and writes CORE.done / ALL.done; buildable+tape+build refreshes to ready in the same pass.
#
# Run: bash research/okx_c1as10_distscale/test_auto_p0_gate.sh
# Optional before/after comparison against another copy: AUTO_P0_SCRIPT=/path/to/auto_p0.sh bash test_auto_p0_gate.sh
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
SCRIPT="${AUTO_P0_SCRIPT:-$HERE/auto_p0.sh}"
TMP=$(mktemp -d "${TMPDIR:-/tmp}/auto_p0_gate.XXXXXX")
trap 'rm -rf "$TMP"' EXIT

ROOT="$TMP/root"
HOME_T="$TMP/home"
CFG="$TMP/cfg"
FRAME=12-21_02_16
DONE="$HOME_T/tq-roots/out/runtime/okx-p0/auto_p0/done/$FRAME"
STATUS="$HOME_T/tq-roots/out/runtime/okx-p0/auto_p0/status.txt"
mkdir -p "$ROOT/research/okx_c1as10_distscale" "$ROOT/research/okx_execution" "$ROOT/tools/ops" \
         "$CFG" "$HOME_T"
cp "$SCRIPT" "$ROOT/research/okx_c1as10_distscale/auto_p0.sh"

# Stub readiness: emits the real JSON semantics (ready_to_build_cut is true for ready AND buildable) from marker
# files under $AUTO_TEST_CFG; archive=buildable until the stub build creates cut_built.
cat > "$ROOT/research/okx_c1as10_distscale/auto_p0_readiness.py" <<'PY'
#!/usr/bin/env python3
import json, os, sys
from pathlib import Path
cfg = Path(os.environ["AUTO_TEST_CFG"])
archive = (cfg / "archive_ok").exists()
tape = (cfg / "tape_ready").exists()
cut_built = (cfg / "cut_built").exists()
cut_state = "ready" if cut_built else ("buildable" if archive else "missing")
frame = sys.argv[sys.argv.index("--frame") + 1] if "--frame" in sys.argv else "12-21_02_16"
print(json.dumps({frame: {
    "archive_exists": archive,
    "ready_to_build_cut": cut_state in ("ready", "buildable"),
    "tape_covers": tape,
    "ready_to_run": cut_state in ("ready", "buildable") and tape,
    "cut_state": cut_state,
    "tape_state": "ready" if tape else "missing",
}}))
PY

# Stub full_day_cut: records the build call, creates the full-cut marker so readiness flips buildable -> ready.
cat > "$ROOT/research/okx_execution/up_live_cap100_full.py" <<'PY'
import os
from pathlib import Path


def full_day_cut(day):
    cfg = Path(os.environ["AUTO_TEST_CFG"])
    with (cfg / "build_calls.log").open("a") as fh:
        fh.write(day + "\n")
    (cfg / "cut_built").touch()
    print("fake full_day_cut", day)
    return cfg / "fake_full_cut.jsonl"
PY

# Stub heavy-space guard: records the call and runs the guarded command (same --heavy -- interface as tools/ops).
cat > "$ROOT/tools/ops/run_guarded.sh" <<'SH'
#!/usr/bin/env bash
set -u
{ printf 'guard'; printf ' %q' "$@"; printf '\n'; } >> "$AUTO_TEST_CFG/guard_calls.log"
[ "${1:-}" = "--heavy" ] || { echo "fake run_guarded: expected --heavy, got ${1:-}" >&2; exit 2; }
shift
[ "${1:-}" = "--" ] && shift
exec "$@"
SH

FAILS=0
check_eq() { # desc expected actual
  if [ "$2" = "$3" ]; then printf 'ok   %s\n' "$1"; else printf 'FAIL %s: expected [%s] got [%s]\n' "$1" "$2" "$3"; FAILS=$((FAILS + 1)); fi
}
check_contains() { # desc file regex
  if grep -qE -- "$3" "$2"; then printf 'ok   %s\n' "$1"; else printf 'FAIL %s: %s lacks /%s/\n' "$1" "$2" "$3"; FAILS=$((FAILS + 1)); fi
}
check_not_contains() { # desc file regex
  if grep -qE -- "$3" "$2"; then printf 'FAIL %s: %s unexpectedly matches /%s/\n' "$1" "$2" "$3"; FAILS=$((FAILS + 1)); else printf 'ok   %s\n' "$1"; fi
}
count_lines() { if [ -f "$1" ]; then wc -l < "$1" | tr -d ' '; else echo 0; fi; }

OUTLOG=""
run_p0() { # label
  local label="$1"; OUTLOG="$TMP/$label.log"
  HOME="$HOME_T" AUTO_TEST_CFG="$CFG" bash "$ROOT/research/okx_c1as10_distscale/auto_p0.sh" \
    --once --no-fetch --frames "$FRAME" --horizon 2099-01-01T00:00:00Z > "$OUTLOG" 2>&1
  local rc=$?
  check_eq "auto_p0 $label exits 0" 0 "$rc"
}
reset_env() {
  rm -rf "$CFG" "$HOME_T/tq-roots"
  mkdir -p "$CFG" "$HOME_T"
}
mark_done() {
  mkdir -p "$DONE"
  local s
  for s in matrix readout append fillclass ev ev_lfc pilot; do touch "$DONE/$s.done"; done
}

echo "== 1. buildable: archive present, full cut missing -> early build fires once, then skip-existing"
reset_env; touch "$CFG/archive_ok"
run_p0 buildable1
check_eq "buildable run1: build_full_cut called once" 1 "$(count_lines "$CFG/build_calls.log")"
check_eq "buildable run1: build ran behind run_guarded --heavy" 1 "$(count_lines "$CFG/guard_calls.log")"
check_contains "buildable run1: guarded command is the heavy-disk-guarded build driver" "$CFG/guard_calls.log" '^guard --heavy -- env .*python3 -c'
check_contains "buildable run1: BUILD gate line names buildable/ready state" "$OUTLOG" 'BUILD 12-21_02_16: archive=1 cut=buildable \(ready=0 buildable=1\)'
check_contains "buildable run1: refreshed readiness is ready" "$OUTLOG" 'archive=1 cut=ready\(1\) tape=missing\(0\) ready=0'
check_contains "buildable run1: status shows ready cut" "$STATUS" 'cut=ready\(1\)'
run_p0 buildable2
check_eq "buildable run2: skip-existing keeps build count at 1" 1 "$(count_lines "$CFG/build_calls.log")"
check_not_contains "buildable run2: no second BUILD gate line" "$OUTLOG" 'BUILD 12-21_02_16'

echo "== 2. ready: cut exists -> no build; READY + done markers write CORE.done / ALL.done"
reset_env; touch "$CFG/archive_ok" "$CFG/cut_built" "$CFG/tape_ready"; mark_done
run_p0 ready
check_eq "ready: build_full_cut not called" 0 "$(count_lines "$CFG/build_calls.log")"
check_eq "ready: run_guarded not called" 0 "$(count_lines "$CFG/guard_calls.log")"
check_contains "ready: stages run" "$OUTLOG" 'READY 12-21_02_16 -> running stages'
check_contains "ready: existing done markers skip stages" "$OUTLOG" 'ALL frames ALL.done'
check_eq "ready: CORE.done written" yes "$([ -f "$DONE/CORE.done" ] && echo yes || echo no)"
check_eq "ready: ALL.done written" yes "$([ -f "$DONE/ALL.done" ] && echo yes || echo no)"
check_contains "ready: status shows ready cut and all=yes" "$STATUS" 'cut=ready\(1\) .*all=yes'

echo "== 3. missing: no archive, no cut, no tape -> no build, not READY"
reset_env
run_p0 missing
check_eq "missing: build_full_cut not called" 0 "$(count_lines "$CFG/build_calls.log")"
check_contains "missing: check line reports missing(0)" "$OUTLOG" 'archive=0 cut=missing\(0\) tape=missing\(0\) ready=0'
check_not_contains "missing: no READY stage launch" "$OUTLOG" 'READY 12-21_02_16 -> running stages'
check_contains "missing: status shows missing cut" "$STATUS" 'cut=missing\(0\)'

echo "== 4. buildable + tape ready: build first, refresh to ready, then READY stages run in the same pass"
reset_env; touch "$CFG/archive_ok" "$CFG/tape_ready"; mark_done
run_p0 buildable_ready
check_eq "buildable+tape: build_full_cut called once" 1 "$(count_lines "$CFG/build_calls.log")"
check_eq "buildable+tape: guarded build once" 1 "$(count_lines "$CFG/guard_calls.log")"
check_contains "buildable+tape: BUILD gate line present" "$OUTLOG" 'BUILD 12-21_02_16: archive=1 cut=buildable'
check_contains "buildable+tape: READY stages run after the early build" "$OUTLOG" 'READY 12-21_02_16 -> running stages'
check_not_contains "buildable+tape: no stage rerun after done markers" "$OUTLOG" 'STAGE 12-21_02_16'
check_eq "buildable+tape: CORE.done written" yes "$([ -f "$DONE/CORE.done" ] && echo yes || echo no)"
check_eq "buildable+tape: ALL.done written" yes "$([ -f "$DONE/ALL.done" ] && echo yes || echo no)"

echo
if [ "$FAILS" = 0 ]; then echo "auto_p0 gate test: PASS"; exit 0; fi
echo "auto_p0 gate test: FAIL ($FAILS check(s))"; exit 1
