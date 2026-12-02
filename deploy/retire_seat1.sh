#!/usr/bin/env bash
# Retire seat 1's facts from the shared env, the step the fold is blocked on.
#
# `live.env` mixes two things: the account's credentials (which every seat shares) and seat 1's own facts (its instrument,
# its two ports 8765/8766, its window). The Phase 1 writer renders `live-up.env` with the facts and no credential (the
# templates load `live.env` first), so folding UP into `toyquant-live@up` refuses -- `--ops seat --seat up` sees 8765/8766
# still held by `live.env`. This removes the seat-1 facts from `live.env` and keeps the credentials, which is the long-term
# n-seat shape: `live.env` = the shared credential, `live-<seat>.env` = each seat's facts.
#
#   sudo bash deploy/retire_seat1.sh --check   # print the lines it would remove, change nothing
#   sudo bash deploy/retire_seat1.sh           # back up live.env and remove the seat-1 facts
#   sudo bash deploy/retire_seat1.sh --self-test
set -u
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
ENV_FILE=${ENV_FILE:-/etc/toyquant/live.env}

# The keys a seat's own env carries (deploy/seat_files.py render_env) and which seat 1's hand-written live.env also
# carries. They move to live-up.env; the credentials and the relay's own config stay.
FACTS=(RELAY_INSTRUMENT RELAY_CONTRACT_SIZE RELAY_TICK_SIZE RELAY_LOT_SIZE
       RELAY_QUANTITY_SCALE RELAY_ORDER_INST_TYPE RELAY_MARKET_LISTEN RELAY_ORDER_LISTEN
       WINDOW_START WINDOW_STOP)

pattern() { printf '^(%s)=' "$(IFS='|'; printf '%s' "${FACTS[*]}")"; }

check() { grep -nE "$(pattern)" "$ENV_FILE" 2>/dev/null || true; }

self_test() {
  local tmp
  tmp=$(mktemp)
  printf 'RELAY_API_KEY=secret\nRELAY_INSTRUMENT=UP-USDT-SWAP\nRELAY_MARKET_LISTEN=127.0.0.1:8765\nRELAY_ORDER_LISTEN=127.0.0.1:8766\nSMTP_HOST=x\n' > "$tmp"
  local before after
  before=$(ENV_FILE="$tmp" check)
  [ -n "$before" ] || { echo "retire_seat1 self-test: the facts were not found" >&2; rm -f "$tmp"; return 1; }
  ENV_FILE="$tmp" bash "$0" > /dev/null 2>&1
  after=$(ENV_FILE="$tmp" check)
  [ -z "$after" ] || { echo "retire_seat1 self-test: facts remain: $after" >&2; rm -f "$tmp"; return 1; }
  grep -q 'RELAY_API_KEY=secret' "$tmp" && grep -q 'SMTP_HOST=x' "$tmp" \
    || { echo "retire_seat1 self-test: a credential or relay line was removed" >&2; rm -f "$tmp"; return 1; }
  ls "$tmp.bak-"* > /dev/null 2>&1 || { echo "retire_seat1 self-test: no backup written" >&2; rm -f "$tmp"; return 1; }
  rm -f "$tmp" "$tmp.bak-"*
  echo "retire_seat1 self-test OK (the facts are removed, the credential and the relay line stay, and a backup is written)"
  return 0
}

if [ "${1:-}" = "--self-test" ]; then self_test; exit $?; fi
if [ ! -r "$ENV_FILE" ]; then echo "retire_seat1: $ENV_FILE is not readable" >&2; exit 1; fi

if [ "${1:-}" = "--check" ]; then
  lines=$(check)
  if [ -z "$lines" ]; then
    echo "retire_seat1: no seat-1 facts in $ENV_FILE -- already retired"
    exit 0
  fi
  printf '%s\n' "$lines"
  exit 0
fi

stamp=$(date -u +%Y%m%dT%H%M%SZ)
cp -p "$ENV_FILE" "$ENV_FILE.bak-$stamp"
# A sed that deletes only the fact lines, keyed by the pattern, so a credential that happens to share a prefix is kept.
sed -i -E "/$(pattern)/d" "$ENV_FILE"
echo "retire_seat1: removed the seat-1 facts from $ENV_FILE; backup at $ENV_FILE.bak-$stamp"
echo "-- what remains is the credential and the relay's own config; the facts now come from live-up.env"
exit 0
