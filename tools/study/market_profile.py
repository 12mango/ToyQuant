#!/usr/bin/env python3
"""Measure a market's physical quantities -- the observables a white-box model derives its parameters from.

Three quantities, each re-derivable from the same record + cut the attribution already reads:

  * **tau_hold**  -- the inventory holding time (submission to first maker fill), seconds, P50/P90. This is the
    `tau` in the Avellaneda-Stoikov inventory penalty `gamma * sigma^2 * tau * q`, so it is the knob that sizes the
    10x carry term the RETROSPECTIVE says dominates the window P&L.
  * **sigma**     -- the short-horizon mid volatility, one std of the 1s mid log-return over the window, annualised
    (`* sqrt(seconds_per_year)`).
  * **kappa**     -- the fill-probability decay rate per tick of quote distance. For each maker submission the distance
    from the submission mid is binned (1 tick, 2, 3, 4+), the fill rate per bin is the count of maker fills over the
    count of submissions, and `kappa` is the slope of `log(fill_rate)` against distance -- a steep `kappa` means quoting
    one tick further out costs most of the fill.

The record is `rec_<day>_orders.csv` (submission rows `kind=order` carry `price`, `ts`, `mid`; maker fills are
`kind=report, exec_type=trade, liquidity_role=maker`), and the cut's `(ts, mid, spread)` series is read the same way
`pnl_attribution.book_series` does.

    python3 tools/study/market_profile.py --days 2026-10-30,...,2026-11-26 --follower UP-USDT-SWAP \
        --records /tmp/tq/fill_state --cuts <cut-dir> --start 13:30 --end 15:30
"""
import argparse
import csv
import math
import statistics
import sys
import tempfile
from pathlib import Path

import pnl_attribution as pa
import fill_decomposition as fd

TICK = 0.0001
SECONDS_PER_YEAR = 365 * 24 * 3600


def holding_times(records, days):
    """Submission-to-first-fill seconds for every maker fill, one value per fill."""
    holds = []
    for day in days:
        path = Path(records) / f"rec_{day}_orders.csv"
        if not path.exists():
            continue
        submitted = {}
        with open(path) as fh:
            for row in csv.DictReader(fh):
                if row.get("kind") == "order":
                    try:
                        submitted[int(row["order_id"])] = int(row["ts"])
                    except (ValueError, TypeError):
                        continue
                elif (row.get("kind") == "report" and row.get("exec_type") == "trade"
                      and row.get("liquidity_role") == "maker"):
                    oid = int(row["order_id"])
                    if oid in submitted:
                        holds.append((int(row["ts"]) - submitted[oid]) / 1000.0)
    return holds


def mid_return_std(cuts_dir, day, follower, start, end, dt_ms=1000):
    """The std of the mid log-return over `dt_ms` within one day's window, from the cut's mid series."""
    cut = pa.resolve_cut(Path(cuts_dir), day, follower, start, end)
    if cut is None:
        return None
    start_ms, end_ms = fd.fm.bl.window_bounds(day, start, end)
    series = pa.book_series(str(cut), end_ms)
    mids = [m for _, m, _ in series]
    if len(mids) < 2:
        return None
    returns = []
    for i in range(1, len(mids)):
        if mids[i - 1] > 0.0 and mids[i] > 0.0:
            returns.append(math.log(mids[i] / mids[i - 1]))
    return statistics.pstdev(returns) if len(returns) > 1 else None


def fill_decay(records, days, tick):
    """Fill rate per tick of quote distance, from every maker submission's distance to its own submission mid."""
    bins = {}  # distance label -> [submissions, fills]
    for day in days:
        path = Path(records) / f"rec_{day}_orders.csv"
        if not path.exists():
            continue
        orders = {}
        fills = set()
        with open(path) as fh:
            for row in csv.DictReader(fh):
                kind = row.get("kind")
                if kind == "order" and row.get("side") in ("B", "S"):
                    try:
                        price = float(row["price"])
                        mid = float(row["mid"] or 0.0)
                        if price > 0.0 and mid > 0.0:
                            orders[int(row["order_id"])] = abs(price - mid) / tick
                    except (ValueError, TypeError):
                        continue
                elif (kind == "report" and row.get("exec_type") == "trade"
                      and row.get("liquidity_role") == "maker"):
                    fills.add(int(row["order_id"]))
        for oid, dist in orders.items():
            label = "1" if dist < 1.5 else ("2" if dist < 2.5 else ("3" if dist < 3.5 else "4+"))
            b = bins.setdefault(label, [0, 0])
            b[0] += 1
            if oid in fills:
                b[1] += 1
    return bins


def pct(values, p):
    s = sorted(values)
    if not s:
        return 0.0
    k = (len(s) - 1) * p / 100.0
    lo, hi = int(math.floor(k)), int(math.ceil(k))
    if lo == hi:
        return s[lo]
    return s[lo] * (hi - k) + s[hi] * (k - lo)


def self_test():
    """The percentile interpolation and the two record readers, on a synthetic two-order record."""
    assert abs(pct([0, 1, 2, 3, 4, 5, 6, 7, 8, 9], 50) - 4.5) < 1e-12
    assert abs(pct([0, 1, 2, 3, 4, 5, 6, 7, 8, 9], 10) - 0.9) < 1e-12
    assert pct([], 50) == 0.0

    header = ("seq,kind,order_id,symbol,side,price,qty,ts,exec_type,cancel_reason,reject_reason,liquidity_role,"
              "fee,owner,tif,local_us,mid,clip,queue_ahead")
    with tempfile.TemporaryDirectory() as room:
        rec = Path(room) / "rec_2026-01-01_orders.csv"
        rec.write_text(
            header + "\n"
            "0,order,1,SYM,B,99.9999,10,0,,,,,,,,0,100.0,1,0\n"
            "1,order,2,SYM,B,99.9997,10,1000,,,,,,,,0,100.0,1,0\n"
            "2,report,1,SYM,B,99.9999,10,10000,trade,none,none,maker,0.1,,,0,100.0,1,0\n"
            "3,report,2,SYM,B,99.9997,10,3000,trade,none,none,maker,0.1,,,0,100.0,1,0\n"
        )
        holds = holding_times(room, ["2026-01-01"])
        assert holds == [10.0, 2.0], holds  # 10000-0 and 3000-1000, in ms -> seconds
        bins = fill_decay(room, ["2026-01-01"], 0.0001)
        # order 1 at 1 tick, order 2 at 3 ticks; both filled.
        assert bins == {"1": [1, 1], "3": [1, 1]}, bins
    print("self-test OK: the percentile interpolation and the tau_hold/kappa readers on a synthetic record")
    return 0


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--self-test", action="store_true")
    ap.add_argument("--days")
    ap.add_argument("--follower", default="UP-USDT-SWAP")
    ap.add_argument("--records", default="/tmp/tq/fill_state")
    ap.add_argument("--cuts", default=str(fd.roots.out("cuts")))
    ap.add_argument("--start", default="13:30")
    ap.add_argument("--end", default="15:30")
    ap.add_argument("--tick", type=float, default=TICK)
    args = ap.parse_args()
    if args.self_test:
        return self_test()
    if not args.days:
        print("market_profile: --days names the days")
        return 2
    days = [d.strip() for d in args.days.split(",") if d.strip()]

    holds = holding_times(args.records, days)
    print(f"tau_hold: n={len(holds)} fills, P50 {pct(holds, 50):.1f}s, P90 {pct(holds, 90):.1f}s")

    sigmas = [s for s in (mid_return_std(args.cuts, d, args.follower, args.start, args.end) for d in days)
              if s is not None]
    if sigmas:
        s_med = statistics.median(sigmas)
        print(f"sigma: median 1s-mid-return std {s_med:.6f} -> annualised {s_med * math.sqrt(SECONDS_PER_YEAR):.3f}")

    bins = fill_decay(args.records, days, args.tick)
    print("kappa (fill rate per quote-distance bin):")
    for label in ("1", "2", "3", "4+"):
        if label in bins:
            subs, fills = bins[label]
            rate = fills / subs if subs else 0.0
            print(f"  {label:>2} tick: {subs:5d} submissions, {fills:4d} fills, fill rate {rate:.4f}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
