#!/usr/bin/env bash
# The workspace timers and services, as one installable command: the new-listing recorder (a systemd user unit), the
# daily UP capture (00:00-15:30 UTC, 15.5 hours), the daily D-1 official-depth fetch (01:00 UTC), the **project-wide
# disk-space guard** (silent reclaim + C: floor every 5 min; 2026-12-21, silent 2026-12-28) and, where the research lane
# is present, the Polymarket capture (a supervised always-on service). They run on the *workspace*, not the live host,
# and they were
# machine-local files under ~/.config/systemd/user until 2026-12-04 -- a new workspace would have had to re-derive them.
#
# Why 00:00 and not 12:30 (measured 2026-12-05). The day-level filter's signal is the 24 h mid RV ending at the 12:30
# UTC open. The official daily archive is published only at **00:17-00:31 UTC of the next day** (Last-Modified of
# 2026-12-01..04: 00:19, 00:17, 00:30, 00:31), so at the open the official record stops at the previous midnight and the
# current day's 00:00-12:30 mid series (12.5 h, the "< 1 day" gap) exists nowhere but our own recording. The record
# therefore starts at 00:00 UTC and runs through the 12:30-15:30 window: one file pair a day supplies both the signal's
# missing segment and the window experiment. The previous 12:30-15:30 span was the window only and could not be a
# signal source.
#
#   bash deploy/local/install_workspace_timers.sh             # write the units, reload, enable and start them
#   bash deploy/local/install_workspace_timers.sh --check     # print the units, change nothing
#   bash deploy/local/install_workspace_timers.sh --self-test # assert both capture timeouts outlive their --max-seconds
#
# The unit files are generated from this checkout's own paths, so the repository carries no machine path and two
# workspaces get the same shape. `%` is doubled in the timer's date format: systemd reads a lone `%` as its own
# specifier, and `%Y` would refuse the unit at load rather than at the window.
set -eu
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
PYTHON=${PYTHON:-$(command -v python3)}
UNIT_DIR=${XDG_CONFIG_HOME:-$HOME/.config}/systemd/user
DATA_ROOT=$("$PYTHON" -c 'import sys; sys.path.insert(0, "tools/lib"); import roots; print(roots.data_dir())' 2>/dev/null || true)
DATA_ROOT=${DATA_ROOT:-$ROOT/data}
OUT_ROOT=$("$PYTHON" -c 'import sys; sys.path.insert(0, "tools/lib"); import roots; print(roots.out_dir())' 2>/dev/null || true)
OUT_ROOT=${OUT_ROOT:-$ROOT/out}
PYTHON_DIR=$(dirname "$PYTHON")
CHECK=0
[ "${1:-}" = "--check" ] && CHECK=1

# **A capture oneshot's `TimeoutStartSec` must outlive its `--max-seconds`.** systemd kills a oneshot at
# TimeoutStartSec and records `Failed with result 'timeout'`: the DNA capture (66,600 s = 18.5 h, through the
# 15:00-18:00 window) was killed at 16:40 UTC daily because its unit carried UP's 60,000 s timeout (measured
# 2026-12-19: the 12-18 file ends 16:39:44Z, missing its last 1h50m). The two constants below are paired with their
# record lengths, and `--self-test` asserts each timeout is strictly larger than its max-seconds.
UP_MAX_SECONDS=55800        # 00:00-15:30 UTC (15.5 h)
UP_TIMEOUT_SECONDS=60000    # + 70 min connect/flush margin
DNA_MAX_SECONDS=66600       # 00:00-18:30 UTC (18.5 h, through the 15:00-18:00 window)
DNA_TIMEOUT_SECONDS=72000   # + 90 min connect/flush margin

newlisting=$UNIT_DIR/toyquant-newlisting.service
capture_service=$UNIT_DIR/toyquant-upcapture.service
capture_timer=$UNIT_DIR/toyquant-upcapture.timer
dnacapture_service=$UNIT_DIR/toyquant-dnacapture.service
dnacapture_timer=$UNIT_DIR/toyquant-dnacapture.timer
depthfetch_service=$UNIT_DIR/toyquant-depthfetch.service
depthfetch_timer=$UNIT_DIR/toyquant-depthfetch.timer
polymarket_service=$UNIT_DIR/toyquant-polymarket.service
space_guard_service=$UNIT_DIR/toyquant-space-guard.service
space_guard_timer=$UNIT_DIR/toyquant-space-guard.timer
# The Polymarket capture is a research-lane script and research/ is git-ignored: the unit is installed only where the
# script is present, so a fresh clone without the research lane skips it instead of failing the installer.
polymarket_script=$ROOT/research/polymarket_capture/capture.py

render_newlisting() {
  cat <<UNIT
[Unit]
Description=ToyQuant new-listing recorder (OKX listing-window capture)
After=network-online.target
Wants=network-online.target

[Service]
Type=simple
WorkingDirectory=$ROOT
ExecStart=$PYTHON $ROOT/tools/live/new_listing_recorder.py --min-free-gb 50
Restart=on-failure
RestartSec=30
# A stop or a reboot takes the capture relays with it: they are started in a new session but inside this cgroup.
KillMode=control-group

[Install]
WantedBy=default.target
UNIT
}

render_capture_service() {
  cat <<UNIT
[Unit]
Description=ToyQuant UP data capture (00:00-15:30 UTC; pre-window signal + window; record only)
After=network-online.target
Wants=network-online.target

[Service]
Type=oneshot
WorkingDirectory=$ROOT
ExecStart=/bin/bash -lc 'cd "$ROOT" && exec "$PYTHON" tools/live/venue_relay.py --instrument UP-USDT-SWAP --record "$DATA_ROOT/v2/crypto/livecapture/UP-USDT-SWAP_\$(date -u +%%Y%%m%%d)" --listen "" --contract-size 10 --tick-size 0.0001 --lot-size 1 --max-seconds $UP_MAX_SECONDS'
# The oneshot must outlive the record: $UP_MAX_SECONDS s of capture plus connect/flush time.
TimeoutStartSec=$UP_TIMEOUT_SECONDS
UNIT
}

render_capture_timer() {
  cat <<UNIT
[Unit]
Description=UP data capture at 00:00 UTC daily (pre-window signal + window)

[Timer]
OnCalendar=*-*-* 00:00:00 UTC
Persistent=false

[Install]
WantedBy=timers.target
UNIT
}

render_dnacapture_service() {
  cat <<UNIT
[Unit]
Description=ToyQuant DNA data capture (00:00-18:30 UTC; forward book and tapes)
After=network-online.target
Wants=network-online.target

[Service]
Type=oneshot
WorkingDirectory=$ROOT
ExecStart=/bin/bash -lc 'cd "$ROOT" && exec "$PYTHON" tools/live/venue_relay.py --instrument DNA-USDT-SWAP --record "$DATA_ROOT/v2/crypto/livecapture/DNA-USDT-SWAP_\$(date -u +%%Y%%m%%d)" --listen "" --contract-size 10 --tick-size 0.0001 --lot-size 1 --max-seconds $DNA_MAX_SECONDS'
# The oneshot must outlive the record: $DNA_MAX_SECONDS s of capture plus connect/flush time; UP's 60,000 s timeout
# killed this 66,600 s record at 16:40 UTC daily until 2026-12-19.
TimeoutStartSec=$DNA_TIMEOUT_SECONDS
UNIT
}

render_dnacapture_timer() {
  cat <<UNIT
[Unit]
Description=DNA data capture at 00:00 UTC daily

[Timer]
OnCalendar=*-*-* 00:00:00 UTC
Persistent=false

[Install]
WantedBy=timers.target
UNIT
}

# The D-1 official depth fetch (2026-12-05). The daily archive for day D is published at 00:17-00:31 UTC of D+1
# (measured Last-Modified 2026-12-01..04), so a 01:00 UTC run fetches "yesterday" with a 30-minute margin and a
# 10-minute randomized delay. `--skip-existing` makes a re-run free; the tool validates the member, the opening
# snapshot and the day stamp before the file is kept. The default output of the tool is the checkout-relative data/,
# which is not this workspace's data root, so the unit names the root explicitly.
render_depthfetch_service() {
  cat <<UNIT
[Unit]
Description=ToyQuant D-1 OKX depth fetch (UP-USDT-SWAP; the archive publishes 00:17-00:31 UTC of the next day)
After=network-online.target
Wants=network-online.target

[Service]
Type=oneshot
WorkingDirectory=$ROOT
ExecStart=/bin/bash -lc 'cd "$ROOT" && exec "$PYTHON" tools/fetch/fetch_okx_depth.py --symbol UP-USDT-SWAP --date "\$(date -u -d "yesterday" +%%F)" --skip-existing --min-free-gb 5 --output-dir "$DATA_ROOT/v2/crypto/UP-USDT-SWAP"'
UNIT
}

render_depthfetch_timer() {
  cat <<UNIT
[Unit]
Description=D-1 OKX depth fetch at 01:00 UTC daily (after the archive publishes at 00:17-00:31)

[Timer]
OnCalendar=*-*-* 01:00:00 UTC
RandomizedDelaySec=600
Persistent=true

[Install]
WantedBy=timers.target
UNIT
}

# The Polymarket capture (2026-12-05): a continuous read-only recorder for the 14-day event-contract window. It was
# started with `detach.sh` and a single background process is not supervision: a crash is silent and the window loses
# hours (measured 2026-12-05: the process died at 08:52 UTC and the gap was 5.5 h before a manual restart). A
# `Restart=always` unit restarts it within 10 s and leaves the crash in the journal.
render_polymarket_service() {
  cat <<UNIT
[Unit]
Description=ToyQuant Polymarket capture (continuous read-only; supervised, Restart=always)
After=network-online.target
Wants=network-online.target

[Service]
Type=simple
WorkingDirectory=$ROOT
ExecStart=$PYTHON $ROOT/research/polymarket_capture/capture.py --hours 0
Restart=always
RestartSec=10

[Install]
WantedBy=default.target
UNIT
}

# The project-wide disk guard (2026-12-21, silent 2026-12-28). The old unit was Polymarket-pilot-only: it reclaimed the
# pilot's archived cuts and logged C: free, while OKX research runs, orders/logs, worktrees and closed-line scan cuts
# grew the WSL VHDX 475 -> 536 GB in four hours and no alert reached the owner. The 2026-12-27/28 fill (C: 23 -> 1.9 GB,
# WSL crash) showed the 10-minute guard reclaimed 0 because it never removed a whole old closed window. This unit runs
# the whole-project guard every 5 minutes: silent reclaim (whole old closed windows oldest-first to a 100 GB target),
# C: floor, no mail/Desktop/balloon; the Polymarket reclaim is invoked inside it, so the pilot's reclaim still runs.
# `--apply` is explicit so a hand-run without it is a dry run; `--no-alert` keeps the automatic path silent (policy
# `alerts_enabled: false` is the backstop). `--test-alert` is the explicit manual delivery test.
# 2026-12-30 08:10:21Z: the 80 GB `reclaim_below` deleted `out/windows/aeon-2026-12-28` (733 MiB) while Round-2/3
# recent6 cuts were in use.  The guard policy now gives whole-window reclaim its own 50 GB floor, a 7-day age floor
# and puts the active research windows (aeon-*, up-*, nes-*, pi-*) in protect_windows + never_delete_windows; the
# ExecStart below also passes `--protect` for them so an older policy file in place still holds them in the normal tier.
render_space_guard_service() {
  cat <<UNIT
[Unit]
Description=ToyQuant project-wide disk guard (silent reclaim + C: floor; no alert channels; Polymarket reclaim kept)
After=network-online.target
Wants=network-online.target

[Service]
Type=oneshot
WorkingDirectory=$ROOT
Environment=HOME=$HOME
Environment=PATH=$PYTHON_DIR:/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin
ExecStart=$PYTHON $ROOT/tools/ops/space_guard.py reclaim --apply --no-alert --protect $OUT_ROOT/windows/aeon-* --protect $OUT_ROOT/windows/up-* --protect $OUT_ROOT/windows/nes-* --protect $OUT_ROOT/windows/pi-*
TimeoutStartSec=900
StandardOutput=append:$OUT_ROOT/runtime/space_guard.timer.log
StandardError=append:$OUT_ROOT/runtime/space_guard.timer.log
UNIT
}

render_space_guard_timer() {
  cat <<UNIT
[Unit]
Description=ToyQuant project-wide disk guard every 5 minutes (silent reclaim + C: floor; replaces the Polymarket-only timer)

[Timer]
OnCalendar=*:0/5
Persistent=true
RandomizedDelaySec=30
Unit=toyquant-space-guard.service

[Install]
WantedBy=timers.target
UNIT
}

self_test() {
  local failed=0 unit max tout label
  for pair in "UP:$UP_MAX_SECONDS:$UP_TIMEOUT_SECONDS:$(render_capture_service)" \
              "DNA:$DNA_MAX_SECONDS:$DNA_TIMEOUT_SECONDS:$(render_dnacapture_service)"; do
    label=${pair%%:*}; rest=${pair#*:}
    max=${rest%%:*}; rest=${rest#*:}; tout=${rest%%:*}; unit=${rest#*:}
    if [ "$tout" -le "$max" ]; then
      echo "self-test: $label TimeoutStartSec ($tout) does not outlive --max-seconds ($max)" >&2; failed=1
    fi
    # The rendered unit is what systemd reads: parse both numbers back out of it rather than trusting the constants.
    rendered_max=$(printf '%s\n' "$unit" | sed -n 's/.*--max-seconds \([0-9][0-9]*\).*/\1/p' | head -1)
    rendered_tout=$(printf '%s\n' "$unit" | sed -n 's/^TimeoutStartSec=\([0-9][0-9]*\).*/\1/p' | head -1)
    if [ "$rendered_max" != "$max" ] || [ "$rendered_tout" != "$tout" ] || [ "${rendered_tout:-0}" -le "${rendered_max:-0}" ]; then
      echo "self-test: the rendered $label unit reads --max-seconds ${rendered_max:-missing} / TimeoutStartSec ${rendered_tout:-missing}" >&2
      failed=1
    fi
  done
  [ "$failed" = 0 ] || return 1
  # The project-wide guard timer must exist in the rendered units and name a real tracked script; a timer pointing at
  # the old research-lane-only script is exactly the 2026-12-21 failure.
  local sg_timer sg_service
  sg_timer=$(render_space_guard_timer)
  sg_service=$(render_space_guard_service)
  printf '%s\n' "$sg_timer" | grep -q '^OnCalendar=\*:0/5$' || { echo "self-test: the space guard timer is not every 5 min" >&2; failed=1; }
  printf '%s\n' "$sg_timer" | grep -q '^Unit=toyquant-space-guard.service$' || { echo "self-test: the space guard timer names the wrong unit" >&2; failed=1; }
  printf '%s\n' "$sg_service" | grep -q 'tools/ops/space_guard.py reclaim --apply --no-alert' || { echo "self-test: the space guard service does not run the project-wide guard silently" >&2; failed=1; }
  for pat in 'aeon-*' 'up-*' 'nes-*' 'pi-*'; do
    printf '%s\n' "$sg_service" | grep -Fq -- "--protect $OUT_ROOT/windows/$pat" || { echo "self-test: the space guard service does not protect $OUT_ROOT/windows/$pat (2026-12-30 08:10Z window deletion)" >&2; failed=1; }
  done
  if printf '%s\n' "$sg_service" | grep -q -- '--alert'; then
    echo "self-test: the space guard service re-enables an alert channel (owner requirement 2026-12-28: silent)" >&2; failed=1
  fi
  [ -f "$ROOT/tools/ops/space_guard.py" ] || { echo "self-test: tools/ops/space_guard.py is absent" >&2; failed=1; }
  [ "$failed" = 0 ] || return 1
  echo "install_workspace_timers self-test OK (UP $UP_MAX_SECONDS s < $UP_TIMEOUT_SECONDS s; DNA $DNA_MAX_SECONDS s < $DNA_TIMEOUT_SECONDS s; silent project-wide space guard every 5 min, active research windows aeon-*/up-*/nes-*/pi-* protected in the rendered unit)"
  return 0
}

if [ "${1:-}" = "--self-test" ]; then self_test; exit $?; fi

if [ "$CHECK" = 1 ]; then
  echo "# $newlisting"; render_newlisting
  echo "# $capture_service"; render_capture_service
  echo "# $capture_timer"; render_capture_timer
  echo "# $dnacapture_service"; render_dnacapture_service
  echo "# $dnacapture_timer"; render_dnacapture_timer
  echo "# $depthfetch_service"; render_depthfetch_service
  echo "# $depthfetch_timer"; render_depthfetch_timer
  if [ -f "$polymarket_script" ]; then echo "# $polymarket_service"; render_polymarket_service
  else echo "# $polymarket_service: skipped (the research-lane capture script is absent)"; fi
  echo "# $space_guard_service"; render_space_guard_service
  echo "# $space_guard_timer"; render_space_guard_timer
  exit 0
fi

mkdir -p "$UNIT_DIR"
render_newlisting > "$newlisting"
render_capture_service > "$capture_service"
render_capture_timer > "$capture_timer"
render_dnacapture_service > "$dnacapture_service"
render_dnacapture_timer > "$dnacapture_timer"
render_depthfetch_service > "$depthfetch_service"
render_depthfetch_timer > "$depthfetch_timer"
if [ -f "$polymarket_script" ]; then render_polymarket_service > "$polymarket_service"; fi
render_space_guard_service > "$space_guard_service"
render_space_guard_timer > "$space_guard_timer"
systemctl --user daemon-reload
systemctl --user enable --now toyquant-newlisting.service
systemctl --user enable --now toyquant-upcapture.timer
systemctl --user enable --now toyquant-dnacapture.timer
systemctl --user enable --now toyquant-depthfetch.timer
if [ -f "$polymarket_script" ]; then systemctl --user enable --now toyquant-polymarket.service; fi
systemctl --user enable --now toyquant-space-guard.timer
# `enable --now` on a timer that is already active keeps its old in-memory schedule: measured 2026-12-05, a rewritten
# 00:00 UTC timer read `NEXT -` until it was restarted. A restart of the *timer* does not touch the capture already
# running, which is what makes re-running this installer safe during the window.
systemctl --user restart toyquant-upcapture.timer
# The DNA capture timer is restarted for the same reason; the running capture is untouched (a timer restart does not
# stop the service it triggered).
systemctl --user restart toyquant-dnacapture.timer
# The same keep-the-old-schedule rule applies to the fetch timer and the project-wide space guard (the old unit in
# ~/.config/systemd/user was the Polymarket-only timer until 2026-12-21; restarting the timer does not run the service).
systemctl --user restart toyquant-depthfetch.timer
systemctl --user restart toyquant-space-guard.timer
echo "install_workspace_timers: wrote $newlisting, $capture_service, $capture_timer, $dnacapture_service, $dnacapture_timer, $depthfetch_service, $depthfetch_timer, $space_guard_service, $space_guard_timer; enabled"
if [ -f "$polymarket_script" ]; then
  echo "install_workspace_timers: wrote $polymarket_service (research lane present); enabled"
  systemctl --user --no-pager status toyquant-newlisting.service toyquant-upcapture.timer toyquant-depthfetch.timer toyquant-polymarket.service toyquant-space-guard.timer 2>&1 | grep -E "^●|Active:|NEXT" || true
else
  echo "install_workspace_timers: Polymarket service skipped (the research-lane capture script is absent)"
  systemctl --user --no-pager status toyquant-newlisting.service toyquant-upcapture.timer toyquant-depthfetch.timer 2>&1 | grep -E "^●|Active:|NEXT" || true
fi
