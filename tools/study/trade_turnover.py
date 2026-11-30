#!/usr/bin/env python3
"""Per-UTC-day notional from a symbol's trade tapes, so a floor can be set from data this tree holds.

The L4 gate's floor asks how much turnover an instrument has to carry before a seat's quote is worth placing, and the
venue's own `turnover_24h_usd` only reaches about thirty days back -- which is why a dead month cannot be read from it
and the tapes are read instead. One row a day: the print count and `sum(price * size)`, which is what an instrument
traded on that UTC day.

    python3 tools/study/trade_turnover.py --dir data/v2/crypto/NES-USDT-SWAP --symbol NES-USDT-SWAP \\
        --out out/study/nes-turnover-60d.csv

The day comes from the tape's own filename (`okx_trades_<day>_<symbol>.csv`), never from a print's timestamp, because
a tape's last prints can spill past midnight and the file is the day the fetch asked for. A tape that holds no readable
row is an error that names the file (`docs/TOOLS.md`, convention 3): a table with an empty column and a zero exit is
the shape that hid four empty CSVs on 2026-11-28. A row with an unreadable price or size is counted and reported on
stderr rather than silently skipped, and the count is on the summary line.
"""
import argparse
import csv
import glob
import os
import re
import sys
from pathlib import Path

TAPE = re.compile(r"okx_trades_(\d{4}-\d{2}-\d{2})_(.+)\.csv$")
COLUMNS = ("day", "prints", "notional_usd")


def day_of(path):
    """The UTC day a tape is named for, or None when the filename is not one of the fetch's."""
    m = TAPE.search(os.path.basename(path))
    return m.group(1) if m else None


def notional_of(path):
    """`(prints, notional)` for one tape, and how many rows it could not read."""
    prints, notional, skipped = 0, 0.0, 0
    with open(path, newline="") as handle:
        for row in csv.DictReader(handle):
            try:
                notional += float(row["price"]) * float(row["size"])
            except (KeyError, TypeError, ValueError):
                skipped += 1
                continue
            prints += 1
    return prints, notional, skipped


def collect(directory, symbol, days=None):
    """One `(day, prints, notional)` per tape, sorted by day; a day asked for and absent is an error."""
    pattern = os.path.join(directory, f"okx_trades_*_{symbol}.csv")
    rows, unreadable, seen = [], [], set()
    for path in sorted(glob.glob(pattern)):
        day = day_of(path)
        if day is None:
            unreadable.append(path)
            continue
        if days is not None and day not in days:
            continue
        prints, notional, skipped = notional_of(path)
        if prints == 0:
            raise SystemExit(f"{path}: no readable trade row ({skipped} unreadable) -- not a tape")
        if skipped:
            print(f"warn: {path}: {skipped} row(s) with no price or size, not counted", file=sys.stderr)
        rows.append((day, prints, notional))
        seen.add(day)
    if not rows:
        raise SystemExit(f"{pattern}: no trade tape -- nothing to measure")
    if days is not None and days - seen:
        raise SystemExit(f"missing tape(s) for: {', '.join(sorted(days - seen))}")
    return sorted(rows)


def self_test():
    """A two-row tape sums to its own notional, and the day comes from the filename, not the print."""
    import tempfile

    with tempfile.TemporaryDirectory() as tmp:
        path = os.path.join(tmp, "okx_trades_2026-01-02_NES-USDT-SWAP.csv")
        with open(path, "w", newline="") as handle:
            handle.write("instrument_name,trade_id,side,price,size,created_time\n")
            handle.write("NES-USDT-SWAP,1,buy,0.5,4,0\n")
            handle.write("NES-USDT-SWAP,2,sell,0.25,2,0\n")
        rows = collect(tmp, "NES-USDT-SWAP")
        assert rows == [("2026-01-02", 2, 2.5)], rows
        try:
            collect(tmp, "UP-USDT-SWAP")
        except SystemExit as error:
            assert "no trade tape" in str(error), error
        else:
            raise AssertionError("a missing symbol has to refuse, not print an empty table")
    print("self-test OK: a tape sums to price x size, the day is the filename's, and a missing symbol refuses")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--dir", help="the directory holding the symbol's trade tapes")
    parser.add_argument("--symbol", default="NES-USDT-SWAP")
    parser.add_argument("--days", help="comma separated YYYY-MM-DD; absent reads every tape in the directory")
    parser.add_argument("--out", required=False, help="CSV to write; absent prints to stdout")
    parser.add_argument("--self-test", action="store_true")
    args = parser.parse_args()
    if args.self_test:
        self_test()
        return
    if not args.dir:
        raise SystemExit("--dir is required unless --self-test")
    days = None if not args.days else {d.strip() for d in args.days.split(",") if d.strip()}
    rows = collect(args.dir, args.symbol, days)
    lines = [",".join(COLUMNS)] + [f"{day},{prints},{notional:.0f}" for day, prints, notional in rows]
    text = "\n".join(lines) + "\n"
    if args.out:
        Path(args.out).parent.mkdir(parents=True, exist_ok=True)
        Path(args.out).write_text(text)
        print(f"{args.out}: {len(rows)} day(s), {sum(r[2] for r in rows):.0f} USD", file=sys.stderr)
    else:
        sys.stdout.write(text)


if __name__ == "__main__":
    main()
