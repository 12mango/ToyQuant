#!/usr/bin/env python3
"""The three distributions a live record measures that the replay only assumes.

The replay's physics is a set of constants -- 100 ms of latency, a post-only refusal rate the book implies, a close-out
cost -- and the live record is the only place those constants can be measured. This tool reads `--record-orders`'s CSV
(the fifteen columns `deploy/order_summary.py` checks, matched by prefix so a record from either binary reads) and prints:
the round trip time from a submission to the first report for the same id (p50/p90/p99 and n); the post-only and reject
rates as a share of submissions; and the funnel's counts, so one window is one screen.

**The round trip is measured on `local_us` when the record carries it** -- the writer's own microsecond clock, on both
the submission and the report, which is one clock and therefore subtractable. On a record written before 2026-11-30 the
only pair available is `ts` (the engine's event time against the venue frame's market time), and that one is *refused by
name* rather than averaged: on the 2026-11-29 window 359 of 738 first reports predated their own submission.

    python3 tools/live/record_stats.py --file /var/lib/toyquant/live_orders.csv
    python3 tools/live/record_stats.py --file /var/lib/toyquant/live_nes_orders.csv --since 1795965300000 --until 1795971600000
    python3 tools/live/record_stats.py --file /var/lib/toyquant/live_orders.csv --day 2026-11-29 --close-window 15:29:00-15:31:00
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
        # A prefix: the recorder gained `local_us` and `mid` on 2026-11-30, and a reader that demanded exactly fifteen
        # would refuse every record the new binary writes -- including the two columns this tool now prefers.
        if found[:len(HEADER)] != HEADER:
            raise SystemExit(f"record_stats: {path} has columns {list(found)}, which do not start with the recorder's "
                             f"fifteen")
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


def _fills(group_rows, close=None):
    """One group of fills: count, contracts, VWAP and the fees the rows carry, in the record's own units."""
    def inside(row, window):
        ts = int(row["ts"] or 0)
        return window is None or (window[0] <= ts < window[1])

    reports = [row for row in group_rows if row["kind"] == "report"]
    chosen = []
    for row in reports:
        # A fill is a trade report: an acknowledgement or a cancel carries `liquidity_role=unknown` on a live record, and
        # counting that as a fill is how one window read 1,532 of them against the journal's 56 (measured 2026-11-30).
        if row["exec_type"] != "trade":
            continue
        ts = int(row["ts"] or 0)
        if close is None or inside(row, close):
            chosen.append(row)
    units = sum(int(row["qty"] or 0) for row in chosen)
    notional = sum(int(row["qty"] or 0) * float(row["price"] or 0) for row in chosen)
    fee = 0.0
    for row in chosen:
        try:
            fee += float(row["fee"] or 0)
        except ValueError:
            pass
    return {"n": len(chosen), "contracts": units / 1e7,
            "vwap": (notional / units) if units else None, "fee": fee}


def stats(rows, since=None, until=None, close=None):
    def inside(row):
        ts = int(row["ts"] or 0)
        if since is not None and ts < since:
            return False
        if until is not None and ts >= until:
            return False
        return True

    rows = [row for row in rows if inside(row)]
    # A fill is a trade report, and only that. The first version of this test also accepted any row carrying a
    # `liquidity_role`, which on a live record is `unknown` on every acknowledgement and cancel: the 2026-11-29 window
    # read 1,532 "fills" and a fill rate of **2.08** where the journal booked 56 trades, and a rate above one is the one
    # number a reader must meet before trusting the rest (measured 2026-11-30, the record's own first dump).
    reports = [row for row in rows if row["kind"] == "report"]
    fills = [row for row in reports if row["exec_type"] == "trade"]
    # The two endings a post-only order can have, separated by the only witness the record carries: whether a cancel
    # left this client before the venue's answer. Measured 2026-11-30: both relays labelled every cancel of a post-only
    # order `post_only`, so one window's 679 own cancels read as 682 venue refusals; the rows are what tell them apart,
    # and this split is the number that says whether `post_only_cancels` was ever about the venue.
    cancels_requested = 0
    asked = set()
    venue_declines = 0
    own_post_only = 0
    for row in rows:                      # the recorder writes in order, so the first row for an id is its first event
        if row["kind"] == "cancel":
            cancels_requested += 1
            asked.add(row["order_id"])
        elif row["kind"] == "report" and row["cancel_reason"] == "post_only":
            if row["order_id"] in asked:
                own_post_only += 1
            else:
                venue_declines += 1
    submits = [row for row in rows if row["kind"] == "order"]
    post_only = [row for row in reports if row["cancel_reason"] == "post_only"]
    rejects = [row for row in reports if row["reject_reason"] and row["reject_reason"] != "none"]
    # The first report for an id, on each clock the record may carry. The local one is preferred because both ends of it
    # are written by this process; the session clock is kept for a record written before 2026-11-30, and refused by name
    # when its two ends disagree, which they do on every live window measured so far.
    have_local = bool(rows) and "local_us" in rows[0]
    first_report = {}
    first_local = {}
    for row in reports:
        key = row["order_id"]
        if not key:
            continue
        if key not in first_report and int(row["ts"] or 0) > 0:
            first_report[key] = int(row["ts"])
        if have_local and key not in first_local and int(row["local_us"] or 0) > 0:
            first_local[key] = int(row["local_us"])
    rtts = []
    local_rtts = []
    inversions = 0
    local_inversions = 0
    for row in submits:
        key, sent = row["order_id"], int(row["ts"] or 0)
        got = first_report.get(key)
        if got is not None and sent > 0:
            if got < sent:
                inversions += 1
            else:
                rtts.append(got - sent)
        if not have_local:
            continue
        sent_local = int(row["local_us"] or 0)
        got_local = first_local.get(key)
        if got_local is None or sent_local <= 0:
            continue
        if got_local < sent_local:
            local_inversions += 1
        else:
            local_rtts.append(got_local - sent_local)
    # One clock, named: `local_us` when the record has it, `ts` when it does not. Never the better-looking of the two.
    clock, chosen, trouble = ("local_us", local_rtts, local_inversions) if have_local else ("ts", rtts, inversions)
    rtt_note = ""
    if trouble:
        rtt_note = (f"not measurable on this record: {trouble} of {len(submits)} first reports predate their submission "
                    f"on the {clock} clock")
        if not have_local:
            rtt_note += (", so the submission and report stamps are different clocks (the engine's event clock against "
                         "the venue frame's market time)")
    count = len(submits) or 1
    outside = [row for row in rows if close is None or not (close[0] <= int(row["ts"] or 0) < close[1])]
    return {
        "rows": len(rows), "submits": len(submits), "reports": len(reports), "fills": len(fills),
        "rtt_p50": None if trouble else pct(chosen, 0.50),
        "rtt_p90": None if trouble else pct(chosen, 0.90),
        "rtt_p99": None if trouble else pct(chosen, 0.99),
        "rtt_n": len(chosen),
        "rtt_clock": clock,
        "rtt_note": rtt_note,
        "post_only_rate": len(post_only) / count, "reject_rate": len(rejects) / count,
        "fill_rate": len(fills) / count,
        "cancels_requested": cancels_requested,
        "venue_declines": venue_declines, "own_post_only": own_post_only,
        "session_fills": _fills(outside), "close_fills": _fills(rows, close) if close else None,
    }


def report(path, result):
    local = result.get("rtt_clock") == "local_us"

    def ms(value):
        # `local_us` is microseconds by definition; a `ts` round trip is in the record's own unit, which on the live
        # venue is milliseconds, so it is printed as the raw number the rows carry.
        if value is None:
            return "-"
        return f"{value / 1000:.3f} ms" if local else f"{value} ms"

    def group(name, fills):
        if fills is None:
            return None
        vwap = "-" if fills["vwap"] is None else f"{fills['vwap']:.6f}"
        return (f"{name}: n={fills['n']} contracts={fills['contracts']:.0f} vwap={vwap} "
                f"fee={fills['fee']:.6f}")

    rtt_line = (f"rtt: {result['rtt_note']}" if result.get("rtt_note")
                else f"rtt: p50={ms(result['rtt_p50'])} p90={ms(result['rtt_p90'])} p99={ms(result['rtt_p99'])} "
                     f"(n={result['rtt_n']} clock={result.get('rtt_clock', 'ts')})")
    lines = [f"file: {path}",
             f"rows={result['rows']} submits={result['submits']} reports={result['reports']} "
             f"fills={result['fills']}",
             rtt_line,
             f"rates of submissions: fill={result['fill_rate']:.4f} "
             f"post_only={result['post_only_rate']:.4f} reject={result['reject_rate']:.4f}",
             # The split that a post-only question turns on: a `post_only` report with a cancel of ours before it is our
             # own re-quote, and only one without is the venue declining a marketable quote.
             f"post-only reports: venue_declines={result['venue_declines']} "
             f"own_cancels={result['own_post_only']} (cancels_requested={result['cancels_requested']})"]
    for line in (group("fills outside the close window", result["session_fills"]),
                 group("fills inside the close window", result["close_fills"])):
        if line:
            lines.append(line)
    return lines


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
        writer.writerow([8, "report", "e", "UP-USDT-SWAP", "S", "0.2177", "70000000", 9500, "trade", "", "", "taker",
                         "0.007619", "1", "IOC"])
        path = handle.name
    result = stats(load(path), since=0, until=10000)
    assert result["submits"] == 3, result
    assert result["reports"] == 5, result
    assert result["fills"] == 2, result
    assert result["rtt_n"] == 3, result
    # rtts are 120 (a), 300 (b) and 50 (c): the middle row is 120, the last two are 300.
    assert result["rtt_p50"] == 120 and result["rtt_p90"] == 300, result
    assert abs(result["post_only_rate"] - 1 / 3) < 1e-9, result
    assert abs(result["reject_rate"] - 1 / 3) < 1e-9, result
    # A window that excludes the slow reports keeps the one inside it.
    narrow = stats(load(path), since=0, until=1150)
    assert narrow["rtt_p50"] == 120 and narrow["rtt_n"] == 1, narrow
    # The close window separates the seven-contract taker fill from the session's own: its VWAP is the price the
    # statement names, and its fee is the row's fee, not an estimate (the 2026-11-29 close lost 0.0889 on this shape).
    split = stats(load(path), since=0, until=10000, close=(9000, 10000))
    assert split["session_fills"]["n"] == 1 and split["session_fills"]["contracts"] == 1.0, split
    close = split["close_fills"]
    assert close["n"] == 1 and close["contracts"] == 7.0, close
    assert abs(close["vwap"] - 0.2177) < 1e-12 and abs(close["fee"] - 0.007619) < 1e-12, close
    # The label's two endings, which is the split a post-only question turns on: the same `cancel_reason=post_only`
    # means "the venue declined this" only when no cancel of ours came first. Order b above has no cancel row, so it is
    # a venue decline; a cancel row before the report is our own re-quote.
    with tempfile.NamedTemporaryFile("w", suffix=".csv", delete=False, newline="") as handle:
        writer = csv.writer(handle)
        writer.writerow(HEADER)
        writer.writerow([1, "order", "v", "UP-USDT-SWAP", "B", "0.21", "10000000", 1000, "", "", "", "", "", "", ""])
        writer.writerow([2, "report", "v", "UP-USDT-SWAP", "B", "0", "0", 1050, "", "post_only", "", "", "", "", ""])
        writer.writerow([3, "order", "w", "UP-USDT-SWAP", "S", "0.22", "10000000", 2000, "", "", "", "", "", "", ""])
        writer.writerow([4, "cancel", "w", "UP-USDT-SWAP", "S", "0.22", "10000000", 2100, "", "", "", "", "", "", ""])
        writer.writerow([5, "report", "w", "UP-USDT-SWAP", "S", "0", "0", 2200, "", "post_only", "", "", "", "", ""])
        path2 = handle.name
    split = stats(load(path2), since=0, until=10000)
    assert split["venue_declines"] == 1 and split["own_post_only"] == 1, split
    assert split["cancels_requested"] == 1, split
    # A row with a role and no trade is not a fill: on a live record every acknowledgement and cancel carries
    # `liquidity_role=unknown`, and counting those made one window read 1,532 fills against the journal's 56.
    with tempfile.NamedTemporaryFile("w", suffix=".csv", delete=False, newline="") as handle:
        writer = csv.writer(handle)
        writer.writerow(HEADER)
        writer.writerow([1, "order", "x", "UP-USDT-SWAP", "B", "0.21", "10000000", 1000, "", "", "", "", "", "", ""])
        writer.writerow([2, "report", "x", "UP-USDT-SWAP", "B", "0", "0", 1100, "resting", "none", "", "unknown", "", "", ""])
        writer.writerow([3, "report", "x", "UP-USDT-SWAP", "B", "0.21", "10000000", 1200, "trade", "", "", "maker",
                         "0.001", "1", ""])
        path3 = handle.name
    shaped = stats(load(path3), since=0, until=10000)
    assert shaped["reports"] == 2 and shaped["fills"] == 1, shaped
    assert shaped["session_fills"]["n"] == 1, shaped
    # Two clocks are refused by name rather than averaged: a first report stamped before its own submission is the
    # record saying the two stamps are not one clock (measured 2026-11-30: 359 of 738 on the live window).
    with tempfile.NamedTemporaryFile("w", suffix=".csv", delete=False, newline="") as handle:
        writer = csv.writer(handle)
        writer.writerow(HEADER)
        writer.writerow([1, "order", "y", "UP-USDT-SWAP", "B", "0.21", "10000000", 2000, "", "", "", "", "", "", ""])
        writer.writerow([2, "report", "y", "UP-USDT-SWAP", "B", "0", "0", 1900, "resting", "none", "", "unknown", "", "", ""])
        path4 = handle.name
    mixed = stats(load(path4), since=0, until=10000)
    assert mixed["rtt_p50"] is None and "predate" in mixed["rtt_note"], mixed
    assert any("not measurable" in line for line in report(path4, mixed)), report(path4, mixed)
    # The same inversion with `local_us` present is *measurable*: the writer's own clock is one clock, so the two ends
    # subtract even when the session stamps disagree -- which is the whole reason the column exists.
    with tempfile.NamedTemporaryFile("w", suffix=".csv", delete=False, newline="") as handle:
        writer = csv.writer(handle)
        writer.writerow(list(HEADER) + ["local_us", "mid"])
        writer.writerow([1, "order", "z", "UP-USDT-SWAP", "B", "0.21", "10000000", 2000, "", "", "", "", "", "", "",
                         1700000000000000, "0.21"])
        writer.writerow([2, "report", "z", "UP-USDT-SWAP", "B", "0", "0", 1900, "resting", "none", "", "unknown", "",
                         "", "", 1700000000120000, "0.21"])
        path5 = handle.name
    local = stats(load(path5), since=0, until=10**18)
    assert local["rtt_clock"] == "local_us" and local["rtt_p50"] == 120000, local
    assert any("clock=local_us" in line and "120.000 ms" in line for line in report(path5, local)), report(path5, local)
    print("record_stats self-test OK")


def parse_close(day, window):
    """`--day 2026-11-29 --close-window 15:29:00-15:31:00` as epoch-millisecond bounds, or a refusal naming the shape."""
    from datetime import datetime, timezone
    if not day or not window:
        raise SystemExit("record_stats: --close-window needs --day, so '15:29:00-15:31:00' has a date")
    try:
        start_text, end_text = window.split("-", 1)
        base = datetime.strptime(day, "%Y-%m-%d").replace(tzinfo=timezone.utc)
        start = base.replace(**{key: int(value) for key, value in zip(("hour", "minute", "second"),
                                                                     start_text.split(":"))})
        end = base.replace(**{key: int(value) for key, value in zip(("hour", "minute", "second"),
                                                                    end_text.split(":"))})
    except ValueError as error:
        raise SystemExit(f"record_stats: --close-window takes HH:MM:SS-HH:MM:SS after --day YYYY-MM-DD ({error})")
    return int(start.timestamp() * 1000), int(end.timestamp() * 1000)


def main(argv):
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--file", help="the recorder's CSV")
    parser.add_argument("--since", type=int, help="epoch milliseconds, inclusive")
    parser.add_argument("--until", type=int, help="epoch milliseconds, exclusive")
    parser.add_argument("--day", help="the UTC day the close window is read on")
    parser.add_argument("--close-window", help="HH:MM:SS-HH:MM:SS, the wind-down's fills split out")
    parser.add_argument("--self-test", action="store_true")
    args = parser.parse_args(argv)
    if args.self_test:
        self_test()
        return 0
    if not args.file or not Path(args.file).exists():
        raise SystemExit(f"record_stats: no such record: {args.file}")
    close = parse_close(args.day, args.close_window) if args.close_window else None
    print("\n".join(report(args.file, stats(load(args.file), args.since, args.until, close))))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
