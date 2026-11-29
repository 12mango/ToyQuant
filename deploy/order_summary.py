#!/usr/bin/env python3
"""Summarise an order record: what was submitted, what came back, and why the refusals happened.

`--record-orders` writes `<prefix>_orders.csv` with fifteen columns (`seq,kind,order_id,symbol,side,price,qty,ts,
exec_type,cancel_reason,reject_reason,liquidity_role,fee,owner,tif`), one row per order event. The window's question --
"why does a post-only quote get declined at the price it was sent at" -- is a question about *reasons and prices*, so
this tool prints the counts by kind, by cancel reason and by reject reason, then the rows themselves: a reason histogram
that names `PostOnly` fifty times beside a price column is the first thing to read, and the raw tail is the second.

    python3 deploy/order_summary.py --file /var/lib/toyquant/live_orders.csv --tail 20
    python3 deploy/order_summary.py --file /var/lib/toyquant/live-nes_orders.csv --symbol NES-USDT-SWAP
    python3 deploy/order_summary.py --self-test

A file whose header is not the recorder's fifteen columns is refused by name: a summary of another file's columns reads
as a quiet window, which is the failure this tool exists to avoid.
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
        if found != HEADER:
            raise SystemExit(f"order_summary: {path} has columns {list(found)}, not the recorder's fifteen "
                             f"({','.join(HEADER)})")
        rows = list(reader)
    if not rows:
        raise SystemExit(f"order_summary: {path} has a header and no rows -- a record with nothing in it is a session "
                         f"that never reached the venue")
    return rows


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
        # A foreign header is refused by name, and an empty record too: a summary of nothing reads as a quiet window.
        wrong = Path(scratch) / "wrong.csv"
        wrong.write_text("a,b,c\n1,2,3\n", encoding="utf-8")
        try:
            load(str(wrong))
        except SystemExit as refused:
            assert "not the recorder's fifteen" in str(refused), refused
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
    parser.add_argument("--self-test", action="store_true")
    args = parser.parse_args()
    if args.self_test:
        return self_test()
    if not args.file:
        parser.error("--file names the record (or --self-test)")
    rows = load(args.file)
    for line in summarise(rows, args.file):
        print(line)
    print(f"-- last {args.tail} row(s)" + (f" on {args.symbol}" if args.symbol else ""))
    for line in tail(rows, args.tail, args.symbol):
        print(line)
    return 0


if __name__ == "__main__":
    sys.exit(main())
