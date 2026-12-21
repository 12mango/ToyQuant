#!/usr/bin/env bash
#
# A serial queue for the heavy measurements: registered, resumable, and read as files rather than remembered.
#
# The four failures this exists for are all measured in this tree. A terminal whose shell integration loses a command's
# end takes the command with it, and every command typed afterwards is dropped (three times on 2026-11-23); a reboot wipes
# `/tmp/tq` and every detached run's log (2026-11-28, five jobs at once); the 7.7 GB tmpfs filled by a fourteen-symbol
# sweep and the last two symbols died with **exit 120 and an empty log**, which is the tell for a full `/tmp` rather than a
# traceback (2026-11-26); and "three fetches and two sweeps running, each with a log, none of them with a named consumer"
# is the state `.clinerules` was written from. So a job is a file with four cells -- the command, the artifact it writes,
# the tool that reads that artifact, and the bar that closes it -- the queue runs one at a time, and the state lives in the
# tree (`$TQ_OUT_DIR/jobs`, default `out/jobs/`), which survives a reboot, rather than in `/tmp`, which does not.
#
#   tools/ops/jobq.sh add nes28 --artifact /tmp/tq/nes28/f1_control.csv \
#       --consumer "python3 tools/study/sweep_summary.py --read /tmp/tq/nes28/f1_control.csv" \
#       --bar "median fills >= 25, closed median positive, <= 15% dead windows" \
#       -- bash tools/sweep/up_ten_contract_cell.sh --arm f1_control --symbol NES-USDT-SWAP --days ... \
#            --latency-us 10000 --out /tmp/tq/nes28
#       # `--post-hook "rclone copy <artifact> gdrive:ToyQuant/raw"` runs detached after a successful job -- the
#       # Google Drive lane's "download then upload", which never blocks the next job.
#   tools/ops/jobq.sh run        # start the runner detached (refused if one is alive)
#   tools/ops/jobq.sh status     # the registry: state, elapsed, exit, artifact, bar
#   tools/ops/jobq.sh tail <name> [lines]
#   tools/ops/jobq.sh stop       # finish the current job, then stop
#
# **The default C: floor guard.** Before a queued job starts, the runner calls `tools/ops/run_guarded.sh --heavy` as a
# preflight when that wrapper exists (the project-wide disk guard: it reclaims when C: is below the trigger and refuses
# below 30 GB, EMERGENCY below 15 GB). A refusal marks the job `blocked` and prints the guard's sentence in the runner
# log instead of running into a full disk. `TQ_GUARD_FORCE=1 tools/ops/jobq.sh run` (or `run_guarded.sh --heavy --force
# -- <command>` for a direct run) is the documented loud escape; `TQ_GUARD_NO_RECLAIM=1` checks without reclaiming. The
# wrapper logs every check to `$TQ_OUT_DIR/runtime/space_guard_wrapper.log`.
#
# **The constraints are this machine's, measured 2026-11-29**: 8 cores, 15 GB of memory, and 6.0 GB free on `/tmp`'s
# 7.7 GB tmpfs -- so the binding resource is the tmpfs, not the CPU, and one symbol's seven-day cut set is ~1.5 GB by the
# gate's own note. Hence: **one job at a time** (a serial queue is the only shape that keeps two sweeps out of one cuts
# directory, and `okx_maker_baseline.py` already refuses a second writer by name), **nice 10** so a foreground `fast` is
# not starved, and a **disk guard** that refuses a job needing more free space than the data filesystem has and marks it
# `blocked` instead of filling the slice. A foreground gate may run beside the queue; if tier0 goes red with only
# `venue_order_session_test` (#23) named while a job is running, that is the load-sensitive flake the handoff records --
# re-run tier0 alone, do not debug it.
set -u

ROOT=$(cd "$(dirname "$0")/../.." && pwd)
# The queue's state is generated output, so it asks Cut 4's resolver for the out root instead of spelling `out/`:
# `TQ_OUT_DIR` moves the queue with the artifacts it points at, and `JOBQ_ROOT` still overrides one test's scratch.
. "$ROOT/tools/lib/roots.sh"
STATE=${JOBQ_ROOT:-$TQ_OUT_DIR/jobs}
NICE_LEVEL=${JOBQ_NICE:-10}
# The guard measures the filesystem the data actually lands on, not `/tmp`'s tmpfs. Measured 2026-12-02: the depth
# downloads write to `$TQ_DATA_DIR/v2/crypto`, and the old `/tmp` default blocked a 25 GB job while the data disk held
# 866 GB free. `JOBQ_DISK` still overrides for a job that stages on another mount.
DISK_PATH=${JOBQ_DISK:-$TQ_DATA_DIR}
# The build tree is the compiler's output, not the evidence root, so it does **not** follow `TQ_OUT_DIR`: the digest a
# job records has to name the binary `bash .run.sh build` wrote, or `status` would compare two different files.
BINARY=$ROOT/out/build/linux-debug/toy_quant

usage() { sed -n '2,42p' "$0"; }

sanitize() { printf '%s' "$1" | tr -c 'a-zA-Z0-9_.-' '_'; }

free_gb() {
  # `df` in kilobytes and integer arithmetic: no `du`, no `bc`, nothing that a full disk can fail to start.
  local avail
  avail=$(df -Pk "$DISK_PATH" 2>/dev/null | awk 'NR==2 {print $4}')
  [ -n "$avail" ] || { echo 0; return; }
  echo $((avail / 1024 / 1024))
}

header_of() { sed -n 's/^# jobq //p' "$1"; }
field_of() { header_of "$1" | sed -n "s/^$2=//p" | head -1; }

cmd_add() {
  local name="" artifact="" consumer="" bar="" needs="1.5" verdict="" hook=""
  [ $# -ge 1 ] || { echo "jobq: add needs a name" >&2; return 2; }
  name=$(sanitize "$1"); shift
  while [ $# -gt 0 ]; do
    case "$1" in
      --artifact) artifact=${2:-}; shift 2 ;;
      --consumer) consumer=${2:-}; shift 2 ;;
      --verdict) verdict=${2:-}; shift 2 ;;
      --post-hook) hook=${2:-}; shift 2 ;;
      --bar) bar=${2:-}; shift 2 ;;
      --needs-gb) needs=${2:-}; shift 2 ;;
      --) shift; break ;;
      *) echo "jobq: add does not know '$1'" >&2; return 2 ;;
    esac
  done
  if [ $# -eq 0 ]; then
    echo "jobq: add needs a command after '--', and a job without one is a row with no work in it" >&2
    return 2
  fi
  case "$needs" in *[!0-9.]*|'') echo "jobq: --needs-gb takes a number" >&2; return 2 ;; esac
  # **A job may enqueue, never start.** `jobq add` from inside a job is the chain mechanism, and the runner picks the new
  # file up after the current one finishes; a second runner or a second detached process is the one state this queue
  # exists to prevent -- it would escape the registry, the disk guard and the `nice` level in a single line. Measured
  # 2026-11-28: the question "does a nested background experiment stay manageable" is answered by refusing it, not by
  # describing it.
  case " $* " in
    *jobq.sh\ run*|*jobq\ run*|*detach.sh*|*detach.sh\ *)
      echo "jobq: a job may enqueue (jobq add) but must not start a runner or a second detached process" >&2
      return 2 ;;
  esac
  mkdir -p "$STATE"/pending "$STATE"/running "$STATE"/done
  # A name is a key: a second job with it would make the registry ambiguous the way two rows for one window make a ledger
  # double-count. Any state counts, because a finished job's log is still the answer to "what did that one do".
  if [ -n "$(find "$STATE" -name "[0-9]*-$name.job" -print -quit 2>/dev/null)" ]; then
    echo "jobq: '$name' is already registered (pending, running or done) -- pick another name" >&2
    return 1
  fi
  local seq file part
  seq=$(find "$STATE" -name '*.job' 2>/dev/null | wc -l)
  file=$(printf '%s/pending/%04d-%s.job' "$STATE" "$((seq + 1))" "$name")
  {
    printf '# jobq name=%s\n' "$name"
    printf '# jobq artifact=%s\n' "$artifact"
    printf '# jobq consumer=%s\n' "$consumer"
    printf '# jobq bar=%s\n' "$bar"
    printf '# jobq needs_gb=%s\n' "$needs"
    printf '# jobq verdict=%s\n' "$verdict"
    printf '# jobq post_hook=%s\n' "$hook"
    printf '# jobq added=%s\n' "$(date -u +%Y-%m-%dT%H:%MZ)"
    # **Which binary and which commit produced the artifact.** Two jobs that ran on different builds write CSVs that look
    # alike; without this cell the difference is a memory. `status` compares the recorded digest with the current build and
    # says `binary=changed` when they part, which is the cheap half of the snapshot copy the two-phase workflow wants.
    printf '# jobq binary=%s\n' "$(sha256sum "$BINARY" 2>/dev/null | cut -d' ' -f1)"
    printf '# jobq commit=%s\n' "$(git -C "$ROOT" rev-parse --short HEAD 2>/dev/null)"
    printf 'cd %q || exit 1\n' "$ROOT"
    printf 'exec'
    for part in "$@"; do printf ' %q' "$part"; done
    printf '\n'
  } > "$file"
  echo "$file"
}

cmd_run() {
  local foreground=0
  [ "${1:-}" = "--foreground" ] && foreground=1
  mkdir -p "$STATE"/pending "$STATE"/running "$STATE"/done
  if [ "$foreground" = 0 ] && [ -f "$STATE/runner.pid" ] &&
     kill -0 "$(cat "$STATE/runner.pid" 2>/dev/null)" 2>/dev/null; then
    echo "jobq: the runner is already alive (pid $(cat "$STATE/runner.pid")) -- one queue per tree" >&2
    return 1
  fi
  if [ "$foreground" = 0 ]; then
    rm -f "$STATE/runner.exit" "$STATE/stop"
    setsid bash "$0" run --foreground > "$STATE/runner.log" 2>&1 < /dev/null &
    echo "$STATE/runner.log"
    return 0
  fi
  echo $$ > "$STATE/runner.pid"
  rm -f "$STATE/stop"
  # A job left in `running/` is a job whose runner died with the machine. Requeue it rather than let the status table say
  # "running" for ever: the jobs are deterministic and resumable (the cut cache, `--skip-existing`), so the price of a
  # restart is the replay and not the data -- measured 2026-11-28, when a reboot took `/tmp/tq` and five logs with it.
  local orphan
  for orphan in "$STATE"/running/*.job; do
    [ -e "$orphan" ] || continue
    if mv "$orphan" "$STATE/pending/$(basename "$orphan")" 2>/dev/null; then
      echo "jobq: requeued $(basename "$orphan" .job) -- its runner was gone"
    fi
  done
  local job name needs exit_code
  while true; do
    if [ -f "$STATE/stop" ]; then
      echo "jobq: stop requested after the current job"
      break
    fi
    job=$(ls "$STATE"/pending/*.job 2>/dev/null | sort | head -1)
    [ -n "$job" ] || break
    name=$(field_of "$job" name)
    if [ -z "$name" ]; then
      echo "jobq: $(basename "$job") has no name header -- moved aside rather than run unnamed" >&2
      mv "$job" "$STATE/malformed.job" 2>/dev/null || rm -f "$job"
      continue
    fi
    needs=$(field_of "$job" needs_gb); needs=${needs:-1.5}
    # The guard is the one thing that must happen before the work: a job that fills /tmp dies with exit 120 and an empty
    # log, which reads as a traceback nobody can find.
    if ! awk -v free="$(free_gb)" -v need="$needs" 'BEGIN { exit !(free + 0 >= need + 0) }'; then
      # Marked and skipped, not a stop: a `--needs-gb` set too high for one job must not starve the nine behind it, and a
      # genuinely full mount is refused once per job at the cost of one `df` each. The `.blocked` suffix keeps the job out
      # of the `pending/*.job` glob, so the loop cannot spin on it.
      echo "jobq: blocked -- $name needs ${needs} GB and $(free_gb) GB is free on $DISK_PATH"
      mv "$job" "$STATE/pending/$(basename "$job" .job).blocked" 2>/dev/null || true
      continue
    fi
    # The project-wide C: floor (the guard the wrapper installs): `run_guarded.sh --heavy` reclaims when C: is under
    # the trigger and refuses below 30 GB (EMERGENCY below 15 GB). Run it as a preflight before the job starts; a
    # refusal (rc 75) marks the job blocked with the guard's own sentence instead of running into a full disk, the same
    # shape as the `--needs-gb` refusal above. Only when the wrapper exists, so a tree without the guard still queues.
    # Escape: `TQ_GUARD_FORCE=1` (proceeds loudly, the wrapper's own documented force), or call run_guarded directly
    # with --force. The wrapper logs each check to `$TQ_OUT_DIR/runtime/space_guard_wrapper.log`.
    if [ -f "$ROOT/tools/ops/run_guarded.sh" ]; then
      local guard_out guard_rc=0
      guard_out=$(bash "$ROOT/tools/ops/run_guarded.sh" --heavy -- true 2>&1) || guard_rc=$?
      if [ "$guard_rc" -ne 0 ]; then
        echo "jobq: blocked -- $name: space guard refused (rc=$guard_rc); clear C: space or set TQ_GUARD_FORCE=1 to override: $(printf '%s' "$guard_out" | tail -n 2 | tr '\n' ' ')"
        mv "$job" "$STATE/pending/$(basename "$job" .job).blocked" 2>/dev/null || true
        continue
      fi
    fi
    mv "$job" "$STATE/running/$(basename "$job")"
    job="$STATE/running/$(basename "$job")"
    date -u +%Y-%m-%dT%H:%MZ > "$STATE/$name.started"
    echo "jobq: $name start $(date -u +%H:%M:%SZ) needs=${needs}GB free=$(free_gb)GB"
    nice -n "$NICE_LEVEL" bash "$job" > "$STATE/$name.log" 2>&1
    exit_code=$?
    echo "$exit_code" > "$STATE/$name.exit"
    date -u +%Y-%m-%dT%H:%MZ > "$STATE/$name.finished"
    # **The consumer runs here, once, and its answer is one line** -- a job whose artifact nothing reads is a wait, not an
    # experiment, and reading twenty-one day blocks by eye is the cost this removes. The whole output is kept beside the
    # line so a verdict that is a table can still be read; a job that failed gets a verdict that says so instead of a
    # consumer reading a file that is not there.
    local verdict_cmd verdict_exit
    verdict_cmd=$(field_of "$job" verdict)
    if [ -n "$verdict_cmd" ] && [ "$exit_code" = "0" ]; then
      verdict_exit=0
      nice -n "$NICE_LEVEL" timeout 300 bash -c "$verdict_cmd" > "$STATE/$name.verdict.out" 2>&1 || verdict_exit=$?
      if [ "$verdict_exit" = "0" ]; then
        tail -n 1 "$STATE/$name.verdict.out" > "$STATE/$name.verdict"
      else
        echo "verdict FAILED (exit $verdict_exit, see $name.verdict.out)" > "$STATE/$name.verdict"
      fi
      echo "jobq: $name verdict: $(cat "$STATE/$name.verdict")"
    elif [ -n "$verdict_cmd" ]; then
      echo "verdict skipped (the job exited $exit_code)" > "$STATE/$name.verdict"
    fi
    # The post-hook is the queue's cloud tail: run after a successful job, **detached**, so a multi-gigabyte upload does
    # not block the next job. The log is `$name.hook.log`, and a failed job skips the hook -- an artifact that never
    # landed is never pushed. Read before the job moves to `done/`, whose old path `field_of` would no longer see.
    local hook
    hook=$(field_of "$job" post_hook)
    mv "$job" "$STATE/done/$(basename "$job")" 2>/dev/null || true
    echo "jobq: $name done exit=$exit_code $(date -u +%H:%M:%SZ)"
    if [ -n "$hook" ] && [ "$exit_code" = "0" ]; then
      nohup bash -c "$hook" > "$STATE/$name.hook.log" 2>&1 &
      echo "jobq: $name post-hook launched (pid $!)"
    elif [ -n "$hook" ]; then
      echo "jobq: $name post-hook skipped (the job exited $exit_code)"
    fi
    # A failed job does not stop the queue -- one bad day in a sweep must not hide the nine behind it -- but it is loud in
    # the log and in the status row, which is where a reader looks.
  done
  rm -f "$STATE/runner.pid"
  echo "jobq: queue empty"
}

cmd_status() {
  mkdir -p "$STATE"/pending "$STATE"/running "$STATE"/done
  printf '%-10s %-9s %-11s %-6s %-9s %s\n' name state started exit artifact bar
  local job base name state started artifact bar size exit_text
  {
    ls "$STATE"/pending/*.job "$STATE"/running/*.job "$STATE"/done/*.job 2>/dev/null
    ls "$STATE"/pending/*.blocked 2>/dev/null
  } | sort | while read -r job; do
    [ -n "$job" ] || continue
    base=$(basename "$job"); base=${base%.job}; base=${base%.blocked}
    name=${base#*-}
    exit_text=$(cat "$STATE/$name.exit" 2>/dev/null || echo -)
    if [ "$exit_text" != "-" ]; then
      state="done($exit_text)"
    elif [ -e "$STATE/$name.started" ]; then
      state="running"
    elif [ "${job%.blocked}" != "$job" ]; then
      state="blocked"
    else
      state="pending"
    fi
    started=$(cat "$STATE/$name.started" 2>/dev/null || echo "-")
    artifact=$(field_of "$job" artifact)
    bar=$(field_of "$job" bar)
    if [ -n "$artifact" ] && [ -e "$artifact" ]; then
      size=$(du -h "$artifact" 2>/dev/null | cut -f1)
      artifact="ok ${size}"
    else
      artifact="absent"
    fi
    printf '%-10s %-9s %-11s %-6s %-9s %s\n' "$name" "$state" "${started#*T}" "$exit_text" "$artifact" "$bar"
  done
  # **What the table cannot say, and each line of it is a failure this session paid for.** A job that exits 0 without its
  # artifact is the "present but empty" shape -- on 2026-11-29 twenty-two of twenty-six re-records had their artifact path
  # guessed (`f1_control.csv`) while the cell writes `<arm>.csv`, so every row read `absent` and the runs were fine. A job
  # whose recorded binary differs from the one built now produced a number from another tree. And the verdict is the
  # consumer's own answer: one line a job, printed last so a reader stops here.
  local job name artifact exit_text recorded current
  current=$(sha256sum "$BINARY" 2>/dev/null | cut -d' ' -f1)
  for job in "$STATE"/done/*.job; do
    [ -e "$job" ] || continue
    name=$(field_of "$job" name)
    artifact=$(field_of "$job" artifact)
    exit_text=$(cat "$STATE/$name.exit" 2>/dev/null || echo -)
    if [ "$exit_text" = "0" ] && [ -n "$artifact" ] && [ ! -e "$artifact" ]; then
      echo "jobq: WARNING $name exited 0 and its artifact is absent: $artifact" >&2
    fi
    recorded=$(field_of "$job" binary)
    if [ -n "$recorded" ] && [ -n "$current" ] && [ "$recorded" != "$current" ]; then
      echo "jobq: $name ran on another binary (${recorded%$'\n'} vs ${current}), so its row is from an older tree"
    fi
  done
  for job in "$STATE"/done/*.job; do
    [ -e "$job" ] || continue
    name=$(field_of "$job" name)
    [ -f "$STATE/$name.verdict" ] && echo "verdict $name: $(cat "$STATE/$name.verdict")"
  done
  # A table that printed is a successful read, whatever the last row happened to be. Without this the status of the
  # final `[ -f ... ]` was the command's status, so `status` exited 1 on every queue whose last done job carried no
  # verdict -- a wrapper's exit code read as a failure, which is the "wrapper's exit status is part of the
  # measurement" rule failing in the one tool that prints the measurements' state.
  return 0
}

cmd_tail() {
  local name
  name=$(sanitize "${1:-}")
  [ -n "$name" ] || { echo "jobq: tail needs a name" >&2; return 2; }
  [ -f "$STATE/$name.log" ] || { echo "jobq: no log for '$name' in $STATE" >&2; return 1; }
  tail -n "${2:-20}" "$STATE/$name.log"
}

cmd_stop() {
  mkdir -p "$STATE"
  touch "$STATE/stop"
  echo "jobq: the runner will finish the job it is on and stop; 'rm $STATE/stop' cancels that"
}

cmd_self_test() {
  local scratch status needle
  scratch=$(mktemp -d)
  JOBQ_ROOT=$scratch JOBQ_NICE=0 bash "$0" add one --artifact "$scratch/a.txt" --verdict 'echo the-consumer-answered' \
    --bar "a trivial artefact" -- sh -c "echo hi > $scratch/a.txt" > /dev/null
  JOBQ_ROOT=$scratch JOBQ_NICE=0 bash "$0" add two --bar "fails loudly" -- sh -c 'exit 7' > /dev/null
  JOBQ_ROOT=$scratch JOBQ_NICE=0 bash "$0" add three --needs-gb 99999 --bar "blocked by the disk guard" -- true > /dev/null
  JOBQ_ROOT=$scratch JOBQ_NICE=0 bash "$0" add four --artifact "$scratch/never-written.txt" \
    --bar "exits 0 without its artefact" -- true > /dev/null
  JOBQ_ROOT=$scratch JOBQ_NICE=0 bash "$0" add five --bar "its post-hook touches a file" \
    --post-hook "touch $scratch/hooked.txt" -- true > /dev/null
  if JOBQ_ROOT=$scratch JOBQ_NICE=0 bash "$0" add one -- true > /dev/null 2>&1; then
    echo "jobq self-test: a duplicate name was accepted" >&2
    rm -rf "$scratch"
    return 1
  fi
  # Force C: free high for the normal path so the test does not depend on the host's free space; the default guard
  # still runs (it exists in the tree) and passes.
  SPACE_GUARD_C_FREE_OVERRIDE_GB=500 JOBQ_ROOT=$scratch JOBQ_NICE=0 bash "$0" run --foreground > "$scratch/selftest.log" 2>&1
  # The post-hook runs detached, so it is polled rather than assumed done with the queue.
  for _ in $(seq 1 100); do
    [ -f "$scratch/hooked.txt" ] && break
    sleep 0.05
  done
  [ -f "$scratch/hooked.txt" ] || { echo "jobq self-test: the post-hook did not run" >&2; rm -rf "$scratch"; return 1; }
  status=$(JOBQ_ROOT=$scratch bash "$0" status 2>&1)
  for needle in "done(0)" "done(7)" "blocked" "ok " "verdict one: the-consumer-answered" "WARNING four"; do
    printf '%s' "$status" | grep -q -- "$needle" || {
      echo "jobq self-test: '$needle' is not in the table:" >&2
      printf '%s\n' "$status" >&2
      rm -rf "$scratch"
      return 1
    }
  done
  # The table's own exit status: the last done job here (`two`) carries no verdict, which is exactly the row that made
  # `status` exit 1 after printing, so this assertion is the defect's reproduction and its fix in one line.
  JOBQ_ROOT=$scratch bash "$0" status > /dev/null 2>&1 || {
    echo "jobq self-test: status exited nonzero after printing a table" >&2
    rm -rf "$scratch"
    return 1
  }
  # The artefact cell is the row's second cell and has to say something the state cannot: a job that exits 0 without
  # writing its file is the "artifact present but empty" failure read from the other side.
  printf '%s' "$status" | grep -q 'three *blocked' || {
    echo "jobq self-test: the blocked row is not rendered:" >&2
    printf '%s\n' "$status" >&2
    rm -rf "$scratch"
    return 1
  }
  # The default C: floor guard path: with C: forced to 5 GB (EMERGENCY), the wrapper refuses (rc 75/guard rc 30) and
  # jobq marks the job blocked without running it; TQ_GUARD_FORCE=1 is the documented escape and lets a second job
  # run loudly. Both go through the real run_guarded.sh + space_guard.py override, so the wiring is tested end to end.
  local gscratch gstatus
  gscratch=$(mktemp -d)
  JOBQ_ROOT=$gscratch JOBQ_NICE=0 bash "$0" add guardblock --bar "blocked by the space guard" \
    -- sh -c "echo ran > $gscratch/blocked.ran" > /dev/null
  TQ_GUARD_NO_RECLAIM=1 SPACE_GUARD_C_FREE_OVERRIDE_GB=5 JOBQ_ROOT=$gscratch JOBQ_NICE=0 bash "$0" run --foreground > "$gscratch/guard.log" 2>&1
  grep -q 'space guard refused' "$gscratch/guard.log" || {
    echo "jobq self-test: the space-guard refusal was not reported:" >&2
    cat "$gscratch/guard.log" >&2
    rm -rf "$scratch" "$gscratch"
    return 1
  }
  [ ! -e "$gscratch/blocked.ran" ] || {
    echo "jobq self-test: a job refused by the space guard still ran" >&2
    rm -rf "$scratch" "$gscratch"
    return 1
  }
  gstatus=$(JOBQ_ROOT=$gscratch bash "$0" status 2>&1)
  printf '%s' "$gstatus" | grep -q 'guardblock *blocked' || {
    echo "jobq self-test: a space-guard-refused job is not marked blocked:" >&2
    printf '%s\n' "$gstatus" >&2
    rm -rf "$scratch" "$gscratch"
    return 1
  }
  JOBQ_ROOT=$gscratch JOBQ_NICE=0 bash "$0" add guardforce --bar "forced past the space guard" \
    -- sh -c "echo ran > $gscratch/forced.ran" > /dev/null
  TQ_GUARD_FORCE=1 TQ_GUARD_NO_RECLAIM=1 SPACE_GUARD_C_FREE_OVERRIDE_GB=5 JOBQ_ROOT=$gscratch JOBQ_NICE=0 bash "$0" run --foreground > "$gscratch/force.log" 2>&1
  [ -f "$gscratch/forced.ran" ] || {
    echo "jobq self-test: TQ_GUARD_FORCE=1 did not let the job run:" >&2
    cat "$gscratch/force.log" >&2
    rm -rf "$scratch" "$gscratch"
    return 1
  }
  gstatus=$(JOBQ_ROOT=$gscratch bash "$0" status 2>&1)
  printf '%s' "$gstatus" | grep -q 'guardforce *done(0)' || {
    echo "jobq self-test: the forced job did not finish done(0):" >&2
    printf '%s\n' "$gstatus" >&2
    rm -rf "$scratch" "$gscratch"
    return 1
  }
  rm -rf "$scratch" "$gscratch"
  echo "jobq self-test OK (duplicate refused, exits 0 and 7 recorded, the disk guard blocking, the space-guard refusal and TQ_GUARD_FORCE escape, the post-hook run, the table rendered)"
  return 0
}

main() {
  local command=${1:-status}
  shift || true
  case "$command" in
    add) cmd_add "$@" ;;
    run) cmd_run "$@" ;;
    status) cmd_status ;;
    tail) cmd_tail "$@" ;;
    stop) cmd_stop ;;
    self-test) cmd_self_test ;;
    -h|--help|help) usage ;;
    *) echo "jobq: unknown command $command (add|run|status|tail|stop|self-test)" >&2; return 2 ;;
  esac
}

main "$@"

