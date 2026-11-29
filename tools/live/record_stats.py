#!/usr/bin/env python3
"""The three distributions a live record measures that the replay only assumes.

The replay's physics is a set of constants -- 100 ms of latency, a post-only refusal rate the book implies, a close-out
cost -- and the live record is the only place those constants can be measured. This tool reads `--record-orders`'s CSV
(`seq,kind,...,tif`, the same fifteen columns `deploy/order_summary.py` checks) and prints: the round trip time from a
submission to the first report for the same id (p50/p90/p99 and n); the post-only and reject rates as a share of
submissions; and the funnel's counts, so one window is one screen.

    python3 tools/live/record_stats.py --file /var/lib/toyquant/live_orders.csv
    python3 tools/live/record_stats.py --file /var/lib/toyquant/live_nes_orders.csv --since 1795965300000 --until 1795971600000
    python3 tools/live/record_stats.py --self-test

The numbers are quoted as *measured on this record*, not as the replay's defaults: replacing a default is a separate,
recorded change (a marked block re-derives it), because a constant that moves silently changes every row priced under
the old one. A record that cannot be read is an error naming the file, never a zero.
"""
import argparse
import csv
import sys
from pathlib import Path

HEADER = ("seq", "kind", "order_id", "symbol", "side", "price", "qty", "ts", "exec_type", "cancel_reason",
          "reject_reason", "liquidity_role", "fee", "owner", "tif")


def load(path):
    with open(path, newline="", encoding="utf-8", errors="replace") as handle:
        reader = csv.DictReader(handle)
        found = tuple(reader.fieldnames or ())
        if found != HEADER:
            raise SystemExit(f"record_stats: {path} has columns {list(found)}, not the recorder's fifteen")
        rows = list(reader)
    if not rows:
        raise SystemExit(f"record_stats: {path} has a header and no rows -- nothing was measured")
    return rows


def pct(values, fraction):
    """The nearest-rank percentile: no interpolation, so every printed number is a row's number."""
    if not values:
        return None
    ordered = sorted(values)
    index = max(0, min(len(ordered) - 1, int(round(fraction * (len(ordered) - 1)))))
    return ordered[index]


def stats(rows, since=None, until=None):
    def inside(row):
        ts = int(row["ts"] or 0)
        if since is not None and ts < since:
            return False
        if until is not None and ts >= until:
            return False
        return True

    rows = [row for row in rows if inside(row)]
    submits = [row for row in rows if row["kind"] == "order"]
    reports = [row for row in rows if row["kind"] == "report"]
    fills = [row for row in reports if row["exec_type"] == "trade" or row["liquidity_role"]]
    post_only = [row for row in reports if row["cancel_reason"] == "post_only"]
    rejects = [row for row in reports if row["reject_reason"] and row["reject_reason"] != "none"]
    first_report = {}
    for row in reports:
        key = row["order_id"]
        if key and key not in first_report and int(row["ts"] or 0) > 0:
            first_report[key] = int(row["ts"])
    rtts = []
    for row in submits:
        key = row["order_id"]
        sent = int(row["ts"] or 0)
        got = first_report.get(key)
        if got is not None and sent > 0 and got >= sent:
            rtts.append(got - sent)
    count = len(submits) or 1
    return {
        "rows": len(rows), "submits": len(submits), "reports": len(reports), "fills": len(fills),
        "rtt_p50": pct(rtts, 0.50), "rtt_p90": pct(rtts, 0.90), "rtt_p99": pct(rtts, 0.99), "rtt_n": len(rtts),
        "post_only_rate": len(post_only) / count, "reject_rate": len(rejects) / count,
        "fill_rate": len(fills) / count,
    }


def report(path, result):
    def ms(value):
        return "-" if value is None else f"{value} ms"

    return [f"file: {path}",
            f"rows={result['rows']} submits={result['submits']} reports={result['reports']} fills={result['fills']}",
            f"rtt: p50={ms(result['rtt_p50'])} p90={ms(result['rtt_p90'])} p99={ms(result['rtt_p99'])} "
            f"(n={result['rtt_n']})",
            f"rates of submissions: fill={result['fill_rate']:.4f} post_only={result['post_only_rate']:.4f} "
            f"reject={result['reject_rate']:.4f}"]


def self_test():
    """A record with known times and reasons: the tool's own numbers, re-derived."""
    import tempfile
    with tempfile.NamedTemporaryFile("w", suffix=".csv", delete=False, newline="") as handle:
        writer = csv.writer(handle)
        writer.writerow(HEADER)
        writer.writerow([1, "order", "a", "UP-USDT-SWAP", "B", "0.21", "10000000", 1000, "", "", "", "", "", "", ""])
        writer.writerow([2, "report", "a", "UP-USDT-SWAP", "B", "0.21", "10000000", 1120, "", "none", "", "", "", "", ""])
        writer.writerow([3, "order", "b", "UP-USDT-SWAP", "S", "0.22", "10000000", 2000, "", "", "", "", "", "", ""])
        writer.writerow([4, "report", "b", "UP-USDT-SWAP", "S", "0", "0", 2300, "", "post_only", "", "", "", "", ""])
        writer.writerow([5, "order", "c", "UP-USDT-SWAP", "B", "0.23", "10000000", 3000, "", "", "", "", "", "", ""])
        writer.writerow([6, "report", "c", "UP-USDT-SWAP", "B", "0", "0", 3050, "", "", "OrderRejected", "", "", "", ""])
        writer.writerow([7, "report", "d", "UP-USDT-SWAP", "B", "0.24", "10000000", 4000, "trade", "", "", "maker",
                         "0.0001", "1", "GTC"])
        path = handle.name
    result = stats(load(path), since=0, until=10000)
    assert result["submits"] == 3, result
    assert result["reports"] == 4, result
    assert result["fills"] == 1, result
    assert result["rtt_n"] == 3, result
    # rtts are 120 (a), 300 (b) and 50 (c): the middle row is 120, the last two are 300.
    assert result["rtt_p50"] == 120 and result["rtt_p90"] == 300, result
    assert abs(result["post_only_rate"] - 1 / 3) < 1e-9, result
    assert abs(result["reject_rate"] - 1 / 3) < 1e-9, result
    # A window that excludes the slow reports keeps the one inside it.
    narrow = stats(load(path), since=0, until=1150)
    assert narrow["rtt_p50"] == 120 and narrow["rtt_n"] == 1, narrow
    print("record_stats self-test OK")


def main(argv):
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--file", help="the recorder's CSV")
    parser.add_argument("--since", type=int, help="epoch milliseconds, inclusive")
    parser.add_argument("--until", type=int, help="epoch milliseconds, exclusive")
    parser.add_argument("--self-test", action="store_true")
    args = parser.parse_args(argv)
    if args.self_test:
        self_test()
        return 0
    if not args.file or not Path(args.file).exists():
        raise SystemExit(f"record_stats: no such record: {args.file}")
    print("\n".join(report(args.file, stats(load(args.file), args.since, args.until))))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
