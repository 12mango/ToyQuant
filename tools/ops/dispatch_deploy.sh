#!/bin/bash
# Dispatch, watch and read this repository's workflow runs -- the deploy loop without a browser.
#
#   tools/ops/dispatch_deploy.sh run              # dispatch deploy.yml (data_gate stays false)
#   tools/ops/dispatch_deploy.sh run --ops stop   # dispatch ops.yml with an action
#   tools/ops/dispatch_deploy.sh run --ops journal --since 2026-12-15T06:20:00Z --until 2026-12-15T06:30:00Z
#                                                 # read the alert/stop journal slice (notify state, units, sudo/session rows)
#   tools/ops/dispatch_deploy.sh triage [--since ISO] [--until ISO] [--lines N]
#                                                 # the first read when an alert arrives: one dispatch, one saved report under
#                                                 # out/runtime/triage-<UTC>.txt (alert archive, failed units, package-driven
#                                                 # restarts, needrestart exemption, journal tails, diagnosis)
#   tools/ops/dispatch_deploy.sh run --ops report --at 2026-11-27T15:36:00Z   # one window's report, no mail
#   tools/ops/dispatch_deploy.sh run --ops set-key \
#     --key engine.max_orders_per_second,engine.order_burst --value 20,4 --add   # one setting, or a zipped list
#   tools/ops/dispatch_deploy.sh run --base-sha 0e05ee4   # Cut 2: the diff the release-path classifier reads
#   tools/ops/dispatch_deploy.sh check            # is the token the right shape, and does GitHub accept it
#   tools/ops/dispatch_deploy.sh status           # the last few runs and their state
#   tools/ops/dispatch_deploy.sh logs [--failed]  # the newest run's log (failed steps only with --failed)
#   tools/ops/dispatch_deploy.sh logs ops.yml     # the same for another workflow: **`logs` and `wait` default to
#                                                 # deploy.yml**, so reading an ops run means naming it -- measured
#                                                 # 2026-11-28, five reads of the wrong run before the default was noticed
#   tools/ops/dispatch_deploy.sh wait             # block until the newest run finishes
#   tools/ops/dispatch_deploy.sh health         # every seat's readiness, units, timers and record in one dispatch;
#                                                # run it first when a window behaves oddly or before a launch
#   tools/ops/dispatch_deploy.sh run --ops verify --seat up
#                                                # one read after a fill/start: units + check_health + calendar +
#                                                # runtime-vs-schedule + inventory, ending in one VERIFY line
#   tools/ops/dispatch_deploy.sh run --ops reload-config --seat aeon --intent resize \
#     --owner-go <token> [--mode schedule|active|drain] [--apply now|boundary]
#                                                # Phase 2 hot reload: the four reload-config inputs ops.yml declares
#                                                # (owner-go is required by the reader for any upsize; a downsize/quote/
#                                                # skew/mode change needs no token). --apply now is the default.
#   (predeploy for a mutating --ops action self-tests only the scripts that action ships and runs, ~20-30 s instead of
#    the ~145 s full set; `--full-predeploy` or TOYQUANT_PREDEPLOY_FULL=1 restores the whole set for a dispatch.)
#   tools/ops/dispatch_deploy.sh window [--seat NAME] [save] [target]
#                                                 # dispatch `--ops ledger`, wait, and save the series into
#                                                 # `$TQ_OUT_DIR/runtime/window_ledger[-NAME].csv` (default
#                                                 # `out/runtime/`), then print it -- the window's numbers reaching this
#                                                 # tree without a journal pasted by hand. On a templated host, name the
#                                                 # seat: a no-seat read prints each seat's last row and this verb refuses
#                                                 # to merge them into one series
#   tools/ops/dispatch_deploy.sh record [--seat NAME] 2026-11-29T13:30:00Z 2026-11-29T15:30:00Z
#                                                 # dispatch `--ops record`, save the window's rows under the same
#                                                 # root's `runtime/record-*.csv` and print the reader's table
#
# The credential is one file, ignored, mode 600: `secrets/gh.token`, a fine-grained token for this repository with
# **Actions: Read and write** and nothing else. It is not a push token and it cannot be: a token without `Contents: write`
# cannot create the `v*` tag that also triggers a deploy, so the only restart it can cause is a dispatch.
#
#   github.com/settings/tokens?type=beta -> Repository access: only 12mango/ToyQuant -> Permissions: Actions: Read and write
#   install -m 600 /dev/null secrets/gh.token && sudoedit secrets/gh.token
#
# What this tool refuses, on purpose: a dirty working tree (a deploy of something the gate has not seen), a dispatch while
# a run of the same workflow is in progress (the workflow's own `concurrency` would queue it, but a queue nobody reads is
# how two deploys look like one), and `data_gate=true` (that job needs a self-hosted runner this host does not have).
set -u

ROOT=$(cd "$(dirname "$0")/../.." && pwd)
# The two files this tool saves are generated output, so they ask Cut 4's resolver for the out root instead of spelling
# `out/`: one environment change moves every saved series with the rest of the evidence.
. "$ROOT/tools/lib/roots.sh"
TOKEN_FILE="${GH_TOKEN_FILE:-$ROOT/secrets/gh.token}"
API=${TOYQUANT_API:-https://api.github.com}
DRY_RUN=0

usage() { sed -n '2,30p' "$0"; }

repo_slug() {
  local url
  url=$(git -C "$ROOT" remote get-url origin 2>/dev/null) || return 1
  printf '%s' "$url" | sed -e 's#^git@github.com:##' -e 's#^https://github.com/##' -e 's#\.git$##'
}

read_token() {
  if [ -n "${GH_TOKEN:-}" ]; then printf '%s' "$GH_TOKEN"; return 0; fi
  if [ ! -r "$TOKEN_FILE" ]; then
    echo "dispatch_deploy: no token -- expected $TOKEN_FILE (a fine-grained token, Actions: Read and write) or GH_TOKEN" >&2
    return 1
  fi
  tr -d '\r\n' < "$TOKEN_FILE"
}

api() {  # api <method> <path> [body]
  local method=$1 path=$2 body=${3:-} token
  token=$(read_token) || return 2
  if [ "$DRY_RUN" = 1 ]; then
    echo "would: curl -X $method $API$path (Authorization: token ***) ${body:+with body $body}"
    return 0
  fi
  if [ -n "$body" ]; then
    curl -sS -X "$method" -H "Authorization: token $token" -H 'Accept: application/vnd.github+json' \
      -H 'X-GitHub-Api-Version: 2022-11-28' -d "$body" "$API$path"
  else
    curl -sS -X "$method" -H "Authorization: token $token" -H 'Accept: application/vnd.github+json' \
      -H 'X-GitHub-Api-Version: 2022-11-28' "$API$path"
  fi
}

newest_run() {  # newest_run <workflow-file>
  api GET "/repos/$SLUG/actions/workflows/$1/runs?per_page=1" |
    python3 -c 'import json,sys
raw = sys.stdin.read().strip()
if not raw:
    print(0, "unknown", "-", "")
    raise SystemExit
d = json.loads(raw); r=(d.get("workflow_runs") or [{}])[0];
print(r.get("id",0), r.get("status","none"), r.get("conclusion") or "-", r.get("html_url",""))'
}

dispatched_id() {  # dispatched_id <workflow>: the run this shell dispatched; empty when none was recorded
  [ -f "/tmp/tq/dispatch-$1.id" ] && cat "/tmp/tq/dispatch-$1.id" 2>/dev/null || true
}

run_state() {  # run_state <id>: "state conclusion url" for one run, so a wait cannot land on a previous one
  api GET "/repos/$SLUG/actions/runs/$1" |
    python3 -c 'import json,sys
raw = sys.stdin.read().strip()
if not raw:
    print("unknown", "-", "")
    raise SystemExit
d = json.loads(raw)
print(d.get("status","none"), d.get("conclusion") or "-", d.get("html_url",""))'
}

require_clean_tree() {
  local dirty
  dirty=$(git -C "$ROOT" status --porcelain)
  if [ -n "$dirty" ]; then
    echo "dispatch_deploy: the working tree is dirty -- a deploy would carry something the gate has not seen:" >&2
    printf '%s\n' "$dirty" | head -5 | sed 's/^/  /' >&2
    return 1
  fi
}

in_progress() {  # in_progress <workflow-file> -> prints the run id when one is queued or running
  newest_run "$1" | awk '$2 == "queued" || $2 == "in_progress" {print $1}'
}

cmd_run() {
  local workflow=deploy.yml body action="" at="" lines="" seconds="" key="" value="" add=0 base_sha="" seat="" since="" until=""
  local owner_go="" intent="" rel_mode="" rel_apply=""
  while [ $# -gt 0 ]; do
    case "$1" in
      --ops) workflow=ops.yml; action=${2:-}; shift 2 ;;
      --at) at=${2:-}; shift 2 ;;
      --since) since=${2:-}; shift 2 ;;
      --until) until=${2:-}; shift 2 ;;
      --lines) lines=${2:-}; shift 2 ;;
      --seconds) seconds=${2:-}; shift 2 ;;
      --key) key=${2:-}; shift 2 ;;
      --value) value=${2:-}; shift 2 ;;
      # `--ops seat`'s name. The spec travels in `--key`/`--value` like `set-key`'s, so one input pair serves both actions
      # and the seat's name is the only new one.
      --seat) seat=${2:-}; shift 2 ;;
      --owner-go) owner_go=${2:-}; shift 2 ;;
      --intent) intent=${2:-}; shift 2 ;;
      --mode) rel_mode=${2:-}; shift 2 ;;
      --apply) rel_apply=${2:-}; shift 2 ;;
      --profile) profile=${2:-}; shift 2 ;;
      --add) add=1; shift ;;
      # Cut 2: the release-path classifier diffs this commit against the one being deployed. A dispatch has no `before`,
      # so the base is named here or the classifier answers `full` -- which is the safe default.
      --base-sha) base_sha=${2:-}; shift 2 ;;
      --no-predeploy) SKIP_PREDEPLOY=1; shift ;;
      --full-predeploy) FORCE_FULL_PREDEPLOY=1; shift ;;
      --allow-dirty) ALLOW_DIRTY=1; shift ;;
      *) echo "dispatch_deploy: unknown argument $1" >&2; return 2 ;;
    esac
  done
  if [ -n "$base_sha" ]; then
    case "$base_sha" in *[!0-9a-fA-F]*) echo "dispatch_deploy: --base-sha takes a commit hash, not '$base_sha'" >&2; return 2 ;; esac
    if [ "$workflow" != deploy.yml ]; then
      echo "dispatch_deploy: --base-sha is deploy.yml's (the release-path classifier), not $workflow's" >&2
      return 2
    fi
  fi
  # The three `set-key` inputs. `ops.yml` declares them and this dispatcher has to carry them, or the only way to apply a
  # setting is the browser -- which is the loop this tool exists to close. They are one action's inputs, so naming them
  # for another workflow is refused here rather than arriving at a step that ignores them and reports a run that changed
  # nothing. Measured 2026-11-28: the card's four budget values were one dispatch away and the body had no room for them.
  if [ -n "$key$value" ] || [ "$add" = 1 ]; then
    if [ "$workflow" != ops.yml ] || [ "${action:-}" != set-key ] && [ "${action:-}" != seat ] && [ "${action:-}" != unset-key ] && [ "${action:-}" != set-env ]; then
      echo "dispatch_deploy: --key/--value/--add are '--ops set-key' inputs, not $workflow's (action '${action:-none}')" >&2
      return 2
    fi
  fi
  if [ "$add" = 1 ] && [ -z "$key" ]; then
    echo "dispatch_deploy: --add says 'append this key', and no --key was named" >&2
    return 2
  fi
  if [ -n "$owner_go$intent$rel_mode$rel_apply" ]; then
    # The four inputs ops.yml declares for reload-config. They travel to the workflow body below; a character that is
    # not in the workflow's own closed set is refused here, before the POST, for the same reason --since/--until are.
    if [ "$workflow" != ops.yml ] || [ "${action:-}" != reload-config ]; then
      echo "dispatch_deploy: --owner-go/--intent/--mode/--apply are '--ops reload-config' inputs, not $workflow's (action '${action:-none}')" >&2
      return 2
    fi
    if [ -n "$owner_go" ]; then
      case "$owner_go" in *[!A-Za-z0-9._:-]*) echo "dispatch_deploy: --owner-go must be letters, digits and . _ : -, not '$owner_go'" >&2; return 2 ;; esac
    fi
    if [ -n "$intent" ]; then
      case "$intent" in resize|mode|quote|rollback|none) ;; *) echo "dispatch_deploy: --intent must be resize|mode|quote|rollback|none, not '$intent'" >&2; return 2 ;; esac
    fi
    if [ -n "$rel_mode" ]; then
      case "$rel_mode" in schedule|active|drain) ;; *) echo "dispatch_deploy: --mode must be schedule|active|drain, not '$rel_mode'" >&2; return 2 ;; esac
    fi
    if [ -n "$rel_apply" ]; then
      case "$rel_apply" in now|boundary) ;; *) echo "dispatch_deploy: --apply must be now or boundary, not '$rel_apply'" >&2; return 2 ;; esac
    fi
  fi
  if [ -n "$seat" ]; then
    # The seat is an input of the seat actions and of the journal actions: a seat's engine log is where a window's orders
    # are read from, and an action that cannot be aimed at a seat answers only for seat 1 (measured 2026-11-29:
    # `--ops tail-logs --seat nes` was refused here, and the diagnosis of a seat with an empty record waited a round trip).
    case "$workflow:${action:-}" in
      ops.yml:seat|ops.yml:seat-start|ops.yml:retire-seat|ops.yml:profile|ops.yml:arm-seat|ops.yml:set-key|ops.yml:stop|ops.yml:cancel|ops.yml:flatten|ops.yml:lock|ops.yml:unlock|ops.yml:account|ops.yml:unset-key|ops.yml:set-env|ops.yml:orders|ops.yml:record|ops.yml:fills|ops.yml:report|ops.yml:tail-logs|ops.yml:journal|ops.yml:ledger|ops.yml:status|ops.yml:seats-check|ops.yml:seat-probe|ops.yml:reload|ops.yml:reload-config|ops.yml:restart|ops.yml:restart-check|ops.yml:verify) ;;
      *) echo "dispatch_deploy: --seat is the seat-scoped actions' input (seat, seat-start, retire-seat, orders, record, ...), not $workflow's (action '${action:-none}')" >&2
         return 2 ;;
    esac
  fi
  # The record's, the journal's and the triage's two window bounds. They belong to `--ops record`/`--ops fills`/
  # `--ops journal`/`--ops triage`, and they are ISO instants because the tool that converts them into the record's own
  # clock unit is the one that reads the file -- a bound converted here would be a second conversion, and a wrong one
  # selects a window silently.
  if [ -n "$since$until" ]; then
    if [ "$workflow" != ops.yml ] || { [ "${action:-}" != record ] && [ "${action:-}" != fills ] && [ "${action:-}" != journal ] && [ "${action:-}" != triage ]; }; then
      echo "dispatch_deploy: --since/--until are '--ops record'/'--ops fills'/'--ops journal'/'--ops triage' inputs, not $workflow's (action '${action:-none}')" >&2
      return 2
    fi
    for instant in "$since" "$until"; do
      [ -z "$instant" ] && continue
      case "$instant" in *[!0-9A-Za-z:.+-]*) echo "dispatch_deploy: --since/--until take ISO instants, not '$instant'" >&2; return 2 ;; esac
    done
  fi
  if [ "${action:-}" = unset-key ]; then
    # `unset-key` names one env key to remove (a prefix pattern): it has no `--value` and no zipping.
    [ -n "$key" ] || { echo "dispatch_deploy: --ops unset-key names the env key to remove (--key)" >&2; return 2; }
    [ -z "$value" ] || { echo "dispatch_deploy: --value is set-key/seat's input, not unset-key's" >&2; return 2; }
    case "$key" in *[!0-9A-Za-z_]*) echo "dispatch_deploy: --key takes an env key name, not '$key'" >&2; return 2 ;; esac
  elif [ -n "$key" ] || [ -n "$value" ]; then
    if [ -z "$key" ] || [ -z "$value" ]; then
      echo "dispatch_deploy: --key and --value go together; one without the other is a setting nobody named" >&2
      return 2
    fi
    # Both are zipped by `ops.yml`, so a character that is not in a key, a number or a comma is refused here, and a list
    # whose halves differ in length is refused before the runner starts rather than in the job. Same reason `--at` and
    # `--lines` are checked: these characters go into a JSON body and a local refusal costs a second, a host one a round trip.
    case "$key" in *[!0-9A-Za-z_.,-]*) echo "dispatch_deploy: --key takes section.name[,section.name], not '$key'" >&2; return 2 ;; esac
    # `/` is allowed in a value because `engine.record_orders` takes an absolute path, and `live_config.py` is the reader that
    # refuses a relative one -- the guard here is about what can reach a JSON body, not about what a path may look like.
    # `:` is here for a seat's window hours (`--key window_start --value 01:00`): a clock is HH:MM, and refusing
  # the colon made the one input a seat now takes unreachable.
  case "$value" in *[!0-9A-Za-z_.,/:-]*) echo "dispatch_deploy: --value takes a value[,value], not '$value'" >&2; return 2 ;; esac
    local keys=() values=()
    IFS=',' read -r -a keys <<< "$key"
    IFS=',' read -r -a values <<< "$value"
    if [ "${#keys[@]}" -ne "${#values[@]}" ]; then
      echo "dispatch_deploy: ${#keys[@]} key(s) against ${#values[@]} value(s) -- they are zipped, so they must match" >&2
      return 2
    fi
  fi
  # **A read installs nothing, so the deploy's clean-tree rule does not bind it.** Measured 2026-12-06: a window read
  # was refused while the tree was mid-edit, and a read is exactly what a session needs during work. The static checks
  # still run (they catch a broken workflow or script before the round trip); only the dirty-tree refusal is dropped,
  # and `--no-predeploy` still skips both.
  local read_only=0
  # The default must be the *empty* action, not `status`: a deploy dispatch carries no action, matched the status
  # reader and skipped the clean-tree refusal the header promises (2026-12-11 audit). Only a named reader is a read.
  case " ${READER_ACTIONS} " in *" ${action:-} "*) [ -n "${action:-}" ] && read_only=1 ;; esac
  if [ "${ALLOW_DIRTY:-0}" != 1 ] && [ "$read_only" = 0 ]; then require_clean_tree || return 1; fi
  # Fail-fast, locally, in about three seconds: a fault found on the host costs a runner start, a build, an upload and a
  # journal round trip (measured 2026-11-27, several of four to five minutes each).
  if [ "${SKIP_PREDEPLOY:-0}" != 1 ] && [ "$DRY_RUN" = 0 ]; then
    # The predeploy mode travels with the dispatch: a reader runs the static checks (plus its own fast shipped
    # self-test), an ops write runs the self-tests of the scripts that action ships and runs, a deploy runs all of
    # them. `--full-predeploy` / TOYQUANT_PREDEPLOY_FULL=1 forces the whole set for any dispatch.
    if ! TOYQUANT_PREDEPLOY_READ_ONLY="$read_only" TOYQUANT_PREDEPLOY_ACTION="${action:-}" \
         TOYQUANT_PREDEPLOY_FULL="${FORCE_FULL_PREDEPLOY:-0}" bash tools/ops/predeploy.sh; then
      echo "dispatch_deploy: predeploy refused; nothing was dispatched" >&2
      return 1
    fi
  fi
  local running=""
  # Without a token there is nothing to ask, so the dry run does not pretend to know whether a run is in flight.
  if [ "$DRY_RUN" = 0 ]; then running=$(in_progress "$workflow"); fi
  if [ -n "$running" ]; then
    echo "dispatch_deploy: $workflow already has run $running queued or running; waiting is cheaper than queueing a second" >&2
    return 1
  fi
  if [ "$workflow" = ops.yml ]; then
    # `--at` is an ISO instant and `--lines` a count: both go into a JSON body, so a character that does not belong in
    # either is refused here rather than escaped there.
    if [ -n "$at" ]; then
      case "$at" in *[!0-9A-Za-z:.+-]*) echo "dispatch_deploy: --at takes an ISO instant, not '$at'" >&2; return 2 ;; esac
    fi
    if [ -n "$lines" ]; then
      case "$lines" in *[!0-9]*) echo "dispatch_deploy: --lines takes a number, not '$lines'" >&2; return 2 ;; esac
    fi
    if [ -n "$seconds" ]; then
      case "$seconds" in *[!0-9]*) echo "dispatch_deploy: --seconds takes a number, not '$seconds'" >&2; return 2 ;; esac
      if [ "$seconds" -lt 1 ] || [ "$seconds" -gt 30 ]; then
        echo "dispatch_deploy: --seconds is the probe's length, 1 to 30; '$seconds' is outside that" >&2
        return 2
      fi
    fi
    body="{\"ref\":\"main\",\"inputs\":{\"action\":\"${action:-status}\""
    if [ -n "$lines" ]; then body="$body,\"lines\":\"$lines\""; fi
    if [ -n "$seconds" ]; then body="$body,\"seconds\":\"$seconds\""; fi
    if [ -n "$at" ]; then body="$body,\"at\":\"$at\""; fi
    if [ -n "$since" ]; then body="$body,\"since\":\"$since\""; fi
    if [ -n "$until" ]; then body="$body,\"until\":\"$until\""; fi
    if [ -n "$key" ]; then body="$body,\"key\":\"$key\",\"value\":\"$value\""; fi
    if [ -n "${profile:-}" ]; then
      case "$profile" in profiles/*.yaml) ;; *) echo "dispatch_deploy: --profile is a path under profiles/, not '$profile'" >&2; return 2 ;; esac
      body="$body,\"profile\":\"$profile\""
    fi
    if [ -n "$seat" ]; then
      # One seat, or -- for the seat action only -- a comma list: one dispatch renders several seats from their
      # manifests (2026-12-07: three single-seat dispatches for three renders). Every other seat action takes one name.
      case "$seat" in *[!a-z0-9,]*) echo "dispatch_deploy: --seat takes lower-case letters and digits (a comma list for the seat action), not '$seat'" >&2; return 2 ;; esac
      case "$seat" in *,*)
        if [ "${action:-}" != seat ] || [ "$workflow" != ops.yml ]; then
          echo "dispatch_deploy: --seat is one seat for --ops ${action:-none}; the comma list is the seat action's" >&2; return 2
        fi ;;
      esac
      body="$body,\"seat\":\"$seat\""
    fi
    if [ -n "$owner_go" ]; then body="$body,\"owner-go\":\"$owner_go\""; fi
    if [ -n "$intent" ]; then body="$body,\"intent\":\"$intent\""; fi
    if [ -n "$rel_mode" ]; then body="$body,\"mode\":\"$rel_mode\""; fi
    if [ -n "$rel_apply" ]; then body="$body,\"apply\":\"$rel_apply\""; fi
    if [ "$add" = 1 ]; then body="$body,\"add\":true"; fi
    body="$body}}"
  else
    # `data_gate` is deliberately absent: its runner does not exist on this host, and a queued job nobody serves is how a
    # green deploy read as a hung one (measured 2026-11-27, deploy #8). `base_sha` is the one input a dispatch may carry,
    # because the release-path classifier needs a diff and a dispatch has no `before` to diff against.
    if [ -n "$base_sha" ]; then
      body="{\"ref\":\"main\",\"inputs\":{\"base_sha\":\"${base_sha}\"}}"
    else
      body='{"ref":"main"}'
    fi
  fi
  if [ "$DRY_RUN" = 1 ]; then
    echo "would: POST /repos/$SLUG/actions/workflows/$workflow/dispatches $body"
    return 0
  fi
  # **The id file is this dispatch's or it is nobody's.** A previous dispatch leaves `/tmp/tq/dispatch-<workflow>.id`
  # behind, and `wait` used to trust it: measured 2026-12-02 03:30Z, `seat_activate` dispatched the account probe, the
  # new run was not listed in 180s, and its `wait` read a 01:45 file and reported that hour-old run's failure as the
  # probe's. Removing it here means `wait` can only follow this dispatch's id or say it is following the newest.
  rm -f "/tmp/tq/dispatch-$workflow.id"
  # **The previous newest is read before the POST.** Read after it, the dispatch's own run is already the newest, the
  # loop waits for something newer than itself for 180s and gives up; measured 2026-12-02 on three dispatches in a row.
  local before new id=""
  before=$(newest_run "$workflow" | cut -d' ' -f1)
  local status
  status=$(curl -sS -o /dev/null -w '%{http_code}' -X POST \
    -H "Authorization: token $(read_token)" -H 'Accept: application/vnd.github+json' \
    -H 'X-GitHub-Api-Version: 2022-11-28' -d "$body" \
    "$API/repos/$SLUG/actions/workflows/$workflow/dispatches")
  case "$status" in
    204)
      # The run id is not in the 204: it is the newest this workflow has once GitHub has listed it, and the *previous*
      # newest is the trap. Measured 2026-12-01 16:00Z: two waits read an hour-old run, the profile ran against the code
      # before the deploy that was still building, and the sequence's order was fiction. The id is recorded here and the
      # wait follows that run, not "the newest".
      for _ in $(seq 1 36); do
        new=$(newest_run "$workflow" | cut -d' ' -f1)
        # **The comparison needs a real `before`.** With the API unreachable before the POST (measured 2026-12-02
        # 03:45Z, a DNS failure) `before` is empty, every new id differs from it, and the first poll records whatever
        # run the API returns -- the previous dispatch. An empty `before` records no id and `wait` says so.
        if [ -n "$before" ] && [ -n "$new" ] && [ "$new" != "0" ] && [ "$new" != "$before" ]; then id=$new; break; fi
        sleep 5
      done
      if [ -n "$id" ]; then
        mkdir -p /tmp/tq
        printf '%s\n' "$id" > "/tmp/tq/dispatch-$workflow.id"
        echo "dispatched $workflow run $id; run it with: $0 wait"
      else
        echo "dispatched $workflow; its id was not visible within 180s -- $0 wait will follow the newest"
      fi
      ;;
    401|403) echo "dispatch_deploy: the token was refused ($status) -- it needs Actions: Read and write on $SLUG" >&2; return 1 ;;
    *) echo "dispatch_deploy: dispatch answered $status" >&2; return 1 ;;
  esac
}

cmd_status() {
  local workflow run
  for workflow in deploy.yml ops.yml; do
    run=$(newest_run "$workflow")
    printf '%-12s %s\n' "$workflow" "$run"
  done
}

cmd_wait() {
  local workflow=${1:-deploy.yml} id="" state="" new timeout=${WAIT_SECONDS:-1800} waited=0
  local expected="" conclusion="" url="" last=""
  [ -f "/tmp/tq/dispatch-$workflow.id" ] && expected=$(cat "/tmp/tq/dispatch-$workflow.id" 2>/dev/null || true)
  if [ -n "$expected" ]; then
    # The run this shell dispatched, by id: a wait that reads "the newest" can answer with a previous run, and on a
    # morning of back-to-back actions it does (measured 2026-12-01).
    id=$expected
    while [ "$waited" -lt "$timeout" ]; do
      read -r state conclusion url <<<"$(run_state "$id")"
      if [ "$state $conclusion" != "$last" ]; then
        echo "$workflow run $id: $state ${conclusion:-(no conclusion yet)} ${url}"
        last="$state $conclusion"
      fi
      if [ "$state" = completed ]; then
        [ "$conclusion" = success ] && return 0
        echo "dispatch_deploy: run $id finished $conclusion" >&2
        return 1
      fi
      sleep 5
      waited=$((waited + 5))
    done
    echo "dispatch_deploy: gave up after ${timeout}s with run $id in $state" >&2
    return 1
  fi
  while [ "$waited" -lt "$timeout" ]; do
    new=$(newest_run "$workflow")
    set -- $new
    if [ "$1" != "$id" ] || [ "$2" != "$state" ]; then
      id=$1; state=$2
      echo "$workflow run $id: $state ${3:-(no conclusion yet)} ${4:-}"
    fi
    if [ "$state" = completed ]; then
      [ "$3" = success ] && return 0
      echo "dispatch_deploy: run $id finished ${3}" >&2
      return 1
    fi
    sleep 5
    waited=$((waited + 5))
  done
  echo "dispatch_deploy: gave up after ${timeout}s with run $id in $state" >&2
  return 1
}

cmd_logs() {
  # The point of this verb is the *text* a job printed: the ops actions report their result there, and a deploy's failure
  # is a sentence in it. The API hands a job's log as a redirect to a zip, so it is fetched and unpacked -- a list of steps
  # says which step failed and never why.
  local workflow=${1:-deploy.yml} lines=${TAIL_LINES:-40} id jobs job html
  # **The run this shell dispatched first.** "The newest" is a different question, and on a morning of back-to-back
  # actions it answers with a later dispatch's log -- measured 2026-12-06: a window read's record run was followed by a
  # timers read, and the reader answered "no recorder header in that log". The id is saved by cmd_run.
  id=$(dispatched_id "$workflow")
  if [ -n "$id" ] && [ "$id" != 0 ]; then
    read -r _ _ html <<<"$(run_state "$id")"
  else
    read -r id _ _ html <<<"$(newest_run "$workflow")"
  fi
  echo "run $id: ${html:-}"
  # The harness gives every shell call a fresh `/tmp`, so the directory the download names has to exist before curl
  # writes into it: without this, `-o /tmp/tq/joblog.zip` fails silently and the reader reports an absent log for a
  # run that has one (measured 2026-12-01, the first failed ops dispatch after the body moved to a tracked script).
  mkdir -p /tmp/tq
  jobs=$(api GET "/repos/$SLUG/actions/runs/$id/jobs")
  printf '%s' "$jobs" | python3 "$ROOT/tools/ops/jobs.py" list
  # A failed job first; with none, the **last** job, because an ops action reports its result in a job that succeeds and
  # that result is the whole point of asking (measured 2026-11-27: `--ops stop` printed the position it left and the tool
  # showed only `completed success`).
  local targets
  targets=$(printf '%s' "$jobs" | python3 "$ROOT/tools/ops/jobs.py" failed)
  [ -z "$targets" ] && targets=$(printf '%s' "$jobs" | python3 "$ROOT/tools/ops/jobs.py" last)
  for job in $targets; do
    echo "--- log tail of job $job"
    curl -sSL -H "Authorization: token $(read_token)" -H 'Accept: application/vnd.github+json' \
      "$API/repos/$SLUG/actions/jobs/$job/logs" -o /tmp/tq/joblog.zip 2>/dev/null || true
    python3 "$ROOT/tools/ops/jobs.py" tail "$lines"
  done
}

cmd_check() {
  # A credential that is wrong must say *how* it is wrong: shape first (a fine-grained token is `github_pat_` + 22 + `_` +
  # 59 = 93 characters), then whether GitHub accepts it, then whether it can see this repository. Measured 2026-11-27: a
  # token pasted with one extra character answered 401 with no hint, and the shape is what identified it.
  local token
  token=$(read_token) || return 2
  local shape
  shape=$(printf '%s' "$token" | awk -F_ '{ out = ""; for (i = 1; i <= NF; i++) out = out length($i) "/"; print out }')
  echo "token: ${#token} bytes, prefix $(printf '%s' "$token" | cut -c1-11), segments $shape"
  case "$token" in
    github_pat_*)
      if [ "${#token}" -ne 93 ]; then
        echo "  a fine-grained token is 93 characters (github_pat_ + 22 + _ + 59); this one is ${#token} -- re-copy it" >&2
      fi ;;
    *) [ "${#token}" -eq 40 ] || echo "  a classic token is 40 characters; this one is ${#token}" >&2 ;;
  esac
  local user repo
  user=$(curl -sS -o /dev/null -w '%{http_code}' -H "Authorization: token $token" "$API/user")
  echo "  GET /user -> $user"
  repo=$(curl -sS -o /dev/null -w '%{http_code}' -H "Authorization: token $token" "$API/repos/$SLUG")
  echo "  GET /repos/$SLUG -> $repo"
  if [ "$user" != 200 ]; then
    echo "  the token is not accepted at all: re-copy it (a fine-grained token is shown once, and is 93 characters)" >&2
    return 1
  fi
  if [ "$repo" != 200 ]; then
    echo "  the token is valid but cannot see $SLUG: give it Repository access for that repository" >&2
    return 1
  fi
  echo "  ok -- Actions: Read and write is the last thing to confirm, and \`status\` proves it"
}

fetch_job_log() {  # fetch_job_log <run-id> -> /tmp/tq/joblog.txt, the whole log with no rendering prefix
  # The API hands a job's log as a redirect to a zip, so it is fetched and unpacked; `lines` prints it without the two
  # spaces `tail` adds, which is what a *parser* needs -- a record, not a rendering. Two verbs below read a record out of
  # it (the window series and the order record), so the fetch is one function rather than two copies.
  local id=$1 jobs job
  mkdir -p /tmp/tq
  jobs=$(api GET "/repos/$SLUG/actions/runs/$id/jobs")
  job=$(printf '%s' "$jobs" | python3 "$ROOT/tools/ops/jobs.py" last)
  if [ -z "$job" ]; then
    echo "dispatch_deploy: run $id has no job to read -- nothing was pulled, and no file was written" >&2
    return 1
  fi
  curl -sSL -H "Authorization: token $(read_token)" -H 'Accept: application/vnd.github+json' \
    "$API/repos/$SLUG/actions/jobs/$job/logs" -o /tmp/tq/joblog.zip || {
      echo "dispatch_deploy: could not fetch the log of job $job -- nothing was pulled" >&2
      return 1
    }
  python3 "$ROOT/tools/ops/jobs.py" lines > /tmp/tq/joblog.txt || return 1
}

cmd_window() {
  # One command from the host's window series to a file in this tree. The host is the only machine that can see the
  # ledger, and until this verb existed the numbers were copied out of a journal by hand -- which is how a window came to
  # be read from two lines pasted into a conversation while its own row carried neither. The file it saves is under
  # the out root, which is generated output and stays out of the commit, so the series travels with the tree without
  # becoming a tracked copy of the host's state.
  local seat="" save="" target=300 id
  if [ "${1:-}" = "--seat" ]; then
    seat=${2:-}
    if [ -z "$seat" ]; then echo "dispatch_deploy: window --seat needs a seat name" >&2; return 2; fi
    shift 2
  fi
  save=${1:-$TQ_OUT_DIR/runtime/window_ledger${seat:+-$seat}.csv}
  target=${2:-300}
  local args=(--ops ledger)
  [ -n "$seat" ] && args+=(--seat "$seat")
  cmd_run "${args[@]}" || return 1
  cmd_wait ops.yml || return 1
  id=$(dispatched_id ops.yml)
  html=""
  if [ -z "$id" ]; then read -r id _ _ html <<<"$(newest_run ops.yml)"; fi
  if [ -z "$html" ]; then read -r _ _ html <<<"$(run_state "$id")"; fi
  echo "run $id: ${html:-}"
  fetch_job_log "$id" || return 1
  # A templated host writes one series per seat and `--ops ledger` with no `--seat` prints each seat's last row rather
  # than one CSV table; `--from-log` would have to pick one header and key rows by window start, which merges seats
  # (NES and UP share a 00:01 start on some rows). Refuse and name the seats instead of saving a merged file.
  # The job log keeps the runner's timestamp prefix on each line (`2026-…Z ledger: no --seat; …`), so the marker is matched
  # anywhere in the line, not anchored: an anchored grep missed it and `window_ledger.py --from-log` then parsed the
  # mixed per-seat blocks and died on the legacy row's column shift (2026-12-19 05:33Z). The seats are named the same
  # way, stripped of the prefix.
  if [ -z "$seat" ] && grep -q 'ledger: no --seat; this host writes one series per seat' /tmp/tq/joblog.txt; then
    echo "dispatch_deploy: window: this host writes one series per seat; re-run with --seat <name>:" >&2
    echo "  $0 window --seat up      # saves out/runtime/window_ledger-up.csv" >&2
    grep -E -- '-- seat |legacy shared file|ledger: no --seat' /tmp/tq/joblog.txt \
      | sed -E 's/^[0-9]{4}-[0-9]{2}-[0-9]{2}T[0-9:.]+Z //' | head -12 >&2 || true
    return 1
  fi
  # `--from-log` refuses a log with no CSV in it rather than writing an empty file: a pull that reports success over
  # nothing is the failure this whole path exists to prevent.
  python3 "$ROOT/tools/ops/window_ledger.py" --from-log /tmp/tq/joblog.txt --save "$save" \
    --table --progress "$target"
}

cmd_health() {
  # **The verb to run first.** One dispatch answers every seat: the L4 floor row, the symbol the engine and relay
  # name, the order instrument code against the venue's spec, the units, the timers and the record. On 2026-12-06 the
  # same answer cost five dispatches and forty minutes, each of them a round trip through the Actions queue and a log
  # that had to be read by hand.
  cmd_run --ops seats || return 1
  cmd_wait ops.yml || return 1
  TAIL_LINES=${HEALTH_LINES:-160} cmd_logs ops.yml
}

cmd_triage() {
  # **The first read when an alert arrives.** One read-only dispatch answers: which mails were attempted (archive),
  # failures now, package-driven restarts and their upgraded packages, unit state, the needrestart exemption, and the
  # journal tails of the units that alerted. The report is also saved under the out root so the next conversation reads
  # a file rather than a transcript. `--since/--until` bound the window (default 24 h); `--lines` caps each tail.
  local since="" until="" lines=${TRIAGE_LINES:-25} id save args=()
  while [ $# -gt 0 ]; do
    case "$1" in
      --since) since=${2:-}; shift 2 ;;
      --until) until=${2:-}; shift 2 ;;
      --lines) lines=${2:-}; shift 2 ;;
      *) echo "dispatch_deploy: triage takes --since/--until/--lines, not $1" >&2; return 2 ;;
    esac
  done
  args=(--ops triage --lines "$lines")
  [ -n "$since" ] && args+=(--since "$since")
  [ -n "$until" ] && args+=(--until "$until")
  cmd_run "${args[@]}" || return 1
  cmd_wait ops.yml || return 1
  id=$(dispatched_id ops.yml)
  html=""
  if [ -z "$id" ]; then read -r id _ _ html <<<"$(newest_run ops.yml)"; fi
  if [ -z "$html" ]; then read -r _ _ html <<<"$(run_state "$id")"; fi
  echo "run $id: ${html:-}"
  fetch_job_log "$id" || return 1
  mkdir -p "$TQ_OUT_DIR/runtime"
  save="$TQ_OUT_DIR/runtime/triage-$(date -u +%Y%m%dT%H%MZ).txt"
  # The job log carries the runner's timestamp prefix and the surrounding step boilerplate; the triage reader prints
  # BEGIN/END markers, so the saved artifact is just its block with the prefixes stripped.
  python3 - "$save" <<'PY' || return 1
import re, sys
save = sys.argv[1]
begin, end = "=== ALERT TRIAGE BEGIN ===", "=== ALERT TRIAGE END ==="
prefix = re.compile(r"^\s*\d{4}-\d{2}-\d{2}T[0-9:.]+Z\s?")
out, inside = [], False
for raw in open("/tmp/tq/joblog.txt", encoding="utf-8", errors="replace").read().splitlines():
    line = prefix.sub("", raw)
    if begin in line:
        inside = True
    if inside:
        out.append(line)
    if end in line and inside:
        break
if not out:
    sys.exit("dispatch_deploy: no ALERT TRIAGE block in the job log -- the action did not run the reader")
open(save, "w", encoding="utf-8").write("\n".join(out) + "\n")
print(f"triage saved: {save}")
sys.stdout.write("\n".join(out) + "\n")
PY
}

cmd_record() {
  # One command from the host's order record to a file in this tree, and its reading in the same pass. The record is what
  # the post-only split and the per-fill edge are read from (Tier 2 #8), and until this verb existed the only way to see
  # its rows was to paste them out of a job log -- which is not a record a gate can re-derive. The file lands under
  # the out root (generated output, never committed) and the reader runs on it here, because a saved artifact nothing
  # reads is a wait rather than a measurement.
  local seat="" since="" until="" save="" id
  if [ "${1:-}" = "--seat" ]; then
    seat=${2:-}
    if [ -z "$seat" ]; then echo "dispatch_deploy: record --seat needs a seat name" >&2; return 2; fi
    shift 2
  fi
  since=${1:-} until=${2:-} save=${3:-}
  local args=(--ops record)
  [ -n "$seat" ] && args+=(--seat "$seat")
  [ -n "$since" ] && args+=(--since "$since")
  [ -n "$until" ] && args+=(--until "$until")
  cmd_run "${args[@]}" || return 1
  cmd_wait ops.yml || return 1
  id=$(dispatched_id ops.yml)
  html=""
  if [ -z "$id" ]; then read -r id _ _ html <<<"$(newest_run ops.yml)"; fi
  if [ -z "$html" ]; then read -r _ _ html <<<"$(run_state "$id")"; fi
  echo "run $id: ${html:-}"
  fetch_job_log "$id" || return 1
  if [ -z "$save" ]; then save="$TQ_OUT_DIR/runtime/record-${seat:+$seat-}$(date -u +%Y%m%dT%H%MZ).csv"; fi
  python3 "$ROOT/tools/live/record_dump.py" --from-log /tmp/tq/joblog.txt --save "$save" || return 1
  # The saved file is already the window -- the host bounded it with the same two instants -- so the reader is given the
  # file and never a second conversion of the bounds.
  python3 "$ROOT/tools/live/record_stats.py" --file "$save"
}

main() {
  local command=${1:-status}
  shift || true
  case "$command" in
    run) [ "${1:-}" = "--dry-run" ] && { DRY_RUN=1; shift; }; cmd_run "$@" ;;
    status) [ "${1:-}" = "--dry-run" ] && DRY_RUN=1; cmd_status ;;
    wait) cmd_wait "$@" ;;
    logs) cmd_logs "$@" ;;
    health) cmd_health ;;
    triage) cmd_triage "$@" ;;
    window) cmd_window "$@" ;;
    record) cmd_record "$@" ;;
    check) cmd_check ;;
    -h|--help|help) usage ;;
    *) echo "dispatch_deploy: unknown command $command (check|run|status|wait|logs|health|triage|window|record)" >&2; return 2 ;;
  esac
}

# The actions that only read: no file is installed, no unit is started, so they are allowed on a dirty tree (cmd_run)
# and their dispatch checks are the static half of predeploy (plus, for triage/verify, their own shipped self-test);
# measured 2026-12-30: read-only predeploy 13.4 s, full 145.6 s, ops action-scoped ~21-29 s.
READER_ACTIONS="${READER_ACTIONS:-status seats seats-check timers orders record report ledger tail-logs triage journal account diagnose verify restart-check}"

SLUG=${TOYQUANT_REPO:-$(repo_slug)}
if [ -z "$SLUG" ]; then
  echo "dispatch_deploy: no origin remote -- set TOYQUANT_REPO=owner/name" >&2
  exit 2
fi
main "$@"
