#!/usr/bin/env python3
"""The three-hour price sigma a stop's noise bound needs, per day, from the trade tapes.

A stop line has two bounds and this tool measures the lower one. `L_noise = k * Cap_eff * sigma_win` is the mark a
fully-loaded seat can lose to ordinary movement inside one window, and `sigma_win` is the only term in it that is a
property of the market rather than of the account: the standard deviation of one-minute log returns over the window,
scaled by `sqrt(minutes)`. The tool prints one row per day and the two aggregates the bound is taken from -- the median
and the 95th percentile -- so a stop can be quoted as a multiple of something measured instead of a dollar figure.

    python3 tools/study/window_sigma.py --dir data/v2/crypto/UP-USDT-SWAP --symbol UP-USDT-SWAP \\
        --days 2026-10-30,...,2026-11-26 --start 12:30 --end 15:30 --cap-usd 152.6 --k 2.0,2.5
    python3 tools/study/window_sigma.py --self-test

The price is the **last print of each minute** -- a trade tape has no mid, and the mid is what a mark uses; the
substitution is the one approximation here and it is stated rather than hidden. A day with fewer than half the window's
minutes printed is reported and left out of the aggregates, because a sigma from five prints is a number about the
tape's gaps. The minutes are cut on the window's own clock, and the window is named in UTC like every other window in
this tree: 12:30-15:30 is the live seat's.
"""
import argparse
import csv
import math
import statistics
import sys
from pathlib import Path

UTC_MINUTE_MS = 60_000


def minutes_of(day, start, end):
    """The window's epoch-millisecond bounds, from `--day YYYY-MM-DD` and two `HH:MM` UTC clocks."""
    from datetime import datetime, timezone
    base = datetime.strptime(day, "%Y-%m-%d").replace(tzinfo=timezone.utc)

    def at(hhmm):
        hour, minute = hhmm.split(":")
        return base.replace(hour=int(hour), minute=int(minute))

    return int(at(start).timestamp() * 1000), int(at(end).timestamp() * 1000)


def last_price_per_minute(path, since_ms, until_ms):
    """The window's last print in each minute, as `[(minute_index, price)]` in time order."""
    marks = {}
    with open(path, newline="", encoding="utf-8", errors="replace") as handle:
        reader = csv.DictReader(handle)
        for row in reader:
            try:
                stamp = int(row["created_time"])
                price = float(row["price"])
            except (KeyError, TypeError, ValueError):
                continue
            if stamp < since_ms or stamp >= until_ms or price <= 0.0:
                continue
            marks[stamp // UTC_MINUTE_MS] = price
    return sorted(marks.items())


def sigma_of(marks, minutes):
    """The window's sigma: one-minute log returns scaled by `sqrt(minutes)`. None when there are too few prints."""
    closes = [price for _, price in marks]
    if len(closes) < max(3, minutes // 2):
        return None
    returns = [math.log(b / a) for a, b in zip(closes, closes[1:]) if a > 0.0 and b > 0.0]
    if len(returns) < 2:
        return None
    return statistics.stdev(returns) * math.sqrt(minutes)


def percentile(values, fraction):
    ordered = sorted(values)
    index = max(0, min(len(ordered) - 1, int(round(fraction * (len(ordered) - 1)))))
    return ordered[index]

def run(directory, symbol, days, start, end, cap_usd, ks):
    minutes = None
    rows = []
    for day in days:
        path = Path(directory) / f"okx_trades_{day}_{symbol}.csv"
        if not path.is_file():
            print(f"{day} missing {path.name}")
            continue
        since_ms, until_ms = minutes_of(day, start, end)
        if minutes is None:
            minutes = (until_ms - since_ms) // UTC_MINUTE_MS
        marks = last_price_per_minute(str(path), since_ms, until_ms)
        sigma = sigma_of(marks, minutes)
        if sigma is None:
            print(f"{day} prints={len(marks)} -- too few minutes to measure")
            continue
        rows.append((day, len(marks), marks[-1][1], sigma))
        print(f"{day} prints={len(marks)} last={marks[-1][1]:.6f} sigma_3h={sigma * 100:.3f}%")
    if not rows:
        raise SystemExit("window_sigma: no day could be measured")
    sigmas = [row[3] for row in rows]
    median = statistics.median(sigmas)
    p95 = percentile(sigmas, 0.95)
    bounds = " ".join(f"L_noise(k={k:g})={k * cap_usd * p95:.2f}" for k in ks)
    print(f"[SIGMA] days={len(rows)} cap_usd={cap_usd:g} median={median * 100:.3f}% "
          f"p95={p95 * 100:.3f}% {bounds}")
    return 0


def self_test():
    """A tape whose one-minute returns alternate +1 and -1 percent: the sigma is `ln(1.01)` on the nose."""
    import tempfile
    day, start, end = "2026-01-02", "12:30", "15:30"
    since_ms, until_ms = minutes_of(day, start, end)
    minutes = (until_ms - since_ms) // UTC_MINUTE_MS
    path = Path(tempfile.mkdtemp()) / f"okx_trades_{day}_TEST.csv"
    rows = []
    for index in range(minutes):
        price = 1.01 if index % 2 == 0 else 1.0
        rows.append({"instrument_name": "TEST", "trade_id": str(index), "side": "buy",
                     "price": f"{price:.6f}", "size": "1", "created_time": str(since_ms + index * UTC_MINUTE_MS + 1)})
    with open(path, "w", newline="", encoding="utf-8") as handle:
        writer = csv.DictWriter(handle, fieldnames=list(rows[0].keys()))
        writer.writeheader()
        writer.writerows(rows)
    marks = last_price_per_minute(str(path), since_ms, until_ms)
    assert len(marks) == minutes, len(marks)
    sigma = sigma_of(marks, minutes)
    # The closes alternate between 1.01 and 1.0, so every return is +a or -a with `a = ln(1.01)`. With an odd number of
    # returns the two signs are not equally represented (90 against 89 here), so the sample standard deviation is
    # `a * sqrt((n^2-1) / (n(n-1)))` rather than `a` -- the first version of this test asserted the naive form and failed by
    # 0.28 percent, which is the arithmetic, not the tool.
    a = math.log(1.01)
    n = minutes - 1
    expected = a * math.sqrt((n * n - 1) / (n * (n - 1))) * math.sqrt(minutes)
    assert abs(sigma - expected) < 1e-12, (sigma, expected)
    # A day with too few prints is refused rather than measured: five minutes of a 180-minute window is a tape gap.
    sparse = last_price_per_minute(str(path), since_ms, since_ms + 5 * UTC_MINUTE_MS)
    assert len(sparse) == 5 and sigma_of(sparse, minutes) is None, sparse
    print("window_sigma self-test OK (alternating tape pins the sigma; a sparse day is refused)")
    return 0


def main(argv):
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--dir", help="the symbol's directory under data/v2/crypto")
    parser.add_argument("--symbol", default="UP-USDT-SWAP")
    parser.add_argument("--days", help="comma separated YYYY-MM-DD")
    parser.add_argument("--start", default="12:30", help="window start, HH:MM UTC")
    parser.add_argument("--end", default="15:30", help="window end, HH:MM UTC")
    parser.add_argument("--cap-usd", type=float, default=152.6, help="the fully-loaded notional the bound is against")
    parser.add_argument("--k", default="2.0,2.5", help="the multiples of sigma to print the bound at")
    parser.add_argument("--binary", type=Path, default=None,
                        help="accepted because tools/gate/check_docs.py appends --binary to a marked block's "
                             "`tool:` line; the sigma is computed from the tapes and never from a binary")
    parser.add_argument("--self-test", action="store_true")
    args = parser.parse_args(argv)
    if args.self_test:
        return self_test()
    if not args.dir or not args.days:
        parser.error("--dir and --days name the tapes (or --self-test)")
    days = [part.strip() for part in args.days.split(",") if part.strip()]
    ks = [float(part) for part in args.k.split(",") if part.strip()]
    return run(args.dir, args.symbol, days, args.start, args.end, args.cap_usd, ks)


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
