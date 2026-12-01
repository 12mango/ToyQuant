#!/usr/bin/env bash
# tq <verb>: the tree's one entry point. The verbs call what already exists; this file is a dispatcher, not a second
# implementation of anything.
#
#   tq status        the facts a new session needs before it touches the tree: `resume.sh`'s tree/handoff/queue screen,
#                    then the two roots, the registry's coverage and whether the live template still reads as a config
#   tq deploy [args]  dispatch deploy.yml through tools/ops/dispatch_deploy.sh
#   tq record [args]  dispatch the record action the same way
#   tq audit    [args]  check_leaks, then the data inventory: the two questions that need no market data
#   tq --self-test   every section above prints, an unknown verb is refused, and the verbs are offered
#
# Why `status` composes `tools/ops/resume.sh` rather than repeating it: that tool already prints the commit beside the
# remote's, the handoff's state block and the queue, and a second copy of those three facts is the drift this file is
# meant to end. The three sections this verb adds are the ones resume does not carry.
set -u

ROOT=$(cd "$(dirname "$0")/../.." && pwd)
cd "$ROOT" || exit 1
. tools/lib/roots.sh

status() {
  local data live
  # Display only: `resume.sh` exits non-zero on a dirty tree or a failed job, and a status verb that turns red for a
  # fact it is reporting is a gate in disguise.
  bash tools/ops/resume.sh || true
  echo "== roots"
  if [ -d "$TQ_DATA_DIR/v2/crypto" ]; then data=ok; else data=missing; fi
  echo "data $TQ_DATA_DIR ($data)   out $TQ_OUT_DIR"
  echo "== registry"
  echo "$(python3 tools/gate/check_params.py 2>/dev/null | sed -n '1s/^\[PARAMS\] //p')"
  echo "== live template"
  if python3 tools/live/live_config.py --flags config/live.example.yaml >/dev/null 2>&1; then live=ok; else live=refused; fi
  echo "config/live.example.yaml: $live"
}

self_test() {
  local out
  out=$(status 2>&1) || { echo "self-test: status exited non-zero" >&2; return 1; }
  for needle in "== tree" "== handoff" "== queue" "== roots" "== registry" "== live template"; do
    case "$out" in *"$needle"*) ;; *) echo "self-test: status does not print '$needle'" >&2; return 1 ;; esac
  done
  bash "$0" nosuchverb >/dev/null 2>&1
  [ $? -eq 2 ] || { echo "self-test: an unknown verb was not refused" >&2; return 1; }
  bash "$0" --help 2>&1 | grep -q "deploy" || { echo "self-test: the deploy verb is not offered" >&2; return 1; }
  echo "tq self-test OK (resume's three sections and the three this verb adds, an unknown verb refused)"
}

case "${1:-}" in
  status) status ;;
  # The verbs over the tools that already exist: the dispatcher is a name, not a second implementation.
  deploy) shift; exec bash tools/ops/dispatch_deploy.sh run "$@" ;;
  record) shift; exec bash tools/ops/dispatch_deploy.sh record "$@" ;;
  audit)  shift; python3 tools/gate/check_leaks.py "$@"; exec python3 tools/fetch/data_inventory.py "$@" ;;
  --self-test) self_test ;;
  ""|-h|--help) sed -n '2,14p' "$0" | sed 's/^# \{0,1\}//' ;;
  *) echo "tq: no verb '$1' (verbs: status, --self-test)" >&2; exit 2 ;;
esac
