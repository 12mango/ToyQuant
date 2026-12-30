#!/usr/bin/env bash
# Put the previous program back, restart, and say whether the session came up. The deploy copies the running binary to
# `toy_quant.prev` before it unpacks a new one, so the rollback is one `install` and one `restart` -- the version that was
# running a minute ago, which is the only version anybody has evidence for.
#
#   sudo bash deploy/rollback.sh                      # put the previous program back and check it
#   sudo bash deploy/rollback.sh --refuse <sha>       # the same, and leave the latch the next deploy reads
#   sudo bash deploy/rollback.sh --refuse <sha> --no-restart   # between windows: restore and leave it stopped
#   sudo bash deploy/rollback.sh --refuse <sha> --seat up      # restore and restart ONLY that seat's pair
#                                                              (stop engine -> stop/start its relay -> start engine);
#                                                              other seats' running processes are not touched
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
SEAT=""
while [ $# -gt 0 ]; do
  case "$1" in
    --refuse) REFUSE=${2:?--refuse needs the release being refused}; shift 2 ;;
    --no-restart) NO_RESTART=1; shift ;;
    --seat) SEAT=${2:?--seat needs a seat name}; shift 2 ;;
    *) echo "rollback: unknown argument $1" >&2; exit 2 ;;
  esac
done
if [ -n "$SEAT" ]; then
  case "$SEAT" in *[!a-z0-9]*) echo "rollback: '$SEAT' is not a seat name" >&2; exit 2 ;; esac
fi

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
if [ -n "$SEAT" ]; then
  # One seat only. `Requires=` makes a relay restart stop the engine, so the deterministic order is stop the engine,
  # stop/start that seat's relay, then start the engine (the engine's ExecStartPre waits for the relay's ports). Every
  # other seat's running process -- a carried position, an open wave -- is not touched; a rollback of UP cannot restart
  # another seat's engine (V2 §5: AEON never in the rollback blast radius).
  #
  # A restart over an open position or a resting order orphans fills (AGENTS §10.1; the 2026-12-30 03:26Z incident), so
  # the seat-scoped rollback refuses unless the venue reads flat and pending 0; a carried seat must go through the
  # owner-approved stop -> cancel -> flatten -> unlock -> seat-start sequence (or `--no-restart` and then `--ops seat-start`).
  probe=${OKX_PROBE:-/opt/toyquant/tools/live/okx_probe.py}
  seat_env="/etc/toyquant/live-$SEAT.env"
  seat_yaml="/etc/toyquant/live-$SEAT.yaml"
  inst=$(sed -n 's/^RELAY_INSTRUMENT=//p' "$seat_env" 2>/dev/null | tail -1)
  if [ -z "$inst" ]; then
    inst=$(sed -n 's/^[[:space:]]*symbol:[[:space:]]*//p' "$seat_yaml" 2>/dev/null | head -1 | tr -d '"\r')
  fi
  if [ ! -f "$probe" ] || [ -z "$inst" ]; then
    echo "rollback: cannot verify seat $SEAT is flat (no okx_probe or instrument); refusing a seat restart -- use --no-restart or the stop/cancel/flatten/unlock/seat-start sequence" >&2
    exit 1
  fi
  pos_out=$(INST_ID="$inst" /usr/bin/python3 "$probe" position 2>/dev/null || true)
  pend_out=$(INST_ID="$inst" /usr/bin/python3 "$probe" pending 2>/dev/null || true)
  flat_verdict=$(/usr/bin/python3 - "$pos_out" "$pend_out" "$inst" <<'PYFLAT'
import json
import sys
pos_raw, pend_raw, inst = sys.argv[1], sys.argv[2], sys.argv[3]
def read(raw, label):
    try:
        data = json.loads(raw)
    except ValueError:
        return None, f"{label} unreadable"
    if not isinstance(data, dict) or data.get("instId") not in (None, inst):
        return None, f"{label} unreadable or another instrument"
    return data.get("rows") or [], "ok"
pos, pos_note = read(pos_raw, "position")
pend, pend_note = read(pend_raw, "pending")
if pos is None or pend is None:
    print("unknown (" + "; ".join(n for n in (pos_note, pend_note) if n) + ")")
    sys.exit(0)
try:
    units = sum(float(row.get("pos") or 0) for row in pos)
except (TypeError, ValueError):
    print("position unparseable")
    sys.exit(0)
if abs(units) > 0 or len(pend) > 0:
    print(f"venue position {units:g} contract(s), pending {len(pend)}; a restart over an open position/order is refused")
else:
    print("ok")
PYFLAT
)
  if [ "$flat_verdict" != "ok" ]; then
    echo "rollback: refusing to restart toyquant-live@$SEAT: $flat_verdict -- use the owner-approved stop -> cancel -> flatten -> unlock -> seat-start sequence (or --no-restart, then --ops seat-start)" >&2
    exit 1
  fi
  if ! systemctl is-active --quiet "toyquant-live@$SEAT"; then
    echo "rollback: toyquant-live@$SEAT is not active; use --no-restart to restore the binary without opening a window (then --ops seat-start)" >&2
    exit 1
  fi
  echo "rollback: seat $SEAT verified flat and pending 0; restarting only its pair"
  systemctl stop "toyquant-live@$SEAT" 2>/dev/null || true
  systemctl stop "toyquant-relay@$SEAT" 2>/dev/null || true
  systemctl start "toyquant-relay@$SEAT" || { echo "rollback: toyquant-relay@$SEAT did not start" >&2; exit 1; }
  systemctl start "toyquant-live@$SEAT" || { echo "rollback: toyquant-live@$SEAT did not start" >&2; exit 1; }
else
  active_sessions=$(systemctl list-units --type=service --state=active --no-legend 'toyquant-live@*.service' 2>/dev/null | awk '{ print $1 }')
  if [ -n "$active_sessions" ]; then
    for unit in $active_sessions; do
      systemctl restart "$unit" || { echo "rollback: $unit did not restart" >&2; exit 1; }
    done
  else
    systemctl restart "$SERVICE_NAME"
  fi
fi
# The unit gives the session twelve seconds to cancel what it holds; three is enough for the process to be up and is what
# the deploy itself waits before the health check reads the journal.
sleep 3

exec bash "$HERE/check_health.sh"
