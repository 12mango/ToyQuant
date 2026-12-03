#!/usr/bin/env python3
"""Split a replay window's P&L into four orthogonal per-fill terms that must add up to `net_pnl_usd`, at three horizons.

This is an extension of `fill_decomposition.py`, not a second instrument. That tool already writes the identity
`net = spread + drift - fees` and checks it against the sweep CSV's `net_usd`, but its "drift" lumps two different
risks into one number: the short-horizon adverse selection right after a fill (what a state gate can shrink) and the
long-horizon move of the inventory held to the window's close (what a position term is). It also reports only sums,
so a term whose *mean* is small but whose per-fill dispersion is large reads as quiet when it is the risk. This tool
extends the same record reader, mid series and sweep reconciliation, splits the drift at a markout horizon, reads the
decision at THREE horizons, and slices the fills by state so a state that "looks neutral on average but bleeds in the
tail" is visible.

Four terms, each one number per maker fill, summed over a window:

    capture + markout(t) + inventory_carry(t) - fee == net_pnl_usd        (a HARD check, at every horizon)

  * **capture**          -- `sign * (mid_at_fill - price) * coins`: what the fill earned at the instant it happened,
                           against the mid of the book it arrived into. Horizon-independent.
  * **markout(t)**       -- `sign * (mid_at_horizon - mid_at_fill) * coins`: the horizon drift. Signed as favourable
                           drift, so a fill that is adversely selected reads a *negative* markout. This is the identity
                           term; its negative is the engine's "adverse selection" cost (`run_accounting.cpp` prices
                           `adverse_selection += markout` as `price - last_mid` for a buy).
  * **inventory_carry(t)**-- `sign * (mid_at_end - mid_at_horizon) * coins`: the remaining drift from the markout
                           horizon to the window close. Because the horizon mid cancels out of the sum, this shifts per
                           horizon while the four-term total does not.
  * **fee**              -- the record's own `fee` column, in USD (subtracted). Horizon-independent.

The identity holds at every horizon because `capture + markout(t) + inventory_carry(t)` telescopes to
`sign * (mid_at_end - price) * coins`, which does not depend on `t`. The headline reported beside the carry is the
**markout net** -- the P&L of the fill priced at the markout horizon, before the inventory is carried to the close:

    markout_net(t) = sign * (mid_at_horizon - price) * coins - fee
                   = capture + markout(t) - fee                 (drift-signed markout)
                   = capture - adverse_selection(t) - fee       (adverse_selection = -markout, the engine's sign)

so `markout_net(t) + inventory_carry(t) == net_pnl_usd` at every horizon. The spec's "capture - markout - fee" is this
same number read with `markout` as the adverse-selection *cost* (the engine's sign); this file keeps the identity term
`markout` drift-signed (it is the sign that telescopes) and states the equivalence here.

The horizons are `--horizons-ms 1000,5000,30000` (default 1s, 5s, 30s). The 1s horizon is the convention every other
reader of `rec_*_orders.csv` uses (`fill_basis_asymmetry.py` and `fill_markout_by_state.py` both price
`fm.mid_at(mids, stamp + 1000)`); the 5s and 30s horizons separate a fill's immediate adverse selection from the longer
drift that becomes inventory carry.

The per-fill data source is the same pair `fill_decomposition.decompose` opens, read the same way (maker rows only,
because the venue's record carries the counterparty's mirror taker rows too):

  * `rec_<day>_orders.csv` (under `--records`, default `/tmp/tq/fill_state`) -- columns `kind` (`report`),
    `exec_type` (`trade`), `liquidity_role` (`maker`), `side` (`B`/`S`), `price`, `qty` (engine units, `/ 1e6` coins),
    `ts` (session clock, ms), `fee` (USD). The record's own `mid` column is available but the reconciliation prices
    from the cut, the way `decompose` does.
  * `out/cuts/okx_<follower>_<day>_<start>_<end>.jsonl` -- the book for the window, named with BOTH bounds (e.g.
    `okx_UP-USDT-SWAP_2026-11-28_1330_1530.jsonl`). The window bounds are `--start HH:MM` / `--end HH:MM` (default
    13:30/15:30); the two-bound name is resolved first and the legacy one-bound `okx_<follower>_<day>_<start>.jsonl` is
    the fallback, so a warm legacy cache still reads. This tool reads the cut once into a `(ts, mid, spread)` series with
    the same book maintenance `fm.mids_from_jsonl` uses, so `mid_at_fill`, `mid_at_horizon` and the bid-ask spread at
    fill time all come from one pass; the last mid before `--end` is `mid_at_end`.

STATE SLICING. `--slice` groups the maker fills by one dimension and reports, per bucket and per horizon, the fill
count and the markout-net **median, mean, and per-fill variance/std-dev** (the fourth lesson: "the mean of the position
term is not its risk" -- `docs/RETROSPECTIVE.md`, "Reading a table by its sums"):

  * `halfhour` -- 48 buckets a day, from the record's `ts` (session clock, epoch ms): `(ts // 1_800_000) % 48`, i.e.
    the UTC half-hour of the day.
  * `spread`   -- the bid-ask spread at fill time, read from the cut at the fill's timestamp and binned by tick width
    (`--tick`, default 0.0001 = UP-USDT-SWAP's price step): 1 tick / 2 / 3 / 4+.
  * `clip`    -- the quote layer the filled order was (1 primary, 2..N the `--extra-layers`), from the record's `clip`
    column. Bucketed by the raw layer number.
  * `queue`   -- the displayed queue ahead of the order at fill, from the record's `queue_ahead` column, binned to the
    two states that matter: `front` (0, the order was first) and `back` (anything larger). The record carries both
    columns now; a record without them still gets a named "column absent" refusal.

    python3 tools/study/pnl_attribution.py --days 2026-11-05,2026-11-26 --sweep /tmp/tq/db40000/f1_control.csv \
        --horizons-ms 1000,5000,30000 --slice spread
    python3 tools/study/pnl_attribution.py --self-test
"""
import argparse
import csv
import json
import math
import statistics
import sys
import tempfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import fill_decomposition as fd  # noqa: E402  (the record reader, the sweep reader, the window bounds: one implementation)

# 1s / 5s / 30s / 3m / 10m. The short horizons carry the hard identity (every fill has a mid that far ahead); the long
# ones carry the macro shape -- a curve that recovers by 30s and turns back down by 10m is a slow trend, not reversion.
HORIZONS_MS = (1000, 5000, 30000, 180000, 600000)
TOLERANCE_USD = 0.01                # a cent: the tolerance fill_decomposition reconciles against
QUANTITY_SCALE = fd.QUANTITY_SCALE
TICK = 0.0001                       # UP-USDT-SWAP's price step, for the spread-width bucket
HALF_HOUR_MS = 1_800_000            # 48 buckets a day
TERMS = ("capture", "markout", "inventory_carry", "fee")
IDENTITY = "capture + markout + inventory_carry - fee == net_pnl_usd"
# The two columns the C++ Ack-latency change will add; the `clip`/`queue` slices read them and refuse until they exist.
CLIP_COLUMN = "clip"
QUEUE_COLUMN = "queue_ahead"
SPREAD_BUCKET_ORDER = ("1", "2", "3", "4+")


def series_at(series, stamp, column):
    """The value of `column` in the last series record at or before `stamp`, or None when the series is empty or the
    stamp predates it. `series` is a list of tuples whose first element is the timestamp.
    """
    if not series or stamp < series[0][0]:
        return None
    low, high, found = 0, len(series) - 1, None
    while low <= high:
        middle = (low + high) // 2
        if series[middle][0] <= stamp:
            found = series[middle][column]
            low = middle + 1
        else:
            high = middle - 1
    return found


def halfhour_of(stamp):
    """The UTC half-hour bucket of a session-clock timestamp, 0..47 (48 buckets a day)."""
    return (stamp // HALF_HOUR_MS) % 48


def halfhour_label(bucket):
    """`27` -> `13:30`, the start of that UTC half-hour."""
    return f"{bucket // 2:02d}:{bucket % 2 * 30:02d}"


def spread_bucket(spread, tick):
    """The tick-width bucket of a bid-ask spread: `1`, `2`, `3` or `4+`."""
    if spread is None or spread <= 0.0:
        return "?"
    ticks = spread / tick
    if ticks <= 1.0:
        return "1"
    if ticks <= 2.0:
        return "2"
    if ticks <= 3.0:
        return "3"
    return "4+"


def book_series(path, end_ms):
    """`(ts, mid, spread)` per change, read from the cut's jsonl.

    The book maintenance mirrors `fm.mids_from_jsonl` (levels whose size reaches zero are deleted; a mid needs both
    sides), extended to also carry the bid-ask spread, so the mid, the horizon mid and the fill-time spread all come from
    one pass and cannot disagree. The series is clipped at `end_ms`; the book is maintained from the file's first record
    so the window opens on a populated touch.
    """
    book = {"bid": {}, "ask": {}}
    best = {"bid": None, "ask": None}
    series, last = [], (None, None)
    with open(path, encoding="utf-8", errors="replace") as handle:
        for line in handle:
            line = line.strip()
            if not line.startswith("{"):
                continue
            record = json.loads(line)
            ts = int(record["ts"])
            if ts >= end_ms:
                break
            touched = {"bid": [], "ask": []}
            for key, side in (("bids", "bid"), ("asks", "ask")):
                for price, size, *_ in record.get(key, []):
                    price, size = float(price), float(size)
                    if size == 0.0:
                        book[side].pop(price, None)
                    else:
                        book[side][price] = size
                    touched[side].append((price, size))
            if not book["bid"]:
                best["bid"] = None
            elif best["bid"] is None or best["bid"] not in book["bid"]:
                best["bid"] = max(book["bid"])
            else:
                for price, size in touched["bid"]:
                    if size > 0.0 and price > best["bid"]:
                        best["bid"] = price
            if not book["ask"]:
                best["ask"] = None
            elif best["ask"] is None or best["ask"] not in book["ask"]:
                best["ask"] = min(book["ask"])
            else:
                for price, size in touched["ask"]:
                    if size > 0.0 and price < best["ask"]:
                        best["ask"] = price
            if best["bid"] is None or best["ask"] is None:
                continue
            mid = 0.5 * (best["bid"] + best["ask"])
            spread = best["ask"] - best["bid"]
            if (mid, spread) != last:
                series.append((ts, mid, spread))
                last = (mid, spread)
    return series


def attribute(fills, mid_at, end_mid, horizons=HORIZONS_MS):
    """Per-fill attribution at every horizon.

    `fills` is an iterable of dicts with `side` (`B`/`S`), `price`, `coins`, `fee` and `ts` (ms). Returns
    `(capture, fees, markout, carry, markout_net)` where `capture` and `fees` are horizon-independent lists and the other
    three are dicts keyed by horizon. A fill whose mid, horizon mid or end mid is missing is skipped; its absence is the
    caller's to report. In production the horizon is far shorter than the window, so `mid_at(stamp + t)` always exists
    whenever `mid_at(stamp)` does and every list stays aligned.
    """
    capture, fees = [], []
    markout = {tau: [] for tau in horizons}
    carry = {tau: [] for tau in horizons}
    markout_net = {tau: [] for tau in horizons}
    for row in fills:
        stamp = int(row["ts"])
        price = float(row["price"])
        coins = float(row["coins"])
        mid = mid_at(stamp)
        if mid is None or end_mid is None or price <= 0.0:
            continue
        sign = 1.0 if row["side"] == "B" else -1.0
        cap = sign * (mid - price) * coins
        fee = float(row.get("fee") or 0.0)
        capture.append(cap)
        fees.append(fee)
        for tau in horizons:
            mid_h = mid_at(stamp + tau)
            if mid_h is None:
                continue
            mk = sign * (mid_h - mid) * coins
            ck = sign * (end_mid - mid_h) * coins
            markout[tau].append(mk)
            carry[tau].append(ck)
            markout_net[tau].append(cap + mk - fee)  # = sign*(mid_h - price)*coins - fee
    return capture, fees, markout, carry, markout_net


def percentile(values, pct):
    """The `pct`-th percentile by linear interpolation over the sorted series; empty reads 0.0."""
    s = sorted(values)
    if not s:
        return 0.0
    k = (len(s) - 1) * pct / 100.0
    lo = int(math.floor(k))
    hi = int(math.ceil(k))
    if lo == hi:
        return s[lo]
    return s[lo] * (hi - k) + s[hi] * (k - lo)


def terms_stats(values):
    """The sum, mean per fill, population per-fill variance/std-dev, and the P10/P90 tail of one term's series.

    The tail is what a mean hides: a maker that is calm almost always and loses a pulse on one fill reads a healthy mean
    and a deep P10, which is the "pulse jump" a coin's tail has to catch."""
    n = len(values)
    if n == 0:
        return {"sum": 0.0, "mean": 0.0, "median": 0.0, "variance": 0.0, "stddev": 0.0, "p10": 0.0, "p90": 0.0, "n": 0}
    total = sum(values)
    mean = total / n
    variance = sum((value - mean) ** 2 for value in values) / n
    return {"sum": total, "mean": mean, "median": statistics.median(values), "variance": variance,
            "stddev": math.sqrt(variance), "p10": percentile(values, 10.0), "p90": percentile(values, 90.0), "n": n}


def reconcile(capture, markout, carry, fees, net_pnl_usd, tolerance=TOLERANCE_USD):
    """The four-term identity against the replay's `net_pnl_usd`, as a dict plus the gap and the verdict."""
    sums = {"capture": sum(capture), "markout": sum(markout), "inventory_carry": sum(carry), "fee": sum(fees)}
    gross = sums["capture"] + sums["markout"] + sums["inventory_carry"]
    implied = gross - sums["fee"]
    gap = implied - net_pnl_usd
    return {**sums, "gross": gross, "implied": implied, "net": net_pnl_usd, "gap": gap,
            "ok": abs(gap) <= tolerance, "fills": len(capture)}


def name_the_break(result, tolerance=TOLERANCE_USD):
    """Which term disagrees when the identity fails, or None when it holds.

    `capture + markout + inventory_carry` is exact against `sign * (mid_at_end - price) * coins` by construction (the
    horizon mid cancels), so the external gap against `net_pnl_usd` can only come from the fee column or from a fill set
    that is missing or extra rows. The fee term is named when the recorded fee differs from what the gross implies
    (`gross - net_pnl_usd`); otherwise the fill set -- the three price terms -- is named.
    """
    if result["ok"]:
        return None
    fee_implied = result["gross"] - result["net"]
    if abs(result["fee"] - fee_implied) > tolerance:
        return "fee"
    return "fill set (capture + markout + inventory_carry)"


def record_fills(record, extra=None):
    """The maker fills of one record as dicts ready for `attribute`, with `coins` already scaled.

    The filter is the one every reader of this file shares (`fill_decomposition`, `fill_basis_asymmetry`,
    `gate_latency_counterfactual`): `kind == report`, `exec_type == trade`, `liquidity_role == maker`, because the venue
    writes the counterparty's mirror taker rows and counting them would halve the meaning of every term. `extra` names an
    optional record column (the `clip`/`queue` slices) carried through as `slice_value`.
    """
    fills = []
    with open(record, newline="") as handle:
        for row in csv.DictReader(handle):
            if row["kind"] != "report" or row["exec_type"] != "trade":
                continue
            if row.get("liquidity_role") != "maker":
                continue
            fill = {"ts": int(row["ts"]), "side": row["side"], "price": float(row["price"]),
                    "coins": float(row["qty"]) / QUANTITY_SCALE, "fee": float(row["fee"] or 0.0)}
            if extra:
                fill["slice_value"] = row.get(extra)
            fills.append(fill)
    return fills


def record_fieldnames(record):
    """The header columns of one record, for the `clip`/`queue` absence check."""
    with open(record, newline="") as handle:
        reader = csv.DictReader(handle)
        return reader.fieldnames or []


def slice_refusal(dimension, column, fieldnames):
    """The named refusal a `clip`/`queue` slice prints when its column has not landed yet."""
    available = ", ".join(fieldnames) if fieldnames else "(no columns)"
    return (f"pnl_attribution: --slice {dimension}: the record has no `{column}` column "
            f"(it is added by the C++ Ack-latency change); refused. Record columns: {available}")


def slice_key(fill, dimension, spread_value):
    """The bucket key of one fill under a slice dimension."""
    if dimension == "halfhour":
        return halfhour_of(int(fill["ts"]))
    if dimension == "spread":
        return spread_bucket(spread_value, TICK)
    if dimension == "queue":
        # `queue_ahead` is a continuous displayed size; bin it to the two states that matter: at the front (0) or
        # behind (anything larger). Empty reads as `?`.
        value = fill.get("slice_value")
        if value in (None, ""):
            return "?"
        try:
            return "front" if int(value) == 0 else "back"
        except ValueError:
            return "?"
    # clip: the raw record column value, empty reads as `?`.
    value = fill.get("slice_value")
    return value if value not in (None, "") else "?"


def bucket_order(keys, dimension):
    """The bucket order to print in: numeric for halfhour, tick order for spread, lexical for clip/queue."""
    if dimension == "halfhour":
        return sorted(keys)
    if dimension == "spread":
        rank = {name: index for index, name in enumerate(SPREAD_BUCKET_ORDER)}
        return sorted(keys, key=lambda key: rank.get(key, len(SPREAD_BUCKET_ORDER)))
    if dimension == "queue":
        order = {"front": 0, "back": 1, "?": 2}
        return sorted(keys, key=lambda key: order.get(key, len(order)))
    return sorted(keys)


def slice_report(markout_net, keys, horizons, dimension):
    """Group fills by `keys` (one key per fill, aligned with `markout_net`'s lists) and return per-bucket stats.

    Returns a list of `(label, n, {horizon: stats})` in a stable bucket order. `markout_net` is the per-horizon dict from
    `attribute`; `keys` is a list the same length as each horizon's list.
    """
    grouped = {}
    for index, key in enumerate(keys):
        grouped.setdefault(key, []).append(index)
    rows = []
    for key in bucket_order(list(grouped.keys()), dimension):
        indices = grouped[key]
        row = {"label": key, "n": len(indices), "horizons": {}}
        for tau in horizons:
            values = [markout_net[tau][i] for i in indices]
            row["horizons"][tau] = terms_stats(values)
        rows.append(row)
    return rows


def format_term_table(capture, fees, markout, carry, horizons):
    """The four terms with sum/mean/variance/std-dev: capture and fee once, markout and carry per horizon."""
    lines = []
    for name, values in (("capture", capture), ("fee", fees)):
        stats = terms_stats(values)
        lines.append(f"{name:>16}  {'-':>6}  sum={stats['sum']:>+12.4f}  mean={stats['mean']:>+12.4f}  "
                     f"var={stats['variance']:>12.4f}  std={stats['stddev']:>12.4f}")
    for tau in horizons:
        for name, values in (("markout", markout[tau]), ("inventory_carry", carry[tau])):
            stats = terms_stats(values)
            lines.append(f"{name:>16}  {tau // 1000:>4}s  sum={stats['sum']:>+12.4f}  mean={stats['mean']:>+12.4f}  "
                         f"var={stats['variance']:>12.4f}  std={stats['stddev']:>12.4f}")
    return "\n".join(lines)


def cut_stems(day, follower, start, end):
    """The cut's file stems in resolution order: the two-bound name, then the legacy one-bound name.

    The cut is written as `okx_{follower}_{day}_{start}_{end}.jsonl` now (both bounds, e.g. `_1330_1530`); the legacy
    `okx_{follower}_{day}_{start}.jsonl` (`_1330`) is kept as a fallback so a warm cache of the old name still reads.
    """
    start_s = start.replace(":", "")
    end_s = end.replace(":", "")
    return (f"okx_{follower}_{day}_{start_s}_{end_s}", f"okx_{follower}_{day}_{start_s}")


def resolve_cut(cuts_dir, day, follower, start, end):
    """The first existing cut for the window: the two-bound name, then the legacy one-bound name, or None."""
    for stem in cut_stems(day, follower, start, end):
        path = Path(cuts_dir) / f"{stem}.jsonl"
        if path.exists():
            return path
    return None


def attribute_day(day, follower, records, horizons, tick, dimension, start, end):
    """One window's attribution and slice keys, or a refusal when the record, cut or a stub column is absent.

    Returns `(payload, why)` where `payload` is a dict on success and None on refusal; `why` carries the reason.
    """
    record = Path(records) / f"rec_{day}_orders.csv"
    cut = resolve_cut(fd.roots.out("cuts"), day, follower, start, end)
    if not record.exists() or cut is None:
        return None, f"{day}: no record or no cut"
    start_ms, end_ms = fd.fm.bl.window_bounds(day, start, end)
    series = book_series(str(cut), end_ms)
    if not series:
        return None, f"{day}: the cut holds no mid"
    end_mid = series[-1][1]
    extra = None
    if dimension == "clip":
        fieldnames = record_fieldnames(record)
        if CLIP_COLUMN not in fieldnames:
            return None, slice_refusal("clip", CLIP_COLUMN, fieldnames)
        extra = CLIP_COLUMN
    elif dimension == "queue":
        fieldnames = record_fieldnames(record)
        if QUEUE_COLUMN not in fieldnames:
            return None, slice_refusal("queue", QUEUE_COLUMN, fieldnames)
        extra = QUEUE_COLUMN
    fills = record_fills(record, extra)
    if not fills:
        return None, f"{day}: no maker fill in the record"
    mid_at = lambda stamp: series_at(series, stamp, 1)  # noqa: E731
    spread_at = lambda stamp: series_at(series, stamp, 2)  # noqa: E731
    capture, fees, markout, carry, markout_net = attribute(fills, mid_at, end_mid, horizons)
    # The per-fill spread and slice key, aligned with `attribute`'s lists: a fill that `attribute` skipped (no mid) is
    # dropped here by the same test, so the key list stays aligned with the horizon lists.
    keys, spreads = [], []
    for row in fills:
        if mid_at(int(row["ts"])) is None or float(row["price"]) <= 0.0:
            continue
        spread = spread_at(int(row["ts"]))
        spreads.append(spread)
        keys.append(slice_key(row, dimension, spread))
    skipped = len(fills) - len(capture)
    return {"capture": capture, "fees": fees, "markout": markout, "carry": carry, "markout_net": markout_net,
            "keys": keys, "end_mid": end_mid, "total": len(fills), "skipped": skipped}, ""


def self_test():
    """Synthetic fills for the four-term telescoping, the multi-horizon split, the bucket rules and the stub refusal.

    The book series is built in memory and read through `series_at`, so the horizons and the telescoping are exercised on
    the same code path a real day uses, with no record or cut on disk.
    """
    # (ts, mid, spread): the mid falls to 99.5 by 1s, 99.0 by 5s, and recovers to 101 by 30s (the close). One buy filled
    # at 99.0 against a mid of 100.0, one coin, no fee: capture +1.0 and net = (101 - 99) = +2.0 at every horizon.
    series = [(0, 100.0, 0.0002), (1000, 99.5, 0.0003), (5000, 99.0, 0.0001), (30000, 101.0, 0.0002)]
    end_mid = 101.0
    mid_at = lambda stamp: series_at(series, stamp, 1)  # noqa: E731
    horizons = (1000, 5000, 30000)
    fills = [{"ts": 0, "side": "B", "price": 99.0, "coins": 1.0, "fee": 0.0}]
    capture, fees, markout, carry, markout_net = attribute(fills, mid_at, end_mid, horizons)
    assert capture == [1.0] and fees == [0.0], (capture, fees)
    # The split at each horizon, hand-checked: markout is the drift, carry the rest, and their sum is the constant net.
    assert markout[1000] == [-0.5] and carry[1000] == [1.5] and markout_net[1000] == [0.5], (markout, carry, markout_net)
    assert markout[5000] == [-1.0] and carry[5000] == [2.0] and markout_net[5000] == [0.0], (markout, carry, markout_net)
    assert markout[30000] == [1.0] and carry[30000] == [0.0] and markout_net[30000] == [2.0], (markout, carry, markout_net)
    # The identity holds at every horizon (it telescopes to the close, so it is the same 2.0 three times), and
    # markout_net + inventory_carry == net at each horizon.
    for tau in horizons:
        check = reconcile(capture, markout[tau], carry[tau], fees, 2.0)
        assert check["ok"] and abs(check["gap"]) < 1e-12, (tau, check)
        assert abs(sum(markout_net[tau]) + sum(carry[tau]) - 2.0) < 1e-12, (tau, markout_net[tau], carry[tau])

    # The fee break, still named on the fee term at the horizon that holds the identity's other three terms exact.
    fills[0]["fee"] = 1.0
    capture, fees, markout, carry, markout_net = attribute(fills, mid_at, end_mid, horizons)
    check = reconcile(capture, markout[1000], carry[1000], fees, 2.0)
    assert not check["ok"] and abs(check["gap"] - -1.0) < 1e-12, check
    assert name_the_break(check) == "fee", check

    # Two terms with the same mean and different variance: the reporting must separate what the mean cannot. A flat
    # series and a two-point spread both mean 1.0; the flat one has zero variance and the spread one has variance 1.0.
    flat = terms_stats([1.0, 1.0, 1.0, 1.0])
    wide = terms_stats([0.0, 0.0, 2.0, 2.0])
    assert flat["mean"] == wide["mean"] == 1.0, (flat, wide)
    assert flat["variance"] == 0.0 and flat["stddev"] == 0.0, flat
    assert abs(wide["variance"] - 1.0) < 1e-12 and abs(wide["stddev"] - 1.0) < 1e-12, wide

    # The bucket rules: the UTC half-hour of the day, and the tick-width bins.
    assert halfhour_of(48_600_000) == 27 and halfhour_label(27) == "13:30", halfhour_of(48_600_000)
    assert spread_bucket(0.0001, 0.0001) == "1", spread_bucket(0.0001, 0.0001)
    assert spread_bucket(0.0002, 0.0001) == "2", spread_bucket(0.0002, 0.0001)
    assert spread_bucket(0.0003, 0.0001) == "3", spread_bucket(0.0003, 0.0001)
    assert spread_bucket(0.0005, 0.0001) == "4+", spread_bucket(0.0005, 0.0001)

    # The two stub dimensions refuse by name when their column has not landed, and name the column and the record.
    refusal = slice_refusal("clip", CLIP_COLUMN, ["kind", "side", "price"])
    assert "clip" in refusal and "no `clip` column" in refusal, refusal
    refusal = slice_refusal("queue", QUEUE_COLUMN, [])
    assert "queue_ahead" in refusal and "queue" in refusal, refusal

    # The cut naming: the two-bound name is tried first, then the legacy one-bound name, so a warm legacy cache still
    # reads. This is pinned with a real directory so the resolution (not just the strings) is what is tested.
    stems = cut_stems("2026-11-28", "UP-USDT-SWAP", "13:30", "15:30")
    assert stems == ("okx_UP-USDT-SWAP_2026-11-28_1330_1530", "okx_UP-USDT-SWAP_2026-11-28_1330"), stems
    with tempfile.TemporaryDirectory() as room:
        cuts = Path(room)
        # Both names present: the two-bound name wins.
        (cuts / "okx_UP-USDT-SWAP_2026-11-28_1330_1530.jsonl").write_text("")
        (cuts / "okx_UP-USDT-SWAP_2026-11-28_1330.jsonl").write_text("")
        assert resolve_cut(cuts, "2026-11-28", "UP-USDT-SWAP", "13:30", "15:30").name == \
            "okx_UP-USDT-SWAP_2026-11-28_1330_1530.jsonl"
        # Only the legacy name present: it is the fallback, not a refusal.
        (cuts / "okx_UP-USDT-SWAP_2026-11-28_1330_1530.jsonl").unlink()
        assert resolve_cut(cuts, "2026-11-28", "UP-USDT-SWAP", "13:30", "15:30").name == \
            "okx_UP-USDT-SWAP_2026-11-28_1330.jsonl"
        # Neither present: refused.
        (cuts / "okx_UP-USDT-SWAP_2026-11-28_1330.jsonl").unlink()
        assert resolve_cut(cuts, "2026-11-28", "UP-USDT-SWAP", "13:30", "15:30") is None

    # The curve classification: a fill that recovers by the middle horizon is mean-reverting; one that is still
    # negative there is informed flow. Pinned on the two shapes the method distinguishes.
    assert classify_curve({1000: -2.0, 5000: +1.0, 30000: +3.0}, (1000, 5000, 30000)) == "mean-reverting"
    assert classify_curve({1000: -6.0, 5000: -6.5, 30000: +1.0}, (1000, 5000, 30000)) == "informed-flow"
    # A curve that recovers by 30s and turns back down by 10m is a slow trend, not reversion.
    slow = {1000: -1.0, 5000: +1.0, 30000: +2.0, 180000: +1.0, 600000: -3.0}
    assert classify_curve(slow, (1000, 5000, 30000, 180000, 600000)) == "slow-trend"
    # The tail: a series with one deep loser reads a healthy mean and a deep P10, which is the pulse the tail catches.
    t = terms_stats([0.0, 0.0, 0.0, 0.0, -1.0, -1.0, -1.0, -1.0, -1.0, -1.0])
    assert t["mean"] == -0.6 and abs(t["p10"] - -1.0) < 1e-12 and abs(t["p90"] - 0.0) < 1e-12, t

    print("self-test OK: the four terms telescope at every horizon, markout_net + carry == net, the fee break is named, "
          "a term's variance is reported apart from its mean, the buckets are pinned, the clip/queue stubs refuse "
          "by name, and the two-bound cut name wins over the legacy fallback")
    return 0


# The minimum maker fills a window must have before its decay curve is classifiable -- the same floor the admission
# rule's sparse-day clause uses, so a classification and an admission never part company on the sample size.
CLASSIFY_MIN_FILLS = 25


def classify_curve(markout_net, horizons):
    """Route a window by its aggregate markout-decay curve, three ways. `markout_net` maps each horizon to its summed
    value. Still negative at 5s = informed flow (adverse selection persists). Positive at 5s but negative again at 10m
    = slow trend (reverts, then trends away). Positive at 5s and not turned down at 10m = mean-reverting."""
    hs = set(horizons)
    if 5000 in hs and markout_net[5000] <= 0.0:
        return "informed-flow"
    if 30000 in hs and 600000 in hs and markout_net[30000] > 0.0 and markout_net[600000] < 0.0:
        return "slow-trend"
    return "mean-reverting"


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--self-test", action="store_true", help="run the synthetic reconciliation and variance cases")
    parser.add_argument("--days", help="comma separated days that have a record and a cut")
    parser.add_argument("--follower", default="UP-USDT-SWAP")
    parser.add_argument("--records", default="/tmp/tq/fill_state")
    parser.add_argument("--start", default="13:30", help="the window start, HH:MM (default 13:30)")
    parser.add_argument("--end", default="15:30", help="the window end, HH:MM (default 15:30)")
    parser.add_argument("--sweep", help="the sweep CSV whose net_usd is the reconciliation target")
    parser.add_argument("--horizons-ms", default=",".join(map(str, HORIZONS_MS)),
                        help="comma separated markout horizons in milliseconds (default 1000,5000,30000)")
    parser.add_argument("--slice", choices=("halfhour", "spread", "clip", "queue"),
                        help="group fills by state: halfhour, spread, clip, or queue (clip/queue refuse until their "
                             "column lands)")
    parser.add_argument("--tick", type=float, default=TICK,
                        help=f"the instrument's price step, for the spread-width bucket (default {TICK:g})")
    parser.add_argument("--tolerance", type=float, default=TOLERANCE_USD,
                        help=f"the reconciliation tolerance in USD (default {TOLERANCE_USD})")
    parser.add_argument("--classify", action="store_true",
                        help="after the days, print the aggregate markout-decay classification (mean-reverting vs "
                             "informed-flow)")
    args = parser.parse_args()

    if args.self_test:
        return self_test()
    if not args.days or not args.sweep:
        print("pnl_attribution: --days names the days and --sweep names the sweep CSV whose net_usd is the "
              "reconciliation target; a hard identity needs both")
        return 2
    horizons = tuple(int(part) for part in args.horizons_ms.split(",") if part.strip())
    if not horizons:
        print("pnl_attribution: --horizons-ms needs at least one horizon")
        return 2
    days = [part.strip() for part in args.days.split(",") if part.strip()]
    net = fd.sweep_net_usd(args.sweep)
    refused = False
    agg_capture = 0.0
    agg_fees = 0.0
    agg_markout = {tau: 0.0 for tau in horizons}
    agg_fills = 0
    dimension = "halfhour" if args.classify else args.slice
    agg_mn5 = []        # every per-fill markout_net at 5s, for the tail (P10/P90)
    agg_halfhour = {}   # half-hour bucket -> {"fills": n, "mn5": sum}, for the tidal density
    for day in days:
        payload, why = attribute_day(day, args.follower, args.records, horizons, args.tick, dimension,
                                     args.start, args.end)
        if payload is None:
            print(why)
            refused = True
            continue
        replay = net.get(day)
        if replay is None:
            print(f"{day}: the sweep has no net_usd row, so the identity cannot be checked")
            refused = True
            continue
        agg_capture += sum(payload["capture"])
        agg_fees += sum(payload["fees"])
        for tau in horizons:
            agg_markout[tau] += sum(payload["markout"][tau])
        agg_fills += len(payload["capture"])
        if 5000 in horizons:
            agg_mn5.extend(payload["markout_net"][5000])
            for key, mn in zip(payload["keys"], payload["markout_net"][5000]):
                d = agg_halfhour.setdefault(key, {"fills": 0, "mn5": 0.0})
                d["fills"] += 1
                d["mn5"] += mn
        print(f"\n{day}: {len(payload['capture'])} fills joined (of {payload['total']} maker fills, "
              f"{payload['skipped']} without a mid) at end_mid={payload['end_mid']:.6f}")
        print(format_term_table(payload["capture"], payload["fees"], payload["markout"], payload["carry"], horizons))
        print(f"{'markout_net':>16}  (capture - adverse_selection - fee), per horizon:")
        for tau in horizons:
            stats = terms_stats(payload["markout_net"][tau])
            print(f"{'':>16}  {tau // 1000:>4}s  sum={stats['sum']:>+12.4f}  mean={stats['mean']:>+12.4f}  "
                  f"median={stats['median']:>+12.4f}  var={stats['variance']:>12.4f}  std={stats['stddev']:>12.4f}")
        # The hard check, at every horizon: the identity telescopes, so all horizons must land on the same replay net.
        for tau in horizons:
            check = reconcile(payload["capture"], payload["markout"][tau], payload["carry"][tau], payload["fees"],
                              replay, args.tolerance)
            if check["ok"]:
                print(f"reconciled at {tau // 1000}s: {IDENTITY} = {check['implied']:+.4f} against "
                      f"net_pnl_usd {check['net']:+.4f} (gap {check['gap']:+.4f} within {args.tolerance:g})")
            else:
                refused = True
                term = name_the_break(check, args.tolerance)
                print(f"pnl_attribution: at {tau // 1000}s the four terms do NOT reconcile "
                      f"(|gap|={abs(check['gap']):.4f} > tolerance {args.tolerance:g}):")
                print(f"  {IDENTITY} = {check['capture']:+.4f} + {check['markout']:+.4f} + "
                      f"{check['inventory_carry']:+.4f} - {check['fee']:.4f} = {check['implied']:+.4f}")
                print(f"  the replay's net_pnl_usd is {check['net']:+.4f}, gap {check['gap']:+.4f}")
                print(f"  the term that breaks the identity: {term}")
        if args.slice:
            label = {"halfhour": "UTC half-hour", "spread": "spread width (ticks)", "clip": "clip rung",
                     "queue": "queue_ahead"}[args.slice]
            rows = slice_report(payload["markout_net"], payload["keys"], horizons, args.slice)
            print(f"\nstate slice ({args.slice} -- {label}): markout_net median / mean / variance per horizon")
            header = f"{'bucket':>10} {'fills':>6}"
            for tau in horizons:
                header += f" {'med':>9}{tau // 1000}s {'mean':>9}{tau // 1000}s {'var':>9}{tau // 1000}s"
            print(header)
            for row in rows:
                key = halfhour_label(row["label"]) if args.slice == "halfhour" else row["label"]
                line = f"{str(key):>10} {row['n']:>6}"
                for tau in horizons:
                    stats = row["horizons"][tau]
                    line += f" {stats['median']:>+12.4f} {stats['mean']:>+12.4f} {stats['variance']:>12.4f}"
                print(line)
    if args.classify:
        if agg_fills < CLASSIFY_MIN_FILLS:
            print(f"\nclassification: insufficient fills ({agg_fills} < {CLASSIFY_MIN_FILLS}), unclassifiable")
        else:
            net_by_tau = {tau: agg_capture + agg_markout[tau] - agg_fees for tau in horizons}
            curve = ", ".join(f"{tau // 1000}s {net_by_tau[tau]:+.2f}" for tau in horizons)
            tail = terms_stats(agg_mn5)
            print(f"\nclassification: {classify_curve(net_by_tau, horizons)} "
                  f"(markout_net {curve}; {agg_fills} fills)")
            print(f"  tail (per-fill markout_net 5s): P10 {tail['p10']:+.4f} / median {tail['median']:+.4f} "
                  f"/ P90 {tail['p90']:+.4f}")
            if agg_halfhour:
                print("  half-hour density + markout_net 5s mean:")
                for key in sorted(agg_halfhour):
                    d = agg_halfhour[key]
                    print(f"    {halfhour_label(key):>5}: {d['fills']:>4} fills, "
                          f"markout_net 5s {d['mn5'] / d['fills']:+.4f}")
    return 1 if refused else 0


if __name__ == "__main__":
    sys.exit(main())
