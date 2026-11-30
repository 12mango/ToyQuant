#!/usr/bin/env python3
"""Summarise an order record: what was submitted, what came back, and why the refusals happened.

`--record-orders` writes `<prefix>_orders.csv` with fifteen columns (`seq,kind,order_id,symbol,side,price,qty,ts,
exec_type,cancel_reason,reject_reason,liquidity_role,fee,owner,tif`) and, since 2026-11-30, two more at the end
(`local_us,mid`): the writer's own microsecond clock and the midpoint it last saw. The fifteen are matched by prefix, so a
record from either binary reads and a dump of it keeps every column the file carried. The window's question --
"why does a post-only quote get declined at the price it was sent at" -- is a question about *reasons and prices*, so
this tool prints the counts by kind, by cancel reason and by reject reason, then the rows themselves: a reason histogram
that names `PostOnly` fifty times beside a price column is the first thing to read, and the raw tail is the second.

    python3 deploy/order_summary.py --file /var/lib/toyquant/live_orders.csv --tail 20
    python3 deploy/order_summary.py --file /var/lib/toyquant/live-nes_orders.csv --symbol NES-USDT-SWAP
    python3 deploy/order_summary.py --self-test

A file whose header does not start with the recorder's fifteen columns is refused by name: a summary of another file's
columns reads as a quiet window, which is the failure this tool exists to avoid.
"""
import argparse
import csv
import sys
from collections import Counter
from pathlib import Path

HEADER = ("seq", "kind", "order_id", "symbol", "side", "price", "qty", "ts", "exec_type", "cancel_reason",
          "reject_reason", "liquidity_role", "fee", "owner", "tif")


def load(path):
    """The rows as dicts, or a refusal naming the file and the header it actually carries."""
    with open(path, newline="", encoding="utf-8", errors="replace") as handle:
        reader = csv.DictReader(handle)
        found = tuple(reader.fieldnames or ())
        # A prefix, not an equality: the recorder gained `local_us` and `mid` on 2026-11-30 and a reader that demanded
        # exactly fifteen would refuse every record the new binary writes. A file that does not *start* with the
        # fifteen is still somebody else's file, and is named as such.
        if found[:len(HEADER)] != HEADER:
            raise SystemExit(f"order_summary: {path} has columns {list(found)}, which do not start with the recorder's "
                             f"fifteen ({','.join(HEADER)})")
        rows = list(reader)
    if not rows:
        raise SystemExit(f"order_summary: {path} has a header and no rows -- a record with nothing in it is a session "
                         f"that never reached the venue")
    return rows


def clock_scale(rows):
    """The record's clock unit, from the width of its own `ts` column: 10 digits a second, 13 a millisecond, 16 a
    microsecond. It is measured rather than assumed, because a bound converted with the wrong unit is a range that
    silently selects nothing -- the live venue's market clock is milliseconds and a Deribit-recorded leg's is
    microseconds, and only the file knows which one it was written with."""
    for row in rows:
        text = (row["ts"] or "").strip()
        if text.isdigit():
            scale = {"10": 1, "13": 1_000, "16": 1_000_000}.get(str(len(text)))
            if scale is None:
                raise SystemExit(f"order_summary: a ts of {len(text)} digits is not a second, millisecond or "
                                 f"microsecond clock, so no bound can be converted into it")
            return scale
    raise SystemExit("order_summary: no row carries a numeric ts, so the record's clock unit cannot be read")


def instant(text, scale):
    """An ISO-8601 instant in the record's clock unit. A bound with no zone is refused: the record's bounds are UTC."""
    from datetime import datetime
    try:
        moment = datetime.fromisoformat(text.replace("Z", "+00:00"))
    except ValueError as error:
        raise SystemExit(f"order_summary: '{text}' is not an ISO-8601 instant ({error})")
    if moment.tzinfo is None:
        raise SystemExit(f"order_summary: '{text}' carries no zone; the record's bounds are UTC")
    return int(round(moment.timestamp() * 1_000_000)) * scale // 1_000_000


def select(rows, since=None, until=None):
    """The rows inside `[since, until)` in the record's own unit -- the window a session is read over."""
    if since is None and until is None:
        return rows
    return [row for row in rows
            if (since is None or int(row["ts"] or 0) >= since) and (until is None or int(row["ts"] or 0) < until)]


def summarise(rows, path):
    """The counts a refusal question is read from, as text lines."""
    kinds = Counter(row["kind"] for row in rows)
    symbols = Counter(row["symbol"] for row in rows)
    cancels = Counter(row["cancel_reason"] for row in rows if row["cancel_reason"])
    rejects = Counter(row["reject_reason"] for row in rows if row["reject_reason"])
    return [f"file: {path} ({len(rows)} row(s))",
            "kind: " + ", ".join(f"{name}={count}" for name, count in sorted(kinds.items())),
            "symbol: " + ", ".join(f"{name or '?'}={count}" for name, count in sorted(symbols.items())),
            "cancel reasons: " + (", ".join(f"{name}={count}" for name, count in cancels.most_common()) or "none"),
            "reject reasons: " + (", ".join(f"{name}={count}" for name, count in rejects.most_common()) or "none")]


def tail(rows, count, symbol=""):
    """The last `count` rows, one line each -- a refusal is read with its price beside it, not as a total."""
    chosen = [row for row in rows if not symbol or row["symbol"] == symbol]
    lines = [f"{'kind':<8} {'symbol':<15} {'side':<4} {'price':<10} {'qty':<8} {'ts':<16} reason"]
    for row in chosen[-count:]:
        reason = row["reject_reason"] or row["cancel_reason"] or row["exec_type"]
        lines.append(f"{row['kind']:<8} {row['symbol']:<15} {row['side']:<4} {row['price']:<10} {row['qty']:<8} "
                     f"{row['ts']:<16} {reason}")
    return lines


def self_test():
    """The counts, a symbol filter, and the two refusals (a foreign header, an empty record)."""
    import tempfile

    header = ",".join(HEADER) + "\n"

    def make(seq, kind, symbol, reason="", reject="", price="0.19"):
        return f"{seq},{kind},o{seq},{symbol},B,{price},1,1000,{reason},{reason},{reject},maker,0.0,owner,tif"

    with tempfile.TemporaryDirectory() as scratch:
        path = Path(scratch) / "live_orders.csv"
        path.write_text(header + "\n".join([
            make(1, "submit", "UP-USDT-SWAP"),
            make(2, "reject", "UP-USDT-SWAP", reject="PostOnly"),
            make(3, "submit", "NES-USDT-SWAP", price="0.2293"),
            make(4, "cancel", "NES-USDT-SWAP", reason="PostOnly"),
            make(5, "fill", "NES-USDT-SWAP"),
        ]) + "\n", encoding="utf-8")
        rows = load(str(path))
        lines = summarise(rows, str(path))
        assert any("submit=2" in line for line in lines), lines
        assert any("PostOnly=1" in line for line in lines), lines
        assert any("NES-USDT-SWAP=3" in line for line in lines), lines
        only_nes = tail(rows, 10, "NES-USDT-SWAP")
        assert len(only_nes) == 4 and not any("UP-USDT-SWAP" in line for line in only_nes), only_nes
        # The dump's window is selected in the record's own unit, and the unit is read from the file rather than
        # assumed: 13 digits is a millisecond clock, and the same ISO bound is a different number in each of the three.
        ms_path = Path(scratch) / "milliseconds.csv"
        def ms_row(seq, kind, ts, reason=""):
            return f"{seq},{kind},o{seq},UP-USDT-SWAP,B,0.19,1,{ts},{reason},{reason},,maker,0.0,owner,tif"
        ms_path.write_text(header + "\n".join([
            ms_row(1, "order", 1796000000000),
            ms_row(2, "cancel", 1796000000100),
            ms_row(3, "report", 1796000000200, reason="post_only"),
        ]) + "\n", encoding="utf-8")
        ms_rows = load(str(ms_path))
        assert clock_scale(ms_rows) == 1000, clock_scale(ms_rows)
        assert len(select(ms_rows, instant("2026-11-30T00:00:00Z", 1000))) == 3
        assert len(select(ms_rows, until=instant("2026-11-30T00:53:20.150Z", 1000))) == 2
        # A bound with no zone is refused: the record's clock is UTC and a local reading of it moves the window by hours.
        try:
            instant("2026-11-30T00:53:20", 1000)
        except SystemExit as refused:
            assert "no zone" in str(refused), refused
        else:
            raise AssertionError("a bound with no zone was accepted")
        # A record from the binary that carries the writer's clock and the mid reads, and nothing about the extra
        # columns changes the summary: the fifteen are matched by prefix, so both vintages of the file are one format.
        wide_path = Path(scratch) / "wide.csv"
        wide_path.write_text(header.rstrip("\n") + ",local_us,mid\n"
                             + "1,order,o1,UP-USDT-SWAP,B,0.19,1,1000,,,,,,,tif,1700000000000001,0.1905\n",
                             encoding="utf-8")
        wide_rows = load(str(wide_path))
        assert {"local_us", "mid"} <= set(wide_rows[0].keys()), wide_rows[0].keys()
        # A foreign header is refused by name, and an empty record too: a summary of nothing reads as a quiet window.
        wrong = Path(scratch) / "wrong.csv"
        wrong.write_text("a,b,c\n1,2,3\n", encoding="utf-8")
        try:
            load(str(wrong))
        except SystemExit as refused:
            assert "do not start with the recorder's fifteen" in str(refused), refused
        else:
            raise AssertionError("a foreign header was accepted")
        empty = Path(scratch) / "empty.csv"
        empty.write_text(header, encoding="utf-8")
        try:
            load(str(empty))
        except SystemExit as refused:
            assert "header and no rows" in str(refused), refused
        else:
            raise AssertionError("an empty record was accepted")
    print("order_summary self-test OK")
    return 0


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--file", required=False, help="the record, e.g. /var/lib/toyquant/live_orders.csv")
    parser.add_argument("--symbol", default="", help="only this instrument's rows in the tail")
    parser.add_argument("--tail", type=int, default=20, help="how many rows to print last (default 20)")
    parser.add_argument("--since", help="the dump's first instant, ISO-8601 UTC (used with --rows)")
    parser.add_argument("--until", help="the dump's end instant, ISO-8601 UTC, exclusive (used with --rows)")
    parser.add_argument("--rows", action="store_true",
                        help="print the rows inside --since/--until as the recorder's own CSV, and nothing else")
    parser.add_argument("--self-test", action="store_true")
    args = parser.parse_args()
    if args.self_test:
        return self_test()
    if not args.file:
        parser.error("--file names the record (or --self-test)")
    rows = load(args.file)
    if args.rows:
        # The dump is a *record*, not a summary: no banner, no counts -- the header and the rows, so the caller can save
        # exactly what the session wrote and read it with the same fifteen columns. An empty selection is an error that
        # names the bounds: a dump of nothing reads as a quiet window.
        scale = clock_scale(rows)
        chosen = select(rows, instant(args.since, scale) if args.since else None,
                        instant(args.until, scale) if args.until else None)
        if not chosen:
            raise SystemExit(f"order_summary: no row of {args.file} is inside {args.since or 'the first row'}.."
                             f"{args.until or 'the last row'} -- an empty dump reads as a quiet window")
        writer = csv.writer(sys.stdout, lineterminator="\n")
        # The file's own columns, whatever they are: a dump that wrote the fifteen it was compiled against would drop
        # the clock and the mid the record exists to carry, and the artifact would be a different file from the one the
        # session wrote.
        columns = [name for name in chosen[0].keys() if name is not None]
        writer.writerow(columns)
        writer.writerows([[row[name] for name in columns] for row in chosen])
        return 0
    for line in summarise(rows, args.file):
        print(line)
    print(f"-- last {args.tail} row(s)" + (f" on {args.symbol}" if args.symbol else ""))
    for line in tail(rows, args.tail, args.symbol):
        print(line)
    return 0


if __name__ == "__main__":
    sys.exit(main())
