#!/usr/bin/env bash
#
# Tiered behaviour check for the L2 replay path. Run this bare: a pipe (`| grep`, `2>&1 | tail`) returns the filter's
# status, not this script's, and a red tier read as green was committed three times on 2026-12-01. The exit code here is
# the answer.
#
# The full-file comparison is the strong check, but it reads 1.5 GB, so it is not worth running on
# every edit. This splits the checks into what a change has to pass immediately and what it has to
# pass before it is accepted, and the times below are measured on the development host rather than
# estimated:
#
#   tier 0  (~3 s)   the unit tests, because a red test must not be able to pass this gate
#   tier 1  code half (~23 s)  about twenty invariants on the 200k slice and the L1 fixtures -- events, orders,
#                    fills, PnL, queue consumed, the recorder round trip, direct against threaded, the paper
#                    broker and its reconciliation, the two-book run, the session and halt paths, the depth
#                    guards -- plus the source-level checks (every field written, the layering, the eight
#                    verdicts) and the seven tool self-tests plus the two figure checks
#   tier 1  docs half (~1.5 min here)  every number a document quotes, re-derived; the prose, link and layering
#                    lints; `mkdocs build --strict` and the site's repository name. It is almost exactly two pages'
#                    blocks: `docs/performance/history-03-studies.md` at ~65 s and
#                    `docs/performance/history-04-the-fee-is-not-the-wall.md` at ~44 s, whose eight equity replays are
#                    about five seconds each. A page with no block of that kind costs about six seconds
#   tier 1  whole (~1-2 min here)  both halves; this is what `fast` runs, so `fast` is backgrounded
#   tier 2  (~26 s)  full 1.5 GB stdout hash against a cached reference
#   tier 3  (~10 s built, 632 s cold)  the same tests (6 s) and one short replay (4 s) under ASan and UBSan
#
# The halves are separate verbs because they are paid for by different kinds of change, and paying minutes
# to learn nothing about the line that was just edited is not a gate, it is a tax:
#
#   smoke            two replays, six fields each: ~1 s, the cheapest thing that can see a broken line
#   code             tier 0 plus the code half: ~20 s, the loop for a change under src/ or tests/
#   docs [paths]     the document half, on the whole set or on the pages named: ~6 s a page, ~3.5 min for the set
#                    on a loaded host
#   fast             tier 0 plus both halves: ~4 min, once per task and before a commit; run it through
#                    `tools/gate/detach.sh` rather than in the foreground
#   all              everything: the acceptance gate
#
# An incremental build after touching one source file is ~16 s on this host, so the smallest honest code
# loop is build plus `smoke`, then build plus `code`, and the document loop is `docs <page>` on the pages that
# changed. Tier 0 first because a red unit test must not be able to pass a gate that only compares replay
# output; that bug happened, and the tier exists because of it.
#
# Tier 1 catches essentially everything a reader or book change can get wrong, because it compares
# event counts, order and fill counts, realised PnL and consumed queue position. Tier 2 is what makes
# a timing claim defensible: it rules out every explanation except cost. Tier 3 is the one standard C++
# check the project did not run: a leak in the block reader, an out-of-range slot in the ladder or a
# signed overflow in the parser is invisible in a normal build.
#
# Usage:
#   tools/gate/verify_l2.sh smoke            # two replays, six fields: the smallest real assertion
#   tools/gate/verify_l2.sh code  [binary]   # tier 0 and the code half of tier 1, the code loop
#   tools/gate/verify_l2.sh docs  [pages...] # the document half, on everything or on the pages named
#   tools/gate/verify_l2.sh fast  [binary]   # tier 0 and tier 1, once per task and before a commit
#   tools/gate/verify_l2.sh ref   [binary]   # store the current full-file output as the reference
#   tools/gate/verify_l2.sh full  [binary]   # tier 2 only, against the stored reference
#   tools/gate/verify_l2.sh asan            # tier 3 only, the sanitizer build
#   tools/gate/verify_l2.sh all   [binary]   # all tiers, for accepting a change
#   tools/gate/verify_l2.sh sweep-pick      # the sweep archive selector's self-test (AEON-like no-trades archive skipped,
#                                           # first archive with trades chosen, SWEEP_GATE_SYMBOL pin honoured, bad pin refused)
#
# Binary defaults to out/build/linux-debug/toy_quant. Output is one line per tier on success, and
# the expected/actual values on failure. Exit status is 0 when every requested tier matched.

set -u
cd "$(dirname "$0")/../.." || exit 1

# Cut 4: the two generated roots are resolved in one place, and this gate asks for them rather than writing `data/` and
# `out/`. Until the move they default to those paths, so a run on this host reads exactly what it read before; the day
# `TQ_DATA_DIR` or `TQ_OUT_DIR` points elsewhere the gate follows without a second edit. The build tree does not follow
# `TQ_OUT_DIR` (the compiler writes it, and its path is the preset's), so the binary defaults below stay literal.
# The roots may live outside the checkout (Cut 4, 2026-12-01). `.roots` is the ignored, machine-local file that
# names them, so a gate run by hand resolves the tree the runner does; an environment variable still wins.
[ -f .roots ] && . ./.roots
. tools/lib/roots.sh

# The gate judges the artifact it is handed, so an artifact older than its sources makes a green tier mean nothing.
# Measured 2026-11-26, twice in one session: `code` and then `fast` reported a red tier against a *stale* binary, and
# the "failure" was a test that had never been compiled -- the fix was a build, not a change. The tiers that execute
# the binary therefore refuse a stale one and name the command, because a missing input is an error that names the
# input (docs/TOOLS.md, convention 3) and a silent build inside a gate would move the tier times the rules quote.
require_fresh_binary() {
  local dir newest stale
  [ -x "$BIN" ] || { echo "  $BIN is not executable; run: bash .run.sh build"; return 1; }
  dir=$(dirname "$BIN")
  newest=$(find "$dir" -maxdepth 1 -type f -printf '%T@ %p\n' 2>/dev/null | sort -n | tail -1 | cut -d' ' -f2-)
  [ -n "$newest" ] || return 0
  stale=$(find src tests \( -name '*.h' -o -name '*.cpp' \) -newer "$newest" 2>/dev/null | head -3)
  if [ -n "$stale" ]; then
    echo "  the build is older than its sources, so this tier would judge a stale artifact:"
    printf '    %s\n' $stale
    echo "  run: bash .run.sh build"
    return 1
  fi
  return 0
}

# Every verb but `docs` takes the binary as its second argument. `docs` takes pages instead, and the one verb whose
# second argument is not a binary is the one that broke: `verify_l2.sh docs docs/PERFORMANCE.md` read the page as the
# binary, so every block that names its own binary looked for `docs/ring_bench`. A page argument is not a path to a
# program, so the binary for that verb comes from GATE_BIN and defaults like the rest.
DEFAULT_BIN=out/build/linux-debug/toy_quant
BIN="${2:-$DEFAULT_BIN}"
DOC_CHECK_LOG="$(mktemp)"
FIELD_CHECK_LOG="$(mktemp)"
PROSE_CHECK_LOG="$(mktemp)"
TOOL_CHECK_LOG="$(mktemp)"
VERDICT_CHECK_LOG="$(mktemp)"
RISK_CHECK_LOG="$(mktemp)"
LEAK_CHECK_LOG="$(mktemp)"
LIVE_CFG_LOG="$(mktemp)"
STOP_SMOKE_LOG="$(mktemp)"
ADOPT_SMOKE_LOG="$(mktemp)"
TRADES="$TQ_DATA_DIR/v2/crypto/deribit_trades_2020-04-01_BTC-PERPETUAL.csv.gz"
L1_TRADES="$TQ_DATA_DIR/v2/fixtures/test_aggTrades_5k.csv"
L1_BBO="$TQ_DATA_DIR/v2/fixtures/test_bookTicker_5k.csv"
FULL_DEPTH="$TQ_DATA_DIR/v2/crypto/deribit_incremental_book_L2_2020-04-01_BTC-PERPETUAL.csv"
SLICE_200K=/tmp/depth_200k_base.csv
SLICE_2M=/tmp/depth_2m.csv
# The second day exists only as a gzipped snapshot file, so its slice is cut through zcat. It backs the
# out-of-sample check in docs/PERFORMANCE_HISTORY.md, whose numbers the gate re-derives. All three slices are
# built on demand, so the cut costs a second once and nothing afterwards.
SNAPSHOT_0501="$TQ_DATA_DIR/v2/crypto/deribit_book_snapshot_25_2020-05-01_BTC-PERPETUAL.csv.gz"
SLICE_0501=/tmp/snap_0501_200k.csv
# The second book of the two-instrument run: the same venue, the same day, a different instrument. Its depth
# file is gzipped because that is how it arrives, so its slice is cut through zcat like the snapshot above. The
# pair exists so that the one read a single position cannot produce -- gross exposure against net -- is measured
# on a real replay rather than only on an account built by a test.
ETH_TRADES="$TQ_DATA_DIR/v2/crypto/deribit_trades_2020-04-01_ETH-PERPETUAL.csv.gz"
ETH_DEPTH="$TQ_DATA_DIR/v2/crypto/deribit_incremental_book_L2_2020-04-01_ETH-PERPETUAL.csv.gz"
SLICE_ETH_200K=/tmp/eth_depth_200k.csv
# The funding block in docs/PERFORMANCE_HISTORY.md replays ten minutes around the 2024-03-28 08:00 UTC funding
# settlement, because a Binance day file is cut on UTC midnight and midnight is itself a settlement instant, so a
# window that begins with the day applies that settlement to an account that holds nothing. The two slices are one
# streamed pass each over the day files, cached in /tmp like the rest, and skipped when the day is not on disk.
BINANCE_TRADES_0328="$TQ_DATA_DIR/v2/crypto/BTCUSDT-aggTrades-2024-03-28.csv"
BINANCE_BBO_0328="$TQ_DATA_DIR/v2/crypto/BTCUSDT-bookTicker-2024-03-28.csv"
SLICE_SETTLE_TRADES=/tmp/btc_trades_settle.csv
SLICE_SETTLE_BBO=/tmp/btc_bbo_settle.csv
SETTLE_FROM=1711612500000
SETTLE_TO=1711613100000
REF_HASH=tests/fixtures/l2_full_ref.sha256

# The slices are cut from the tracked depth file. /tmp is volatile, so cut them again on demand
# rather than failing with a confusing "input file does not exist".
ensure_slices() {
  [ -f "$SLICE_200K" ] || head -n 200001 "$FULL_DEPTH" > "$SLICE_200K"
  [ -f "$SLICE_2M" ] || head -n 2000001 "$FULL_DEPTH" > "$SLICE_2M"
  if [ ! -f "$SLICE_ETH_200K" ] && [ -f "$ETH_DEPTH" ]; then
    zcat "$ETH_DEPTH" | head -n 200001 > "$SLICE_ETH_200K"
  fi
  if [ ! -f "$SLICE_0501" ] && [ -f "$SNAPSHOT_0501" ]; then
    zcat "$SNAPSHOT_0501" 2>/dev/null | head -n 200001 > "$SLICE_0501"
  fi
  # The out-of-sample table in docs/PERFORMANCE_HISTORY.md quotes one replay per day, each against a slice of that
  # day, and the blocks name the slice. Cutting them here means a day whose slice is missing fails with a run rather
  # than a confusing "input file does not exist", for the same reason as the three above.
  for day_file in "$TQ_DATA_DIR"/v2/crypto/deribit_book_snapshot_25_*_BTC-PERPETUAL.csv "$TQ_DATA_DIR"/v2/crypto/deribit_book_snapshot_25_*_BTC-PERPETUAL.csv.gz; do
    [ -e "$day_file" ] || continue
    case "$day_file" in
      *2020-05-01*) continue ;;
    esac
    day=$(printf '%s' "$day_file" | sed -n 's/.*_\([0-9]\{4\}-[0-9]\{2\}-[0-9]\{2\}\)_BTC-PERPETUAL\.csv\(\.gz\)\{0,1\}$/\1/p')
    [ -n "$day" ] || continue
    day_slice="/tmp/snap_$(printf '%s' "$day" | tr -d -)_200k.csv"
    if [ ! -f "$day_slice" ]; then
      case "$day_file" in
        *.gz) zcat "$day_file" | head -n 200001 > "$day_slice" ;;
        *) head -n 200001 "$day_file" > "$day_slice" ;;
      esac
    fi
  done
  # The two slices the funding block names, cut from the Binance day files the same way and skipped when those are
  # not on disk. The window starts five minutes before the 08:00 UTC settlement and ends five minutes after it, so
  # the replay is holding a position when the settlement arrives; the cut is one pass per file through the tool the
  # document names, rather than an inline filter that a reader would have to trust.
  if [ ! -f "$SLICE_SETTLE_TRADES" ] && [ -f "$BINANCE_TRADES_0328" ]; then
    python3 tools/fetch/slice.py window --input "$BINANCE_TRADES_0328" --column 6 \
      --from "$SETTLE_FROM" --to "$SETTLE_TO" --output "$SLICE_SETTLE_TRADES" > /dev/null
  fi
  if [ ! -f "$SLICE_SETTLE_BBO" ] && [ -f "$BINANCE_BBO_0328" ]; then
    python3 tools/fetch/slice.py window --input "$BINANCE_BBO_0328" --column 6 \
      --from "$SETTLE_FROM" --to "$SETTLE_TO" --output "$SLICE_SETTLE_BBO" > /dev/null
  fi
}

# Sort the tokens so the comparison does not depend on the order the summary lines happen to print in.
tokens() { tr ' ' '\n' | grep -v '^$' | sort | tr '\n' ' '; }

# The sweep's 400-level archive is chosen from the day's archives whose symbol ALSO has an OKX trades CSV in
# trades_utc. Until 2026-12-27 the code half took `ls .../*.tar.gz | head -1`, the alphabetically first archive:
# AEON-USDT-SWAP has an 11-22 400lv archive but no okx trades CSV, so the maker sweep produced no rows and
# check_sweep_columns.py raised FileNotFoundError -- the code gate went red for every change, unrelated to the diff
# (measured 12-27; the archive/trades intersection for 2026-11-22 is CRV, GALA, ICP, JTO, TRB, WIF). `SWEEP_GATE_SYMBOL`
# pins a symbol; a pin with no matching archive + trades CSV fails closed (the caller reports it and sets tool_check=1)
# rather than silently skipping the sweep. An empty day/list returns 1; the caller then prints its skip note.
sweep_archive_for() {
  local day=$1 archives=$2 trades=$3 pin=${4:-} a sym
  for a in "$archives"/*/*L2orderbook-400lv-"$day".tar.gz; do
    [ -e "$a" ] || continue
    sym=$(basename "$a" | sed 's/-L2orderbook.*//')
    [ -n "$pin" ] && [ "$sym" != "$pin" ] && continue
    [ -f "$trades/okx_trades_${day}_${sym}.csv" ] || continue
    printf '%s\n' "$a"
    return 0
  done
  return 1
}

sweep_pick_self_test() {
  local tmp rc=0 picked
  tmp=$(mktemp -d)
  mkdir -p "$tmp/crypto/AEON-USDT-SWAP" "$tmp/crypto/CRV-USDT-SWAP" "$tmp/crypto/TRB-USDT-SWAP" "$tmp/crypto/trades_utc"
  for sym in AEON-USDT-SWAP CRV-USDT-SWAP TRB-USDT-SWAP; do
    : > "$tmp/crypto/$sym/$sym-L2orderbook-400lv-2026-11-22.tar.gz"
  done
  # AEON is alphabetically first and has NO trades CSV; CRV and TRB do.
  : > "$tmp/crypto/trades_utc/okx_trades_2026-11-22_CRV-USDT-SWAP.csv"
  : > "$tmp/crypto/trades_utc/okx_trades_2026-11-22_TRB-USDT-SWAP.csv"
  picked=$(sweep_archive_for 2026-11-22 "$tmp/crypto" "$tmp/crypto/trades_utc" "") || picked=""
  if [ "$(basename "${picked:-none}")" != "CRV-USDT-SWAP-L2orderbook-400lv-2026-11-22.tar.gz" ]; then
    echo "sweep-pick self-test: an archive without a trades CSV was not skipped (picked '${picked:-none}')" >&2; rc=1
  fi
  picked=$(sweep_archive_for 2026-11-22 "$tmp/crypto" "$tmp/crypto/trades_utc" "TRB-USDT-SWAP") || picked=""
  if [ "$(basename "${picked:-none}")" != "TRB-USDT-SWAP-L2orderbook-400lv-2026-11-22.tar.gz" ]; then
    echo "sweep-pick self-test: SWEEP_GATE_SYMBOL pin was not honoured (picked '${picked:-none}')" >&2; rc=1
  fi
  if sweep_archive_for 2026-11-22 "$tmp/crypto" "$tmp/crypto/trades_utc" "AEON-USDT-SWAP" >/dev/null 2>&1; then
    echo "sweep-pick self-test: a pin with no trades CSV was accepted" >&2; rc=1
  fi
  if sweep_archive_for 2026-11-23 "$tmp/crypto" "$tmp/crypto/trades_utc" "" >/dev/null 2>&1; then
    echo "sweep-pick self-test: a day with no archives was accepted" >&2; rc=1
  fi
  rm -f "$tmp/crypto/trades_utc"/*.csv
  if sweep_archive_for 2026-11-22 "$tmp/crypto" "$tmp/crypto/trades_utc" "" >/dev/null 2>&1; then
    echo "sweep-pick self-test: a root with no trades CSVs was accepted" >&2; rc=1
  fi
  rm -rf "$tmp"
  if [ "$rc" -eq 0 ]; then
    echo "sweep-pick self-test OK (AEON-like archive skipped, first archive with trades chosen, pin honoured, bad pin/empty day/no-trades refused)"
  fi
  return $rc
}

L2_WANT=$(printf '%s' "incremental_batches=117288 submitted_orders=406 trade_reports=1 queue_ahead_consumed=55460 realized_pnl=-0.002 equity=1000" | tokens)
L1_WANT=$(printf '%s' "submitted_orders=13734 trade_reports=2277 fill_rate=0.175872 realized_pnl=-33.7861 equity=966.196" | tokens)

tier0() {
  local build_dir log
  build_dir=$(dirname "$BIN")
  log=$(ctest --test-dir "$build_dir" 2>&1 | grep -E 'tests passed')
  if printf '%s' "$log" | grep -q '100% tests passed'; then
    echo "tier0 OK"
    return 0
  fi
  echo "tier0 MISMATCH"
  echo "  ${log:-ctest produced no result; is $build_dir built?}"
  ctest --test-dir "$build_dir" --rerun-failed --output-on-failure 2>&1 | tail -20 | sed 's/^/  /'
  return 1
}

tier1() {
  # `tier1 [full|code|docs] [documents...]` runs the whole tier, the code half of it, or the document half. The split
  # exists because the two halves are paid for by different kinds of change: the code half asserts about twenty
  # invariants on a 200k-row slice and costs about twelve seconds, while the document half re-derives every number a
  # document quotes and costs about seventy-five -- sixty of them in one page, because its block replays Databento
  # windows rather than Deribit slices. A loop that pays seventy-five seconds to learn nothing about the line it just
  # edited is not a gate, it is a tax.
  local mode=${1:-full}
  if [ $# -gt 0 ]; then shift; fi
  local l2=$L2_WANT l1=$L1_WANT rc=0
  # Declared unconditionally because a mode skips blocks, and `set -u` refuses to read a counter that the skipped
  # block would have declared: the summary asks about every one of them whichever half was run.
  local fields_check=0 prose_check=0 verdict_check=0 risk_check=0 rec_ok=0 thr_ok=0 broker_ok=0 multi_ok=0 \
        session_ok=0 close_ok=0 fairref_ok=0 continuous_ok=0 halt_ok=0 halted_ok=0 runtime_ok=0 depth_guard_ok=0 \
        doc_check=0 tool_check=0 leak_check=0 live_cfg_ok=0 stop_ok=0 adopt_ok=0
  # Every metric field a summary prints has to be written somewhere. A field that is read but never
  # written looks exactly like a field whose value is zero, and this project shipped four of those in
  # one line before. Source-level, so it costs nothing and runs on every edit.
  local fields_check=0
  if [ "$mode" != docs ]; then
  python3 tools/gate/check_written_fields.py > "$FIELD_CHECK_LOG" 2>&1 || fields_check=1
  fi
  # The publication boundary. A secret, a machine path or a private file that is tracked is one commit away from being
  # published, and this is the last place that can see all of them at once; the deny-list's `[audit]` section prints
  # what is still public without failing the tier, so the count is a progress bar rather than a permanent red.
  python3 tools/gate/check_leaks.py > "$LEAK_CHECK_LOG" 2>&1 || leak_check=1
  # The live file *is* a command line, so the last word on it is the engine's parser rather than this script's reading of
  # it: the template's flags are generated, `ws` is prepended with a port nothing listens on, and the run has to get past
  # argument validation -- an `Error:` or `Usage:` line is the failure. This is the check that would have caught
  # `--snapshot-out` (l2_replay only, refused in `ws`) before a host did, and it catches every coupling of that shape
  # without anybody having to enumerate them.
  local live_cfg_ok=0 live_cfg_flags live_cfg_out
  # The artifact must not carry the tree it was built in: a compile-time root put the CI runner's checkout directory inside
  # a shipped binary and the host died creating its log directory there (the sixth deploy). `.rodata` holds string
  # *constants*; DWARF paths live in `.debug_*`, so this reads the code's own data and not the symbols beside it.
  if readelf -p .rodata "$BIN" 2>/dev/null | grep -qF "$(pwd)"; then
    printf 'the binary carries its build tree as a string constant: %s\n' "$(pwd)" > "$LIVE_CFG_LOG"
    live_cfg_ok=1
  fi
  mapfile -t live_cfg_flags < <(python3 tools/live/live_config.py --flags config/live.example.yaml 2>&1)
  if [ "${#live_cfg_flags[@]}" -lt 3 ]; then
    printf 'the live template produced %s line(s):\n%s\n' "${#live_cfg_flags[@]}" "$(printf '%s\n' "${live_cfg_flags[@]}")" > "$LIVE_CFG_LOG"
    live_cfg_ok=1
  else
    # `127.0.0.1:1` is the endpoint, so the run fails at the connect and not at the parser -- and the marker that the
    # parser accepted the whole command line is the engine's own first line, `[Mode: WebSocket]`. A refusal prints
    # `Error: ...` plus the usage text; a *runtime* failure prints `Error:` too (a refused connect), which is why the
    # marker decides and the error line alone does not.
    live_cfg_out=$("$BIN" ws 127.0.0.1:1 "${live_cfg_flags[@]:1}" --fast-validation 2>&1 | head -6)
    if printf '%s\n' "$live_cfg_out" | grep -q '\[Mode'; then
      :
    elif printf '%s\n' "$live_cfg_out" | grep -qE '^(Error|Usage):'; then
      printf 'the engine refused the live template:\n%s\n' "$live_cfg_out" > "$LIVE_CFG_LOG"
      live_cfg_ok=1
    else
      printf 'the engine did not report a [Mode] line for the live template:\n%s\n' "$live_cfg_out" > "$LIVE_CFG_LOG"
      live_cfg_ok=1
    fi
  fi
  # Prose is not covered by check_docs.py, which only reads marked number blocks, and a paragraph that
  # describes a stale model set is exactly what that leaves behind. This compares the claims against the
  # source: flags, queue models and tool paths.
  local prose_check=0
  if [ "$mode" != code ]; then
  python3 tools/gate/lint_prose.py docs > "$PROSE_CHECK_LOG" 2>&1 || prose_check=1
  # A link is the only thing in the documents that a reader follows rather than reads, and nothing checked one until a
  # split moved a hundred of them: the file has to exist and the `#anchor` has to match a heading in it. Counting the
  # openings as well catches the other half -- a link whose parentheses do not balance is invisible to a pattern that
  # wants a well-formed one, so it would silently drop out of this check instead of failing it.
  python3 tools/gate/check_links.py >> "$PROSE_CHECK_LOG" 2>&1 || prose_check=1
  python3 tools/gate/check_layering.py >> "$PROSE_CHECK_LOG" 2>&1 || prose_check=1
  # `docs/adr/` keeps one fact in two places -- the record's status line and the index table -- so the pair is checked
  # like every other pair in this repository. It is the cheapest check here and the only one that can catch a decision
  # that was replaced and never said so.
  python3 tools/gate/check_adr.py >> "$PROSE_CHECK_LOG" 2>&1 || prose_check=1
  # The site build is the one document check this gate did not run, and the gap had teeth: `mkdocs build --strict`
  # refuses a link that resolves outside `docs_dir`, so a relative link to `../CHANGELOG.md` was invisible here and
  # red in CI -- every local tier green on a site that could not be built. Skipped rather than failed when mkdocs is
  # not installed, because the checks in this tier must not depend on a Python package; CI installs it, and there the
  # check is not optional.
  if command -v mkdocs > /dev/null 2>&1; then
    mkdir -p "$TQ_OUT_DIR"/lat
    mkdocs build --strict -d "$TQ_OUT_DIR"/lat/site_gate >> "$PROSE_CHECK_LOG" 2>&1 || prose_check=1
    # The site carries the repository's name in its title and in the header link, and both come from one place:
    # `site_name` and `repo_name` in mkdocs.yml. A stale value there publishes a site that names a repository that
    # no longer exists -- which is exactly what the published site did for two weeks after the rename, because
    # nothing checked the built pages rather than the source they came from.
    if grep -rl 'ToyQuant-v1' "$TQ_OUT_DIR"/lat/site_gate > /dev/null 2>&1; then
      echo "FAIL the built site still carries the old repository name: $(grep -rl 'ToyQuant-v1' "$TQ_OUT_DIR"/lat/site_gate | head -3 | tr '\n' ' ')" >> "$PROSE_CHECK_LOG"
      prose_check=1
    fi
  fi
  fi
  if [ "$mode" != docs ]; then
  # The eight closed lines are claims about arithmetic too, and a copied number drifts the way a copied claim does.
  # This re-derives every quotient from the recorded inputs, checks that the first gate to fire is the one the line
  # is recorded as binding on, and refuses an optimistic bound read as an opening. Source-level and data-free, so it
  # costs nothing and runs on every edit.
  local verdict_check=0
  python3 tools/study/viability.py > "$VERDICT_CHECK_LOG" 2>&1 || verdict_check=1
  # The pre-trade controls are measured rather than asserted in prose: the no-flag run must reproduce the
  # baseline, a permissive setting must not change it, and each named control must actually refuse an order
  # and still reconcile. tools/sweep/risk_check.sh holds the four runs and their invariants.
  local risk_check=0
  bash tools/sweep/risk_check.sh "$BIN" "$TRADES" "$SLICE_200K" BTC-PERPETUAL > "$RISK_CHECK_LOG" 2>&1 || risk_check=1
  l2=$("$BIN" l2_replay "$TRADES" "$SLICE_200K" BTC-PERPETUAL 0 active_l2 1 conservative \
        --fast-validation 2>&1 | grep -oE 'incremental_batches=117288|submitted_orders=406|trade_reports=1|queue_ahead_consumed=55460|realized_pnl=-0.002|equity=1000' | tokens)
  l1=$("$BIN" replay "$L1_TRADES" "$L1_BBO" BTCUSDT 0 optimized 1000000 2>&1 |
        grep -oE 'submitted_orders=13734|trade_reports=2277|fill_rate=0.175872|realized_pnl=-33.7861|equity=966.196' | tokens)
  [ "$l2" = "$L2_WANT" ] || rc=1
  [ "$l1" = "$L1_WANT" ] || rc=1
  # The recorder's assertion, which is what the recorder half of Stage A claims: the stream a replay
  # delivered, written back out in the replay shape and replayed again, is the same run. The
  # comparison drops the two kinds of line that have to differ, the input paths in the [Mode] line
  # and the [REC] line that only the recording run prints, and requires every other number to match
  # exactly: event counts, orders, fills, the queue that was consumed, PnL and the final equity.
  local rec_ok=0 rec_prefix="$TQ_OUT_DIR/lat/rec_gate"
  mkdir -p "$TQ_OUT_DIR"/lat
  # The recording run is paced at 200x, so the assertion covers the claim as Stage A words it — a
  # paced session becomes a replayable file — while the schedule stays a fraction of a second of wall
  # clock and the tier never waits out the window. The replay of the recording is unpaced, because
  # what is being compared is the decisions, not the sleeps.
  rec_a=$("$BIN" l2_replay "$TRADES" "$SLICE_200K" BTC-PERPETUAL 0 active_l2 1 prorata --fast-validation \
        --live-pacing=200 --record="$rec_prefix" 2>&1 | grep -v -e '^\[Mode:' -e '^\[REC\]' -e '^\[LIVE\]')
  rec_b=$("$BIN" l2_replay "${rec_prefix}_trades.csv" "${rec_prefix}_depth.csv" BTC-PERPETUAL 0 active_l2 1 \
        prorata --fast-validation 2>&1 | grep -v -e '^\[Mode:' -e '^\[REC\]' -e '^\[LIVE\]')
  [ "$rec_a" = "$rec_b" ] || rec_ok=1
  # The threading assertion: the same slice through a feed thread and a ring has to report the same
  # numbers as the direct path, because threading changes when a decision is taken and not what it is.
  # The [LATENCY] line is allowed to differ, being the measurement rather than the result, and it has
  # to carry exactly one hand-off per delivered event, which is checked against the run's own event
  # count instead of a number copied out of this script.
  local thr_ok=0 thr_raw thr plain
  thr_raw=$("$BIN" l2_replay "$TRADES" "$SLICE_200K" BTC-PERPETUAL 0 active_l2 1 prorata --fast-validation \
        --feed-thread 2>&1)
  plain=$("$BIN" l2_replay "$TRADES" "$SLICE_200K" BTC-PERPETUAL 0 active_l2 1 prorata --fast-validation \
        2>&1 | grep -v '^\[Mode:')
  thr=$(printf '%s' "$thr_raw" | grep -v -e '^\[Mode:' -e '^\[LATENCY\]')
  [ "$thr" = "$plain" ] || thr_ok=1
  thr_events=$(printf '%s' "$thr_raw" | grep -oE 'events=[0-9]+' | head -1 | sed 's/events=//')
  thr_handoffs=$(printf '%s' "$thr_raw" | grep -oE '^\[LATENCY\] handoffs=[0-9]+' | sed 's/.*=//')
  [ -n "$thr_events" ] && [ "$thr_events" = "$thr_handoffs" ] || thr_ok=1
  # The broker sits between the strategy and the engine, so a broker with no faults configured has to
  # produce the run without it, apart from the two lines that are the broker and the reconciliation, and
  # the reconciliation has to agree with the portfolio. A faulted broker, on the other hand, has to be
  # visible: a fault injection whose faults cannot be seen is worse than none, because the run carrying it
  # looks exactly like a clean one.
  local broker_ok=0 broker_raw broker_plain broker_break
  broker_raw=$("$BIN" l2_replay "$TRADES" "$SLICE_200K" BTC-PERPETUAL 0 active_l2 1 prorata --fast-validation \
        --paper-broker 2>&1)
  broker_plain=$("$BIN" l2_replay "$TRADES" "$SLICE_200K" BTC-PERPETUAL 0 active_l2 1 prorata --fast-validation \
        2>&1 | grep -v '^\[Mode:')
  [ "$(printf '%s' "$broker_raw" | grep -v -e '^\[Mode:' -e '^\[BROKER\]' -e '^\[RECON\]')" = "$broker_plain" ] ||
    broker_ok=1
  printf '%s' "$broker_raw" | grep -q '^\[RECON\].*status=ok' || broker_ok=1
  printf '%s' "$broker_raw" | grep -q '^\[RECON\].*quantity_breaks=0 max_quantity_break=0 net_quantity_break=0 gross_quantity_break=0' ||
    broker_ok=1
  printf '%s' "$broker_raw" | grep -q '^\[BROKER\].*orders_rejected=0 fills_seen=[0-9]* fills_split=0 fills_dropped=0' ||
    broker_ok=1
  # One lost execution report has to show up as a break, in the same columns the check above reads as
  # zero. Which column it lands in depends on the fills the window happens to have, so only the verdict
  # is asserted here.
  broker_break=$("$BIN" l2_replay "$TRADES" "$SLICE_200K" BTC-PERPETUAL 0 active_l2 1 prorata --fast-validation \
        --paper-broker --broker-drop-every=1 2>&1 | grep -oE '^\[RECON\].*status=[a-z]+$')
  printf '%s' "$broker_break" | grep -q 'status=break' || broker_ok=1
  # The two-book run: a second instrument into the same account. Three different claims, each its own number.
  # Both streams were delivered -- the event count equals the sum of the two books' own counts, which a merge
  # that dropped or duplicated a stream could not satisfy. Both books decided, one [EXECUTION] line each, which
  # is the count a single-book run cannot produce. And the account reports one book of two legs valued at each
  # instrument's own face value: ten dollars for a BTC contract, one for an ETH one, so a gross of 11 against a
  # net of 9 is what says the two legs are not the same position. The block is skipped when the second
  # instrument's data is not on disk, the way the funding block below is, because the archive is not in the tree.
  local multi_ok=0
  if [ -f "$ETH_TRADES" ] && [ -f "$SLICE_ETH_200K" ]; then
    local multi multi_events multi_booked multi_books multi_lines
    multi=$("$BIN" l2_replay "$TRADES" "$SLICE_200K" BTC-PERPETUAL 0 active_l2 1 prorata --fast-validation \
          --symbol-b=ETH-PERPETUAL --trades-b="$ETH_TRADES" --depth-b="$SLICE_ETH_200K" 2>&1)
    printf '%s' "$multi" |
      grep -q '^\[EXPOSURE\] symbols=2 legs=BTC-PERPETUAL:1:10,ETH-PERPETUAL:-1:-1 gross_usd=11 net_usd=9 gross_to_net=1.22222 fees_usd=0.0202$' ||
      multi_ok=1
    multi_lines=$(printf '%s' "$multi" | grep -c '^\[EXECUTION\] symbol=')
    [ "$multi_lines" = 2 ] || multi_ok=1
    multi_books=$(printf '%s' "$multi" | grep -oE '^\[L2 DATA\].* books=[0-9]+' | grep -oE 'books=[0-9]+' |
      sed 's/books=//' | head -1)
    [ "$multi_books" = 2 ] || multi_ok=1
    multi_events=$(printf '%s' "$multi" | grep -oE '^\[L2 DATA\].* events=[0-9]+' | grep -oE 'events=[0-9]+' |
      sed 's/events=//' | head -1)
    multi_booked=$(printf '%s' "$multi" | grep -oE '^\[BOOK\] .*events=[0-9]+' |
      awk -F'events=' '{sum += $2} END {print sum + 0}')
    [ -n "$multi_events" ] && [ "$multi_events" = "$multi_booked" ] || multi_ok=1
    # The cap is the account's, not each book's. With ten dollars the BTC book fills to ten and the ETH book is
    # refused every quote, because its own dollar would be the eleventh: the exposure line then reports one leg
    # rather than two, and the fees are the one book's. Two books each comparing their own notional with the same
    # cash would report two legs and eleven dollars here, which is the bug this assertion exists for.
    printf '%s' "$("$BIN" l2_replay "$TRADES" "$SLICE_200K" BTC-PERPETUAL 0 active_l2 1 prorata \
      --fast-validation --max-exposure-usd=10 --symbol-b=ETH-PERPETUAL --trades-b="$ETH_TRADES" \
      --depth-b="$SLICE_ETH_200K" 2>&1)" |
      grep -q '^\[EXPOSURE\] symbols=1 legs=BTC-PERPETUAL:1:10 gross_usd=10 net_usd=10 gross_to_net=1 fees_usd=0.0144$' ||
      multi_ok=1
  fi
  # The session's two halves: a run that writes its state, and a run that takes it over. What has to hold is that
  # the resumed run's account *is* the account the first run reported -- every field of [PORTFOLIO] and [EXPOSURE],
  # because a snapshot that loses one of them (a fee, a trade count, an entry price) leaves a different account and
  # nothing else would notice. The resumed run replays the same file and holds its own orders until the snapshot's
  # clock, so it has no decisions left to take and its summary is the state it was handed.
  local session_ok=0 session_dir
  session_dir=$(mktemp -d)
  "$BIN" l2_replay "$TRADES" "$SLICE_200K" BTC-PERPETUAL 0 active_l2 1 prorata --fast-validation \
    --snapshot-out="$session_dir/session" > "$session_dir/first.log" 2>&1 || session_ok=1
  "$BIN" l2_replay "$TRADES" "$SLICE_200K" BTC-PERPETUAL 0 active_l2 1 prorata --fast-validation \
    --snapshot-in="$session_dir/session" > "$session_dir/second.log" 2>&1 || session_ok=1
  grep -q '^toyquant-session 2$' "$session_dir/session" || session_ok=1
  local first_account second_account first_book second_book resume orders live gone
  first_account=$(grep -E '^\[PORTFOLIO\]' "$session_dir/first.log")
  second_account=$(grep -E '^\[PORTFOLIO\]' "$session_dir/second.log")
  first_book=$(grep -E '^\[EXPOSURE\]' "$session_dir/first.log")
  second_book=$(grep -E '^\[EXPOSURE\]' "$session_dir/second.log")
  [ -n "$first_account" ] && [ "$first_account" = "$second_account" ] || session_ok=1
  [ -n "$first_book" ] && [ "$first_book" = "$second_book" ] || session_ok=1
  resume=$(grep -E '^\[RESUME\]' "$session_dir/second.log")
  printf '%s' "$resume" | grep -q 'legs=1' || session_ok=1
  orders=$(printf '%s' "$resume" | grep -oE ' orders=[0-9]+' | grep -oE '[0-9]+')
  live=$(printf '%s' "$resume" | grep -oE ' live=[0-9]+' | grep -oE '[0-9]+')
  gone=$(printf '%s' "$resume" | grep -oE ' gone=[0-9]+' | grep -oE '[0-9]+')
  # Every order the snapshot listed is resolved into one of the two buckets, so the three numbers cannot drift
  # apart: an order that is neither live nor gone is an order the recovery did not look at.
  [ -n "$orders" ] && [ "$orders" = "$((live + gone))" ] || session_ok=1
  # The same two halves with two books: one account, one record per book, each with its own clock and id sequence.
  # The claim is the same -- the resumed run's account is the account the first run reported -- and the extra
  # assertion is that the snapshot names both books and that each of them resolves its own orders.
  if [ -f "$ETH_TRADES" ] && [ -f "$SLICE_ETH_200K" ]; then
    local pair_dir pair_first_account pair_second_account books resume_lines
    pair_dir=$(mktemp -d)
    "$BIN" l2_replay "$TRADES" "$SLICE_200K" BTC-PERPETUAL 0 active_l2 1 prorata --fast-validation \
      --symbol-b=ETH-PERPETUAL --trades-b="$ETH_TRADES" --depth-b="$SLICE_ETH_200K" \
      --snapshot-out="$pair_dir/session" > "$pair_dir/first.log" 2>&1 || session_ok=1
    "$BIN" l2_replay "$TRADES" "$SLICE_200K" BTC-PERPETUAL 0 active_l2 1 prorata --fast-validation \
      --symbol-b=ETH-PERPETUAL --trades-b="$ETH_TRADES" --depth-b="$SLICE_ETH_200K" \
      --snapshot-in="$pair_dir/session" > "$pair_dir/second.log" 2>&1 || session_ok=1
    books=$(grep -c '^book=' "$pair_dir/session")
    [ "$books" = 2 ] || session_ok=1
    resume_lines=$(grep -c '^\[RESUME\]' "$pair_dir/second.log")
    [ "$resume_lines" = 2 ] || session_ok=1
    pair_first_account=$(grep -E '^\[PORTFOLIO\]' "$pair_dir/first.log")
    pair_second_account=$(grep -E '^\[PORTFOLIO\]' "$pair_dir/second.log")
    [ -n "$pair_first_account" ] && [ "$pair_first_account" = "$pair_second_account" ] || session_ok=1
    [ "$(grep -E '^\[EXPOSURE\]' "$pair_dir/first.log")" = \
      "$(grep -E '^\[EXPOSURE\]' "$pair_dir/second.log")" ] || session_ok=1
    rm -rf "$pair_dir"
  fi
  rm -rf "$session_dir"
  # The end of the session, priced. A run that stops holding something has marked it at the last midpoint; --close-out
  # sends it out at the touch and reports what the exit cost. The assertion is the identity that holds whether or not
  # the exit filled: what was carried is what closed plus what is left, and the line says which of the three happened
  # (filled, refused, no liquidity at the touch) instead of leaving a reader to guess.
  local close_ok=0 close_line close_position close_closed close_residual
  close_line=$("$BIN" l2_replay "$TRADES" "$SLICE_200K" BTC-PERPETUAL 0 active_l2 1 prorata --fast-validation \
    --close-out 2>&1 | grep -oE '^\[WIND-DOWN\].*$')
  [ -n "$close_line" ] || close_ok=1
  close_position=$(printf '%s' "$close_line" | grep -oE ' position=-?[0-9]+' | grep -oE '\-?[0-9]+')
  close_closed=$(printf '%s' "$close_line" | grep -oE ' closed=[0-9]+' | grep -oE '[0-9]+')
  close_residual=$(printf '%s' "$close_line" | grep -oE ' residual=-?[0-9]+' | grep -oE '\-?[0-9]+')
  [ -n "$close_position" ] && [ -n "$close_closed" ] && [ -n "$close_residual" ] &&
    [ "${close_position#-}" = "$((close_closed + ${close_residual#-}))" ] || close_ok=1
  # The logged quote reference and the segmented-session carry (the 2026-12-25c parity ruler; both research-only,
  # default off). The fixture is built here on a MILLISECOND clock, because a schedule boundary is minutes of the UTC
  # day and the Deribit 200k slice's microsecond clock cannot address one: UP 00:00-00:08Z, a 0.0399/0.0401 book that
  # shifts to 0.0398/0.0400 at 2 s, a sell sweep at 2.05 s that fills the maker's 11 ct bid at 0.0398, a
  # standby gap 00:06-00:07Z with a buy print that fills the window-mode close-out, and 20 prints inside the touch in
  # the second active window so a run reset at the boundary can re-warm. `--log-fair-ref` is log-only: stripping its
  # three fields must reproduce the default-off run; `--continuous-replay` keeps the view state across the gap:
  # window mode closes out and re-enters flat with fresh q_med samples, continuous mode carries the 11 ct and its
  # 1,200-odd q_med samples and closes out only at the feed end.
  local synth_dir synth_sched off_out nofair_out on_out fair_line off_reentry on_reentry
  local off_i1 on_i1 off_samples on_samples
  synth_dir=$(mktemp -d)
  python3 - "$synth_dir" <<'PY'
import json, pathlib, sys
t0 = 1797984000000  # 2026-12-23T00:00:00Z, milliseconds
out = pathlib.Path(sys.argv[1])
sym = "UP-USDT-SWAP"
def book_line(ts, action, bids, asks):
    return json.dumps({"instId": sym, "action": action, "ts": str(ts),
                       "bids": [[f"{p:.4f}", str(s), "1"] for p, s in bids],
                       "asks": [[f"{p:.4f}", str(s), "1"] for p, s in asks]}, separators=(",", ":"))
rows = []
for ms in range(0, 480000, 100):
    if ms < 2000:
        bids = [(0.0399, 100), (0.0398, 100 + (ms // 100) % 2), (0.0397, 100)]
        asks = [(0.0401, 50), (0.0402, 50), (0.0403, 50)]
    else:
        bids = [(0.0398, 100 + (ms // 100) % 2), (0.0397, 100), (0.0396, 100)]
        asks = [(0.0400, 60), (0.0401, 60), (0.0402, 60)]
    # A snapshot every second keeps `last_view_` current: a replay's incremental batches do not advance it, and a
    # boundary walk always starts from the last snapshot, so the 00:06 and the 00:07 boundary each sit in their own
    # snapshot gap and are applied once (the gate asserts the transition count is 3 for both runs).
    if ms % 1000 == 0:
        rows.append(book_line(t0 + ms, "snapshot", bids, asks))
    else:
        rows.append(book_line(t0 + ms, "update", [(0.0398, bids[0][1])], []))
(out / "synth_depth.jsonl").write_text("\n".join(rows) + "\n")
tr = ["instrument_name,trade_id,side,price,size,created_time"]
tid = 1000
def add(ts, side, px, sz):
    global tid
    tr.append(f"{sym},{tid},{side},{px},{sz},{ts}")
    tid += 1
for k in range(20):
    add(t0 + 100 + k * 75, "buy" if k % 2 == 0 else "sell", "0.0401" if k % 2 == 0 else "0.0399", "1")
add(t0 + 2050, "sell", "0.0398", "200")       # fills the resting 0.0398 bid (100 ct ahead consumed)
add(t0 + 360500, "buy", "0.0398", "200")      # fills the window-mode close-out sell at the 00:06 boundary
for k in range(20):
    add(t0 + 420100 + k * 75, "buy" if k % 2 == 0 else "sell", "0.0399", "1")  # second-window warm-up, no fills
add(t0 + 479000, "sell", "0.0399", "1")
(out / "synth_trades.csv").write_text("\n".join(tr) + "\n")
PY
  synth_sched='00:00-00:06,active,100000000,500000000,3,10;00:06-00:07,standby,0,0,3,0;00:07-24:00,active,100000000,500000000,3,10'
  off_out=$("$BIN" l2_replay "$synth_dir/synth_trades.csv" "$synth_dir/synth_depth.jsonl" UP-USDT-SWAP 0 active_l2 1 \
    prorata --venue-tick-size=0.0001 --venue-tick-ack --fast-validation --schedule="$synth_sched" --signal-mode=depth_noguard --quote-distance-bps=15 \
    --target-notional-usd=4.30 --usd-cap-k=4 --advance-debounce-ms=5000 --as-skew-steady --order-latency-us=250000 \
    --cancel-latency-us=250000 --close-out --settle-residual --settle-taker-bps=5 --own-share-cap=0.5 \
    --q-med-window-sec=180 --log-fair-ref --record-orders="$synth_dir/off" 2>&1) || fairref_ok=1
  nofair_out=$("$BIN" l2_replay "$synth_dir/synth_trades.csv" "$synth_dir/synth_depth.jsonl" UP-USDT-SWAP 0 active_l2 1 \
    prorata --venue-tick-size=0.0001 --venue-tick-ack --fast-validation --schedule="$synth_sched" --signal-mode=depth_noguard --quote-distance-bps=15 \
    --target-notional-usd=4.30 --usd-cap-k=4 --advance-debounce-ms=5000 --as-skew-steady --order-latency-us=250000 \
    --cancel-latency-us=250000 --close-out --settle-residual --settle-taker-bps=5 --own-share-cap=0.5 \
    --q-med-window-sec=180 --record-orders="$synth_dir/nofair" 2>&1) || fairref_ok=1
  on_out=$("$BIN" l2_replay "$synth_dir/synth_trades.csv" "$synth_dir/synth_depth.jsonl" UP-USDT-SWAP 0 active_l2 1 \
    prorata --venue-tick-size=0.0001 --venue-tick-ack --fast-validation --schedule="$synth_sched" --signal-mode=depth_noguard --quote-distance-bps=15 \
    --target-notional-usd=4.30 --usd-cap-k=4 --advance-debounce-ms=5000 --as-skew-steady --order-latency-us=250000 \
    --cancel-latency-us=250000 --close-out --settle-residual --settle-taker-bps=5 --own-share-cap=0.5 \
    --q-med-window-sec=180 --log-fair-ref --continuous-replay --record-orders="$synth_dir/on" 2>&1) || continuous_ok=1
  # --log-fair-ref: the three fields are present on [I1] and only there; stripping them reproduces the default-off line.
  fair_line=$(printf '%s\n' "$off_out" | grep -m1 '^\[I1\]')
  printf '%s\n' "$fair_line" | grep -q ' fair_ref=' || fairref_ok=1
  printf '%s\n' "$fair_line" | grep -q ' fair_shift_ticks=' || fairref_ok=1
  printf '%s\n' "$fair_line" | grep -q ' fair_imb=' || fairref_ok=1
  # `[ORDER-LOG] path=` names the two runs' separate record files; it is the only line outside the [I1] fields that
  # may differ between the two runs.
  [ "$(printf '%s\n' "$off_out" | grep -v '^\[ORDER-LOG\]' | sed -E 's/ fair_ref=[^ ]+ fair_shift_ticks=[^ ]+ fair_imb=[^ ]+$//')" = "$(printf '%s\n' "$nofair_out" | grep -v '^\[ORDER-LOG\]')" ] ||
    fairref_ok=1
  printf '%s\n' "$nofair_out" | grep -q 'fair_ref=' && fairref_ok=1
  # fair_ref = price + fair_shift_ticks x tick; depth_noguard's fixed shift is 2 ticks, so shift = 2 x imbalance.
  python3 -c 'import re,sys
kv = dict(re.findall(r"(\w+)=([^\s]+)", sys.argv[1]))
p, r, s, i = float(kv["price"]), float(kv["fair_ref"]), float(kv["fair_shift_ticks"]), float(kv["fair_imb"])
assert abs((r - p) / 0.0001 - s) <= 0.05, (p, r, s)
assert abs(s - 2.0 * i) <= 0.01, (s, i)
assert -1.0 <= i <= 1.0 and abs(i) > 0.1, i' "$fair_line" || fairref_ok=1
  # --continuous-replay: the window-mode run closes out at the 00:06 boundary and re-enters flat; the continuous
  # run keeps the 11 ct position and the q_med window it built in the first active window, and closes out at the end.
  [ "$(printf '%s\n' "$off_out" | grep -c '^\[REGIME_TRANSITION\]')" = 3 ] || continuous_ok=1
  [ "$(printf '%s\n' "$on_out" | grep -c '^\[REGIME_TRANSITION\]')" = 3 ] || continuous_ok=1
  off_reentry=$(printf '%s\n' "$off_out" | grep -m1 '^\[REGIME_TRANSITION\] ts=1797984420000 from=standby to=active')
  on_reentry=$(printf '%s\n' "$on_out" | grep -m1 '^\[REGIME_TRANSITION\] ts=1797984420000 from=standby to=active')
  printf '%s\n' "$off_reentry" | grep -q ' position_units=0 ' || continuous_ok=1
  printf '%s\n' "$on_reentry" | grep -q ' position_units=110000000 ' || continuous_ok=1
  printf '%s\n' "$off_out" | grep -q '^\[WIND-DOWN\].* position=110000000 ' || continuous_ok=1
  printf '%s\n' "$on_out" | grep -q '^\[WIND-DOWN\].* position=110000000 ' || continuous_ok=1
  off_i1=$(printf '%s\n' "$off_out" | grep -m1 -E '^\[I1\] ts=17979844[2-9]')
  on_i1=$(printf '%s\n' "$on_out" | grep -m1 -E '^\[I1\] ts=17979844[2-9]')
  [ -n "$off_i1" ] && [ -n "$on_i1" ] || continuous_ok=1
  off_samples=$(printf '%s\n' "$off_i1" | grep -oE ' q_med_samples_bid=[0-9]+' | grep -oE '[0-9]+')
  on_samples=$(printf '%s\n' "$on_i1" | grep -oE ' q_med_samples_bid=[0-9]+' | grep -oE '[0-9]+')
  [ -n "$off_samples" ] && [ "$off_samples" -le 5 ] || continuous_ok=1
  [ -n "$on_samples" ] && [ "$on_samples" -ge 100 ] || continuous_ok=1
  printf '%s\n' "$off_i1" | grep -q ' q_med_fallback=[1-9]' || continuous_ok=1
  printf '%s\n' "$on_i1" | grep -q ' q_med_fallback=0' || continuous_ok=1
  rm -rf "$synth_dir"
  # A latched kill switch flattens. The two halves had to be fixed to make this true: the switch refused every order
  # including the one that would close the position, and the account was never marked during a run so the loss it
  # reads sat in the position rather than in the PnL. Here the limit is below the run's own loss, so the switch fires,
  # closes the contract the book was holding, and the account ends flat -- `[EXPOSURE] symbols=0` is the assertion,
  # because a halt that leaves the position open is a control that stops without reducing anything.
  local halt_ok=0 halt_line
  halt_line=$("$BIN" l2_replay "$TRADES" "$SLICE_200K" BTC-PERPETUAL 0 active_l2 1 prorata --fast-validation \
    --kill-switch-loss-usd=0.001 2>&1)
  printf '%s' "$halt_line" | grep -q 'kill_switch_triggered=1' || halt_ok=1
  printf '%s' "$halt_line" | grep -q 'kill_switch_closed_quantity=1' || halt_ok=1
  printf '%s' "$halt_line" | grep -q '^\[EXPOSURE\] symbols=0 legs=none' || halt_ok=1
  # And a limit the run never reaches leaves it exactly as it was: the control is opt-in, and a run that arms it above
  # its own loss keeps the numbers every document quotes.
  printf '%s' "$("$BIN" l2_replay "$TRADES" "$SLICE_200K" BTC-PERPETUAL 0 active_l2 1 prorata --fast-validation \
    --kill-switch-loss-usd=0.02 2>&1)" | grep -q 'kill_switch_triggered=0' || halt_ok=1
  # A depth file that never delivers a depth level used to produce a beautifully formatted run of zeros and an exit
  # code of zero -- a measurement of nothing that read like a result. It is an error now, and so is a book that was
  # given no market events in a run that trades several. Both are checked by their message, because the point is that
  # the run refuses rather than that it fails.
  local depth_guard_ok=0 guard_dir
  guard_dir=$(mktemp -d)
  printf 'exchange,symbol,timestamp,local_timestamp,is_snapshot,side,price,amount\n' > "$guard_dir/header_only.csv"
  "$BIN" l2_replay "$TRADES" "$guard_dir/header_only.csv" BTC-PERPETUAL 0 active_l2 1 prorata --fast-validation \
    > "$guard_dir/empty.log" 2>&1 && depth_guard_ok=1
  grep -q 'delivered no depth events' "$guard_dir/empty.log" || depth_guard_ok=1
  # A crossed snapshot is not a market. The book already refused the top of one; now it counts it, so a run that
  # skipped thousands of crossed books cannot read like a run whose strategy chose not to quote. The count rides on
  # [L2 DATA] and is absent when it is zero, which is why the clean run is asserted by its absence.
  printf 'exchange,symbol,timestamp,local_timestamp,is_snapshot,side,price,amount\n' > "$guard_dir/crossed.csv"
  printf 'deribit,BTC-PERPETUAL,1585699200245000,1585699200355684,true,bid,100.5,10\n' >> "$guard_dir/crossed.csv"
  printf 'deribit,BTC-PERPETUAL,1585699200245000,1585699200355684,true,ask,99.5,10\n' >> "$guard_dir/crossed.csv"
  printf 'exchange,symbol,timestamp,local_timestamp,id,side,price,amount\n' > "$guard_dir/trades.csv"
  printf 'deribit,BTC-PERPETUAL,1585699201296000,1585699201311299,70745369,buy,100.0,10\n' >> "$guard_dir/trades.csv"
  "$BIN" l2_replay "$guard_dir/trades.csv" "$guard_dir/crossed.csv" BTC-PERPETUAL 0 active_l2 1 prorata \
    --fast-validation 2>&1 | grep -q '^\[L2 DATA\].* crossed_book_batches=1' || depth_guard_ok=1
  # And the window every recorded number comes from has none: the count is a statement about the data, so a slice that
  # acquired a crossed book would change what those numbers mean.
  "$BIN" l2_replay "$TRADES" "$SLICE_200K" BTC-PERPETUAL 0 active_l2 1 prorata --fast-validation 2>&1 |
    grep -q 'crossed_book_batches' && depth_guard_ok=1
  rm -rf "$guard_dir"
  fi
  # The HALTED lock's session path (Phase 5a S3): the unit's environment names the seat, the state directory holds the
  # day's lock, and the session gates the strategy to Standby before the first view -- the lock the kill switch writes is
  # what stops a `Restart=always` from turning a kill into a silent re-arm. The two halves that make the lock a clock and
  # an identity are asserted too: yesterday's day is expired and another seat's name is not this seat. On the 200k slice a
  # live lock reads `submitted_orders=0` and everything unhalted reads 381.
  local halted_ok=0 halted_dir halted_day halted_yesterday halted_out
  halted_dir=$(mktemp -d)
  halted_day=$(date -u +%Y%m%d)
  halted_yesterday=$(date -u -d yesterday +%Y%m%d)
  mkdir -p "$halted_dir/state"
  printf 'reason=gate\n' > "$halted_dir/state/halted-gate-$halted_day.lock"
  halted_out=$(TOYQUANT_SEAT=gate TOYQUANT_STATE_DIR="$halted_dir/state" "$BIN" l2_replay "$TRADES" "$SLICE_200K" \
    BTC-PERPETUAL 0 active_l2 1 prorata --fast-validation 2>&1)
  printf '%s' "$halted_out" | grep -q '^\[HALTED\] seat=gate .*quoting nothing' || halted_ok=1
  printf '%s' "$halted_out" | grep -q 'submitted_orders=0' || halted_ok=1
  printf '%s' "$halted_out" | grep -q 'trade_reports=0' || halted_ok=1
  # The day in the name is the expiry: yesterday's lock is invisible to today and the seat quotes.
  rm -f "$halted_dir/state/halted-gate-$halted_day.lock"
  printf 'reason=gate\n' > "$halted_dir/state/halted-gate-$halted_yesterday.lock"
  halted_out=$(TOYQUANT_SEAT=gate TOYQUANT_STATE_DIR="$halted_dir/state" "$BIN" l2_replay "$TRADES" "$SLICE_200K" \
    BTC-PERPETUAL 0 active_l2 1 prorata --fast-validation 2>&1)
  printf '%s' "$halted_out" | grep -q '^\[HALTED\]' && halted_ok=1
  printf '%s' "$halted_out" | grep -qE 'submitted_orders=[1-9][0-9]*' || halted_ok=1
  # And the name is the identity: another seat's lock does not halt this one.
  rm -f "$halted_dir/state/halted-gate-$halted_yesterday.lock"
  printf 'reason=gate\n' > "$halted_dir/state/halted-other-$halted_day.lock"
  halted_out=$(TOYQUANT_SEAT=gate TOYQUANT_STATE_DIR="$halted_dir/state" "$BIN" l2_replay "$TRADES" "$SLICE_200K" \
    BTC-PERPETUAL 0 active_l2 1 prorata --fast-validation 2>&1)
  printf '%s' "$halted_out" | grep -q '^\[HALTED\]' && halted_ok=1
  printf '%s' "$halted_out" | grep -qE 'submitted_orders=[1-9][0-9]*' || halted_ok=1
  rm -rf "$halted_dir"
  # The runtime state JSON's schedule hash (Phase 5a S5) is the reader's own sha256 of the serialized rows -- the number
  # `live_config.py --write-schedule` puts in the sidecar and the health comparison recomputes. A local hash makes every
  # fresh start report "a reload the engine has not taken" (measured live 2026-12-07 16:43Z, the first NES schedule
  # start), so the identity is asserted here on the same slice, with no host.
  local runtime_ok=0 runtime_dir runtime_schedule runtime_hash
  runtime_dir=$(mktemp -d)
  runtime_schedule='00:00-12:00,standby,0,0,3,0;12:00-24:00,active,10000000,190000000,3,0'
  "$BIN" l2_replay "$TRADES" "$SLICE_200K" BTC-PERPETUAL 0 active_l2 1 prorata --fast-validation \
    --schedule="$runtime_schedule" --runtime-json="$runtime_dir/state.json" > /dev/null 2>&1 || runtime_ok=1
  runtime_hash=$(python3 -c 'import json,sys; print(json.load(open(sys.argv[1])).get("schedule_hash",""))' \
    "$runtime_dir/state.json" 2>/dev/null)
  [ "$runtime_hash" = "$(printf '%s' "$runtime_schedule" | sha256sum | cut -d' ' -f1)" ] || runtime_ok=1
  [ "$(python3 -c 'import json,sys; print(json.load(open(sys.argv[1])).get("schedule_rows",""))' \
    "$runtime_dir/state.json" 2>/dev/null)" = "2" ] || runtime_ok=1
  # The clock fields come from the feed, not from `last_view_`: a live session's normal depth event is an incremental
  # batch, and before the 2026-12-08 fix the state reported last_event=0 / a 1970 next boundary on such a run.
  [ "$(python3 -c 'import json,sys; print(1 if int(json.load(open(sys.argv[1])).get("last_event_utc_ms",0)) > 0 else 0)' \
    "$runtime_dir/state.json" 2>/dev/null)" = "1" ] || runtime_ok=1
  python3 -c 'import json,sys; s=json.load(open(sys.argv[1])); assert s.get("next_boundary_utc","").startswith("1970")==False' \
    "$runtime_dir/state.json" 2>/dev/null || runtime_ok=1
  rm -rf "$runtime_dir"
  # The numbers the documents quote are claims about this code, and hand-copied claims drift: one did,
  # a "thirty times per fill" that a re-measurement turned into ten. They are checked at the same gate
  # as the invariants, on the same slices, so a documented value that stops being true fails a run.
  local doc_check=0
  if [ "$mode" != code ]; then
    # A named document is what a documentation edit is about, and the whole set is what a commit is about: the verb
    # passes `docs` by default and the paths when it has them, so a page costs its own seconds rather than the set's.
    local doc_paths=docs
    if [ $# -gt 0 ]; then doc_paths="$@"; fi
    # shellcheck disable=SC2086
    python3 tools/gate/check_docs.py --binary "$BIN" $doc_paths \
      > "$DOC_CHECK_LOG" 2>&1 || doc_check=1
  fi
  # The IEX HIST reader walks the pcap, IP, UDP and IEX-TP framing that a decoder sits on top of. The file it
  # walks in this test is built by the tool rather than downloaded, because the archive is behind an account,
  # so the container walk is the part that can be checked on every edit. It says nothing about DEEP messages,
  # which is why the tool decodes none.
  local tool_check=0
  if [ "$mode" != docs ]; then
  python3 tools/sweep/okx_maker_baseline.py --self-test > "$TOOL_CHECK_LOG" 2>&1 || tool_check=1
  # After the baseline self-test's `>` above: a >> line before it would be truncated out of the log (the self-test still
  # ran and fails the tier through tool_check, but a passing line must be visible in the tool log).
  sweep_pick_self_test >> "$TOOL_CHECK_LOG" 2>&1 || tool_check=1
  # The sweep's CSV is the contract between a C++ run and the table every research cell is read from, and until now
  # nothing ran the tool at all. Two one-minute sweeps -- the maker and an execution parent -- and then the column
  # check: about a second each once the day's cut is cached, and it catches the two failures that were invisible in the
  # table (a taker-only row's `n/a` fee, and an `[EXECUTION_ALGO]` block that stopped being parsed).
  # Archive selection (2026-12-27): the first 11-22 400lv archive whose symbol also has an OKX trades CSV -- not the
  # alphabetically first archive, which picked AEON (no trades CSV) and made the gate red for every change.
  # `SWEEP_GATE_SYMBOL=TRB-USDT-SWAP` pins a symbol; a pin that is unavailable fails the tool check, never skips.
  sweep_day=2026-11-22
  sweep_pin=${SWEEP_GATE_SYMBOL:-}
  sweep_archive=""
  sweep_archive=$(sweep_archive_for "$sweep_day" "$TQ_DATA_DIR/v2/crypto" "$TQ_DATA_DIR/v2/crypto/trades_utc" \
                  "$sweep_pin") || sweep_archive=""
  if [ -n "$sweep_archive" ]; then
    sweep_symbol=$(basename "$sweep_archive" | sed 's/-L2orderbook.*//')
    sweep_work=$(mktemp -d)
    SWEEP_GATE_CUTS=/tmp/tq/gate_sweep
    python3 tools/sweep/okx_maker_baseline.py --symbol "$sweep_symbol" --days 2026-11-22 \
      --archives "$TQ_DATA_DIR/v2/crypto" \
      --start 14:59 --end 15:00 --cuts "$SWEEP_GATE_CUTS" --models prorata --base-spread-grid 3 \
      --refresh-grid 1 --out "$sweep_work/maker.csv" > "$sweep_work/maker.log" 2>&1
    python3 tools/sweep/okx_maker_baseline.py --symbol "$sweep_symbol" --days 2026-11-22 \
      --archives "$TQ_DATA_DIR/v2/crypto" \
      --start 14:59 --end 15:00 --strategy execution_l2 --cuts "$SWEEP_GATE_CUTS" --models prorata \
      --base-spread-grid "" --refresh-grid "" \
      --extra="--parent=sell:10000000:60 --algo=market --algo-entry=cross" \
      --out "$sweep_work/execution.csv" > "$sweep_work/execution.log" 2>&1
    python3 tools/gate/check_sweep_columns.py "$sweep_work/maker.csv" "$sweep_work/execution.csv" \
      >> "$TOOL_CHECK_LOG" 2>&1 || tool_check=1
    rm -rf "$sweep_work"
  elif [ -n "$sweep_pin" ]; then
    echo "sweep columns: FAIL SWEEP_GATE_SYMBOL=$sweep_pin has no 400-level archive with a trades CSV for $sweep_day under $TQ_DATA_DIR/v2/crypto" >> "$TOOL_CHECK_LOG"
    tool_check=1
  else
    echo "sweep columns: skipped, no 400-level archive with a trades CSV on disk for $sweep_day under $TQ_DATA_DIR/v2/crypto" >> "$TOOL_CHECK_LOG"
  fi
  python3 tools/fetch/fetch_iex_hist.py --self-test >> "$TOOL_CHECK_LOG" 2>&1 || tool_check=1
  # The trade fetch's multi-symbol slice: one venue-wide download kept per symbol, each instrument alone -- the fix for
  # the 2026-12-02 D3 pass that re-downloaded the same 28 archives four times (~8 h). Its self-test was added with the
  # mode; no tier ran the tool before.
  python3 tools/fetch/fetch_okx_trades.py --self-test >> "$TOOL_CHECK_LOG" 2>&1 || tool_check=1
  # The capacity table is arithmetic over the fee schedule, and that schedule is what every equities row in the
  # documents is priced with: a table of money is worth what its arithmetic is, so its own hand-checked cells run
  # here rather than being trusted.
  python3 tools/study/capacity_table.py --self-test >> "$TOOL_CHECK_LOG" 2>&1 || tool_check=1
  # The interval tool is the one that decides whether a mean is quotable at all, and its own arithmetic is checked
  # here for the same reason: an interval that was wrong in the direction of confidence would make every row it
  # touches look more settled than it is. Its replay mode is exercised by the marked block in
  # docs/PERFORMANCE_HISTORY.md, which the doc check above runs, so this tier does not replay the windows twice.
  python3 tools/study/pnl_interval.py --self-test >> "$TOOL_CHECK_LOG" 2>&1 || tool_check=1
  # The walk-forward is the tool that decides whether a swept parameter was a finding or the window it was found
  # on, and its selection rule, its tie rule, its handling of a missing cell and its two refusals are arithmetic a
  # document quotes: they run here so a change to any of them fails a gate rather than a re-read.
  python3 tools/study/walk_forward.py --self-test >> "$TOOL_CHECK_LOG" 2>&1 || tool_check=1
  # The summary tool is what turns a sweep CSV into the row a document quotes, and the spread it prints beside the median
  # is what told the last size ladder's story: a median carried by one day is not a curve.
  python3 tools/study/sweep_summary.py --self-test >> "$TOOL_CHECK_LOG" 2>&1 || tool_check=1
  # The volatility window is the tick range over a fixed window that `src/strategy/maker/active_l2_market_maker.h`
  # records as the thing its per-second speed cannot be. A range, the two averages and the median split are what a
  # document would quote, and the split's tie rule is the kind of detail that drifts silently, so it is checked.
  python3 tools/study/volatility_window.py --self-test >> "$TOOL_CHECK_LOG" 2>&1 || tool_check=1
  # The slice driver is what turns "are the quiet minutes the losing ones?" into two files that can be joined:
  # its per-slice parse of a run's own fields, its rule that a slice with no trade is counted rather than replayed,
  # and its refusal to turn a failed replay into a row of zeros are what a reader trusts, and a fake binary in its
  # self-test is cheaper than the ninety-six replays a real run needs.
  python3 tools/study/slice_pnl.py --self-test >> "$TOOL_CHECK_LOG" 2>&1 || tool_check=1
  # The relay owns the venue's message shapes and the order channel's translation, which nothing else in the tree
  # can check: its hand-built login signature against a pinned vector, a peer that verifies the login that crossed
  # a socket, the refusals, and the reconnect that re-logs-in and re-subscribes are what keep the live leg honest,
  # so they run here rather than being trusted. `tests/relay_order_channel_test` drives the simulated backend with
  # the real adapter; this runs the private route's own checks with no key and no endpoint.
  python3 tools/live/venue_relay.py --self-test >> "$TOOL_CHECK_LOG" 2>&1 || tool_check=1
  # The deploy's invariants are two files in this tree disagreeing, which is a thing a local gate can see and a host
  # cannot: a `RELAY_*` name the relay reads and the template does not define, the engine's endpoint and the relay's
  # listener naming different ports, a unit ordered before its dependency by `Wants=` only, a `TimeoutStopSec` shorter
  # than the engine's own cancel sweep, a program a unit names and the bundle never ships. Every one of those cost a
  # deploy round trip before this line existed (audit of 2026-11-27, rules 1-8 in the tool's docstring).
  python3 tools/gate/check_deploy.py --self-test >> "$TOOL_CHECK_LOG" 2>&1 || tool_check=1
  # The rejection guard's wrapper: a seat that quotes all window and never trades is a fault; the timer runs this.
  bash deploy/reject_guard_seats.sh --self-test >> "$TOOL_CHECK_LOG" 2>&1 || tool_check=1
  # The window-timer sync: the bootstrap and the seat action share it, so a broken one is a silent window.
  bash deploy/window_timers.sh --self-test >> "$TOOL_CHECK_LOG" 2>&1 || tool_check=1
  # Phase 5a S3's manual unlock: the reasons archived before the locks go, the dirty lock too, idempotent, a missing seat
  # refused. It is the operator's way out of a halted seat, so its self-test belongs to the tier that proves it.
  bash deploy/unlock_seat.sh --self-test >> "$TOOL_CHECK_LOG" 2>&1 || tool_check=1
  # The config dry-run the pre-commit hook runs: a good profile passes, a gapped schedule is refused by the reader's
  # --check (not only by --flags), a non-config path runs nothing.
  bash tools/gate/check_config.sh --self-test >> "$TOOL_CHECK_LOG" 2>&1 || tool_check=1
  # The control-plane patrol: the clean pass, the mid-row degrade (apply=now, one signal), the idempotent trigger, the
  # restore and the broken-gate error -- the P4 migration's self-test.
  python3 deploy/gate_patrol.py --self-test >> "$TOOL_CHECK_LOG" 2>&1 || tool_check=1
  python3 tools/gate/check_deploy.py >> "$TOOL_CHECK_LOG" 2>&1 || tool_check=1
  # The live config is a contract: the template's keys are the engine's flags, and an unknown key is refused by name. That
  # is what keeps `config/live.yaml` from silently becoming a different run than its file says.
  python3 tools/live/live_config.py --self-test >> "$TOOL_CHECK_LOG" 2>&1 || tool_check=1
  # The calendar gate is the live units' `ExecStartPre`: its DST arithmetic, its band edges, its two policies and the
  # typos it refuses decide whether a window opens, so they run here rather than on the host at 13:30 UTC.
  python3 tools/live/calendar_gate.py --self-test >> "$TOOL_CHECK_LOG" 2>&1 || tool_check=1
  # The calendar's one fetched layer: payload shapes (milliseconds and seconds), the carry-forward when a fetch fails,
  # the atomic write, and the cross-check that may warn and may never close a window.
  python3 tools/live/sync_venue_calendar.py --self-test >> "$TOOL_CHECK_LOG" 2>&1 || tool_check=1
  # The three public context columns: the 24-hour arithmetic, the floor on a short series, and the rule that a venue
  # refusal is an empty cell with a reason rather than a zero. The report and the backtest join both read this module.
  python3 tools/live/venue_context.py --self-test >> "$TOOL_CHECK_LOG" 2>&1 || tool_check=1
  # The order record's rotation: the engine opens its record with trunc, so the rotation runs as the unit's last
  # ExecStartPre to move the previous session aside. The self-test pins the missing-record pass, a rotation, the
  # session cap and the unwritable-archive exit-0 rule (an archive must never cost a window).
  bash deploy/rotate_order_record.sh --self-test >> "$TOOL_CHECK_LOG" 2>&1 || tool_check=1
  # The window series' reader: the `window` verb rebuilds the CSV out of an `--ops ledger` job log, and the first row the
  # deployed report wrote carried a quoted `verdict_detail` with a comma in it (measured 2026-12-09 15:04Z: the naive
  # comma count read 27 columns against 26 and the whole series was refused). Its self-test pins the quoted cell.
  python3 tools/ops/window_ledger.py --self-test >> "$TOOL_CHECK_LOG" 2>&1 || tool_check=1
  # The join that puts those columns beside a sweep's per-day rows: the cache round-trip, the blank-not-zero rule and
  # the day it cannot fill, which is the shape that decides whether a cross-month row is readable at all.
  python3 tools/study/env_columns.py --self-test >> "$TOOL_CHECK_LOG" 2>&1 || tool_check=1
  # The admission ruler as code: six clauses registered before the batch ran, one line a candidate, and the two
  # replacement clauses read against the baseline's own numbers. A conclusion read off a table by eye is a conclusion
  # that depends on who read it; this is the same reading twice.
  python3 tools/study/window_admission.py --self-test >> "$TOOL_CHECK_LOG" 2>&1 || tool_check=1
  # The funnel's arithmetic: the moments of a hand-computable series, the standard error's closed form, the expected
  # maximum rising with the trial count, and a refusal by name. A page that quotes a deflated ratio needs the number
  # under it to be one the gate can recompute.
  python3 tools/study/significance.py --self-test >> "$TOOL_CHECK_LOG" 2>&1 || tool_check=1
  # The sim-vs-real gap: the queue model's error, read as the signed difference between a replay's fill rate/net and the
  # record's own. Its self-test pins the sign, the rounding and the unmeasured hole.
  python3 tools/study/sim_vs_real.py --self-test >> "$TOOL_CHECK_LOG" 2>&1 || tool_check=1
  # The daily driver: it starts the replay with the record's own latency and the profile's strategy keys. Its self-test
  # pins the profile-to-flag mapping and the hole-is-dropped rule.
  python3 tools/study/sim_vs_real_daily.py --self-test >> "$TOOL_CHECK_LOG" 2>&1 || tool_check=1
  # The four-term P&L split that extends fill_decomposition (which has no self-test and is not wired here): capture,
  # markout, inventory_carry and fee must telescope to net_pnl_usd, the fee break is named, and a term's variance is
  # reported apart from its mean. The same class as the comment above -- a self-test no tier invokes is a wish.
  python3 tools/study/pnl_attribution.py --self-test >> "$TOOL_CHECK_LOG" 2>&1 || tool_check=1
  # The market physical quantities (tau_hold, sigma, kappa) the white-box derivation reads: the percentile
  # interpolation and the two record readers, on a synthetic two-order record.
  python3 tools/study/market_profile.py --self-test >> "$TOOL_CHECK_LOG" 2>&1 || tool_check=1
  # The white-box derivation: the A-S half-spread (adverse-selection + inventory terms, fee floor), the decay fit
  # and the skew slope, pinned on hand cases.
  python3 tools/study/derive_params.py --self-test >> "$TOOL_CHECK_LOG" 2>&1 || tool_check=1
  # The guarded Relay restart: the three guards (non-trading window, no live session, code changed) as pure logic. Its
  # self-test pins the window edges, the session states and the changed/unknown commit.
  python3 deploy/relay_restart_guard.py --self-test >> "$TOOL_CHECK_LOG" 2>&1 || tool_check=1
  # The fold's first step: remove seat 1's facts from the shared env and keep the credential. Its self-test pins that.
  bash deploy/retire_seat1.sh --self-test >> "$TOOL_CHECK_LOG" 2>&1 || tool_check=1
  # The fold's last step: enable @up's timers and retire the plain unit's. Its self-test pins the clock read and --check.
  bash deploy/fold_finish.sh --self-test >> "$TOOL_CHECK_LOG" 2>&1 || tool_check=1
  # The report itself: its window's clock, its empty cells, the bar's five clauses and the ledger row one window a
  # file. It needs no network and no journal, so a change to the mail's arithmetic fails here instead of on the host.
  python3 deploy/daily_report.py --self-test >> "$TOOL_CHECK_LOG" 2>&1 || tool_check=1
  # S8-5: the notifications -- the two mails' composition and the failure episode's cooldown, so one crash loop is one
  # mail rather than five (2026-12-04). It ran only at predeploy until the Phase 5a acceptance list named it; a self-test
  # no tier invokes is a wish (the record path's own two, 2026-11-30).
  python3 deploy/notify.py --self-test >> "$TOOL_CHECK_LOG" 2>&1 || tool_check=1
  # S8-6: the health check's schedule comparison -- the expected row at a sampled instant, the sidecar hash and the
  # mismatch sentence. The tool was written for Gate 2 (2026-12-07) and its self-test had no tier running it.
  python3 tools/live/health_schedule.py --self-test >> "$TOOL_CHECK_LOG" 2>&1 || tool_check=1
  # The record's three measured distributions: the round trip from a submission to its first report, the post-only and
  # reject rates, and the two window bounds that select one window from an appended file. This is the input a
  # sim-to-real calibration quotes, so a percentile that drifts has to fail here rather than in a nightly reading.
  python3 tools/live/record_stats.py --self-test >> "$TOOL_CHECK_LOG" 2>&1 || tool_check=1
  # The other two halves of the record path, which until 2026-11-30 had a self-test that **nothing ran**: a self-test no
  # tier invokes is a wish, and the day the recorder gained two columns the dump's own fixture lost a field and passed
  # nowhere -- the failure was found by reading a log instead of by this list. Both parse a record, so a column that moves
  # is a refusal here rather than a window with no rows in it.
  python3 tools/live/record_dump.py --self-test >> "$TOOL_CHECK_LOG" 2>&1 || tool_check=1
  # The close-out review: a reconciled window passes, each break is caught by name, and an empty cell is unknown
  # rather than a pass. The 2026-11-30 row is what it was built on -- its eleven decomposition clauses reconcile to
  # the digit, and its 13:30 label is the residue it now names as a `label_start` failure.
  python3 tools/ops/closeout_check.py --self-test >> "$TOOL_CHECK_LOG" 2>&1 || tool_check=1
  # The one-line seat-day verdict (PASS|SKIP|DIRTY|UNKNOWN) built on the close-out review: the N-seat plan's second item,
  # it reads the same three artifacts and adds the skip classification. Same class -- a self-test no tier invokes is a wish.
  python3 tools/ops/seat_day.py --self-test >> "$TOOL_CHECK_LOG" 2>&1 || tool_check=1
  python3 deploy/order_summary.py --self-test >> "$TOOL_CHECK_LOG" 2>&1 || tool_check=1
  # The parameter registry and the coupling invariants: the live keys classified, the authority rule held against the
  # tool's own allowlist, and the relations a single-value check let drift -- a `$6` stop under a `$160` cap was one.
  python3 tools/gate/check_params.py --self-test >> "$TOOL_CHECK_LOG" 2>&1 || tool_check=1
  python3 tools/gate/check_params.py >> "$TOOL_CHECK_LOG" 2>&1 || tool_check=1
  # The account's total share: the owner's 1.0x sum (config/seats_risk.json) is the authority and the 750/1.5x policy
  # is the backstop (owner 2026-12-07). This ran only by hand until 2026-12-07, when a 5/19 NES cell at 1.006x was
  # caught by a manual `--seats` read and not by the gate.
  python3 tools/gate/check_params.py --seats >> "$TOOL_CHECK_LOG" 2>&1 || tool_check=1
  # Every seat's profile through the Chain-1 peak derivation against seats_risk.json (2026-12-30: --seats trusts the
  # row, so the 12-29 UP fill's peak 288 vs 291 passed commit/deploy until the audit ran this sweep; fixed 402e286).
  python3 tools/gate/check_params.py --seats-profiles >> "$TOOL_CHECK_LOG" 2>&1 || tool_check=1
  # The generated schema against the three sources it is derived from: the registry's five fields, live_config.FLAGS'
  # flag and allowlist, and the C++ AppConfig defaults and parse branches. A schema the sources no longer produce is a
  # red gate, not a note -- the mirror is only worth something if drift fails the build.
  python3 tools/gate/check_params.py --schema >> "$TOOL_CHECK_LOG" 2>&1 || tool_check=1
  # The seat manifests against the profiles and the floors: the Phase-1 mirror (one file per seat, one account policy)
  # must reproduce the running seats' facts before the writer renders from it -- the ceiling declared twice has to be the
  # same number, and the ceiling sum stays inside the account policy's write-time budget.
  python3 tools/gate/check_seats.py --self-test >> "$TOOL_CHECK_LOG" 2>&1 || tool_check=1
  python3 tools/gate/check_seats.py --check >> "$TOOL_CHECK_LOG" 2>&1 || tool_check=1
  # The L4 gate's decision table: pass, dead season, unmeasurable, and the promise that no reading can produce the
  # unit-failure code -- the difference between a skipped window and a failed unit is this file's whole contract.
  python3 tools/live/liquidity_gate.py --self-test >> "$TOOL_CHECK_LOG" 2>&1 || tool_check=1
  # The two seat scripts: the start repairs a file's identity and refuses a missing seat by name, and the probe refuses
  # the window, a running instance, a two-contract clip and the main seat's ceiling. Both were written in answer to the
  # 2026-11-29 NES start, and neither had a self-test in this list until it was asked for.
  bash deploy/start_seat.sh --self-test >> "$TOOL_CHECK_LOG" 2>&1 || tool_check=1
  # The post-change composite read and the dispatch-time predeploy: the calendar precheck and the action-scoped
  # self-test table are the fast path's two new moving parts (2026-12-30), so their own self-tests ride the tier.
  bash deploy/verify_seat.sh --self-test >> "$TOOL_CHECK_LOG" 2>&1 || tool_check=1
  bash tools/ops/predeploy.sh --self-test >> "$TOOL_CHECK_LOG" 2>&1 || tool_check=1
  bash deploy/seat_probe.sh --self-test >> "$TOOL_CHECK_LOG" 2>&1 || tool_check=1
  # The profile installer's two targets: seat 1 is the plain unit's `live.yaml`/`live.env`, a named seat is
  # `live-<seat>.*`. Its self-test existed and no tier ran it, which is how the 2026-12-02 install wrote an inert
  # `/etc/toyquant/live-1.yaml` while the window kept reading `live.yaml` -- a self-test no tier invokes is a wish.
  bash deploy/install_profile.sh --self-test >> "$TOOL_CHECK_LOG" 2>&1 || tool_check=1
  # The seat writer's own proof: a seat rendered from the template and one rendered from its manifest (Phase 1 Stage 2),
  # the refusals, the carry-over, and the manifest render byte-identical to its profile -- same class as install_profile's,
  # a self-test that existed and no tier invoked.
  python3 deploy/seat_files.py --self-test >> "$TOOL_CHECK_LOG" 2>&1 || tool_check=1
  # The host inventory's own proof: the seat table, the missing-file refusal, --facts per seat, and (Phase 2) the
  # sum(ceiling)/equity refusal over the policy's max_ceiling_to_equity -- its self-test existed and no tier ran it.
  bash deploy/seat_inventory.sh --self-test >> "$TOOL_CHECK_LOG" 2>&1 || tool_check=1
  # The workspace capture timers: each oneshot's TimeoutStartSec must outlive its --max-seconds (the DNA capture was
  # killed at 16:40 UTC daily by UP's 60,000 s timeout until 2026-12-19; the self-test parses both numbers back out of
  # the rendered units).
  bash deploy/local/install_workspace_timers.sh --self-test >> "$TOOL_CHECK_LOG" 2>&1 || tool_check=1
  # Cut 4's resolver is one definition in two languages, and the gate ran neither half until this line: a shell that
  # resolved `TQ_DATA_DIR` differently from the Python reader would be a second definition, and the failure it hides is
  # the one the card's bar tests -- both roots pointed elsewhere. The Python half is its self-test; the shell half is
  # asserted here because `roots.sh` is sourced rather than executed, and a relative override has to land under the
  # repository root even when the caller started in `/tmp`.
  python3 tools/lib/roots.py --self-test >> "$TOOL_CHECK_LOG" 2>&1 || tool_check=1
  bash -c 'root=$1
    ( cd /tmp && unset TQ_DATA_DIR TQ_OUT_DIR TQ_TMP_DIR && . "$root/tools/lib/roots.sh" &&
      [ "$TQ_DATA_DIR" = "$root/data" ] && [ "$TQ_OUT_DIR" = "$root/out" ] && [ "$TQ_TMP_DIR" = "$root/tmp" ] ) ||
      { echo "roots.sh: defaults do not resolve under $root from /tmp"; exit 1; }
    ( cd /tmp && export TQ_DATA_DIR=relative-data && . "$root/tools/lib/roots.sh" &&
      [ "$TQ_DATA_DIR" = "$root/relative-data" ] ) ||
      { echo "roots.sh: a relative data override did not land under $root"; exit 1; }
    ( export TQ_OUT_DIR=/tmp/tq-absolute-out && . "$root/tools/lib/roots.sh" &&
      [ "$TQ_OUT_DIR" = /tmp/tq-absolute-out ] ) ||
      { echo "roots.sh: an absolute out override did not win"; exit 1; }
    ( cd /tmp && export TQ_TMP_DIR=relative-tmp && . "$root/tools/lib/roots.sh" &&
      [ "$TQ_TMP_DIR" = "$root/relative-tmp" ] ) ||
      { echo "roots.sh: a relative tmp override did not land under $root"; exit 1; }' _ "$PWD" \
    >> "$TOOL_CHECK_LOG" 2>&1 || tool_check=1
  # The queue's own table: a duplicate name refused, a failed job's exit recorded, the disk guard blocking instead of
  # filling `/tmp`, the artifact cell, and the status of a table whose last row carries no verdict -- the last one
  # returned 1 after printing until it was fixed, so the self-test pins it. It runs here because a self-test no tier
  # invokes is a wish (the record path's own two, 2026-11-30).
  bash tools/ops/jobq.sh self-test >> "$TOOL_CHECK_LOG" 2>&1 || tool_check=1
  # The Google Drive lane's rclone wrapper: the pacer/tps flags that stop gdrive's rate limit (measured 2026-12-02, a
  # bare --transfers 4 sat 3h25m on rateLimitExceeded). Its self-test pins that the flags and both verbs are in the command.
  bash tools/ops/cloud_sync.sh --self-test >> "$TOOL_CHECK_LOG" 2>&1 || tool_check=1
  # The close's cloud tail: the generated record (ledger + journal extracts + reports) to the ops layer, on top of
  # cloud_sync.sh. Its self-test pins that both roots name the ops layer.
  bash tools/ops/eod_sync.sh --self-test >> "$TOOL_CHECK_LOG" 2>&1 || tool_check=1
  # The pre-replay hydrate: pull the raw layer's missing archives. Its self-test pins the pull direction.
  bash tools/ops/hydrate.sh --self-test >> "$TOOL_CHECK_LOG" 2>&1 || tool_check=1
  # The data disk's floor: warn below 30 GB and name the audited eviction. Its self-test pins the threshold both ways.
  bash tools/ops/disk_guard.sh --self-test >> "$TOOL_CHECK_LOG" 2>&1 || tool_check=1
  # The project-wide space guard's policy/alert contract; it must run in the code tier so a broken guard is caught
  # before the next fill-up, not after a reboot.
  python3 tools/ops/space_guard.py --self-test >> "$TOOL_CHECK_LOG" 2>&1 || tool_check=1
  # The wind-down's real price: the mid from the day's own book archive, the book's price for the quantity, and the
  # record's fill -- the measurement a static `--settle-taker-bps`/`--settle-slippage-ticks` assumption is replaced by.
  python3 tools/live/close_cost.py --self-test >> "$TOOL_CHECK_LOG" 2>&1 || tool_check=1
  # A figure that no longer matches the script that draws it is a picture of a system that changed, and neither the
  # site build nor the prose lint reads a `.svg`. Both figures are checked here for that reason: the same contract,
  # and the path figures are the ones a reader meets before any number.
  python3 tools/study/figure_path.py --check >> "$TOOL_CHECK_LOG" 2>&1 || tool_check=1
  python3 tools/study/figure_charge.py --check >> "$TOOL_CHECK_LOG" 2>&1 || tool_check=1
  # A tool script that only works from the repository root is a script a reader meets broken, and the two that were
  # in that state -- `tools/sweep/compare_runs.sh` and `workload_matrix.sh` -- were written before the convention was
  # checked rather than remembered. The invariant is mechanical, so it is a loop: every script opens with the same
  # `cd`, except `lib.sh` (sourced into this script), `detach.sh` (whose whole job is to run in the caller's
  # directory) and `tools/lib/roots.sh` (sourced by the scripts that resolve the generated roots -- a sourced
  # file that cds would move its *caller*, which is the opposite of a guard). `bash -n` rides along, because a syntax error in a tool nothing runs until an afternoon it is needed
  # is the same kind of drift as a missing guard.
  for script in tools/*/*.sh; do
    bash -n "$script" || { echo "syntax error: $script" >> "$TOOL_CHECK_LOG"; tool_check=1; }
    case "$script" in tools/gate/lib.sh|tools/gate/detach.sh|tools/lib/roots.sh) continue ;; esac
    grep -q 'cd "$(dirname "$0")/../.."' "$script" || {
      echo "no cd guard: $script" >> "$TOOL_CHECK_LOG"; tool_check=1; }
  done
  # P2, the stateful stop: one resting order at the simulated venue, SIGTERM, and the four lines the bar names
  # (exit 0, under 5 s, the steps, the venue holding nothing). It is here rather than in tier0 because it drives the
  # real binary through the real unit invocation -- `session_shutdown_test` pins the machine, and the machine was never
  # the defect on 2026-12-01; the session drove it without arming it, and only a run can catch that. Measured on the
  # session's own failure: with the arming removed the smoke reads 20,115 ms and no `step=done`, so it is a bar rather
  # than a ceremony.
  python3 tools/live/stop_smoke.py --binary "$BIN" > "$STOP_SMOKE_LOG" 2>&1 || stop_ok=1
  # Phase 3, the adopted start: the real binary against the scripted order relay -- pending 2 -> 0 and an adopted
  # long, an over-bound refusal (no order, no close, dirty lock), and flat omitted vs flat written producing the same
  # start/recon lines and first order. The full 22-scenario matrix is `tools/live/adopt_smoke.py --all`; this default
  # six-scenario cut (adopted start, over-bound refusal, flat parity, HALTED/dirty/flock gate) runs in ~5 s. It is here for the same reason the stop smoke is: only a run of the
  # binary proves the start path reached quoting, adopted the venue's q and refused where it must.
  python3 tools/live/adopt_smoke.py --binary "$BIN" > "$ADOPT_SMOKE_LOG" 2>&1 || adopt_ok=1
  fi
  local label=tier1
  [ "$mode" = code ] && label=code
  [ "$mode" = docs ] && label=docs
  if [ $rc -eq 0 ] && [ $rec_ok -eq 0 ] && [ $thr_ok -eq 0 ] && [ $broker_ok -eq 0 ] &&
     [ $multi_ok -eq 0 ] &&
     [ $session_ok -eq 0 ] &&
     [ $close_ok -eq 0 ] &&
     [ $fairref_ok -eq 0 ] &&
     [ $continuous_ok -eq 0 ] &&
     [ $halt_ok -eq 0 ] &&
     [ $halted_ok -eq 0 ] &&
     [ $runtime_ok -eq 0 ] &&
     [ $depth_guard_ok -eq 0 ] &&
     [ $doc_check -eq 0 ] &&
     [ $fields_check -eq 0 ] && [ $prose_check -eq 0 ] && [ $tool_check -eq 0 ] &&
     [ $stop_ok -eq 0 ] &&
     [ $adopt_ok -eq 0 ] &&
     [ $leak_check -eq 0 ] &&
     [ $live_cfg_ok -eq 0 ] &&
     [ $verdict_check -eq 0 ]; then
    echo "$label OK"
    return 0
  fi
  echo "$label MISMATCH"
  [ $rec_ok -eq 0 ] || echo "  recorder: replaying the recording did not reproduce the run"
  [ $thr_ok -eq 0 ] || echo "  threads: the threaded run did not match the direct run, or its hand-off count did not"
  [ $broker_ok -eq 0 ] || echo "  broker: the brokered run did not match the direct one, or a lost report was not reported"
  [ $multi_ok -eq 0 ] ||
    echo "  multi: the two-book run did not report two books, two legs, or the sum of its own event counts"
  [ $session_ok -eq 0 ] ||
    echo "  session: the resumed run did not report the account the first run left, or an order went unresolved"
  [ $close_ok -eq 0 ] ||
    echo "  close: the end-of-session line is missing, or what it closed and left does not add up to what it carried"
  [ $fairref_ok -eq 0 ] ||
    echo "  fair-ref: --log-fair-ref did not add its three fields to [I1], changed a line it should not, or the fields disagree with the quote arithmetic"
  [ $continuous_ok -eq 0 ] ||
    echo "  continuous: --continuous-replay did not carry the position and view state across the standby gap, or the window-mode close-out moved"
  [ $halt_ok -eq 0 ] ||
    echo "  halt: the kill switch fired and left the account holding something, or a limit it never reaches changed the run"
  [ $halted_ok -eq 0 ] ||
    echo "  halted: the day's lock did not stop the quoting, or a lock that was expired/another seat's did"
  [ $runtime_ok -eq 0 ] ||
    echo "  runtime: the runtime state JSON's schedule hash is not the reader's sha256, or the row count is wrong"
  [ $depth_guard_ok -eq 0 ] ||
    echo "  depth: an empty depth file or a crossed book was not reported, or the recorded window acquired a crossed one"
  [ $fields_check -eq 0 ] || sed 's/^/  fields: /' "$FIELD_CHECK_LOG"
  [ $leak_check -eq 0 ] || sed 's/^/  leak: /' "$LEAK_CHECK_LOG"
  [ $live_cfg_ok -eq 0 ] || sed 's/^/  live config: /' "$LIVE_CFG_LOG"
  [ $prose_check -eq 0 ] || sed 's/^/  prose: /' "$PROSE_CHECK_LOG"
  [ $tool_check -eq 0 ] || sed 's/^/  tool: /' "$TOOL_CHECK_LOG"
  [ $stop_ok -eq 0 ] || sed 's/^/  stop: /' "$STOP_SMOKE_LOG"
  [ $adopt_ok -eq 0 ] || sed 's/^/  adopt: /' "$ADOPT_SMOKE_LOG"
  [ $verdict_check -eq 0 ] || grep -v '^     also:' "$VERDICT_CHECK_LOG" | sed 's/^/  verdict: /'
  [ $risk_check -eq 0 ] || sed 's/^/  risk: /' "$RISK_CHECK_LOG"
  [ "$l2" = "$L2_WANT" ] || { echo "  L2 want: $L2_WANT"; echo "  L2 got : $l2"; }
  [ "$l1" = "$L1_WANT" ] || { echo "  L1 want: $L1_WANT"; echo "  L1 got : $l1"; }
  [ $doc_check -eq 0 ] || sed 's/^/  doc: /' "$DOC_CHECK_LOG"
  return 1
}

full_hash() {
  # The mode line carries absolute input paths, so it would make the reference a fact about one checkout rather than
  # about the code: dropping it is what lets the hash live in the tree and mean something on any machine. Nothing
  # else is filtered, because the point of this tier is that every number in the run is identical.
  "$BIN" l2_replay "$TRADES" "$FULL_DEPTH" BTC-PERPETUAL 0 active_l2 1 conservative \
    --fast-validation 2>&1 | grep -v '^\[Mode:' | sha256sum | cut -d' ' -f1
}

tier2() {
  if [ ! -f "$REF_HASH" ]; then
    echo "tier2 SKIP (no reference in the tree yet; run: tools/gate/verify_l2.sh ref)"
    return 0
  fi
  local now
  now=$(full_hash)
  if [ "$now" = "$(cat "$REF_HASH")" ]; then
    echo "tier2 OK"
    return 0
  fi
  echo "tier2 MISMATCH"
  echo "  reference: $(cat "$REF_HASH")"
  echo "  current  : $now"
  return 1
}

# Tier 3 sanitizes the code that the other tiers only measure. A leak in the block reader, an out-of-range
# slot in the ladder or a signed overflow in the parser is invisible in a normal build. The build is
# incremental, so the cost is a rebuild of whatever changed plus a few seconds of running, and
# -fno-sanitize-recover=all makes the first undefined behaviour abort instead of warning, so a finding cannot
# be missed by reading the log too quickly. If the toolchain has no sanitizers the tier skips rather than
# failing: a missing compiler feature is not a regression in this code.
tier3() {
  local asan_build_dir=out/build/linux-asan
  local log
  log=$(mktemp)
  if ! cmake --preset linux-asan > "$log" 2>&1; then
    echo "tier3 SKIP (the sanitizer preset did not configure on this toolchain)"
    return 0
  fi
  if ! cmake --build "$asan_build_dir" -j"$(nproc)" >> "$log" 2>&1; then
    echo "tier3 MISMATCH (sanitizer build failed)"
    tail -20 "$log" | sed 's/^/  /'
    return 1
  fi
  local rc=0
  ASAN_OPTIONS="detect_leaks=1:abort_on_error=1" UBSAN_OPTIONS="print_stacktrace=1" \
    ctest --test-dir "$asan_build_dir" >> "$log" 2>&1 || rc=1
  ASAN_OPTIONS="detect_leaks=1:abort_on_error=1" UBSAN_OPTIONS="print_stacktrace=1" \
    "$asan_build_dir/toy_quant" l2_replay "$TRADES" "$SLICE_200K" BTC-PERPETUAL 0 active_l2 1 prorata \
    --fast-validation --no-output >> "$log" 2>&1 || rc=1
  local finding
  finding=$(grep -m3 -E 'ERROR: AddressSanitizer|runtime error:|LeakSanitizer' "$log")
  if [ $rc -eq 0 ] && [ -z "$finding" ]; then
    echo "tier3 OK"
    return 0
  fi
  echo "tier3 MISMATCH"
  [ -z "$finding" ] || echo "$finding" | sed 's/^/  /'
  [ $rc -eq 0 ] || tail -5 "$log" | sed 's/^/  /'
  return 1
}

# The smallest real assertion in the repository: two replays and the six fields they are checked on, a third of a
# second with the slices cut. It exists because the gap between "it compiles" and "it is worth twelve seconds of
# invariants" is where most of a change's mistakes are, and the six fields below are the cheapest thing that can see
# them: an event count, the order count, the fill count, the queue consumed, the PnL and the final equity.
smoke() {
  ensure_slices
  local l2 l1 rc=0
  l2=$("$BIN" l2_replay "$TRADES" "$SLICE_200K" BTC-PERPETUAL 0 active_l2 1 conservative \
        --fast-validation 2>&1 | grep -oE 'incremental_batches=117288|submitted_orders=406|trade_reports=1|queue_ahead_consumed=55460|realized_pnl=-0.002|equity=1000' | tokens)
  l1=$("$BIN" replay "$L1_TRADES" "$L1_BBO" BTCUSDT 0 optimized 1000000 2>&1 |
        grep -oE 'submitted_orders=13734|trade_reports=2277|fill_rate=0.175872|realized_pnl=-33.7861|equity=966.196' | tokens)
  [ "$l2" = "$L2_WANT" ] || { echo "smoke MISMATCH"; echo "  L2 want: $L2_WANT"; echo "  L2 got : $l2"; rc=1; }
  [ "$l1" = "$L1_WANT" ] || { [ $rc -eq 0 ] && echo "smoke MISMATCH"; echo "  L1 want: $L1_WANT"; echo "  L1 got : $l1"; rc=1; }
  [ $rc -eq 0 ] && echo "smoke OK"
  return $rc
}

case "${1:-fast}" in
  smoke) require_fresh_binary || exit 1; smoke ;;
  code) require_fresh_binary || exit 1; ensure_slices; rc=0; tier0 || rc=1; tier1 code || rc=1; exit $rc ;;
  docs) shift; ensure_slices; BIN="${GATE_BIN:-$DEFAULT_BIN}"; require_fresh_binary || exit 1
        python3 tools/study/roadmap_index.py --check >/dev/null || { echo "  docs FAIL: docs/ROADMAP_INDEX.md is stale (tools/study/roadmap_index.py --write)" >&2; exit 1; }
        tier1 docs "$@" ;;
  fast) require_fresh_binary || exit 1; ensure_slices; rc=0; tier0 || rc=1; tier1 || rc=1; exit $rc ;;
  ref)  require_fresh_binary || exit 1; ensure_slices; full_hash > "$REF_HASH"; echo "reference stored: $(cat "$REF_HASH")" ;;
  full) require_fresh_binary || exit 1; ensure_slices; tier2 ;;
  asan) ensure_slices; tier3 ;;
  all)  require_fresh_binary || exit 1; ensure_slices; rc=0; tier0 || rc=1; tier1 || rc=1; tier2 || rc=1; tier3 || rc=1; exit $rc ;;
  sweep-pick) sweep_pick_self_test ;;
  *)    echo "usage: tools/gate/verify_l2.sh smoke|code|docs [paths]|fast|ref|full|asan|all|sweep-pick [binary]" >&2; exit 2 ;;
esac
