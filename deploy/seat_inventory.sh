#!/usr/bin/env bash
# What this host carries, in one answer: every seat, its ceiling, its two ports, its unit, and its last reconciliation.
#
# L2 of the live line's next shape. The sum and the port uniqueness are refused at write time by `--ops seat`, and
# `--ops diagnose` lists what is on disk -- but nothing answered "what does this host carry, and does the account cover
# it" in one line, which is the reading an operator needs before a second window is argued. Two files a seat and one line
# a seat is the whole script; the arithmetic is the sum against the account's own equity, because one account carries
# every seat and a ceiling that only exists per process is a limit nobody holds.
#
#   sudo bash /opt/toyquant/deploy/seat_inventory.sh
#   bash deploy/seat_inventory.sh --self-test      # a temp ETC_DIR, stub systemctl/journalctl, no host
#
# Seat 1 is the plain unit and the plain files (`toyquant-live`, `live.yaml`, `live.env`); every other seat is a line of
# `/etc/toyquant/seats` and the `-<seat>` pair the templates read. A seat whose files are missing is named and the rest
# still print, and the exit status is non-zero: an inventory that skips a broken seat is a table that says the host is
# smaller than it is.
set -u

ETC_DIR=${ETC_DIR:-/etc/toyquant}
UNIT_PREFIX=${UNIT_PREFIX:-toyquant-live}
PROBE=${PROBE:-/opt/toyquant/tools/live/okx_probe.py}
SYSTEMCTL=${SYSTEMCTL:-systemctl}
JOURNALCTL=${JOURNALCTL:-journalctl}
RUNUSER=${RUNUSER:-runuser}
SERVICE_USER=${SERVICE_USER:-toyquant}
# The account policy the run-time refusal reads (shipped beside the other config): its max_ceiling_to_equity is the
# pre-open cap on sum(ceiling)/equity. The write-time budget (max_total_ceiling_usd) is seat_files.py's, not this script's.
POLICY=${POLICY:-/opt/toyquant/config/account_policy.yaml}
REPO_DIR=${REPO_DIR:-/opt/toyquant}
# The engine's runtime state files (`--runtime-json=/var/lib/toyquant/runtime-<seat>.json`): the pid each live engine
# wrote, which is what the running-flags section reads its own command line from.
RUNTIME_DIR=${RUNTIME_DIR:-/var/lib/toyquant}
# The pre-window check, run here in report mode: one row a seat, and a seat that would fail its own window fails this
# inventory too, so `--ops seats` answers "is this host able to open every seat" and not only "what is on it".
SEAT_READY=${SEAT_READY:-$REPO_DIR/deploy/seat_ready.py}

# One venue GET with a 15 s timeout and up to three attempts, the failure reason printed rather than swallowed. The spec
# GET read an empty ctVal for all three seats on 2026-12-10 (the probe's stderr was suppressed and there was no retry),
# so the live-position row said '?' three times; this makes the next occurrence answer with its reason. The 2026-12-19
# recurrence was not a probe failure at all: `okx_probe spec` emits the quoted `"ctVal": "10"` and the sed expected an
# unquoted number (fixed in the live-position section below; the self-test pins the quoted form).
probe_get() {
  local attempt out err
  err=$(mktemp)
  for attempt in 1 2 3; do
    out=$(timeout 15 "$RUNUSER" -u "$SERVICE_USER" -- /usr/bin/python3 "$PROBE" "$@" 2>"$err")
    if [ "$?" -eq 0 ] && [ -n "$out" ]; then rm -f "$err"; printf '%s' "$out"; return 0; fi
    [ "$attempt" -lt 3 ] && sleep 0.5
  done
  printf 'probe %s failed after 3 attempts: %s\n' "$*" "$(head -c 200 "$err" | tr '\n' ' ')" >&2
  rm -f "$err"
  return 1
}

problems=0
warnings=0
fail() { echo "seat_inventory: FAIL $*" >&2; problems=$((problems + 1)); }
# A warning is something the pre-window check will refuse but the inventory should name first: a seat whose env leaves
# the relay on the shared live.env's instrument or instrument code -- seat 1's -- trades one instrument with another's
# code (measured 2026-12-01: `--ops status` probed UP-USDT-SWAP while the NES seat ran), and the fix is a per-seat
# RELAY_INSTRUMENT/RELAY_ORDER_INST_CODE, not a note. Warnings do not change the exit status.
warn() { echo "seat_inventory: WARN $*" >&2; warnings=$((warnings + 1)); }

yaml_number() {  # yaml_number <file> <key>: the number a `key: value` line carries, or empty
  awk -v key="$2" '
    { line = $0; sub(/#.*/, "", line) }
    $0 ~ "^[[:space:]]*" key "[[:space:]]*:" {
      sub(/^[^:]*:[[:space:]]*/, "", line); gsub(/[[:space:]"]/, "", line); print line; exit
    }
  ' "$1" 2>/dev/null
}

env_value() {  # env_value <file> <name>
  awk -v name="$2" '
    $0 ~ "^[[:space:]]*(export[[:space:]]+)?" name "=" {
      value = $0; sub(/^[^=]*=/, "", value); sub(/[[:space:]]*#.*$/, "", value); gsub(/\r/, "", value); print value; exit
    }
  ' "$1" 2>/dev/null
}

seats_list() {  # seats_list: the named seats, one a line, comments stripped
  [ -f "$ETC_DIR/seats" ] || return 0
  sed -e 's/#.*//' -e 's/[[:space:]]//g' "$ETC_DIR/seats" | grep -v '^$' || true
}

unit_state() {  # unit_state <unit>: `active (restarts=N)`, or a sentence saying why it is not
  local active restarts
  active=$("$SYSTEMCTL" show -p ActiveState --value "$1" 2>/dev/null) || active=""
  restarts=$("$SYSTEMCTL" show -p NRestarts --value "$1" 2>/dev/null) || restarts=""
  echo "${active:-unknown} (restarts=${restarts:-?})"
}

last_recon() {  # last_recon <unit>: the window's own end-of-session reconciliation, or a sentence
  local line
  # `[RECON] at=end`, not just `at=end`: the `at=start` line's prose says "at=end is the accounting check", so a loose
  # match reports the start line as the end one (measured on the first run of this script, 2026-11-29).
  line=$("$JOURNALCTL" -u "$1" --since "-3 days" --utc --no-pager -q 2>/dev/null \
         | grep -F '[RECON] at=end' | tail -1) || line=""
  if [ -z "$line" ]; then
    echo "no [RECON] at=end in three days"
  else
    echo "$line" | sed -e 's/^.*\[RECON\]/[RECON]/' -e 's/[[:space:]]\+/ /g'
  fi
}

print_seat() {  # print_seat <label> <yaml> <env> <unit>
  local label=$1 yaml=$2 env=$3 unit=$4 instrument ceiling market order state recon
  instrument=$(yaml_number "$yaml" symbol)
  ceiling=$(yaml_number "$yaml" max_exposure_usd)
  market=$(env_value "$env" RELAY_MARKET_LISTEN)
  order=$(env_value "$env" RELAY_ORDER_LISTEN)
  if [ -z "$instrument" ] || [ -z "$ceiling" ]; then
    fail "$label: $yaml has no engine.symbol or no engine.max_exposure_usd"
    instrument=${instrument:-?}
    ceiling=""
  fi
  if [ -z "$market" ] || [ -z "$order" ]; then
    fail "$label: $env does not name RELAY_MARKET_LISTEN and RELAY_ORDER_LISTEN"
  fi
  # The relay reads the env, the engine the yaml: a seat that leaves either env key out inherits the shared live.env's
  # (seat 1's), and the mismatch is the defect that made the pre-window check exist.
  local env_instrument env_code
  env_instrument=$(env_value "$env" RELAY_INSTRUMENT)
  env_code=$(env_value "$env" RELAY_ORDER_INST_CODE)
  if [ -z "$env_instrument" ]; then
    warn "$label: $env names no RELAY_INSTRUMENT; the shared live.env's instrument applies to this seat"
  elif [ -n "$instrument" ] && [ "$env_instrument" != "$instrument" ]; then
    warn "$label: the yaml trades $instrument but $env names RELAY_INSTRUMENT=$env_instrument"
  fi
  if [ -z "$env_code" ]; then
    warn "$label: $env names no RELAY_ORDER_INST_CODE; the shared code (seat 1's) applies -- the pre-window check refuses it"
  fi
  state=$(unit_state "$unit")
  recon=$(last_recon "$unit")
  printf '%-6s %-14s %8s %-15s %-15s %-22s %-24s %s\n' \
    "$label" "${instrument:-?}" "${ceiling:-?}" "${market:-?}" "${order:-?}" "$unit" "$state" "$recon"
  if [ -n "$ceiling" ]; then echo "$ceiling" >> "$CEILING_FILE"; fi
}

summary() {  # summary: the sum, the account's equity, and the headroom
  local sum equity
  sum=$(awk '{ s += $1 } END { printf "%.0f", s + 0 }' "$CEILING_FILE")
  equity=""
  if [ -r "$PROBE" ] && [ -r "$ETC_DIR/live.env" ]; then
    # The subcommand is `equity`, not `balance`: the probe's CLI maps `equity` to `balance()`, and a bare `balance` is an
    # unknown command that answers nothing (measured 2026-11-29, on this inventory's first runs). The number comes out of
    # its JSON as text, so no `jq` is needed on a host that does not have one.
    equity_line=$("$RUNUSER" -u "$SERVICE_USER" -- /usr/bin/python3 "$PROBE" equity 2>/dev/null) || equity_line=""
    equity=$(printf '%s\n' "$equity_line" | sed -n 's/.*"eq": *"\([0-9.]*\)".*/\1/p' | head -1)
  fi
  echo
  # A seat's window is data now (a drop-in the bootstrap writes from `live-<seat>.env`), so the inventory names
# the next elapse rather than trusting that one timer serves every seat.
echo "-- windows (next elapse, UTC)"
systemctl list-timers --all --no-pager 'toyquant-window-*' 2>/dev/null | sed -n '1,6p' || true

echo "sum: exposure ${sum:-0} USD across $(wc -l < "$CEILING_FILE" | tr -d ' ') seat(s)"
  if [ -z "$equity" ]; then
    # A bare `python3` under `runuser` gets a minimal PATH, so the interpreter is named by its path above; this note is
    # therefore about the answer, not about the path.
    echo "account: equity unavailable (the probe answered nothing as $SERVICE_USER; check $ETC_DIR/live.env)"
    return 0
  fi
  echo "account: equity $equity"
  # The sum is *notional* exposure and the equity is cash, so the ratio is a leverage figure. The owner's policy of
  # 2026-12-02 (threshold updated 2027-01-03 to max_exposure_to_equity 2.5x) makes it a *refusal*, not a note: when the
  # ceilings exceed max_exposure_to_equity times the equity, the
  # inventory fails (exit 1) so an over-leveraged book cannot open pre-market -- the write-time sum stays seat_files.py's
  # max_total_ceiling_usd check, and this is its equity-scaled run-time half.
  if awk -v sum="$sum" -v equity="$equity" 'BEGIN { exit !(equity + 0 > 0) }'; then
    ratio=$(awk -v sum="$sum" -v equity="$equity" 'BEGIN { printf "%.2f", sum / equity }')
    policy_ratio=$(sed -n 's/^[[:space:]]*max_exposure_to_equity:[[:space:]]*//p' "$POLICY" 2>/dev/null | tail -1)
    [ -n "$policy_ratio" ] || policy_ratio=$(sed -n 's/^[[:space:]]*max_ceiling_to_equity:[[:space:]]*//p' "$POLICY" 2>/dev/null | tail -1)
    if [ -z "$policy_ratio" ]; then
      echo "seat_inventory: no max_exposure_to_equity/max_ceiling_to_equity in $POLICY; the equity refusal is not enforced (the write-time budget still is)"
    elif awk -v ratio="$ratio" -v cap="$policy_ratio" 'BEGIN { exit !(ratio + 0 > cap + 0) }'; then
      fail "ceilings are ${ratio}x the equity, over the policy's ${policy_ratio}x (sum $sum vs equity $equity) -- refusing an over-leveraged open"
    else
      echo "account: ceilings are ${ratio}x the equity, inside the policy's ${policy_ratio}x (notional vs cash)"
    fi
  fi
}

make_ready_stub() {  # make_ready_stub <dir>: a stand-in for the pre-window check, which needs the host's files
  printf '#!/usr/bin/env python3\nprint("seat=x instrument=X-USDT-SWAP status=ready")\n' > "$1/seat_ready.py"
  chmod +x "$1/seat_ready.py"
}

self_test() {
  local scratch status status2
  scratch=$(mktemp -d)
  printf 'engine:\n  symbol: UP-USDT-SWAP\n  max_exposure_usd: 120\n' > "$scratch/live-up.yaml"
  printf 'RELAY_MARKET_LISTEN=127.0.0.1:8765\nRELAY_ORDER_LISTEN=127.0.0.1:8766\n' > "$scratch/live-up.env"
  printf 'engine:\n  symbol: NES-USDT-SWAP\n  max_exposure_usd: 100\n' > "$scratch/live-nes.yaml"
  printf 'RELAY_MARKET_LISTEN=127.0.0.1:8767\nRELAY_ORDER_LISTEN=127.0.0.1:8768\n' > "$scratch/live-nes.env"
  printf 'up\nnes\n' > "$scratch/seats"
  printf 'RELAY_ORDER_VENUE=wss://ws.okx.com:8443/ws/v5/private\n' > "$scratch/live.env"
  make_ready_stub "$scratch"
  # The running-flags section: one runtime state whose pid is a live process (this shell, which carries none of the
  # checked engine flags) and one whose pid is not a process at all. The section must read the pid the engine wrote and
  # name a dead pid instead of counting it as a running engine.
  mkdir -p "$scratch/runtime"
  printf '{"pid": %d}\n' "$$" > "$scratch/runtime/runtime-up.json"
  printf '{"pid": 999999999}\n' > "$scratch/runtime/runtime-nes.json"
  ETC_DIR=$scratch RUNTIME_DIR=$scratch/runtime SEAT_READY=$scratch/seat_ready.py SYSTEMCTL=/bin/echo JOURNALCTL=/bin/echo \
    RUNUSER=env PROBE=/bin/false bash "$0" > "$scratch/out.txt" 2> "$scratch/err.txt"
  status=$?
  for needle in "UP-USDT-SWAP" "NES-USDT-SWAP" "sum: exposure 220 USD across 2 seat(s)" "8765" "8766" "8767" "8768"; do
    if ! grep -qF "$needle" "$scratch/out.txt"; then
      echo "self-test: missing '$needle'" >&2; cat "$scratch/out.txt" >&2; rm -rf "$scratch"; return 1
    fi
  done
  if ! grep -q "seat up pid .*none of the checked flags" "$scratch/out.txt"; then
    echo "self-test: the running-flags section did not read the pid's command line" >&2
    cat "$scratch/out.txt" >&2; rm -rf "$scratch"; return 1
  fi
  if ! grep -qF "seat nes: runtime pid '999999999' is not a live process" "$scratch/out.txt"; then
    echo "self-test: a dead runtime pid was not named" >&2; cat "$scratch/out.txt" >&2; rm -rf "$scratch"; return 1
  fi
  # The default-instrument warning: both scratch envs leave RELAY_INSTRUMENT/RELAY_ORDER_INST_CODE to the shared file.
  if ! grep -q "names no RELAY_INSTRUMENT" "$scratch/err.txt"; then
    echo "self-test: the default-instrument warning did not fire" >&2; cat "$scratch/err.txt" >&2; rm -rf "$scratch"; return 1
  fi
  if ! grep -q "names no RELAY_ORDER_INST_CODE" "$scratch/err.txt"; then
    echo "self-test: the default-code warning did not fire" >&2; rm -rf "$scratch"; return 1
  fi
  # A yaml with no env beside it is a retired seat's file, named, not counted.
  printf 'engine:\n  symbol: UP-USDT-SWAP\n  max_exposure_usd: 10\n' > "$scratch/live-1.yaml"
  ETC_DIR=$scratch SEAT_READY=$scratch/seat_ready.py SYSTEMCTL=/bin/echo JOURNALCTL=/bin/echo RUNUSER=env PROBE=/bin/false \
    bash "$0" > "$scratch/out3.txt" 2> "$scratch/err3.txt"
  if ! grep -q "live-1.yaml has no live-1.env beside it" "$scratch/err3.txt"; then
    echo "self-test: the orphan yaml warning did not fire" >&2; cat "$scratch/err3.txt" >&2; rm -rf "$scratch"; return 1
  fi
  rm -f "$scratch/live-1.yaml"
  # A missing seat file is named and fails the run rather than shrinking the host silently.
  rm -f "$scratch/live-nes.env"
  ETC_DIR=$scratch SEAT_READY=$scratch/seat_ready.py SYSTEMCTL=/bin/echo JOURNALCTL=/bin/echo RUNUSER=env PROBE=/bin/false \
    bash "$0" > "$scratch/out2.txt" 2> "$scratch/err2.txt"
  status2=$?
  if ! grep -qF "live-nes.env" "$scratch/err2.txt"; then
    echo "self-test: the missing env file was not named" >&2; rm -rf "$scratch"; return 1
  fi
  if [ "$status2" -eq 0 ]; then
    echo "self-test: a missing seat file exited 0" >&2; rm -rf "$scratch"; return 1
  fi
  # The run-time refusal (Phase 2): 220 over equity 100 is 2.2x, over the policy's 1.5x -- the inventory must fail, and
  # at 1.1x (equity 200) it must pass. A 2027-01-03 policy with max_exposure_to_equity 2.5 accepts 2.2x (new name wins).
  scratch3=$(mktemp -d)
  printf 'engine:\n  symbol: UP-USDT-SWAP\n  max_exposure_usd: 120\n' > "$scratch3/live-up.yaml"
  printf 'RELAY_MARKET_LISTEN=127.0.0.1:8765\nRELAY_ORDER_LISTEN=127.0.0.1:8766\n' > "$scratch3/live-up.env"
  printf 'engine:\n  symbol: NES-USDT-SWAP\n  max_exposure_usd: 100\n' > "$scratch3/live-nes.yaml"
  printf 'RELAY_MARKET_LISTEN=127.0.0.1:8767\nRELAY_ORDER_LISTEN=127.0.0.1:8768\n' > "$scratch3/live-nes.env"
  printf 'up\nnes\n' > "$scratch3/seats"
  printf 'RELAY_ORDER_VENUE=wss://ws.okx.com:8443/ws/v5/private\n' > "$scratch3/live.env"
  printf 'max_total_ceiling_usd: 750\nmax_ceiling_to_equity: 1.5\n' > "$scratch3/account_policy.yaml"
  cat > "$scratch3/probe.py" <<PY
#!/usr/bin/env python3
print('{"cmd":"equity","eq":"' + open('$scratch3/eq').read().strip() + '"}')
PY
  echo 100 > "$scratch3/eq"
  make_ready_stub "$scratch3"
  ETC_DIR=$scratch3 SEAT_READY=$scratch3/seat_ready.py POLICY=$scratch3/account_policy.yaml SYSTEMCTL=/bin/echo JOURNALCTL=/bin/echo RUNUSER=env \
    PROBE=$scratch3/probe.py bash "$0" > "$scratch3/out.txt" 2> "$scratch3/err.txt"
  status3=$?
  [ "$status3" -ne 0 ] || { echo "self-test: a 2.2x book was accepted" >&2; cat "$scratch3/err.txt" >&2; rm -rf "$scratch" "$scratch3"; return 1; }
  grep -q "over the policy's 1.5x" "$scratch3/err.txt" || { echo "self-test: the equity refusal was not named" >&2; cat "$scratch3/err.txt" >&2; rm -rf "$scratch" "$scratch3"; return 1; }
  echo 200 > "$scratch3/eq"
  ETC_DIR=$scratch3 SEAT_READY=$scratch3/seat_ready.py POLICY=$scratch3/account_policy.yaml SYSTEMCTL=/bin/echo JOURNALCTL=/bin/echo RUNUSER=env \
    PROBE=$scratch3/probe.py bash "$0" > "$scratch3/out2.txt" 2> "$scratch3/err2.txt"
  [ $? -eq 0 ] || { echo "self-test: a 1.1x book was refused" >&2; cat "$scratch3/err2.txt" >&2; rm -rf "$scratch" "$scratch3"; return 1; }
  rm -rf "$scratch3"
  # --facts answers the seat's own instrument: the shared file names seat 1's, which is the defect this mode exists
  # for (measured 2026-12-01: `--ops status` probed UP-USDT-SWAP while the NES seat was the one running).
  scratch2=$(mktemp -d)
  printf 'RELAY_INSTRUMENT=UP-USDT-SWAP\nRELAY_ORDER_VENUE=wss://ws.okx.com:8443/ws/v5/private\nRELAY_ORDER_LIVE=1\n' > "$scratch2/live.env"
  printf 'RELAY_INSTRUMENT=NES-USDT-SWAP\nRELAY_MARKET_LISTEN=127.0.0.1:8767\nRELAY_ORDER_LISTEN=127.0.0.1:8768\n' > "$scratch2/live-nes.env"
  facts=$(ETC_DIR=$scratch2 bash "$0" --facts nes 2>&1)
  case "$facts" in
    *"instrument=NES-USDT-SWAP"*) ;;
    *) echo "self-test: --facts nes did not read the seat's instrument" >&2; rm -rf "$scratch" "$scratch2"; return 1 ;;
  esac
  case "$facts" in
    *"venue=wss://ws.okx.com:8443/ws/v5/private"*) ;;
    *) echo "self-test: --facts did not inherit the account's venue" >&2; rm -rf "$scratch" "$scratch2"; return 1 ;;
  esac
  # A seat that names its own venue trio is the per-seat isolation: --facts must report the seat's, not the shared one.
  printf 'RELAY_ORDER_VENUE=wss://wspap.okx.com:443/ws/v5/private\nRELAY_ORDER_LIVE=0\n' >> "$scratch2/live-nes.env"
  override=$(ETC_DIR=$scratch2 bash "$0" --facts nes 2>&1)
  case "$override" in
    *"venue=wss://wspap.okx.com:443/ws/v5/private"*) ;;
    *) echo "self-test: --facts did not read the seat's own venue" >&2; rm -rf "$scratch" "$scratch2"; return 1 ;;
  esac
  case "$override" in
    *"live=0"*) ;;
    *) echo "self-test: --facts did not read the seat's own live flag" >&2; rm -rf "$scratch" "$scratch2"; return 1 ;;
  esac
  # The engine shape: the jump cooldown keys are what the arming-state check reads.
  printf 'engine:\n  symbol: NES-USDT-SWAP\n  jump_window_ms: 1000\n  jump_bps: 12\n  jump_cooldown_ms: 3000\n' \
    > "$scratch2/live-nes.yaml"
  shape=$(ETC_DIR=$scratch2 bash "$0" --facts nes 2>&1)
  case "$shape" in
    *"engine_jump_bps=12"*) ;;
    *) echo "self-test: --facts did not read the engine jump keys" >&2; rm -rf "$scratch" "$scratch2"; return 1 ;;
  esac
  # The tick-scaled jump ruler (owner decision 2026-12-21): a seat that names it instead of jump_bps must still report
  # a jump fact, or the arming-state check would read a live jump cooldown as OFF.
  printf 'engine:\n  symbol: UP-USDT-SWAP\n  jump_window_ms: 1000\n  jump_bps_per_tick: 1.5\n  jump_cooldown_ms: 5000\n' \
    > "$scratch2/live-nes.yaml"
  formula=$(ETC_DIR=$scratch2 bash "$0" --facts nes 2>&1)
  case "$formula" in
    *"engine_jump_bps_per_tick=1.5"*) ;;
    *) echo "self-test: --facts did not read the tick-scaled jump ruler" >&2; rm -rf "$scratch" "$scratch2"; return 1 ;;
  esac
  rm -rf "$scratch2"
  rm -rf "$scratch"
  # The live position check: `okx_probe spec` emits the venue's quoted `"ctVal": "10"`; the old sed read '?' and the
  # whole comparison silently printed `position unavailable` for every seat (2026-12-19). A stub probe answers
  # equity/spec/position, a stub systemctl names up/nes active and dna inactive: up and nes must print the venue vs
  # ledger comparison, dna must be skipped (its runtime state is the last session's), and a near-cap seat warns.
  scratch4=$(mktemp -d)
  printf 'engine:\n  symbol: UP-USDT-SWAP\n  max_exposure_usd: 120\n' > "$scratch4/live-up.yaml"
  printf 'RELAY_MARKET_LISTEN=127.0.0.1:8765\nRELAY_ORDER_LISTEN=127.0.0.1:8766\nRELAY_INSTRUMENT=UP-USDT-SWAP\n' > "$scratch4/live-up.env"
  printf 'engine:\n  symbol: NES-USDT-SWAP\n  max_exposure_usd: 100\n' > "$scratch4/live-nes.yaml"
  printf 'RELAY_MARKET_LISTEN=127.0.0.1:8767\nRELAY_ORDER_LISTEN=127.0.0.1:8768\nRELAY_INSTRUMENT=NES-USDT-SWAP\n' > "$scratch4/live-nes.env"
  printf 'engine:\n  symbol: DNA-USDT-SWAP\n  max_exposure_usd: 60\n' > "$scratch4/live-dna.yaml"
  printf 'RELAY_MARKET_LISTEN=127.0.0.1:8775\nRELAY_ORDER_LISTEN=127.0.0.1:8776\nRELAY_INSTRUMENT=DNA-USDT-SWAP\n' > "$scratch4/live-dna.env"
  printf 'up\nnes\ndna\n' > "$scratch4/seats"
  printf 'RELAY_ORDER_VENUE=wss://ws.okx.com:8443/ws/v5/private\n' > "$scratch4/live.env"
  printf 'max_total_ceiling_usd: 750\nmax_ceiling_to_equity: 1.5\n' > "$scratch4/account_policy.yaml"
  make_ready_stub "$scratch4"
  mkdir -p "$scratch4/runtime"
  printf '{"pid": 999999999, "position_units": 10000000, "orders_sent": 5000, "max_orders": 200000, "target_notional_usd": 34.4, "mid": 0.02468}\n' > "$scratch4/runtime/runtime-up.json"
  printf '{"pid": 999999998, "position_units": -20000000, "orders_sent": 170000, "max_orders": 200000, "target_notional_usd": 8.6, "mid": 0.023}\n' > "$scratch4/runtime/runtime-nes.json"
  printf '{"pid": 999999997, "position_units": 150000000, "orders_sent": 543, "max_orders": 3000}\n' > "$scratch4/runtime/runtime-dna.json"
  cat > "$scratch4/probe.py" <<'PY'
#!/usr/bin/env python3
import os, sys
cmd = sys.argv[1] if len(sys.argv) > 1 else ""
inst = sys.argv[2] if len(sys.argv) > 2 else os.environ.get("INST_ID", "")
if cmd == "equity":
    print('{"cmd": "equity", "eq": "1000"}')
elif cmd == "spec":
    print('{"cmd": "spec", "ctVal": "10", "ctValCcy": "X", "instId": "%s", "instIdCode": 1, "lotSz": 1.0, '
          '"minSz": 1.0, "tickSz": 0.0001, "tickText": "0.0001"}' % inst)
elif cmd == "position":
    if inst == "UP-USDT-SWAP":
        print('{"cmd": "position", "instId": "UP-USDT-SWAP", "rows": [{"pos": "1"}]}')
    elif inst == "NES-USDT-SWAP":
        print('{"cmd": "position", "instId": "NES-USDT-SWAP", "rows": [{"pos": "-2"}]}')
    else:
        print('{"cmd": "position", "instId": "%s", "rows": []}' % inst)
PY
  cat > "$scratch4/systemctl" <<'PY'
#!/usr/bin/env python3
import sys
args = sys.argv[1:]
text = " ".join(args)
if text.startswith("show -p ActiveState --value "):
    print("active" if args[-1] in ("toyquant-live@up", "toyquant-live@nes") else "inactive")
elif text.startswith("show -p NRestarts --value "):
    print("0")
elif text.startswith("show toyquant-report.service"):
    print("ActiveState=inactive Result=success ExecMainStatus=0 NRestarts=0")
PY
  chmod +x "$scratch4/systemctl"
  ETC_DIR=$scratch4 RUNTIME_DIR=$scratch4/runtime SEAT_READY=$scratch4/seat_ready.py POLICY=$scratch4/account_policy.yaml \
    SYSTEMCTL=$scratch4/systemctl JOURNALCTL=/bin/echo RUNUSER=env PROBE=$scratch4/probe.py \
    bash "$0" > "$scratch4/out.txt" 2> "$scratch4/err.txt"
  for needle in \
    "seat up: venue +1 contract(s) = +10000000 units, ledger +10000000 units, position_break=+0 status=ok heartbeat_tolerance=+-2780000000 units (2 clips x 139 ct)" \
    "seat nes: venue -2 contract(s) = -20000000 units, ledger -20000000 units, position_break=+0 status=ok heartbeat_tolerance=+-740000000 units (2 clips x 37 ct)" \
    "== per-seat recon split (position per seat; equity [RECON] is account-level shared)" \
    "seat up: position_recon=ok (venue=ledger); equity:" \
    "seat dna: skipped (unit inactive; runtime state is the last session's, not a live position)" \
    "seat up: cap 5000/200000 wire orders (2.5%" \
    "seat nes: cap 170000/200000 wire orders (85.0%"; do
    if ! grep -qF "$needle" "$scratch4/out.txt"; then
      echo "self-test: missing live-position needle '$needle'" >&2; cat "$scratch4/out.txt" >&2; rm -rf "$scratch4"; return 1
    fi
  done
  if ! grep -q "session cap at 85.0% (170000/200000)" "$scratch4/err.txt"; then
    echo "self-test: the 80% cap warning did not fire" >&2; cat "$scratch4/err.txt" >&2; rm -rf "$scratch4"; return 1
  fi
  if grep -q "cap at 2.5%" "$scratch4/err.txt"; then
    echo "self-test: a 2.5% cap warned" >&2; cat "$scratch4/err.txt" >&2; rm -rf "$scratch4"; return 1
  fi
  # A live break is named on stderr as a warning (not a failure): the ledger side is the last heartbeat's.
  printf '{"pid": 999999998, "position_units": 0, "orders_sent": 5000, "max_orders": 200000, "target_notional_usd": 8.6, "mid": 0.023}\n' > "$scratch4/runtime/runtime-nes.json"
  ETC_DIR=$scratch4 RUNTIME_DIR=$scratch4/runtime SEAT_READY=$scratch4/seat_ready.py POLICY=$scratch4/account_policy.yaml \
    SYSTEMCTL=$scratch4/systemctl JOURNALCTL=/bin/echo RUNUSER=env PROBE=$scratch4/probe.py \
    bash "$0" > "$scratch4/out2.txt" 2> "$scratch4/err2.txt"
  if ! grep -q "seat nes: live position break (venue -20000000 units vs ledger 0)" "$scratch4/err2.txt"; then
    echo "self-test: a live position break was not warned" >&2; cat "$scratch4/err2.txt" >&2; rm -rf "$scratch4"; return 1
  fi
  if ! grep -qF "position_break=-20000000 status=break heartbeat_tolerance=+-740000000 units (2 clips x 37 ct)" "$scratch4/out2.txt"; then
    echo "self-test: a live position break did not print status=break with its heartbeat tolerance" >&2; cat "$scratch4/out2.txt" >&2; rm -rf "$scratch4"; return 1
  fi
  if ! grep -q "within heartbeat tolerance" "$scratch4/err2.txt"; then
    echo "self-test: a break inside the 2-clip heartbeat tolerance was not labelled within tolerance" >&2; cat "$scratch4/err2.txt" >&2; rm -rf "$scratch4"; return 1
  fi
  if ! grep -q "position_recon=break_within_heartbeat_tolerance" "$scratch4/out2.txt"; then
    echo "self-test: the per-seat recon split did not label the within-tolerance break" >&2; cat "$scratch4/out2.txt" >&2; rm -rf "$scratch4"; return 1
  fi
  rm -rf "$scratch4"
  echo "seat_inventory self-test OK (clean pair status $status, missing file status $status2, --facts reads the seat's own instrument, the equity refusal at 2.2x and its pass at 1.1x, the quoted-ctVal live position, inactive-seat skip and the 80% cap warning)"
  return 0
}

if [ "${1:-}" = "--facts" ]; then
  # One seat's facts, so a per-seat action asks the seat rather than the shared file: `RELAY_INSTRUMENT` lives in
  # `live-<seat>.env`. The venue is the account's, so it is inherited from `live.env` unless the seat names it.
  seat=${2:-}
  [ -n "$seat" ] || { echo "seat_inventory: --facts needs a seat" >&2; exit 2; }
  envfile="$ETC_DIR/live-$seat.env"
  unit="$UNIT_PREFIX@$seat"
  [ -f "$envfile" ] || { echo "seat_inventory: $envfile is missing" >&2; exit 1; }
  echo "seat=$seat"
  echo "instrument=$(env_value "$envfile" RELAY_INSTRUMENT)"
  echo "market_port=$(env_value "$envfile" RELAY_MARKET_LISTEN)"
  echo "order_port=$(env_value "$envfile" RELAY_ORDER_LISTEN)"
  venue=$(env_value "$envfile" RELAY_ORDER_VENUE)
  [ -n "$venue" ] || venue=$(env_value "$ETC_DIR/live.env" RELAY_ORDER_VENUE)
  live=$(env_value "$envfile" RELAY_ORDER_LIVE)
  [ -n "$live" ] || live=$(env_value "$ETC_DIR/live.env" RELAY_ORDER_LIVE)
  echo "venue=$venue"
  echo "live=$live"
  echo "unit=$unit"
  # The engine's own shape, from the seat's yaml: what a flag change actually armed (the UP canary's question was "is
  # the jump cooldown on", and the answer lives here -- the 2026-12-07 arming-state check).
  cfg="$ETC_DIR/live-$seat.yaml"
  echo "engine_signal_mode=$(yaml_number "$cfg" signal_mode)"
  echo "engine_jump_window_ms=$(yaml_number "$cfg" jump_window_ms)"
  echo "engine_jump_bps=$(yaml_number "$cfg" jump_bps)"
  echo "engine_jump_bps_per_tick=$(yaml_number "$cfg" jump_bps_per_tick)"
  echo "engine_jump_cooldown_ms=$(yaml_number "$cfg" jump_cooldown_ms)"
  echo "engine_base_spread_ticks=$(yaml_number "$cfg" base_spread_ticks)"
  echo "engine_order_size=$(yaml_number "$cfg" order_size)"
  echo "engine_inventory_limit=$(yaml_number "$cfg" inventory_limit)"
  exit 0
fi

if [ "${1:-}" = "--self-test" ]; then self_test; exit $?; fi

CEILING_FILE=$(mktemp)
trap 'rm -f "$CEILING_FILE"' EXIT
printf '%-6s %-14s %8s %-15s %-15s %-22s %-24s %s\n' \
  seat instrument ceiling market order unit state 'last [RECON] at=end'

if [ -f "$ETC_DIR/seats" ]; then
  for seat in $(sed -e 's/#.*//' -e 's/[[:space:]]//g' "$ETC_DIR/seats" | grep -v '^$'); do
    print_seat "$seat" "$ETC_DIR/live-$seat.yaml" "$ETC_DIR/live-$seat.env" "$UNIT_PREFIX@$seat"
  done
else
  echo "seats: no $ETC_DIR/seats -- no named seats"
fi
# A yaml with no env beside it is a retired seat's file, not a seat (`seat_files.py`'s own rule): the writer's ceiling
# budget stopped counting it (`f07f53e`), and it is named here so the operator's cleanup is a list rather than a memory
# (owner B7: the host orphan cleanup; the 2026-12-07 live batch left live-1.yaml with no live-1.env).
for cfg in "$ETC_DIR"/live*.yaml; do
  [ -f "$cfg" ] || continue
  [ -f "${cfg%.yaml}.env" ] && continue
  warn "$cfg has no $(basename "${cfg%.yaml}.env") beside it -- a retired seat's file, not a seat (removal is the operator's call)"
done
# The backups older than a day: a cleanup decision, so they are listed and not removed.
old_bak=$(find "$ETC_DIR" -maxdepth 1 -name 'live*.bak*' -mtime +1 2>/dev/null | head -20)
if [ -n "$old_bak" ]; then
  echo "-- backups older than a day (a cleanup decision, not this script's):"
  printf '%s\n' "$old_bak" | sed 's/^/   /'
fi
summary
if [ "$warnings" -gt 0 ]; then
  echo "seat_inventory: $warnings warning(s) above -- a defaulted instrument or instrument code" >&2
fi
# **The table is for a reader; the facts are for a tool.** `seat_activate` checks a seat's effective order leg before
# enabling it, and it asked this action for `seat=<name>` / `venue=` / `live=` lines the table never carried: the live
# pass refused a seat whose own run printed the production venue and `live=1` (measured 2026-12-02 03:49Z). The facts
# mode already answers them; printing it here keeps one source and one format.
echo
echo "-- seat facts"
bash "$0" --facts 1
if [ -f "$ETC_DIR/seats" ]; then
  for seat in $(seats_list); do
    bash "$0" --facts "$seat"
  done
fi

# **What each running engine was started with, not what the next start will read.** The facts above come from the yaml;
# a flag change arms on the next start, so the yaml says what is armed and the process's own argv says what is in force
# -- the two together are the arming-state check. The runtime JSON carries the jump trigger count (`jump_pauses`), not
# the jump flags, so this reads the pid the engine wrote and its `/proc/<pid>/cmdline` (world-readable); `--schedule=`
# is printed as the rows it carries because the all-day seats' sizes live there rather than in `--order-size=`.
# Measured 2026-12-09: the jump flags and the 1.5x DNA sizes were rendered at 13:52Z and the seats restarted at 14:51-58Z;
# this is the read that says the restart took.
echo
echo "== the running engines' own flags (started with, not the yaml)"
for seat in $(seats_list); do
  runtime="$RUNTIME_DIR/runtime-$seat.json"
  if [ ! -f "$runtime" ]; then
    echo "seat $seat: no runtime state (the engine has not run since its last render)"
    continue
  fi
  pid=$(python3 -c 'import json, sys
try:
    print(json.load(open(sys.argv[1])).get("pid", ""))
except Exception:
    print("")' "$runtime" 2>/dev/null)
  if [ -z "$pid" ] || [ ! -r "/proc/$pid/cmdline" ]; then
    echo "seat $seat: runtime pid '${pid:-none}' is not a live process"
    continue
  fi
  # The keys the inventory exists to prove are on the running process: the risk/clock pair the seats are read by, the
  # schedule, and the v2 state machine's keys + the owner's order cap. A key this pattern omits is a key the same
  # render's verification cannot see (found 2026-12-10: the #4 `depth-depletion-*` and `venue-max-orders` were
  # invisible while the seats carried them).
  flags=$(tr '\0' '\n' < "/proc/$pid/cmdline" \
          | grep -E '^--(jump-window-ms|jump-bps|jump-bps-per-tick|jump-cooldown-ms|order-size|inventory-limit|schedule|depth-depletion-pct|depth-depletion-ticks|depth-depletion-ttl-ms|venue-max-orders|venue-max-notional)=' \
          | paste -sd' ' -) || flags=""
  echo "seat $seat pid $pid: ${flags:-none of the checked flags is on its command line}"
done

# **The live break, not the window-end one.** `[RECON] at=end` is written only when a session ends, so a fill the engine
# never heard (a market-feed gap) stays invisible until the close. This reads the venue's position and the engine's own
# runtime ledger side by side, in the engine's unit (contracts x ctVal x 1e6), so an inventory read can catch a break
# while the window is still open. Read-only: one position GET and one spec GET a seat.
echo
echo "== live position: the venue vs the engine's runtime ledger"
recon_split_file=$(mktemp)
trap 'rm -f "$recon_split_file"' EXIT
for seat in $(seats_list); do
  runtime="$RUNTIME_DIR/runtime-$seat.json"
  cfg="$ETC_DIR/live-$seat.yaml"
  envfile="$ETC_DIR/live-$seat.env"
  instrument=$(yaml_number "$cfg" symbol)
  [ -n "$instrument" ] || instrument=$(env_value "$envfile" RELAY_INSTRUMENT)
  live_state=$("$SYSTEMCTL" show -p ActiveState --value "toyquant-live@$seat" 2>/dev/null || true)
  if [ "$live_state" != "active" ]; then
    # The runtime state is written at the last heartbeat and there is no post-wind-down snapshot: an inactive seat's
    # `position_units` is the last session's, not a live position (2026-12-19: DNA's 18:00 close left 150M units in the
    # file beside a flat venue). Comparing it would read as a break every night the seat is asleep.
    echo "seat $seat: skipped (unit ${live_state:-unknown}; runtime state is the last session's, not a live position)"
    continue
  fi
  if [ ! -f "$runtime" ] || [ -z "$instrument" ]; then
    echo "seat $seat: no runtime state or instrument"
    continue
  fi
  ledger_units=$(python3 -c 'import json, sys
try:
    print(json.load(open(sys.argv[1])).get("position_units", ""))
except Exception:
    print("")' "$runtime" 2>/dev/null)
  venue_contracts=$(INST_ID="$instrument" probe_get position \
                    | sed -n 's/.*"pos": *"\(-\{0,1\}[0-9.]*\)".*/\1/p' | head -1)
  # `okx_probe spec` emits the venue's JSON with the string `"ctVal": "10"` (plus a plain `ctVal 10` line after it):
  # the old pattern expected an unquoted number, so it read '?' for all three seats and the live-position row silently
  # became `position unavailable` (2026-12-19; the comment above blamed the probe). The optional quote accepts both
  # spellings, so a numeric ctVal from another venue would still read.
  ct_val=$(probe_get spec "$instrument" \
           | sed -n 's/.*"ctVal": *"\{0,1\}\([0-9.eE+-]*\)"\{0,1\}.*/\1/p' | head -1)
  if [ -z "$ledger_units" ] || [ -z "$venue_contracts" ] || [ -z "$ct_val" ]; then
    echo "seat $seat: position unavailable (ledger '${ledger_units:-?}' venue '${venue_contracts:-?}' ctVal '${ct_val:-?}')"
    continue
  fi
  # Heartbeat tolerance: the ledger side is the runtime state written at the last heartbeat, so during active fills a
  # difference of one or two opening clips is a read in flight, not a book error (measured 2027-01-01: UP +144/+290 ct
  # and AEON -618 ct between heartbeats, both 0 on re-read). Tolerance = 2 clips, clip = round(target_notional/(mid*ctVal))
  # from the same runtime state; unknown target/mid leaves the tolerance unlabelled rather than guessing one.
  clip_ct=$(python3 -c 'import json, sys
try:
    d = json.load(open(sys.argv[1])); n0 = float(d.get("target_notional_usd", 0) or 0); m = float(d.get("mid", 0) or 0)
    c = float(sys.argv[2]) if len(sys.argv) > 2 and sys.argv[2] else 0.0
    print(int(n0 / (m * c) + 0.5) if n0 > 0 and m > 0 and c > 0 else 0)
except Exception:
    print(0)' "$runtime" "$ct_val" 2>/dev/null)
  clip_ct=${clip_ct:-0}
  if [ "$clip_ct" -ge 1 ] 2>/dev/null; then
    tol_units=$(awk -v c="$clip_ct" -v ct="$ct_val" 'BEGIN { printf "%.0f", 2 * c * ct * 1e6 }')
    tol_label="heartbeat_tolerance=+-${tol_units} units (2 clips x ${clip_ct} ct)"
  else
    tol_units=0
    tol_label="heartbeat_tolerance=unknown (no target_notional/mid in runtime)"
  fi
  # A break is a warning, not a failure: the ledger side is the last heartbeat's runtime state, so a fill that arrived
  # since that beat reads as a break until the next one. A break that persists across two reads is the finding; a
  # `status=ok` is the normal read.
  venue_units=$(printf '%s %s\n' "$venue_contracts" "$ct_val" | awk '{printf "%.0f", $1 * $2 * 1e6}')
  ledger_int=$(printf '%s\n' "$ledger_units" | awk '{printf "%.0f", $1}')
  break_int=$((venue_units - ledger_int))
  pos_status=break
  [ "$break_int" -eq 0 ] && pos_status=ok
  printf 'seat %s: venue %+.0f contract(s) = %+.0f units, ledger %+.0f units, position_break=%+.0f status=%s %s\n' \
    "$seat" "$venue_contracts" "$venue_units" "$ledger_units" "$break_int" "$pos_status" "$tol_label"
  if [ "$venue_units" = "$ledger_int" ]; then
    printf 'seat %s: position_recon=ok (venue=ledger);\n' "$seat" >> "$recon_split_file"
  else
    break_abs=$(awk -v v="$venue_units" -v l="$ledger_int" 'BEGIN { d = v - l; printf "%.0f", (d < 0 ? -d : d) }')
    if [ "$tol_units" -gt 0 ] 2>/dev/null && [ "$break_abs" -le "$tol_units" ] 2>/dev/null; then
      printf 'seat %s: position_recon=break_within_heartbeat_tolerance (%s <= %s units);\n' "$seat" "$break_abs" "$tol_units" >> "$recon_split_file"
      warn "seat $seat: live position break (venue ${venue_units} units vs ledger ${ledger_int}); within heartbeat tolerance (+-${tol_units} units = 2 clips) -- runtime state is the last heartbeat's; re-read before acting"
    else
      printf 'seat %s: position_recon=break (%s units; > tolerance %s);\n' "$seat" "$break_abs" "$tol_units" >> "$recon_split_file"
      warn "seat $seat: live position break (venue ${venue_units} units vs ledger ${ledger_int}); ${tol_label#heartbeat_tolerance=} -- runtime state is the last heartbeat's; re-read before acting"
    fi
  fi
  # Cap headroom: the adapter's session cap latches the seat off for the rest of the process (no reset), so show the
  # wire-order budget used and warn at 80% -- a warning before the latch, not a failure and not a cap change.
  cap_line=$(python3 -c 'import json, sys
try:
    d = json.load(open(sys.argv[1]))
    print(int(d.get("orders_sent", 0) or 0), int(d.get("max_orders", 0) or 0))
except Exception:
    print("")' "$runtime" 2>/dev/null)
  read -r sent cap <<< "$cap_line" || true
  case "${sent:-}${cap:-}" in
    ''|*[!0-9]*) ;;
    *)
      if [ "$cap" -gt 0 ]; then
        pct=$(awk -v s="$sent" -v c="$cap" 'BEGIN { printf "%.1f", 100.0 * s / c }')
        echo "seat $seat: cap $sent/$cap wire orders ($pct% of the session budget; a hit latches the seat for this process)"
        if awk -v s="$sent" -v c="$cap" 'BEGIN { exit !(s >= 0.8 * c) }'; then
          warn "seat $seat: session cap at $pct% ($sent/$cap); the latch is terminal for this process -- raise the cap and restart at a boundary, or gain a reset"
        fi
      fi ;;
  esac
done

# **Per-seat recon split.** The position reconciliation above is per seat (venue position vs that seat's runtime
# ledger); the engine's `[RECON] at=end` equity line compares the venue's *shared account* equity with one seat's
# session ledger, so on a multi-seat account it carries the other seat's PnL and funding (measured 2026-12-31:
# AEON's -3.86 break was the shared-account PnL of the other seat, explained in W3). Print the two codes separately so
# an account-level equity break is never read as a seat position fault; attribution of the equity break to seats is a
# report-time job (`deploy/daily_report.py`), not a live-position alarm.
echo
echo "== per-seat recon split (position per seat; equity [RECON] is account-level shared)"
for seat in $(seats_list); do
  pos=$(grep -F "seat $seat: " "$recon_split_file" 2>/dev/null | tail -1) || pos=""
  [ -n "$pos" ] || pos="seat $seat: position_recon=skipped (unit inactive or runtime unavailable);"
  echo "$pos equity: $(last_recon "toyquant-live@$seat")"
done
echo "note: position_recon is the seat's own book check; [RECON] equity_break_usd is shared-account (other seat PnL + funding) and is not a seat position fault. A break within heartbeat_tolerance is a read in flight; two consecutive reads beyond it is the finding."

# **The question a launch actually asks.** The table above says what the host carries; this says whether each seat
# could open its window right now, by the same script the unit's ExecCondition runs: the L4 floor row (2026-12-06: a
# host one deploy behind, the gate exited 255 and the window never opened), the order instrument code against the
# venue's spec (that day's second failure: DNA inherited UP's code and 148 of 166 orders came back `51006`), and the
# one symbol the engine and the relay must both name.
echo
echo "== seat readiness (the unit's own pre-window check)"
if [ -x "$SEAT_READY" ]; then
  for seat in $(seats_list); do
    row=$("$SEAT_READY" --seat "$seat" --report 2>&1) || true
    echo "$row"
    case "$row" in
      *status=ready*) ;;
      *status=skip*) echo "seat_inventory: seat $seat could not be verified (the window will decide)" >&2 ;;
      *) fail "seat $seat is NOT ready for its window: $row" ;;
    esac
  done
else
  echo "seat_inventory: $SEAT_READY is absent -- the pre-window checks did not run"
fi

# **Did the window's mail actually run?** The question the owner asked on 2026-12-06, after a window closed with no
# report: the report is one unit for every seat (`toyquant-report.service`, fired by a timer after each possible close),
# so its last ending and the last row each seat's ledger carries are the evidence that a window was reported.
echo
echo "== the window ledger (the last reported window a seat)"
for seat in $(seats_list); do
  ledger="$REPO_DIR/data/runtime/window_ledger-$seat.csv"
  if [ -f "$ledger" ] && [ "$(wc -l < "$ledger")" -ge 2 ]; then
    echo "seat $seat: $(tail -n 1 "$ledger")"
  else
    echo "seat $seat: no reported window yet (no row in $ledger)"
  fi
done
echo
echo "== the report unit (one for every seat)"
printf '   %s\n' "$("$SYSTEMCTL" show toyquant-report.service -p ActiveState -p Result -p ExecMainStatus -p NRestarts 2>/dev/null | tr '\n' ' ')"
"$JOURNALCTL" -u toyquant-report.service -n 4 --utc --no-pager -q 2>/dev/null | sed 's/^/   /' || true

if [ "$problems" -ne 0 ]; then
  echo "seat_inventory: $problems problem(s)" >&2
  exit 1
fi
echo "seat_inventory: OK"
