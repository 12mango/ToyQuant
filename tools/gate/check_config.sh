#!/usr/bin/env bash
# The config dry-run: every live setting, seat manifest, schema/risk file and unit a change touches is re-read by the
# tool that owns it, locally and in well under a second -- before the commit, not in a deploy log or at a unit's
# ExecStartPre on the host. The failure class this exists for: a YAML indentation error, a schedule that does not tile
# the UTC day, a size that breaks the account policy, a port collision -- each of which the deploy's verify or the
# host's own check names one round trip later (measured 2026-11-27 onward: several deploys died on a malformed file a
# local parse could have refused).
#
#   bash tools/gate/check_config.sh                      # the files the working tree changed vs HEAD
#   bash tools/gate/check_config.sh profiles/nes_v1.yaml # explicit paths
#   bash tools/gate/check_config.sh --self-test
#
# The pre-commit hook (tools/gate/install_pre_commit.sh) runs the no-argument form; the tools are each run once however
# many files of their kind changed, because the checks read the whole tree, not just the touched file.
set -uo pipefail
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
cd "$ROOT" || exit 1

profiles=()
seats=0
schema=0
risk=0
units=0
unknown=()

classify() {
    case "$1" in
        profiles/*.yaml) profiles+=("$1");;
        config/seats/*.yaml) seats=1;;
        config/params_schema.yaml|config/param_registry.json) schema=1;;
        config/seats_risk.json|config/account_policy.yaml) risk=1;;
        config/liquidity_floors.json) seats=1;;
        deploy/*.service|deploy/*.timer|deploy/*.env.example|.env.example) units=1;;
        *) ;;
    esac
}

run_checks() {
    local failed=0 path
    for path in "${profiles[@]}"; do
        if ! python3 tools/live/live_config.py --check "$path" > /tmp/tq/check_config.log 2>&1; then
            echo "check_config: $path does not parse:" >&2
            sed 's/^/  /' /tmp/tq/check_config.log >&2
            failed=1
        elif ! python3 tools/live/live_config.py --flags "$path" > /dev/null 2>&1; then
            echo "check_config: $path's flags are refused by the reader" >&2
            failed=1
        fi
    done
    if [ "$seats" = 1 ] && ! python3 tools/gate/check_seats.py --check > /tmp/tq/check_config.log 2>&1; then
        echo "check_config: the seat manifests do not reconcile:" >&2
        sed 's/^/  /' /tmp/tq/check_config.log >&2
        failed=1
    fi
    if [ "$schema" = 1 ] && ! python3 tools/gate/check_params.py --schema > /tmp/tq/check_config.log 2>&1; then
        echo "check_config: the schema does not prove against the C++ defaults:" >&2
        sed 's/^/  /' /tmp/tq/check_config.log >&2
        failed=1
    fi
    if [ "$risk" = 1 ] && ! python3 tools/gate/check_params.py --seats > /tmp/tq/check_config.log 2>&1; then
        echo "check_config: the seats' risk table does not prove:" >&2
        sed 's/^/  /' /tmp/tq/check_config.log >&2
        failed=1
    fi
    if [ "$units" = 1 ] && ! python3 tools/gate/check_deploy.py > /tmp/tq/check_config.log 2>&1; then
        echo "check_config: the deploy's rules refuse the unit/timer change:" >&2
        sed 's/^/  /' /tmp/tq/check_config.log >&2
        failed=1
    fi
    return "$failed"
}

self_test() {
    local rc=0 tmp
    tmp=$(mktemp -d) || { echo "check_config self-test: no temp dir" >&2; return 1; }
    mkdir -p /tmp/tq
    # A good profile through the dispatcher (the path is classified as a profile, so the reader runs).
    bash "$0" profiles/nes_v1.yaml > /dev/null 2>&1 || { echo "check_config self-test: a good profile was refused" >&2; rc=1; }
    # A schedule with a gap: the reader's --check must refuse it (the class this exists for); a gapped table that passes
    # here fails at the unit's ExecStart on the host. The fixture is a minimal synthetic config, not a sed over a tracked
    # profile -- a profile whose rows change must not silently turn the negative case into a positive one (measured
    # 2026-12-07: after the NES all-day table the old sed matched nothing, the "bad" file became the good one, and this
    # self-test failed exactly because it was row-text-coupled).
    cat > "$tmp/bad.yaml" <<'YAML'
engine:
  symbol: NES-USDT-SWAP
  strategy: active_l2
link:
  market_endpoint: 127.0.0.1:8767
schedule:
  a: "00:00-09:00 active 1 1 3 0"
  b: "10:00-24:00 active 1 1 3 0"
YAML
    if python3 tools/live/live_config.py --check "$tmp/bad.yaml" > /dev/null 2>&1; then
        echo "check_config self-test: a gapped schedule passed the reader's --check" >&2
        rc=1
    fi
    # A non-config path classifies as nothing: no check runs and the script succeeds.
    bash "$0" README.md > /dev/null 2>&1 || { echo "check_config self-test: a non-config path did not pass through" >&2; rc=1; }
    rm -rf "$tmp"
    [ "$rc" -eq 0 ] && echo "check_config self-test OK (a good profile passes through the dispatcher, a gapped schedule is refused by the reader, a non-config path runs nothing)"
    return "$rc"
}

if [ "${1:-}" = "--self-test" ]; then
    self_test
    exit $?
fi
mkdir -p /tmp/tq
if [ "$#" -gt 0 ]; then
    for path in "$@"; do classify "$path"; done
else
    # The working tree's change set, staged and unstaged, plus untracked config files (a new profile before `git add`).
    while IFS= read -r path; do
        [ -n "$path" ] && [ -e "$path" ] && classify "$path"
    done < <(git status --porcelain 2>/dev/null | sed -E 's/^.. //; s/^R  .* -> //')
fi
if [ "${#profiles[@]}" -eq 0 ] && [ "$seats$schema$risk$units" = "0000" ]; then
    echo "check_config: no config change"
    exit 0
fi
run_checks
