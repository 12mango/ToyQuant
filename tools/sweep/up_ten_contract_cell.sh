#!/usr/bin/env bash
# The ten-contract UP cell and its two state arms, as a script rather than a shell history.
#
# It exists because the previous run's driver lived in `/tmp` and was one wipe away from the record being unreproducible:
# the studies entry names the cell by reference ("the frozen ten-contract cell with `--settle-residual`") and those words
# are not enough to rebuild it -- the missing pieces were `--extra-layers=1` and `--settle-slippage-ticks=1`, and finding
# them cost a session. A registered arm carries its command, in the tree.
#
#   bash tools/sweep/up_ten_contract_cell.sh                 # all three arms
#   bash tools/sweep/up_ten_contract_cell.sh --arm f1_tox3   # one of them
#
# The bar, registered on 2026-11-26 before the third arm ran: the worst net day at **-120 bps or better** *and* the closed
# median positive on **5 of 7** at **40 fills or more**. It is in the header of the arm it judges, so the ruler and the
# number cannot be read apart.
#
# Measured 2026-11-27, all three arms over 2026-11-16..22 at 13:30-15:30 UTC (prorata, latency 10 ms):
#
#   arm        fills median  closed median  positive   worst net day  settled median
#   f1_control           50         +10.32       5/7        -202.88          +11.33
#   f1_tox2              42          +2.05       4/7         -76.38           -9.42
#   f1_tox3              44          +0.76       4/7         -76.38          -13.56
#
# **Re-measured on twenty-eight days, 2026-10-30..2026-11-26 (2026-11-28), which is the sampling resolution the row was
# refused on rather than a new threshold.** The month holds six tail windows in both directions (11-14 -1123 bps, 11-22
# +1062, 11-23 -944, 11-26 +848, 11-03 -759, 11-25 -534), so a gate and its window are no longer the same seven days:
#
#   arm             fills median  closed median [range]      positive   net median  USD/window  peak pos
#   f1_control                45   +12.27 [-75.19, +90.37]      22/28        +15.96      0.3630    305M
#   f1_tox3                   35   +15.35 [-70.00, +88.63]      21/28        +13.19      0.2048    240M
#   f3_throttle0              44    +8.10 [-54.35, +90.87]      20/28         +4.54      0.1728    200M
#
# What that changes: the control survives the larger sample (median and worst day both inside the bar), the **jump gate's
# median clause is available after all** -- +15.35 against +12.27, with the worst day 5.5 bps smaller and the leave-one-out
# median 14.52 against 11.18 -- and the **fill floor is what refuses it** (35 against 40), at a 44 percent dollar cost.
# The throttle arm is still worse on every column, so its refusal stands. The frontier row's "the tail and the median are
# not available from the same lever at this size" is therefore contradicted by this sample and is left for the owner to
# move, not for this script to rewrite.
#   bash tools/sweep/up_ten_contract_cell.sh --days 2026-10-30,...,2026-11-26
#   bash tools/sweep/up_ten_contract_cell.sh --symbol NES-USDT-SWAP --out /tmp/tq/nes   # the same cell, other seat
#
# `--symbol` and `--tick` exist because the seat rule ranks two instruments on *this* cell. A hard-coded UP here is the
# reason a NES row would have needed a `/tmp` driver, which is the failure `.clinerules` records; the two defaults keep
# every recorded UP row reproducible to the digit.
#
# The debounce ladder (Tier 1 #4) is four runs of one arm, one per value -- `--debounce` is why it is one tracked command:
#   for ms in 40000 5000 1000 250; do bash tools/sweep/up_ten_contract_cell.sh --arm f1_control --debounce $ms \
#       --days <sixty days> --out /tmp/tq/db$ms; done
#
# The control and `f1_tox2` reproduce `rs_up10.csv` and `rs5_up10_tox.csv` to the digit; `f1_tox3` is the registered arm.
# It passes the tail clause by 43.6 bps and fails the median clause, and it is strictly dominated by `f1_tox2` (same worst
# day, lower median, worse settled) because the worst day is toxic under both definitions -- so the line closes with the
# sentence the registration asked for.
set -u
# Whether any run in this invocation failed. `run()` sets it, and the script exits with it: a driver that reports success
# beside a CSV holding one header line is the shape the 2026-11-28 defect took.
FAILED=0
cd "$(dirname "$0")/../.." || exit 1

DAYS=2026-11-16,2026-11-17,2026-11-18,2026-11-19,2026-11-20,2026-11-21,2026-11-22
# The seat the cell runs on and the instrument's own tick. The defaults are UP's, so every recorded row stands; a second
# seat names both, because a tick is a property of the instrument and not of the cell.
SYMBOL=${SYMBOL:-UP-USDT-SWAP}
TICK=${TICK:-0.0001}
# The frozen forty-second suppression, as a value rather than a constant: the debounce ladder varies it and nothing else.
DEBOUNCE=${DEBOUNCE:-40000}
# The session the cell is measured inside, in UTC. Both defaults are the frozen window every recorded row was taken in, so a
# row without `--start`/`--end` reproduces to the digit. They exist because the window itself is a *restriction written
# before measurement* -- the account is available in these two hours -- and a restriction that was never priced is a cost
# nobody can trade against. `tools/sweep/window_grid.sh` moves them and nothing else, which is the schedule line's first
# cut; its bar is registered in `docs/ROADMAP.md`.
START=${START:-13:30}
END=${END:-15:30}
# The cut cache. Every window cut is a decompressed slice of a day's 1.5 GB archive, so a 24-hour scan of 28 days is
# three orders of magnitude more cut than `/tmp` holds: the default is the tool's own `/tmp/tq/upwin`, and a batch points
# it at `out/cuts/<batch>` (generated output, git-ignored, on the same 886 GB filesystem as `data/`).
CUTS=${CUTS:-}
# Where the day archives live. Empty keeps the tool's default (`data/v2/crypto`), which was right while the data sat
# inside the checkout; after Cut 4 the roots are outside it, and the sweep's own roots resolver only covers the trade
# tapes, so a run on a moved root needs this named. Measured 2026-12-01: the NES capped ladder read "no L2orderbook
# archive under data/v2/crypto" with the archives at $TQ_DATA_DIR/v2/crypto.
ARCHIVES=${ARCHIVES:-}
# The cut directory's free-space floor, in GB, passed to the sweep's own guard. Empty leaves the tool's default (2); the
# batches name 5, because the guard runs before a cut and an interrupted cut is a day lost rather than a number wrong.
MIN_FREE=${MIN_FREE:-}
# The clip and the inventory cap, in engine units (1e7 = one contract on UP's grid). The size ladder varies these
# two and nothing else; the defaults are the frozen ten-contract cell, so every recorded row reproduces.
SIZE=${SIZE:-100000000}
CAP=${CAP:-1000000000}
# The live halt threshold, as the same flag the seat runs with: `--pause-ticks-per-second`. Empty means the engine's own
# default, which is what every recorded row before 2026-11-29 was measured at -- so a batch that names it is comparable
# with the live seat and not with those rows, and the job row is where the difference is written down.
PAUSE=${PAUSE:-}
# The same halt on the price's own ruler, in bps a second (Tier 1 #10): the form that can travel to another instrument,
# where a tick speed cannot. 6 ticks a second is 31.6 bps/s on UP at 0.19, so the registered 6-against-9 ordering is
# re-derived by naming 31.6 and 47.4 here over the same sixty days. The engine refuses a run that names both rulers, so
# a caller sets one of `PAUSE` and `PAUSE_BPS` and never both.
PAUSE_BPS=${PAUSE_BPS:-}
# Anything else the binary accepts, as one word list: a flag this script does not name itself (the inventory-cap
# slice's `--inv-above-frac=1` is the first) travels here rather than as a new variable per lever. It is appended to
# `BASE` below, after the arguments, for the reason the debounce is.
EXTRA=${EXTRA:-}
# The round trip a run is given, in **microseconds** because that is the engine's unit: 10000 is ten milliseconds and is the
# value every recorded row was measured at, while the host's own probe reads 73 to 89 ms to the venue's edge and answer. Tier 1
# #7 asks whether an arm's ranking survives the wire this project actually has, and that question is one flag:
#   for arm in f1_control f1_tox2 f6_as_skew; do bash tools/sweep/up_ten_contract_cell.sh --arm $arm --latency-us 100000 \
#       --days <sixty days> --out /tmp/tq/lat100; done
LATENCY=${LATENCY:-10000}
# The L2 signal strategy: `active_l2` is the flow-aware default (micro-price + depth/trade imbalance); `l2_baseline`
# is the plain-mid control the flow reference is judged against.
STRATEGY=${STRATEGY:-active_l2}
# The queue model the replay fills through: prorata is the uniform-cancel default; conservative/optimistic bound it.
MODELS=${MODELS:-prorata}
# The settle arm: the exit a replay cannot fill, priced at the far touch, one tick past it, plus a taker fee.
SETTLE="--settle-residual --settle-taker-bps=5 --settle-slippage-ticks=1"

OUT=${OUT:-/tmp/tq}
arm=all
while [ $# -gt 0 ]; do
  case "$1" in
    --arm) arm=$2; shift 2 ;;
    --days) DAYS=$2; shift 2 ;;
    --strategy) STRATEGY=$2; shift 2 ;;
    --symbol) SYMBOL=$2; shift 2 ;;
    --archives) ARCHIVES=$2; shift 2 ;;
    --tick) TICK=$2; shift 2 ;;
    --debounce) DEBOUNCE=$2; shift 2 ;;
    --start) START=$2; shift 2 ;;
    --end) END=$2; shift 2 ;;
    --latency-us) LATENCY=$2; shift 2 ;;
    --cuts) CUTS=$2; shift 2 ;;
    --min-free-gb) MIN_FREE=$2; shift 2 ;;
    --pause) PAUSE=$2; shift 2 ;;
    --pause-bps) PAUSE_BPS=$2; shift 2 ;;
    --out) OUT=$2; shift 2 ;;
    -h|--help) sed -n '2,52p' "$0"; exit 0 ;;
    *) echo "up_ten_contract_cell: unknown argument $1" >&2; exit 2 ;;
  esac
done
# The base command line, built after the arguments for the same reason as CELL below it: expanded beside the defaults, an
# `--advance-debounce-ms` here baked in 40000 and the debounce ladder ran one arm four times and agreed with itself to the
# digit -- measured 2026-11-28, and the four identical CSVs are what gave the mistake away.
BASE="--post-only --extra-layers=1 --advance-debounce-ms=$DEBOUNCE $SETTLE"
if [ -n "$EXTRA" ]; then BASE="$BASE $EXTRA"; fi
if [ -n "$PAUSE" ]; then BASE="$BASE --pause-ticks-per-second=$PAUSE"; fi
if [ -n "$PAUSE_BPS" ]; then BASE="$BASE --pause-bps-per-second=$PAUSE_BPS"; fi
# Ten contracts a clip into a hundred-contract cap, two layers, post-only, the frozen forty-second suppression. Built after
# the arguments so the symbol and the tick the caller named reach the engine; the defaults reproduce every recorded UP row
# to the digit.
CELL="--symbol $SYMBOL --days $DAYS --strategy $STRATEGY --models $MODELS
      --base-spread-grid 3 --refresh-grid 1 --latency-us $LATENCY --tick $TICK
      --start $START --end $END --order-size $SIZE --inv-limit $CAP"
if [ -n "$CUTS" ]; then CELL="$CELL --cuts $CUTS"; fi
if [ -n "$ARCHIVES" ]; then CELL="$CELL --archives $ARCHIVES"; fi
if [ -n "$MIN_FREE" ]; then CELL="$CELL --min-free-gb $MIN_FREE"; fi
mkdir -p "$OUT"

run() {  # run <name> <switch>
  local name=$1 switch=$2 status=0
  echo "== $name start $(date -u +%H:%M:%S)"
  # shellcheck disable=SC2086  # the two flag strings are word lists by construction, not one argument
  python3 tools/sweep/okx_maker_baseline.py $CELL --days "$DAYS" --extra="$BASE $switch" --out "$OUT/$name.csv" || status=$?
  echo "== $name exit=$status"
  # A run that failed must make the script fail. Measured 2026-11-28: a column added to the row and not to the tool's
  # `COLUMNS` made every day raise, the tool exited 1 on the first one, and this script still exited 0 -- four sweeps read
  # as successful with one header line each in their CSVs.
  [ "$status" -eq 0 ] || FAILED=1
  return "$status"
}

want() { [ "$arm" = all ] || [ "$arm" = "$1" ]; }
want f1_control && run f1_control ""
want f1_tox2 && run f1_tox2 "--amend-on-toxicity --jump-window-ms=40 --jump-ticks=2"
want f1_tox3 && run f1_tox3 "--amend-on-toxicity --jump-window-ms=40 --jump-ticks=3"
# The neighbourhood around that gate, so a threshold that works only at its chosen point is caught as noise rather than
# believed: `--jump-ticks` is an integer, so the interval is its own grid (1, 2, 3, 4) and a "+-20 percent" band is not
# expressible here -- that limitation is worth knowing before the rule is borrowed from a paper.
want f1_tox1 && run f1_tox1 "--amend-on-toxicity --jump-window-ms=40 --jump-ticks=1"
want f1_tox4 && run f1_tox4 "--amend-on-toxicity --jump-window-ms=40 --jump-ticks=4"
# Frontier 3: the size throttle at the same 15 bps trigger P0.1 was refused at, with the adding side paused and then cut
# to one contract. The closing side keeps its full size in both arms -- that is the whole point of the lever.
want f3_throttle0 && run f3_throttle0 "--throttle-adverse-bps=15 --throttle-units=0"
want f3_throttle1 && run f3_throttle1 "--throttle-adverse-bps=15 --throttle-units=10000000"
# Frontier 4, the wind-down: over the last ten minutes the adding side stops and the closing side walks one tick in.
# Measured 2026-11-28 over the same twenty-eight days, beside the control it is compared with:
#
#   arm             fills median  closed median [range]       positive   net median  USD/window  peak pos  settle bps
#   f1_control                45   +12.27 [-75.19, +90.37]       22/28        +15.96      0.3630      305M       2.30
#   f4_winddown10             48   +11.23 [-162.14, +89.94]      21/28         +8.18      0.2587       95M       0.78
#
# It does exactly what it says -- the handover falls from 2.30 to 0.78 bps and the residual from 1.2 contracts to zero,
# and the peak position from 305M to 95M -- and it costs the median, the worst day (-75 to -162) and 29 percent of the
# dollars, because the last ten minutes are the ones that move and the adding side is the only thing averaging into it.
#
# **Re-measured at the wire and at the live halt (2026-11-29),** because the arm was registered before either was the
# ruler: at `--latency-us 100000 --pause-ticks-per-second=6` over the same twenty-eight days `f4_winddown10` reads
# **+12.94 closed** [-23.63, +60.62], 54 fills, 23/28, leave-one-out 12.69, **CE 10.11** against the recorded window's
# **+20.71 / CE 14.75 / 23 of 28 / 43 fills**, and the zero-tick arm is identical on every column again. So the soft
# close is dominated at the wire too (median by 7.8 bps, CE by 4.6), the owner's bar -- `CE(0.02)` and the median both
# above the hard close -- fails on both clauses, and the engine's execute-on-close state machine is **not** the next
# thing to build. Jobs: `b4-winddown10-100ms`, `b4-winddown0-100ms`; verdicts in `out/jobs/*.verdict`.
# The pure form the note asked for -- stop adding, leave the price alone -- is not expressible: `--wind-down-skew-ticks`
# is refused below one tick by the engine.
want f4_winddown10 && run f4_winddown10 "--wind-down-skew-minutes=10 --wind-down-skew-ticks=1 --wind-down-end=15:30"
# The pure form, which the engine refused until 2026-11-28 (zero ticks now means "stop the adding side and leave the
# price alone"; `l2_strategy_test` pins it). Measured over the same twenty-eight days it is **byte-identical** to the
# one-tick arm on every column -- 48 fills, +11.23 closed, 8.18 net, 0.2587 USD, 95M peak, LOO 9.15 -- because a closing
# quote three ticks out moved one tick in is still two ticks from the touch and never fills differently. So the arm's whole
# difference from its control is the adding side going quiet, and not the skew.
want f4_winddown10_pure && run f4_winddown10_pure "--wind-down-skew-minutes=10 --wind-down-skew-ticks=0 --wind-down-end=15:30"
# Tier 2 #3's mechanism, in Avellaneda-Stoikov's shape: the reservation price shifts by `-q*gamma*sigma^2*(T - t)`, with the
# greeks folded into one measured number -- `--as-skew-bps` is the shift at full inventory and a full session remaining -- and
# the clock is the session's own (`--session-start=13:30`, `--wind-down-end=15:30`). It is a different lever from the
# wind-down: that one walks the closing side in over the last ten minutes, this one leans the whole session and relaxes to
# nothing at the close. One tick on UP at 0.19 is 5.3 bps, so 25 bps is about five ticks at full inventory, against the
# proportional shift's three.
want f6_as_skew && run f6_as_skew "--as-skew-bps=25 --session-start=13:30 --wind-down-end=15:30"
# The gradient around it: a smaller lean should pay less tail, cost less median, and the curve says whether any value holds
# both -- the same ladder the throttle and the debounce were read on.
want f6_as_skew10 && run f6_as_skew10 "--as-skew-bps=10 --session-start=13:30 --wind-down-end=15:30"
want f6_as_skew16 && run f6_as_skew16 "--as-skew-bps=16 --session-start=13:30 --wind-down-end=15:30"
echo "== done $(date -u +%H:%M:%S) -- rows in $OUT/f*.csv"
[ "$FAILED" -eq 0 ] || { echo "== a run failed; the rows above are not a complete table" >&2; exit 1; }
