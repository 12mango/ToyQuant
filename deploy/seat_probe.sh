#!/usr/bin/env bash
# Probe one seat's startup off-window: bounded, repeatable, and it says which step the start stopped on.
#
# The failure this exists for: measured 2026-11-29, the NES seat's engine printed `[Mode]` at 13:49:42 and nothing else
# until the unit was stopped at 15:32:26 and SIGKILLed (`ExecMainStatus=9`) -- no `[RECON]`, no end-of-run lines, an
# empty order record. A start that hangs cannot be diagnosed from a journal that is silent, so the engine now prints
# `[START] step=...` before each potentially blocking step, and this script runs that start for a few seconds and reads
# the lines back: the last step printed is the step that held it.
#
# Four guards, because a probe is a live session for a few seconds:
#   * never between 13:25 and 15:35 UTC -- the window's own safety margin;
#   * never beside a running instance of the seat (a second engine on one relay is not a probe);
#   * only a seat whose clip is one contract, and the probe forces the run's ceiling down to `PROBE_CEILING` (50 USD)
#     whatever the seat's file says -- a probe is one contract against a small ceiling, so it cannot be aimed at the main
#     seat by mistake. The main seat's shape is ten contracts against a 160 USD ceiling since the owner funded the `w50b`
#     geometry (2026-11-30); the clip is the discriminator that cannot be overridden, and the ceiling is an override
#     rather than a refusal because a seat's ceiling is a risk number the owner moves. Measured 2026-11-30, `--ops seats`
#     reads the NES seat at **40 USD**, so the refusal this replaces was not what kept the probe off that seat -- an
#     earlier draft of this comment said it was, and the measurement is what corrected it. Forcing the number keeps the
#     guard's own constraint (a probe never carries more than 50 USD) and drops the half that must not decide whether a
#     seat can be diagnosed;
#   * the config is read as the service user, because the 13:30 failure was an identity failure and a probe run as root
#     would not reproduce it.
#
# The account's *environment* is part of that identity, and it is not three variables. Measured on 2026-11-29, three
# probe runs died in the engine's first second: HOME left at root's (the engine builds `$HOME/logs`), `runuser -l`
# refused beside `-u` by this util-linux, and finally `logs` is resolved against the process's *cwd* (or
# `TOYQUANT_ROOT`), so a run started from the SSH account's home died on `failed to create log directory
# <the account's home>/logs: Permission denied` while the unit, with `WorkingDirectory=/opt/toyquant`, never does. The
# engine is therefore started by `systemd-run` with the unit's own `--uid`, `--working-directory` and `StateDirectory`,
# because the environment a unit gives its process is systemd's business and a hand-built copy is a fourth defect waiting.
#
#   sudo bash /opt/toyquant/deploy/seat_probe.sh nes 2
#   bash deploy/seat_probe.sh --self-test
set -u

ETC_DIR=${ETC_DIR:-/etc/toyquant}
UNIT_PREFIX=${UNIT_PREFIX:-toyquant-live}
RELAY_PREFIX=${RELAY_PREFIX:-toyquant-relay}
SERVICE_USER=${SERVICE_USER:-toyquant}
SYSTEMCTL=${SYSTEMCTL:-systemctl}
RUNUSER=${RUNUSER-runuser}
BINARY=${BINARY:-/opt/toyquant/toy_quant}
FLAGS_TOOL=${FLAGS_TOOL:-/opt/toyquant/tools/live/live_config.py}
PROBE_RECORD=${PROBE_RECORD:-/tmp/toyquant-probe}
# The ceiling the probe's own run carries, whatever the seat's file says. It is a cap, not a copy: a seat at 100 USD and a
# seat at 40 both run at 50 or below here.
PROBE_CEILING=${PROBE_CEILING:-50}
# The reader the probe prints the record with, so the prices and reasons a few seconds of session produced reach the job
# log instead of a file on a host nobody reads. The path is the ops action's own staging name: `ops.yml` copies
# `deploy/order_summary.py` to `/tmp/toyquant-order-summary.py` for the `orders` action, and the deploy does not ship it to
# `/opt/toyquant/deploy` -- measured 2026-11-30, the first version looked there, found nothing, and printed no record at
# all, which reads as a session with no rows rather than as a missing reader.
SUMMARY_TOOL=${SUMMARY_TOOL:-/tmp/toyquant-order-summary.py}
PORT_WAIT_S=${PORT_WAIT_S:-20}
NOW_UTC=${NOW_UTC:-}

clock_hhmm() { echo "${NOW_UTC:-$(date -u '+%H:%M')}"; }

# The account, with the environment the unit gives it. `runuser -u` alone keeps root's HOME; `runuser -l` cannot be
# combined with `-u`; and the engine builds `$HOME/logs` at startup, which is why HOME is the state directory the unit
# declares (`StateDirectory=toyquant`, `/var/lib/toyquant`, owned by the account) rather than the passwd home -- the
# first two probe runs died at exactly that line.
WORK_DIR=${WORK_DIR:-/opt/toyquant}
SYSTEMD_RUN=${SYSTEMD_RUN:-systemd-run}
as_user() {
    printf '%s\n' "$RUNUSER -u $SERVICE_USER --"
}
engine_cmd() {
    # The unit's own context, from systemd: the uid, the working directory `logs` resolves against, and the state
    # directory the record prefix lives in. A hand-built `env` copy was tried and was wrong three times in one session.
    printf '%s\n' "$SYSTEMD_RUN --quiet --pipe --wait --collect --uid=$SERVICE_USER --gid=$SERVICE_USER" \
        "--working-directory=$WORK_DIR --property=StateDirectory=toyquant --unit=toyquant-probe-$1"
}

# The window's margin, in whole minutes: 13:25 -> 805, 15:35 -> 935.
in_window() {
    local hhmm minutes h m
    hhmm=$(clock_hhmm)
    h=${hhmm%%:*}; m=${hhmm##*:}
    case "$h$m" in *[!0-9]*) echo "seat_probe: cannot read a UTC clock from '$hhmm'" >&2; return 2 ;; esac
    minutes=$((10#$h * 60 + 10#$m))
    [ "$minutes" -ge 805 ] && [ "$minutes" -le 935 ]
}

# The engine's flags, with the four this probe owns: a session of N seconds, a record prefix that is not the day's, the
# ceiling, and the seat's repricing suppression. Everything else is the seat's own, including `--live-orders` and
# `--starting-cash venue`, which are the path under test.
#
# Why the suppression is zeroed: `--advance-debounce-ms` holds the second advance until that much book time has passed, and
# the seat's 40,000 means a probe of a few seconds never reaches its first order -- measured 2026-11-30, the NES engine
# started at 13:30:02 and its first submission left at 13:30:36. A probe whose question is "what price does this seat send"
# (the question the venue's fifteen `51006` refusals left open) needs the quote, and the debounce changes *when* a quote is
# sent, not how it is priced: mid plus the seat's spread ticks.
rewrite_flags() {
    local flags=$1 seconds=$2 out="" token
    for token in $flags; do
        case "$token" in
            --ws-seconds=*|--ws-seconds|--record-orders=*|--max-exposure-usd=*|--advance-debounce-ms=*) continue ;;
            *) out="$out $token" ;;
        esac
    done
    echo "$out --ws-seconds=$seconds --record-orders=$PROBE_RECORD --max-exposure-usd=$PROBE_CEILING --advance-debounce-ms=0"
}

# The one flag a probe refuses to run without: one contract a clip. The ceiling is not refused but capped, in
# `rewrite_flags`, and the substitution is said out loud here so the log carries both numbers.
guard_flags() {
    local flags=$1 size ceiling
    size=$(echo "$flags" | tr ' ' '\n' | sed -n 's/^--order-size=//p' | tail -1)
    ceiling=$(echo "$flags" | tr ' ' '\n' | sed -n 's/^--max-exposure-usd=//p' | tail -1)
    if [ "$size" != "10000000" ]; then
        echo "seat_probe: this seat's clip is '${size:-unset}' units; a probe runs one contract (10000000)" >&2
        return 1
    fi
    if [ -z "$ceiling" ]; then
        echo "seat_probe: the seat names no ceiling; the probe's run carries --max-exposure-usd=$PROBE_CEILING"
    elif [ "$ceiling" -gt "$PROBE_CEILING" ] 2>/dev/null; then
        echo "seat_probe: ceiling ${ceiling} USD -> ${PROBE_CEILING} USD for the probe's own run"
    fi
}

# Wait for a listener *without connecting to it*. Measured 2026-11-29: the first version tested readiness with
# `/dev/tcp`, and both sockets in this relay are served by a **single accept** -- so the readiness test itself was the
# engine's connection: the order channel accepted the test socket, read nothing, and printed `done ... replies=0`, while
# the market accept raised `the engine closed before the opening handshake`. The engine and the relay were both correct;
# the probe consumed their clients. `ss` reads the kernel's listen table and consumes nothing.
wait_port() {
    local port=$1 tries=$((PORT_WAIT_S * 5)) i
    for i in $(seq 1 "$tries"); do
        if command -v ss >/dev/null 2>&1; then
            if ss -ltn "sport = :$port" 2>/dev/null | grep -q LISTEN; then return 0; fi
        else
            # Without `ss` there is no way to look without connecting; the engine's own connect is then the only test,
            # and the relay's single accept makes that test destructive -- so the wait degrades to a fixed pause.
            sleep 2
            return 0
        fi
        sleep 0.2
    done
    return 1
}

probe_seat=""
stop_probe_relay() {
    [ -n "$probe_seat" ] || return 0
    "$SYSTEMCTL" stop "$RELAY_PREFIX@$probe_seat" >/dev/null 2>&1 || true
}

probe() {
    local seat=$1 seconds=$2 yaml envfile flags log status market_port order_port last_step record
    case "$seat" in ''|*[!a-z0-9]*) echo "seat_probe: '$seat' is not a seat name" >&2; return 2 ;; esac
    case "$seconds" in ''|*[!0-9]*) echo "seat_probe: '$seconds' is not a number of seconds" >&2; return 2 ;; esac
    if [ "$seconds" -lt 1 ] || [ "$seconds" -gt 30 ]; then
        echo "seat_probe: the probe runs 1 to 30 seconds; '$seconds' is outside that" >&2
        return 2
    fi
    if in_window; then
        echo "seat_probe: refusing at $(clock_hhmm) UTC -- a probe never runs inside 13:25-15:35" >&2
        return 3
    fi
    yaml="$ETC_DIR/live-$seat.yaml"
    envfile="$ETC_DIR/live-$seat.env"
    for file in "$yaml" "$envfile"; do
        [ -f "$file" ] || { echo "seat_probe: $file is missing" >&2; return 1; }
    done
    if "$SYSTEMCTL" is-active --quiet "$UNIT_PREFIX@$seat" 2>/dev/null; then
        echo "seat_probe: $UNIT_PREFIX@$seat is running; a probe starts nothing beside a session" >&2
        return 1
    fi
    # The identity under test: the flags are rendered as the account the unit runs as, so a file it cannot read is this
    # script's first failure rather than a start loop on the host.
    if ! flags=$($(as_user) python3 "$FLAGS_TOOL" --flags "$yaml" 2>&1); then
        echo "seat_probe: the service user cannot render $yaml:" >&2
        echo "$flags" >&2
        return 1
    fi
    guard_flags "$flags" || return 1
    flags=$(rewrite_flags "$flags" "$seconds")
    # Which venue this probe dials, and which endpoints it used. The venue is an env fact (`RELAY_ORDER_VENUE`, read by
    # the relay) and the endpoints are the seat's own two ports; a probe that cannot name all three leaves the next
    # reader guessing which book the prices came from, which is what the fifteen `51006` refusals cost on 2026-11-30.
    venue=$(sed -n 's/^RELAY_ORDER_VENUE=//p' "$ETC_DIR/live.env" "$envfile" 2>/dev/null | tail -1)
    order_endpoint=$(printf '%s\n' "$flags" | tr ' ' '\n' | sed -n 's/^--venue-endpoint=//p' | tail -1)
    market_endpoint=$(printf '%s\n' "$flags" | tr ' ' '\n' | sed -n 's/^--ws-endpoint=//p' | tail -1)
    echo "seat_probe: venue=${venue:-?} market_endpoint=${market_endpoint:-?} order_endpoint=${order_endpoint:-?}"
    if [ -z "$venue" ]; then
        echo "seat_probe: refused -- neither live.env nor $envfile names RELAY_ORDER_VENUE, so the probe cannot say which" \
             "venue it dials; a price with no venue is not a reading" >&2
        return 1
    fi
    # The env's order port and the config's order endpoint have to be the same address: the seat's file names the relay
    # it listens on and the yaml names the relay the engine dials, so a mismatch is one of the two left stale by a move.
    order_port_env=$(sed -n 's/^RELAY_ORDER_LISTEN=.*:\([0-9][0-9]*\)$/\1/p' "$envfile" | tail -1)
    if [ -n "$order_port_env" ] && [ -n "$order_endpoint" ]; then
        case "$order_endpoint" in
            *":$order_port_env") : ;;
            *) echo "seat_probe: refused -- $envfile listens on $order_port_env for orders while the config dials" \
                    "$order_endpoint; one of the two files is stale" >&2
               return 1 ;;
        esac
    fi
    # A4's half: the seat env and the shared env are two writers of one fact, and a probe that dials one while the
    # account's file names the other is the mixed-venue defect with a reading attached (2026-12-01). Refuse by name.
    shared_venue=$(sed -n 's/^RELAY_ORDER_VENUE=//p' "$ETC_DIR/live.env" 2>/dev/null | tail -1)
    seat_venue=$(sed -n 's/^RELAY_ORDER_VENUE=//p' "$envfile" 2>/dev/null | tail -1)
    if [ -n "$seat_venue" ] && [ -n "$shared_venue" ] && [ "$seat_venue" != "$shared_venue" ]; then
        echo "seat_probe: refused -- $envfile names $seat_venue while live.env names $shared_venue; the order venue is" \
             "the account's, in live.env, and a seat that overrides it dials one market while it is priced on another" >&2
        return 1
    fi
    # And the venue's environment must be the one the live flag names: the live host takes real orders and the demo host
    # refuses them, so a pair that disagrees answers 401 (or places a demo order that never reaches the market).
    venue_host=$(printf '%s' "$venue" | sed 's|^wss\{0,1\}://\([^/:]*\).*|\1|')
    case "$venue_host" in
        *wspap.okx.com*|*wssap.okx.com*) venue_is_live=0 ;;
        *ws.okx.com*) venue_is_live=1 ;;
        *) venue_is_live=? ;;
    esac
    env_live=$(sed -n 's/^RELAY_ORDER_LIVE=//p' "$ETC_DIR/live.env" "$envfile" 2>/dev/null | tail -1)
    if [ -n "$env_live" ] && [ "$venue_is_live" != "?" ] && [ "${env_live,,}" != "$venue_is_live" ]; then
        echo "seat_probe: refused -- RELAY_ORDER_VENUE is $venue (live=$venue_is_live) while RELAY_ORDER_LIVE=$env_live;" \
             "the two names describe different environments" >&2
        return 1
    fi
    echo "seat_probe: seat=$seat seconds=$seconds (off-window, one contract, record=$PROBE_RECORD)"
    "$SYSTEMCTL" start "$RELAY_PREFIX@$seat" || { echo "seat_probe: the relay did not start" >&2; return 1; }
    # The trap must not read a `local`: it runs after `probe` has returned, when `seat` no longer exists.
    probe_seat=$seat
    trap 'stop_probe_relay' EXIT
    market_port=$(sed -n 's/^RELAY_MARKET_LISTEN=.*:\([0-9][0-9]*\)$/\1/p' "$envfile" | tail -1)
    order_port=$(sed -n 's/^RELAY_ORDER_LISTEN=.*:\([0-9][0-9]*\)$/\1/p' "$envfile" | tail -1)
    for port in "$market_port" "$order_port"; do
        [ -n "$port" ] || { echo "seat_probe: $envfile does not name both listen ports" >&2; return 1; }
        if ! wait_port "$port"; then
            echo "seat_probe: nothing listens on 127.0.0.1:$port after ${PORT_WAIT_S}s" >&2
            return 1
        fi
    done
    log=$(mktemp)
    timeout $((seconds + 40)) $(engine_cmd "$$") "$BINARY" ws $flags > "$log" 2>&1
    status=$?
    echo "seat_probe: the engine exited $status"
    grep -E '^\[(START|Mode|RECON|ORDER-LOG|WS|SHUTDOWN|EXECUTION|STRATEGY)' "$log" | sed 's/^/  /' || true
    # The record the probe wrote, read with the tool that was written for its columns: a refusal histogram beside the
    # prices is the answer to "why did the venue refuse us", and a probe that left that file on a host nobody reads would
    # be answering the question and then dropping the answer.
    record="${PROBE_RECORD}_orders.csv"
    if [ ! -f "$record" ]; then
        echo "seat_probe: the engine wrote no record at $record"
    elif [ ! -f "$SUMMARY_TOOL" ]; then
        echo "seat_probe: the record is at $record and its reader ($SUMMARY_TOOL) is missing -- named rather than skipped,"
        echo "            because a probe that prints nothing reads as a session with no rows"
    else
        echo "seat_probe: the record this probe wrote -- $record"
        python3 "$SUMMARY_TOOL" --file "$record" --tail 5 2>&1 | sed 's/^/  /' || true
    fi
    last_step=$(grep -oE 'step=[a-z-]+' "$log" | tail -1 || true)
    if ! grep -q '\[RECON\] baseline' "$log"; then
        echo "seat_probe: FAILED -- the start did not reach [RECON] baseline (last step: ${last_step:-none})" >&2
        tail -5 "$log" >&2
        return 1
    fi
    # The session step is proven by the feed's own line when the binary predates the `[START]` steps: a host still
    # running the previous deploy has no `step=session` line to find, and a probe must not read that as a hang.
    if ! grep -qE 'step=session|\[WS\] connected=1' "$log"; then
        echo "seat_probe: FAILED -- the start reached the ledger but not the feed (last step: ${last_step:-none})" >&2
        return 1
    fi
    echo "seat_probe: OK -- [START] steps through session, [RECON] baseline printed, engine exited $status"
}

self_test() {
    local scratch out status
    scratch=$(mktemp -d)
    # The flag rewrite owns two tokens and passes every other one through, including the ones under test.
    out=$(PROBE_RECORD=/tmp/x rewrite_flags "--live-orders --starting-cash=venue --ws-seconds=7200 --order-size=10000000" 2)
    case "$out" in
        *"--ws-seconds=2"*) ;;
        *) echo "self-test: the rewrite did not add --ws-seconds=2: $out" >&2; rm -rf "$scratch"; return 1 ;;
    esac
    case "$out" in
        *"--ws-seconds=7200"*) echo "self-test: the rewrite kept the old --ws-seconds" >&2; rm -rf "$scratch"; return 1 ;;
    esac
    case "$out" in
        *"--starting-cash=venue"*) ;;
        *) echo "self-test: the rewrite dropped --starting-cash=venue" >&2; rm -rf "$scratch"; return 1 ;;
    esac
    # The clip is the discriminator that refuses; the ceiling is capped instead, and the cap is a constraint of its own
    # (a probe never carries more than `PROBE_CEILING`). Measured 2026-11-30: refusing a seat above 50 USD locked the probe
    # out of the seat it was written for, so the two assertions below are "the cap is what the run carries" and "the clip
    # still refuses".
    guard_flags "--order-size=10000000 --max-exposure-usd=60" > /dev/null 2>&1 \
        || { echo "self-test: a one-contract seat at 60 USD was refused" >&2; rm -rf "$scratch"; return 1; }
    guard_flags "--order-size=20000000 --max-exposure-usd=10" > /dev/null 2>&1 \
        && { echo "self-test: a two-contract clip passed the guard" >&2; rm -rf "$scratch"; return 1; }
    guard_flags "--order-size=10000000 --max-exposure-usd=40" > /dev/null 2>&1 \
        || { echo "self-test: a one-contract, 40 USD seat was refused" >&2; rm -rf "$scratch"; return 1; }
    out=$(PROBE_RECORD=/tmp/x PROBE_CEILING=50 rewrite_flags "--live-orders --order-size=10000000 --max-exposure-usd=100" 2)
    case "$out" in
        *"--max-exposure-usd=50"*) ;;
        *) echo "self-test: the rewrite did not cap the ceiling at 50: $out" >&2; rm -rf "$scratch"; return 1 ;;
    esac
    case "$out" in
        *"--max-exposure-usd=100"*) echo "self-test: the rewrite kept the seat's own ceiling" >&2; rm -rf "$scratch"; return 1 ;;
    esac
    # The suppression is the reason a short probe used to see no orders at all: the seat carries 40,000 and the probe runs
    # seconds, so the rewrite zeroes it and the quote the probe is looking for exists.
    out=$(PROBE_RECORD=/tmp/x PROBE_CEILING=50 rewrite_flags "--order-size=10000000 --advance-debounce-ms=40000" 2)
    case "$out" in
        *"--advance-debounce-ms=0"*) ;;
        *) echo "self-test: the rewrite did not zero the repricing suppression: $out" >&2; rm -rf "$scratch"; return 1 ;;
    esac
    case "$out" in
        *"--advance-debounce-ms=40000"*) echo "self-test: the rewrite kept the seat's own suppression" >&2; rm -rf "$scratch"; return 1 ;;
    esac
    # The window guard refuses inside 13:25-15:35 and allows outside it, with the clock held still.
    ( NOW_UTC=14:00 in_window ) || { echo "self-test: 14:00 UTC was not refused" >&2; rm -rf "$scratch"; return 1; }
    ( NOW_UTC=16:30 in_window ) && { echo "self-test: 16:30 UTC was refused" >&2; rm -rf "$scratch"; return 1; }
    # A probe during the window names the reason before it touches anything.
    NOW_UTC=14:00 SYSTEMCTL=/bin/false bash "$0" testseat 2 > "$scratch/out.txt" 2>&1
    status=$?
    [ "$status" -eq 3 ] || { echo "self-test: the window guard exited $status, not 3" >&2; cat "$scratch/out.txt" >&2; rm -rf "$scratch"; return 1; }
    grep -q 'never runs inside 13:25-15:35' "$scratch/out.txt" \
        || { echo "self-test: the window refusal did not name its rule" >&2; rm -rf "$scratch"; return 1; }
    # The plan is the command the probe would run: systemd's own uid and working directory are in it (the environment
    # a unit gives its process), and `-l` (which this util-linux refuses beside `-u`) is not. The three harness defects
    # of 2026-11-29 are what these assertions are for.
    out=$(bash "$0" --plan 2>&1)
    case "$out" in
        *" -l "*) echo "self-test: the plan still carries -l beside -u" >&2; rm -rf "$scratch"; return 1 ;;
    esac
    case "$out" in
        *"--working-directory=/opt/toyquant"*) ;;
        *) echo "self-test: the plan does not run in the unit's working directory: $out" >&2; rm -rf "$scratch"; return 1 ;;
    esac
    case "$out" in
        *"--uid=toyquant"*) ;;
        *) echo "self-test: the plan does not run as the service user: $out" >&2; rm -rf "$scratch"; return 1 ;;
    esac
    # The readiness wait reads the listen table: a `/dev/tcp` test here is the engine's own connection and the relay
    # serves one accept, so the test would eat the client it was waiting for (measured 2026-11-29, four probe runs).
    if grep -vE '^[[:space:]]*#' "$0" | grep -q -- '/dev/tc[p]'; then
        echo "self-test: the script still connects to test a listener" >&2; rm -rf "$scratch"; return 1
    fi
    if command -v python3 >/dev/null 2>&1; then
        python3 -c 'import socket,time
s=socket.socket(); s.bind(("127.0.0.1",8899)); s.listen(1); time.sleep(3)' &
    listener_pid=$!
        sleep 0.3
        PORT_WAIT_S=2 wait_port 8899 || { echo "self-test: a listening port was not seen" >&2; kill "$listener_pid" 2>/dev/null; rm -rf "$scratch"; return 1; }
        kill "$listener_pid" 2>/dev/null; wait "$listener_pid" 2>/dev/null
        PORT_WAIT_S=1 wait_port 8899 && { echo "self-test: a silent port was reported ready" >&2; rm -rf "$scratch"; return 1; }
    fi
    rm -rf "$scratch"
    echo "seat_probe self-test OK (rewrite owns four tokens, the ceiling is capped at 50, the suppression is zeroed, the clip still refuses, 14:00 UTC refused by name)"
    return 0
}

if [ "${1:-}" = "--plan" ]; then
    # What the probe would run, without running it: the account, the environment, and the two tokens the probe owns.
    echo "# the flags render, as the service user:"
    echo "$(as_user) python3 $FLAGS_TOOL --flags $ETC_DIR/live-<seat>.yaml"
    echo "# the engine, as the service user, for a few seconds, with its own record:"
    echo "$(engine_cmd plan) $BINARY ws <the seat's flags> --ws-seconds=<n> --record-orders=$PROBE_RECORD"
    exit 0
fi
if [ "${1:-}" = "--self-test" ]; then self_test; exit $?; fi
[ $# -ge 1 ] || { echo "seat_probe: name a seat (or --self-test)" >&2; exit 2; }
probe "$1" "${2:-2}"

