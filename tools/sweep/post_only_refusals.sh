#!/usr/bin/env bash
# The post-only refusal share: is the live window's 92.4 percent the instrument's shape at this tick regime, or a
# defect of the live line?
#
# The live window of 2026-11-29 submitted **738** orders and the venue declined **682** of them as marketable on
# arrival (92.4 percent, `post_only_cancels=682` in `out/runtime/window_ledger.csv`, read from the journal). Two
# explanations fit that number and they point opposite ways:
#
#   * the **shape of the instrument**: a 0.0001 tick on a 0.218 price is 4.6 bps, so a quote placed at the touch is
#     one tick away from being marketable, and the route's round trip is 77 to 118 ms -- in which case the replay at
#     the same latency refuses the same share, and the lever is the quote's distance or a BBO-collapse cancel;
#   * a **live-line defect**: the replay refuses far fewer at the same latency, and the difference is the live path
#     (a stale view, a hand-set distance, a relay that changes the order) rather than the tick regime.
#
# The bar, registered on 2026-11-30 before the first run, so the number cannot pick its own conclusion:
#
#   1. `--latency-us 0` is the control and its share must be **0**; a non-zero control means the strategy prices
#      through the book it is looking at, which is a strategy defect and not latency.
#   2. At `--latency-us 100000` (the measured route) the share on 2026-11-26 -- the trend day, the day the live window
#      that produced 92.4 percent moved like -- must land **within 5 points of 92.4 percent** for the shape reading.
#   3. A share **below 70 percent** at that latency refuses the shape reading: the live line refuses more than the
#      instrument does, and the next measurement is the record's own submission-to-cancel latency, which is blocked on
#      `--ops record --since/--until` (decided in `docs/ROADMAP.md`, not built).
#
# The two shapes are the live seat and the frozen cell: one contract a clip into a ten-contract cap with one layer a
# side (what `config/live.example.yaml` describes), and ten a clip into a hundred with `--extra-layers=1` (what every
# recorded row was measured with). Both run the live file's other knobs -- three ticks out, refreshed every tick, the
# frozen forty-second suppression, post-only, a priced residual -- so the instrument is the only thing that changes.
#
# The cuts are the ones `inv50-28d-100ms` already built (`out/cuts/inv28`, 2026-10-30..11-26); nothing here writes to
# them. 2026-11-19 is the flat day and 2026-11-26 the trend day, which is the pair a share is read against.
#
#   bash tools/sweep/post_only_refusals.sh
#   bash tools/sweep/post_only_refusals.sh --days 2026-11-26 --latencies 0,10000,100000 --out /tmp/tq/po
#   bash tools/sweep/post_only_refusals.sh --days 2026-11-26 --bases 1,2,3 --latencies 100000   # the geometry
#
# Neither the two-day sample nor the instrument's share decides whether post-only pays: the live window's markout
# (+0.209 against the replay's +0.416) is the number that says what the extra orders bought, and it is a different
# question. What this driver answers is narrower and it is the one the 92.4 percent raised.
set -u
cd "$(dirname "$0")/../.." || exit 1

BIN=${BIN:-out/build/linux-debug/toy_quant}
DAYS=2026-11-19,2026-11-26
LATENCIES=0,10000,100000
BASES=3
CUTS=${CUTS:-out/cuts/inv28}
OUT=${OUT:-/tmp/tq/po}
SYMBOL=${SYMBOL:-UP-USDT-SWAP}

while [ $# -gt 0 ]; do
    case "$1" in
        --days) DAYS=$2; shift 2 ;;
        --latencies) LATENCIES=$2; shift 2 ;;
        --bases) BASES=$2; shift 2 ;;
        --cuts) CUTS=$2; shift 2 ;;
        --out) OUT=$2; shift 2 ;;
        --symbol) SYMBOL=$2; shift 2 ;;
        -h|--help) sed -n '2,44p' "$0"; exit 0 ;;
        *) echo "post_only_refusals: unknown argument $1" >&2; exit 2 ;;
    esac
done
mkdir -p "$OUT"
[ -x "$BIN" ] || { echo "post_only_refusals: $BIN is not built; run bash .run.sh build" >&2; exit 1; }

# The live file's shape, and the recorded cell's beside it: name, clip, cap, extra layers. Engine units, 1e7 = one
# contract on this instrument's grid.
SHAPES="live:10000000:100000000:0 cell:100000000:1000000000:1"
# One command, built here rather than at the top of the file, so a variable the argument loop changes reaches it (the
# failure .clinerules records from the debounce ladder, where a flag string expanded beside its default ran one arm
# four times and the four CSVs agreed to the digit).
common="--fast-validation --refresh-price-ticks=1 --post-only --advance-debounce-ms=40000 \
--settle-residual --settle-taker-bps=5 --settle-slippage-ticks=1"

field() {  # field <text> <name> <default>
    local value
    value=$(printf '%s' "$1" | grep -o "$2=[0-9.eE+-]*" | head -1 | cut -d= -f2)
    printf '%s' "${value:-$3}"
}

CSV="$OUT/post_only_refusals.csv"
echo "day,shape,base,latency_us,submitted,declined,refusal_share,fills,net_usd,net_bps" > "$CSV"
printf '%-11s %-5s %4s %10s %10s %9s %9s %7s %9s\n' day shape base latency_us submitted declined share fills net_bps
failed=0
for day in ${DAYS//,/ }; do
    cut="$CUTS/okx_${SYMBOL}_${day}_1330.jsonl"
    trades="$CUTS/trades_${SYMBOL}_${day}.csv"
    if [ ! -s "$cut" ] || [ ! -s "$trades" ]; then
        echo "post_only_refusals: no cut for $day under $CUTS ($cut)" >&2
        exit 1
    fi
    for shape in $SHAPES; do
        IFS=: read -r name clip cap layers <<<"$shape"
        for base in ${BASES//,/ }; do
            for latency in ${LATENCIES//,/ }; do
                log="$OUT/${day}_${name}_b${base}_${latency}.log"
                # shellcheck disable=SC2086  # `common` is a word list by construction
                "$BIN" l2_replay "$trades" "$cut" "$SYMBOL" 0 active_l2 1 prorata $common \
                    --base-spread-ticks="$base" \
                    --order-size="$clip" --inventory-limit="$cap" --extra-layers="$layers" \
                    --order-latency-us="$latency" --cancel-latency-us="$latency" > "$log" 2>&1
                status=$?
                if [ "$status" -ne 0 ] || ! grep -q 'trade_reports' "$log"; then
                    echo "post_only_refusals: $day $name b$base $latency exited $status: $(tail -1 "$log" | cut -c1-160)" >&2
                    failed=1
                    continue
                fi
                text=$(cat "$log")
                submitted=$(field "$text" submitted_orders 0)
                declined=$(field "$text" post_only_cancels 0)
                fills=$(field "$text" trade_reports 0)
                net=$(field "$text" net_pnl_usd 0)
                notional=$(field "$text" maker_notional_usd 0)
                share=$(awk -v d="$declined" -v s="$submitted" 'BEGIN { printf "%.1f", (s > 0 ? 100.0 * d / s : 0.0) }')
                net_bps=$(awk -v n="$net" -v m="$notional" 'BEGIN { printf "%.2f", (m > 0 ? n / m * 10000.0 : 0.0) }')
                echo "$day,$name,$base,$latency,$submitted,$declined,$share,$fills,$net,$net_bps" >> "$CSV"
                printf '%-11s %-5s %4s %10s %10s %8s%% %9s %7s %9s\n' "$day" "$name" "$base" "$latency" "$submitted" "$declined" "$share" "$fills" "$net_bps"
            done
        done
    done
done
echo "rows in $CSV"
# The control clause is checked here rather than left to the reader: a non-zero share at zero latency is the one
# outcome that makes the whole table about the strategy instead of about the route.
if awk -F, 'NR > 1 && $4 == 0 && $7 + 0 > 0.05 { found = 1 } END { exit !found }' "$CSV"; then
    echo "post_only_refusals: the zero-latency control is not zero -- the strategy is pricing through its own book" >&2
    failed=1
fi
[ "$failed" -eq 0 ] || { echo "post_only_refusals: a run failed or the control fired; the table is not complete" >&2; exit 1; }
