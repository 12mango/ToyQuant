#!/usr/bin/env bash
# The workspace timers, as one installable command: the new-listing recorder (a systemd user unit) and the daily UP
# window capture (12:30 UTC, three hours). They run on the *workspace*, not the live host, and they were machine-local
# files under ~/.config/systemd/user until 2026-12-04 -- a new workspace would have had to re-derive them.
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
Description=ToyQuant UP window data capture (record only; the live seat is locked)
After=network-online.target
Wants=network-online.target

[Service]
Type=oneshot
WorkingDirectory=$ROOT
ExecStart=/bin/bash -lc 'cd "$ROOT" && exec "$PYTHON" tools/live/venue_relay.py --instrument UP-USDT-SWAP --record "$DATA_ROOT/v2/crypto/livecapture/UP-USDT-SWAP_\$(date -u +%%Y%%m%%d)" --listen "" --contract-size 10 --tick-size 0.0001 --lot-size 1 --max-seconds 10800'
TimeoutStartSec=12000
UNIT
}

render_capture_timer() {
  cat <<UNIT
[Unit]
Description=UP window data capture at 12:30 UTC daily

[Timer]
OnCalendar=*-*-* 12:30:00 UTC
Persistent=false

[Install]
WantedBy=timers.target
UNIT
}

if [ "$CHECK" = 1 ]; then
  echo "# $newlisting"; render_newlisting
  echo "# $capture_service"; render_capture_service
  echo "# $capture_timer"; render_capture_timer
  exit 0
fi

mkdir -p "$UNIT_DIR"
render_newlisting > "$newlisting"
render_capture_service > "$capture_service"
render_capture_timer > "$capture_timer"
systemctl --user daemon-reload
systemctl --user enable --now toyquant-newlisting.service
systemctl --user enable --now toyquant-upcapture.timer
echo "install_workspace_timers: wrote $newlisting, $capture_service, $capture_timer; both enabled"
systemctl --user --no-pager status toyquant-newlisting.service toyquant-upcapture.timer 2>&1 | grep -E "^●|Active:|NEXT" || true
