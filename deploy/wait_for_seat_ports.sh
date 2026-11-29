#!/usr/bin/env bash
# The wait a second seat's engine needs before it dials, in a tracked script rather than in a unit's Exec line.
#
# Why it is not `wait_for_ports.sh 127.0.0.1:8767 127.0.0.1:8768`: those two numbers are the *seat's*, and a unit that wrote
# them into its own line would be a copy of the configuration in a second place -- the defect that made `preflight.sh` ask
# about its own defaults while `live.yaml` named different endpoints (measured 2026-11-28). Why it is not a `/bin/bash -c`
# one-liner: systemd parses an Exec line for escapes before bash sees it, and a `$`-heavy line is two parsers disagreeing
# about quoting (measured 2026-11-27).
#
# It reads the two names the seat's env file sets, refuses to guess if either is missing (an engine that dials a default
# written nowhere is a session pointed at another seat's book), and hands them to the waiter a deploy already trusts.
set -u
market=${RELAY_MARKET_LISTEN:-}
order=${RELAY_ORDER_LISTEN:-}
if [ -z "$market" ] || [ -z "$order" ]; then
  echo "wait_for_seat_ports: RELAY_MARKET_LISTEN and RELAY_ORDER_LISTEN must be set by /etc/toyquant/live-<seat>.env" >&2
  echo "wait_for_seat_ports: got market='${market}' order='${order}'" >&2
  exit 1
fi
exec /bin/bash "$(dirname "$0")/wait_for_ports.sh" "$market" "$order"
