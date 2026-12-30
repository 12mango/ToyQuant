#!/usr/bin/env bash
# Everything a dispatch can be told locally, before any SSH connection exists.
#
# The rule this exists for: a fault found on the host costs a runner start, a build, an upload and a round trip through
# the journal -- measured 2026-11-27, several rounds of four to five minutes each, every one of them ending on something a
# local parse or a rule could have refused. So the order is: parse the workflows, parse every shell script a dispatch
# carries, run the rules a host would otherwise discover, and only then dispatch.
#
# It is deliberately not `verify_l2.sh fast`: that is the commit-time gate and it costs one to two minutes. This is the
# dispatch-time question -- "is the thing about to travel well-formed and self-consistent".
#
# **The self-test set follows the code the dispatch runs.** Measured 2026-12-30 02:2x HKT on an idle host (seconds):
# predeploy full 145.6, static-only 13.4; seat_inventory 52.7, install_profile 51.9, health_schedule 15.7, reject_guard
# 13.8, seat_ready 13.4, seat_files 10.6, notify 6.5, alert_triage 6.0, gate_patrol 5.6, daily_report 5.0, venue_relay
# 2.9. An `--ops` write action ships and runs a subset of the tree (ops.yml's scp steps); self-testing the rest (e.g.
# reject_guard or seat_inventory for `--ops seat`) costs ~2 minutes per dispatch and tests code that is not on that
# dispatch's path -- those tools still get every self-test at commit (`verify_l2.sh fast`) and at a deploy.
# Modes, in order:
#   * read-only (`--read-only` / TOYQUANT_PREDEPLOY_READ_ONLY=1, set by dispatch_deploy for a reader action): static
#     checks only, plus the reader's own shipped self-test when it is fast and action-specific (triage -> alert_triage,
#     verify -> verify_seat). ~7-13 s instead of 145 s.
#   * ops write (`--action NAME` / TOYQUANT_PREDEPLOY_ACTION, which dispatch_deploy sets for `--ops`): static checks plus
#     the self-tests of the scripts that action ships and runs (seat: seat_files + window_timers; seat-start: start_seat;
#     seat-probe: seat_probe; retire-seat: retire_seat; relay-restart-guarded: relay_restart_guard; orders: order_summary;
#     profile/arm-seat: install_profile; lock/unlock: unlock_seat). An action with no mapping keeps the full set.
#     `--full` / TOYQUANT_PREDEPLOY_FULL=1 forces the full set for any action.
#   * deploy (no action, no read-only): every self-test, as before. Safety is not weakened: the static checks (workflow
#     and shell parse, check_deploy + self-test, lint, links) and the dirty-tree refusal run in every mode; a flag change
#     is still gated at commit by verify_l2.sh and at deploy by the full set.
set -uo pipefail

cd "$(dirname "$0")/../.." || exit 1
failed=0
start=$(date +%s)
read_only=${TOYQUANT_PREDEPLOY_READ_ONLY:-0}
action=${TOYQUANT_PREDEPLOY_ACTION:-}
force_full=${TOYQUANT_PREDEPLOY_FULL:-0}
plan_only=0
self_test_mode=0
while [ $# -gt 0 ]; do
  case "$1" in
    --read-only) read_only=1; shift ;;
    --action) action=${2:-}; shift 2 ;;
    --full) force_full=1; shift ;;
    --plan) plan_only=1; shift ;;
    --self-test) self_test_mode=1; shift ;;
    *) echo "predeploy: unknown argument $1 (predeploy.sh [--read-only] [--action NAME] [--full] [--plan] [--self-test])" >&2; exit 2 ;;
  esac
done

check() {
  local name=$1; shift
  if [ "$plan_only" = 1 ]; then printf 'predeploy: plan %s\n' "$name"; return 0; fi
  local began=$(date +%s%N)
  if "$@" > /tmp/predeploy-step.log 2>&1; then
    local ms=$(( ($(date +%s%N) - began) / 1000000 ))
    printf 'predeploy: %-46s ok (%d ms)\n' "$name" "$ms"
  else
    printf 'predeploy: %-46s FAILED\n' "$name"
    sed -n '1,12p' /tmp/predeploy-step.log | sed 's/^/    /'
    failed=1
  fi
}

parse_workflow() {
  python3 -c 'import sys, yaml; yaml.safe_load(open(sys.argv[1]))' "$1"
}

parse_shell() {
  local path
  for path in "$@"; do
    bash -n "$path" || return 1
  done
}

no_pipefail_races() {
  # `printf ... | grep -q` under `set -o pipefail` is a race: grep exits on the first match, printf takes SIGPIPE, and
  # the pipeline reports 141 for a line that MATCHED. Measured 2026-12-15: `window_timers.sh --self-test` failed once
  # under load with `printf: write error: Broken pipe`, failing tier1 and predeploy on a correct tree; the same pattern
  # sat in `preflight.sh` and `reject_guard_seats.sh`. A here-string (`grep -q ... <<< "$text"`) has no upstream process.
  local script
  for script in deploy/*.sh tools/ops/*.sh tools/gate/*.sh tools/live/*.sh; do
    [ -f "$script" ] || continue
    grep -q 'pipefail' "$script" || continue
    # A comment naming the pattern is documentation, not a pipeline; awk scans without an upstream pipe to kill.
    if awk '/printf .*\| *grep -[A-Za-z]*q/ && $0 !~ /^[[:space:]]*#/ { print FILENAME ":" NR ":" $0; bad = 1 }
            END { exit !bad }' "$script"; then
      return 1
    fi
  done
}

# The remote script in deploy.yml is a heredoc; the runner hands it to bash on the host, so it is parsed here the same
# way. An apostrophe in an echoed sentence once closed a single-quoted ssh argument and killed the step after its
# diagnostics (measured 2026-11-27).
parse_remote() {
  python3 - <<'PY'
import subprocess, sys
text = open('.github/workflows/deploy.yml').read()
start = text.find("<<'REMOTE'")
if start < 0:
    print('deploy.yml has no REMOTE heredoc'); sys.exit(1)
start = text.index('\n', start) + 1
end = text.find("          REMOTE", start)
if end < 0:
    print('deploy.yml has no REMOTE terminator'); sys.exit(1)
body = text[start:end]
open('/tmp/predeploy-remote.sh', 'w').write(body)
sys.exit(subprocess.call(['bash', '-n', '/tmp/predeploy-remote.sh']))
PY
}

self_test() {
  # The mode/table decision is the thing to pin: --plan prints the exact check list without running a self-test.
  local out
  out=$(TOYQUANT_PREDEPLOY_ACTION=seat bash "$0" --plan 2>&1) || { echo "predeploy self-test: --plan failed: $out" >&2; return 1; }
  grep -q 'plan seat_files self-test' <<< "$out" || { echo "predeploy self-test: seat plan lacks seat_files: $out" >&2; return 1; }
  grep -q 'plan window_timers self-test' <<< "$out" || { echo "predeploy self-test: seat plan lacks window_timers: $out" >&2; return 1; }
  grep -q 'plan seat_inventory self-test' <<< "$out" && { echo "predeploy self-test: seat plan runs seat_inventory (not shipped by seat): $out" >&2; return 1; }
  grep -q 'plan install_profile self-test' <<< "$out" && { echo "predeploy self-test: seat plan runs install_profile (not shipped by seat): $out" >&2; return 1; }
  out=$(TOYQUANT_PREDEPLOY_ACTION=seat-start bash "$0" --plan 2>&1)
  grep -q 'plan start_seat self-test' <<< "$out" || { echo "predeploy self-test: seat-start plan lacks start_seat: $out" >&2; return 1; }
  # An unmapped action keeps every self-test (fail-safe default).
  out=$(TOYQUANT_PREDEPLOY_ACTION=mystery bash "$0" --plan 2>&1)
  grep -q 'not in the shipped-script table' <<< "$out" || { echo "predeploy self-test: an unmapped action did not fall back to the full set: $out" >&2; return 1; }
  grep -q 'plan reject_guard self-test' <<< "$out" || { echo "predeploy self-test: the fallback set lacks reject_guard: $out" >&2; return 1; }
  # A read-only verify gets its own self-test; other readers skip host self-tests.
  out=$(TOYQUANT_PREDEPLOY_READ_ONLY=1 TOYQUANT_PREDEPLOY_ACTION=verify bash "$0" --plan 2>&1)
  grep -q 'plan verify_seat self-test' <<< "$out" || { echo "predeploy self-test: verify plan lacks verify_seat: $out" >&2; return 1; }
  grep -q 'plan seat_inventory self-test' <<< "$out" && { echo "predeploy self-test: read-only verify runs seat_inventory: $out" >&2; return 1; }
  # --full forces every self-test for an ops action.
  out=$(TOYQUANT_PREDEPLOY_ACTION=seat bash "$0" --plan --full 2>&1)
  grep -q 'plan seat_inventory self-test' <<< "$out" || { echo "predeploy self-test: --full did not restore the full set: $out" >&2; return 1; }
  # A deploy (no action, not read-only) keeps the full set.
  out=$(bash "$0" --plan 2>&1)
  grep -q 'plan reject_guard self-test' <<< "$out" || { echo "predeploy self-test: the deploy plan lacks reject_guard: $out" >&2; return 1; }
  echo "predeploy self-test OK (ops action self-tests follow the shipped scripts; unmapped action and deploy keep the full set; --full restores it; read-only verify gets its own self-test)"
  return 0
}

if [ "$self_test_mode" = 1 ]; then self_test; exit $?; fi

check "deploy.yml parses"            parse_workflow .github/workflows/deploy.yml
check "ci.yml parses"                  python3 -c 'import yaml; yaml.safe_load(open(".github/workflows/ci.yml"))'
check "ops.yml parses"               parse_workflow .github/workflows/ops.yml
check "deploy.yml's remote script"   parse_remote
check "shell scripts parse"          parse_shell deploy/*.sh tools/ops/*.sh
check "no printf|grep -q under pipefail" no_pipefail_races
check "check_deploy rules"           python3 tools/gate/check_deploy.py
check "check_deploy self-test"       python3 tools/gate/check_deploy.py --self-test
# The ops actions whose shipped scripts have self-tests, and the self-tests each action's dispatch runs. Kept in one
# table so the plan (--plan), the self-test and the dispatch cannot disagree.
full_self_tests() {
  check "daily_report self-test"       python3 deploy/daily_report.py --self-test
  check "report_seats self-test"       bash deploy/report_seats.sh --self-test
  check "seat_ready self-test"         python3 deploy/seat_ready.py --self-test
  check "notify self-test"             python3 deploy/notify.py --self-test
  check "relay self-test"              python3 tools/live/venue_relay.py --self-test
  check "reject_guard self-test"       bash deploy/reject_guard_seats.sh --self-test
  check "window_timers self-test"      bash deploy/window_timers.sh --self-test
  check "unlock_seat self-test"        bash deploy/unlock_seat.sh --self-test
  check "check_config self-test"      bash tools/gate/check_config.sh --self-test
  check "gate_patrol self-test"       python3 deploy/gate_patrol.py --self-test
  check "seat_inventory self-test"    bash deploy/seat_inventory.sh --self-test
  check "workspace timers self-test"   bash deploy/local/install_workspace_timers.sh --self-test
  check "alert_triage self-test"       python3 deploy/alert_triage.py --self-test
  check "verify_seat self-test"        bash deploy/verify_seat.sh --self-test
  check "health_schedule self-test"    python3 tools/live/health_schedule.py --self-test
  check "calendar_gate self-test"      python3 tools/live/calendar_gate.py --self-test
}
ops_self_tests() {  # the scripts this action ships and runs; returns 1 when the action is not mapped
  case "$1" in
    seat)
      check "seat_files self-test"       python3 deploy/seat_files.py --self-test
      check "window_timers self-test"    bash deploy/window_timers.sh --self-test ;;
    seat-start)  check "start_seat self-test" bash deploy/start_seat.sh --self-test ;;
    seat-probe)  check "seat_probe self-test" bash deploy/seat_probe.sh --self-test ;;
    retire-seat) check "retire_seat self-test" bash deploy/retire_seat.sh --self-test ;;
    relay-restart-guarded) check "relay_restart_guard self-test" python3 deploy/relay_restart_guard.py --self-test ;;
    orders)      check "order_summary self-test" python3 deploy/order_summary.py --self-test ;;
    lock|unlock) check "unlock_seat self-test" bash deploy/unlock_seat.sh --self-test ;;
    profile|arm-seat) check "install_profile self-test" bash deploy/install_profile.sh --self-test ;;
    *) return 1 ;;
  esac
  return 0
}
if [ "$read_only" = 1 ] && [ "$force_full" != 1 ]; then
  # The reader's own shipped self-test, only where it is fast and action-specific (triage 6.0 s, verify <1 s); a
  # reader with no action (direct invocation, e.g. a test) keeps the triage reader's self-test as before.
  case "$action" in
    triage|"") check "alert_triage self-test" python3 deploy/alert_triage.py --self-test ;;
    verify)    check "verify_seat self-test"  bash deploy/verify_seat.sh --self-test ;;
  esac
  echo "predeploy: read-only dispatch${action:+ ($action)} -- host self-tests skipped (static checks above)"
elif [ "$force_full" = 1 ]; then
  full_self_tests
elif [ -z "$action" ]; then
  full_self_tests
else
  # Ops write: the scripts this action ships/runs. An unmapped action keeps every self-test (fail-safe default).
  if ! ops_self_tests "$action"; then
    echo "predeploy: ops action '$action' is not in the shipped-script table -- running every self-test"
    full_self_tests
  else
    echo "predeploy: ops action '$action' -- self-tested the scripts it ships and runs (use --full for the whole set)"
  fi
fi
# The two checks whose failure this file exists for: measured 2026-11-27, a new tool without a `docs/TOOLS.md` row passed
# every local check and failed the deploy's verify job instead, one runner and one round trip later.
check "lint_prose"                   python3 tools/gate/lint_prose.py docs
check "check_links"                  python3 tools/gate/check_links.py

if [ -n "$(git status --porcelain)" ] && [ "$read_only" != 1 ] && [ "$plan_only" != 1 ]; then
  echo "predeploy: the working tree is dirty -- a deploy would carry something the gate has not seen"
  failed=1
fi

elapsed=$(( $(date +%s) - start ))
if [ "$failed" = 0 ]; then
  echo "predeploy: OK (${elapsed}s) -- safe to dispatch"
  exit 0
fi
echo "predeploy: refusing the dispatch; fix the check above first" >&2
exit 1
