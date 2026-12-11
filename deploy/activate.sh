#!/usr/bin/env bash
# Bring the host's units to the state a deploy promises, in one auditable sequence -- and nothing more.
#
# **Why this is a script and not four lines in the workflow's SSH string.** A shell line that travels as a
# single-quoted `ssh` argument is parsed twice (by the runner and by the host), so one apostrophe in an echoed
# sentence closed the argument and the step died with `unexpected EOF while looking for matching quote` *after* its
# diagnostics -- which read like a systemd fault (measured 2026-11-27). A tracked script is parsed once, here, by
# `bash -n` in the local preflight and by `check_deploy.py`'s rules.
#
# **What a deploy claims, and what it only reports.** The files landed, the manager loaded the units, the artifact
# runs, the config translates: those are the claim. A relay that will not start is a warning, because the two proofs
# of startability that work are elsewhere (`--ops restart`, and the 13:30 window, whose session `Requires=` the relay).
# A session that is running is the operator's and is never touched: a restart is a SIGTERM to quotes that may be at
# the venue (measured 2026-11-27: 13 s, `stop-sigterm` timed out, SIGKILL, quotes left resting).
#
# Usage: activate.sh [--repo-dir /opt/toyquant] [--relay toyquant-relay] [--session toyquant-live] [--attempts 15]
set -uo pipefail

REPO_DIR=/opt/toyquant
RELAY=toyquant-relay
SESSION=toyquant-live
ATTEMPTS=15
while [ $# -gt 0 ]; do
  case "$1" in
    --repo-dir) REPO_DIR=${2:?}; shift 2 ;;
    --relay) RELAY=${2:?}; shift 2 ;;
    --session) SESSION=${2:?}; shift 2 ;;
    --attempts) ATTEMPTS=${2:?}; shift 2 ;;
    *) echo "activate: unknown argument $1" >&2; exit 2 ;;
  esac
done

echo "activate: reloading the manager and clearing unit state for $RELAY and $SESSION"
systemctl daemon-reload
systemctl reset-failed "$RELAY" "$SESSION" 2>&1 || true

# A start that answers `Unit ... not found` is the manager saying it has no fragment to load: measured 2026-11-27,
# `LoadState=not-found`, `FragmentPath=` empty and `No files found for <unit>` while `show -p LoadState` had answered
# `loaded` a moment before. A reload takes a moment to land, so the start is retried inside a bound and the attempt it
# succeeded on is printed rather than assumed.
# The layout decides the start, before anything is started. The host may run the templated layout (one relay per seat),
# where the plain unit is *retired* by the fold but its old fragment can still be present and startable: measured
# 2026-12-04, this script started it, its live.env no longer carries the order listen, the unit exited with
# `--order-rest needs --order-listen`, and `Restart=on-failure` retried five times and mailed on every attempt. A seat's
# window-start timer is the signal that the host runs the templated layout, and the plain unit is not started then.
seats=""
if [ -f /etc/toyquant/seats ]; then
  for seat in $(sed -e 's/#.*//' -e 's/[[:space:]]//g' /etc/toyquant/seats | grep -v '^$'); do
    if [ "$(systemctl show -p LoadState --value "toyquant-window-start@${seat}.timer" 2>/dev/null)" != "not-found" ]; then
      seats="$seats $seat"
    fi
  done
fi
started=0
if [ -n "$seats" ]; then
  echo "activate: the templated layout owns the relays ($seats); the retired plain $RELAY is not started"
  started=1
else
  for attempt in $(seq 1 "$ATTEMPTS"); do
    if systemctl start "$RELAY"; then
      echo "activate: $RELAY started on attempt $attempt"
      started=1
      break
    fi
    echo "activate: start answered not-found (attempt $attempt/$ATTEMPTS); reloading and waiting" >&2
    systemctl daemon-reload
    systemctl reset-failed "$RELAY" 2>&1 || true
    sleep 1
  done
fi

if [ "$started" = 0 ]; then
  echo "::warning::$RELAY did not start from this session; the files landed and the window starts it"
  echo "activate: the manager's view follows, for the next round"
  ls -l "/etc/systemd/system/$RELAY.service" 2>&1 || true
  systemctl show -p LoadState -p FragmentPath -p ActiveState "$RELAY" 2>&1 || true
  systemctl cat "$RELAY" 2>&1 | head -6 || true
  journalctl -u "$RELAY" -n 8 --no-pager -q 2>&1 || true
else
  # The host may run the templated layout (one unit per seat, `toyquant-relay@<seat>`), where the plain unit does not
  # exist and the start above has nothing to bring up. The schedule is the timer: a seat with a window-start timer is the
  # one whose relay the preflight's ports belong to, so those relays are started here rather than assumed. Measured
  # 2026-12-04: a deploy on a seat-only host waited on ports no unit had been asked to open, the preflight went red, and
  # the release was rolled back for a missing start rather than for a bad binary.
  seats=""
  if [ -f /etc/toyquant/seats ]; then
    for seat in $(sed -e 's/#.*//' -e 's/[[:space:]]//g' /etc/toyquant/seats | grep -v '^$'); do
      if [ "$(systemctl show -p LoadState --value "toyquant-window-start@${seat}.timer" 2>/dev/null)" != "not-found" ]; then
        seats="$seats $seat"
      fi
    done
  fi
  if [ -z "$seats" ]; then
    echo "::warning::the plain relay did not start and no seat carries a window-start timer; the preflight's ports belong to no unit"
  fi
  for seat in $seats; do
    if systemctl start "toyquant-relay@${seat}"; then
      echo "activate: toyquant-relay@${seat} started"
    else
      echo "::warning::toyquant-relay@${seat} did not start; its ports are checked next"
    fi
    seat_market=$(sed -n 's/^RELAY_MARKET_LISTEN=//p' "/etc/toyquant/live-${seat}.env" 2>/dev/null | tail -1)
    seat_order=$(sed -n 's/^RELAY_ORDER_LISTEN=//p' "/etc/toyquant/live-${seat}.env" 2>/dev/null | tail -1)
    bash "$REPO_DIR/deploy/wait_for_ports.sh" "${seat_market:-127.0.0.1:8765}" "${seat_order:-127.0.0.1:8766}"
  done
  # The preflight answers "would this start" in seconds, and points both of the engine's endpoints at 127.0.0.1:1 for
  # its own run, because the relay's order channel serves exactly one client and a check that took it would leave the
  # session without one (measured 2026-11-27).
  #
  # **A red preflight is fatal.** It used to be a line whose status nobody read, and measured 2026-11-27 two deploys
  # printed `preflight: FAIL nothing listens on 127.0.0.1:8765` and both reported success -- a green deploy on a host
  # that could not open a window, which is the failure this guard exists to refuse. The relay is left running (it is not
  # the session), the exit names the script, and the next step is to read the file the preflight named.
  if ! bash "$REPO_DIR/deploy/preflight.sh"; then
    RELEASE=$(cat "$REPO_DIR/RELEASE" 2>/dev/null || echo unknown)
    echo "::error::preflight is red for the files this deploy landed; restoring the previous binary and refusing $RELEASE"
    # `--no-restart`, because `$SESSION` is not running: a rollback that started it would open a window outside the
    # registered hours (a start now with `ws_seconds=10800` ends three hours from now, and the 12:30 timer would then
    # find the unit already up). The previous binary goes back -- the only version anybody has evidence for -- the latch
    # names what was refused, and the window timer starts what is in place.
    if bash "$REPO_DIR/deploy/rollback.sh" --refuse "$RELEASE" --no-restart; then
      echo "activate: the previous binary is back and this release is latched; the window timer starts what is in place"
    else
      echo "::error::the rollback could not restore the previous binary; this host needs a person"
    fi
    exit 1
  fi
fi

# The session is reported, never touched -- with one exception, and it is the one this card exists for. A session that is
# *running* and whose health check is red twice is a release that did not come up, and the previous binary is the only
# version anybody has evidence for; so the second red check rolls back, leaves a `reverted_release` latch naming what was
# refused, and fails the deploy. One red check is not enough: a stop-sigterm and a journal read can race the first read,
# and a rollback that flaps a live session is worse than a red deploy.
# The sessions are the `@` instances on the templated host; the plain unit is the retired seat 1 and is inactive there.
# A health branch gated on it is dead exactly where a release can come back wrong (2026-12-11: the deploy's own
# health/rollback path never ran on the templated host). The gate asks for the active seat engines the deploy did not
# restart; the plain unit stays as the fallback for a host that still runs it.
active_sessions=$(systemctl list-units --type=service --state=active --no-legend 'toyquant-live@*.service' 2>/dev/null | awk '{ print $1 }')
if [ -n "$active_sessions" ] && ! systemctl is-active --quiet "$SESSION"; then
  # The templated host: the deploy restarts nothing that trades (the release's proof is the preflight on the new
  # binary), so a health check here would judge sessions running the *previous* binary -- and a red one would roll
  # back a release whose artifact never reached them. The post-restart health check belongs to `--ops restart`.
  echo "activate: seat session(s) $active_sessions are running and were not restarted by this deploy; the health check belongs to --ops restart"
elif systemctl is-active --quiet "$SESSION"; then
  echo "activate: $SESSION is running and was not touched; the health check follows"
  if bash "$REPO_DIR/deploy/check_health.sh"; then
    echo "activate: the health check is green"
  else
    echo "::warning::the first health check is red while $SESSION runs; checking once more before a rollback"
    sleep 5
    if bash "$REPO_DIR/deploy/check_health.sh"; then
      echo "activate: the second health check is green -- the first read the session mid-start, nothing was rolled back"
    else
      RELEASE=$(cat "$REPO_DIR/RELEASE" 2>/dev/null || echo unknown)
      echo "::error::${active_sessions:-$SESSION} is unhealthy twice; rolling back to the previous release and refusing $RELEASE"
      if bash "$REPO_DIR/deploy/rollback.sh" --refuse "$RELEASE"; then
        echo "activate: the rollback came up healthy; reverted_release names $RELEASE, so the next deploy of it stops here"
      else
        echo "::error::the rollback did not come up healthy either; this host needs a person"
      fi
      exit 1
    fi
  fi
else
  echo "activate: $SESSION is not running, which is the state between windows; the window timer starts it"
  systemctl --no-pager --lines=0 status "$SESSION" 2>&1 | head -3 || true
fi
