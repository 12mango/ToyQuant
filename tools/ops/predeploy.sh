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
# **A read-only dispatch does not need the host-behaviour self-tests** (measured 2026-12-15: they cost 67-103 s per read,
# mostly reject_guard's 46 s and seat_inventory's 17-48 s). `--read-only` (or TOYQUANT_PREDEPLOY_READ_ONLY=1, which
# dispatch_deploy sets for a reader action) keeps the static checks -- workflow and shell parse, check_deploy + its
# self-test, alert_triage self-test, lint_prose, check_links -- and skips the host self-tests: about two seconds instead
# of a minute and a half. A deploy still runs every self-test.
set -uo pipefail

cd "$(dirname "$0")/../.." || exit 1
failed=0
start=$(date +%s)
read_only=${TOYQUANT_PREDEPLOY_READ_ONLY:-0}
while [ $# -gt 0 ]; do
  case "$1" in
    --read-only) read_only=1; shift ;;
    *) echo "predeploy: unknown argument $1 (predeploy.sh [--read-only])" >&2; exit 2 ;;
  esac
done

check() {
  local name=$1; shift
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

check "deploy.yml parses"            parse_workflow .github/workflows/deploy.yml
check "ci.yml parses"                  python3 -c 'import yaml; yaml.safe_load(open(".github/workflows/ci.yml"))'
check "ops.yml parses"               parse_workflow .github/workflows/ops.yml
check "deploy.yml's remote script"   parse_remote
check "shell scripts parse"          parse_shell deploy/*.sh tools/ops/*.sh
check "no printf|grep -q under pipefail" no_pipefail_races
check "check_deploy rules"           python3 tools/gate/check_deploy.py
check "check_deploy self-test"       python3 tools/gate/check_deploy.py --self-test
# The triage reader is the one script a read-only `--ops triage` ships instead of running from the host's deploy tree, so
# its own self-test runs on every dispatch, read-only included; it is a few milliseconds and needs no host.
check "alert_triage self-test"       python3 deploy/alert_triage.py --self-test
if [ "$read_only" = 1 ]; then
  echo "predeploy: read-only dispatch -- host self-tests skipped (static checks above)"
else
  check "daily_report self-test"       python3 deploy/daily_report.py --self-test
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
fi
# The two checks whose failure this file exists for: measured 2026-11-27, a new tool without a `docs/TOOLS.md` row passed
# every local check and failed the deploy's verify job instead, one runner and one round trip later.
check "lint_prose"                   python3 tools/gate/lint_prose.py docs
check "check_links"                  python3 tools/gate/check_links.py

if [ -n "$(git status --porcelain)" ] && [ "$read_only" != 1 ]; then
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
