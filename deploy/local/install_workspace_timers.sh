#!/usr/bin/env bash
# The workspace timers and services, as one installable command: the new-listing recorder (a systemd user unit), the
# daily UP capture (00:00-15:30 UTC, 15.5 hours), the daily D-1 official-depth fetch (01:00 UTC) and, where the research
# lane is present, the Polymarket capture (a supervised always-on service). They run on the *workspace*, not the live
# host, and they were machine-local files under ~/.config/systemd/user until 2026-12-04 -- a new workspace would have
# had to re-derive them.
#
# Why 00:00 and not 12:30 (measured 2026-12-05). The day-level filter's signal is the 24 h mid RV ending at the 12:30
# UTC open. The official daily archive is published only at **00:17-00:31 UTC of the next day** (Last-Modified of
# 2026-12-01..04: 00:19, 00:17, 00:30, 00:31), so at the open the official record stops at the previous midnight and the
# current day's 00:00-12:30 mid series (12.5 h, the "< 1 day" gap) exists nowhere but our own recording. The record
# therefore starts at 00:00 UTC and runs through the 12:30-15:30 window: one file pair a day supplies both the signal's
# missing segment and the window experiment. The previous 12:30-15:30 span was the window only and could not be a
# signal source.
#
#   bash deploy/local/install_workspace_timers.sh           # write the units, reload, enable and start them
#   bash deploy/local/install_workspace_timers.sh --check   # print the units, change nothing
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
CHECK=0
[ "${1:-}" = "--check" ] && CHECK=1

newlisting=$UNIT_DIR/toyquant-newlisting.service
capture_service=$UNIT_DIR/toyquant-upcapture.service
capture_timer=$UNIT_DIR/toyquant-upcapture.timer
depthfetch_service=$UNIT_DIR/toyquant-depthfetch.service
depthfetch_timer=$UNIT_DIR/toyquant-depthfetch.timer
polymarket_service=$UNIT_DIR/toyquant-polymarket.service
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
ExecStart=/bin/bash -lc 'cd "$ROOT" && exec "$PYTHON" tools/live/venue_relay.py --instrument UP-USDT-SWAP --record "$DATA_ROOT/v2/crypto/livecapture/UP-USDT-SWAP_\$(date -u +%%Y%%m%%d)" --listen "" --contract-size 10 --tick-size 0.0001 --lot-size 1 --max-seconds 55800'
# The oneshot must outlive the record: 55800 s of capture plus connect/flush time.
TimeoutStartSec=60000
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

if [ "$CHECK" = 1 ]; then
  echo "# $newlisting"; render_newlisting
  echo "# $capture_service"; render_capture_service
  echo "# $capture_timer"; render_capture_timer
  echo "# $depthfetch_service"; render_depthfetch_service
  echo "# $depthfetch_timer"; render_depthfetch_timer
  if [ -f "$polymarket_script" ]; then echo "# $polymarket_service"; render_polymarket_service
  else echo "# $polymarket_service: skipped (the research-lane capture script is absent)"; fi
  exit 0
fi

mkdir -p "$UNIT_DIR"
render_newlisting > "$newlisting"
render_capture_service > "$capture_service"
render_capture_timer > "$capture_timer"
render_depthfetch_service > "$depthfetch_service"
render_depthfetch_timer > "$depthfetch_timer"
if [ -f "$polymarket_script" ]; then render_polymarket_service > "$polymarket_service"; fi
systemctl --user daemon-reload
systemctl --user enable --now toyquant-newlisting.service
systemctl --user enable --now toyquant-upcapture.timer
systemctl --user enable --now toyquant-depthfetch.timer
if [ -f "$polymarket_script" ]; then systemctl --user enable --now toyquant-polymarket.service; fi
# `enable --now` on a timer that is already active keeps its old in-memory schedule: measured 2026-12-05, a rewritten
# 00:00 UTC timer read `NEXT -` until it was restarted. A restart of the *timer* does not touch the capture already
# running, which is what makes re-running this installer safe during the window.
systemctl --user restart toyquant-upcapture.timer
# The same keep-the-old-schedule rule applies to the fetch timer.
systemctl --user restart toyquant-depthfetch.timer
echo "install_workspace_timers: wrote $newlisting, $capture_service, $capture_timer, $depthfetch_service, $depthfetch_timer; enabled"
if [ -f "$polymarket_script" ]; then
  echo "install_workspace_timers: wrote $polymarket_service (research lane present); enabled"
  systemctl --user --no-pager status toyquant-newlisting.service toyquant-upcapture.timer toyquant-depthfetch.timer toyquant-polymarket.service 2>&1 | grep -E "^●|Active:|NEXT" || true
else
  echo "install_workspace_timers: Polymarket service skipped (the research-lane capture script is absent)"
  systemctl --user --no-pager status toyquant-newlisting.service toyquant-upcapture.timer toyquant-depthfetch.timer 2>&1 | grep -E "^●|Active:|NEXT" || true
fi
