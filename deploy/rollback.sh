#!/usr/bin/env bash
# Put the previous program back, restart, and say whether the session came up. The deploy copies the running binary to
# `toy_quant.prev` before it unpacks a new one, so the rollback is one `install` and one `restart` -- the version that was
# running a minute ago, which is the only version anybody has evidence for.
#
#   sudo bash deploy/rollback.sh                      # put the previous program back and check it
#   sudo bash deploy/rollback.sh --refuse <sha>       # the same, and leave the latch the next deploy reads
#   sudo bash deploy/rollback.sh --refuse <sha> --no-restart   # between windows: restore and leave it stopped
#
# **`--no-restart` is for the state between windows.** There is no session to restart then, and starting one would open a
# window outside the registered hours -- a start at 11:00 with `ws_seconds=10800` ends at 14:00, and the 12:30 timer finds
# the unit already running, so the day's window is the wrong three hours. Measured 2026-11-30 while closing the preflight
# guard: the fix that reads best (`rollback.sh` on a red preflight) is the wrong one until it can leave the host stopped.
#
# **The latch is the deploy card's Cut 1.** A release that a running session was rolled back from is refused on the host
# until somebody changes something: `reverted_release` names it, and the deploy's remote script compares that name with the
# release it just unpacked and stops -- because a third dispatch of the unchanged thing is a change (`.clinerules`), and a
# revert that is immediately re-deployed is a loop with extra steps.
set -euo pipefail

PROGRAM=${PROGRAM:-/opt/toyquant/toy_quant}
SERVICE_NAME=${SERVICE_NAME:-toyquant-live}
LATCH=${LATCH:-/opt/toyquant/data/runtime/reverted_release}
HERE=$(cd "$(dirname "$0")" && pwd)

REFUSE=""
NO_RESTART=0
while [ $# -gt 0 ]; do
  case "$1" in
    --refuse) REFUSE=${2:?--refuse needs the release being refused}; shift 2 ;;
    --no-restart) NO_RESTART=1; shift ;;
    *) echo "rollback: unknown argument $1" >&2; exit 2 ;;
  esac
done

# The latch is written **before** any health check, so a rollback whose own check is red still leaves the record of what
# was refused: the next reader learns the release was reverted even though the host is not healthy yet.
write_latch() {
  [ -n "$REFUSE" ] || return 0
  mkdir -p "$(dirname "$LATCH")"
  printf '%s %s\n' "$REFUSE" "$(date -u +%Y-%m-%dT%H:%M:%SZ)" > "$LATCH"
  echo "rollback: reverted_release <- $REFUSE ($(cut -d' ' -f2- "$LATCH"))"
}

if [ ! -x "$PROGRAM.prev" ]; then
  echo "rollback: no $PROGRAM.prev -- this host has not had a successful deploy yet" >&2
  exit 2
fi

echo "rollback: restoring $PROGRAM.prev -> $PROGRAM"
install -m 0755 "$PROGRAM.prev" "$PROGRAM"

if [ "$NO_RESTART" = 1 ]; then
  # Between windows: restore, name the release, start nothing. The window timer starts what is now in place, which is the
  # only version anybody has evidence for, and no session is opened outside the registered hours.
  write_latch
  echo "rollback: restored and left stopped; the window timer starts the previous binary"
  exit 0
fi

# The latch is written before anything is restarted: a host without the plain fragment (the folded layout) made the
# restart line fail under `set -e` and the latch was never written, so the refused release could be re-deployed
# (measured 2026-12-11). The sessions to restart are the active `@` engines; the plain unit is the fallback only.
write_latch
active_sessions=$(systemctl list-units --type=service --state=active --no-legend 'toyquant-live@*.service' 2>/dev/null | awk '{ print $1 }')
if [ -n "$active_sessions" ]; then
  for unit in $active_sessions; do
    systemctl restart "$unit" || { echo "rollback: $unit did not restart" >&2; exit 1; }
  done
else
  systemctl restart "$SERVICE_NAME"
fi
# The unit gives the session twelve seconds to cancel what it holds; three is enough for the process to be up and is what
# the deploy itself waits before the health check reads the journal.
sleep 3

exec bash "$HERE/check_health.sh"
