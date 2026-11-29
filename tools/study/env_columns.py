#!/usr/bin/env python3
"""Join a sweep's per-day rows with the three public context columns, and name the days the venue cannot serve.

The sweep's CSV says what the strategy did on a day; the context says what the instrument was doing around it. Read
together they answer the question a cross-month reversal raises -- `docs/ROADMAP.md`'s NES row is the worked example,
September-October one way and November the other -- without a session spent looking for news: a dead turnover column
and a shrinking open interest say the market changed, and a live market beside a flat strategy says the engine did.

**The context is not fetched by the sweep.** A 28-day sweep is replay work on local depth files; putting a network
read inside it would make a measurement depend on an exchange's uptime, and a failure would land in the middle of a row
set. So the cache is a separate file, one line a day per symbol, written by `--fetch` and read by every join after it:

    python3 tools/study/env_columns.py --sweep out/jobs/win1230-28d.csv --symbol UP-USDT-SWAP \\
        --start 12:30 --fetch --out out/env/win1230-28d-env.csv

`--cache` names where the day rows live (default `out/env/context-<symbol>.csv`, a generated file and never a tracked
one). A day the venue's public history no longer reaches -- the hourly volume statistic stops about thirty days back --
is **named and the run exits 1**, because a table with an empty column and a zero exit is the shape that hid four
empty CSVs on 2026-11-28. `--allow-missing` writes the table anyway and says how many days it could not fill.

The self-test builds both files, joins them, and pins the refusals: a sweep row with no day, a cache with other
columns, and a cache line with no symbol.
"""
import argparse
import csv
import sys
import tempfile
from datetime import datetime, timezone
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "live"))
import venue_context  # noqa: E402  (one reader for the three columns, here and in the daily report)

COLUMNS = ("turnover_24h_usd", "oi_change_24h_pct", "funding_rate")
CACHE_COLUMNS = ("day", "symbol") + COLUMNS


def read_sweep(path):
    """The sweep's rows, with the day column required: a row without one cannot be joined to anything."""
    with open(path, newline="", encoding="utf-8") as handle:
        rows = list(csv.DictReader(handle))
    if not rows:
        raise SystemExit(f"env_columns: {path} has a header and no rows -- a sweep that produced nothing is not a sweep")
    missing = [index for index, row in enumerate(rows, start=2) if not (row.get("day") or "").strip()]
    if missing:
        raise SystemExit(f"env_columns: {path} has no `day` on line(s) {missing[:5]}")
    return rows


def read_cache(path):
    """The cached day rows as `(day, symbol) -> {three columns}`, refusing a line it cannot read as one."""
    cached = {}
    if not Path(path).exists():
        return cached
    with open(path, newline="", encoding="utf-8") as handle:
        reader = csv.DictReader(handle)
        if tuple(reader.fieldnames or ()) != CACHE_COLUMNS:
            raise SystemExit(f"env_columns: {path} has columns {reader.fieldnames}, not {list(CACHE_COLUMNS)}")
        for number, row in enumerate(reader, start=2):
            day = (row.get("day") or "").strip()
            symbol = (row.get("symbol") or "").strip()
            if not day or not symbol:
                raise SystemExit(f"env_columns: {path}:{number} has no day or no symbol")
            cached[(day, symbol)] = {name: (row.get(name) or "").strip() for name in COLUMNS}
    return cached


def write_cache(path, cached):
    """The whole cache, sorted by day and symbol: one line a day per symbol, rewritten after a fetch."""
    Path(path).parent.mkdir(parents=True, exist_ok=True)
    with open(path, "w", newline="", encoding="utf-8") as handle:
        writer = csv.DictWriter(handle, fieldnames=list(CACHE_COLUMNS))
        writer.writeheader()
        for key in sorted(cached):
            writer.writerow({"day": key[0], "symbol": key[1], **cached[key]})


def window_start(day, start):
    """The instant a day's window opens: the sweep's own `--start`, in UTC."""
    try:
        hour, minute = (int(part) for part in start.split(":"))
        return datetime.strptime(day, "%Y-%m-%d").replace(hour=hour, minute=minute, tzinfo=timezone.utc)
    except ValueError:
        raise SystemExit(f"env_columns: '{day}' with start '{start}' is not a date and an HH:MM in UTC")


def fetch(days, symbol, start, cached):
    """Fill the cache for the days it lacks, one flushed line a day -- the shape a detached fetch is read by."""
    fetched = 0
    for day in sorted(set(days)):
        if (day, symbol) in cached:
            continue
        found = venue_context.context(symbol, window_start(day, start))
        row = venue_context.row_of(found)
        cached[(day, symbol)] = row
        fetched += 1
        filled = sum(1 for name in COLUMNS if row[name])
        print(f"env_columns: {symbol} {day} -> {filled}/3 column(s) {row}"
              + (f" | {'; '.join(found['notes'])}" if found["notes"] else ""), flush=True)
    return fetched


def joined(rows, symbol, cached):
    """The sweep's rows with the three columns, plus the days that could not be filled."""
    out, missing = [], []
    for row in rows:
        day = row["day"].strip()
        values = cached.get((day, symbol), {})
        filled = {name: values.get(name, "") for name in COLUMNS}
        if not any(filled.values()):
            missing.append(day)
        out.append({**row, **filled})
    return out, missing


def shown(value, fmt):
    """A cell as text: `-` for an empty one, because `0.00` for "not measured" is the defect this column set exists for."""
    text = (value or "").strip()
    if not text:
        return "-"
    try:
        return format(float(text), fmt)
    except ValueError:
        return text


def print_table(rows):
    print(f"{'day':>10} {'fills':>5} {'closed':>8} {'net':>8} {'turnover usd':>12} {'oi chg %':>9} {'funding':>10}")
    for row in rows:
        print(f"{row['day']:>10} {shown(row.get('fills'), '.0f'):>5} {shown(row.get('closed_bps'), '+.2f'):>8} "
              f"{shown(row.get('net_bps'), '+.2f'):>8} {shown(row.get('turnover_24h_usd'), '.0f'):>12} "
              f"{shown(row.get('oi_change_24h_pct'), '+.2f'):>9} {shown(row.get('funding_rate'), '.8f'):>10}")


def self_test():
    """A join, a cache that round-trips, and the refusals: no day, wrong columns, an empty sweep."""
    sweep = ("day,strategy,model,fills,closed_bps,net_bps\n"
             "2026-11-05,active_l2,prorata,42,24.57,22.73\n"
             "2026-11-06,active_l2,prorata,40,12.00,10.00\n")
    cache = ("day,symbol,turnover_24h_usd,oi_change_24h_pct,funding_rate\n"
             "2026-11-05,UP-USDT-SWAP,2719187,+19.45,0.00005000\n"
             "2026-11-06,UP-USDT-SWAP,3000000,-2.10,0.00005000\n")
    with tempfile.TemporaryDirectory() as scratch:
        sweep_path, cache_path = Path(scratch) / "sweep.csv", Path(scratch) / "cache.csv"
        sweep_path.write_text(sweep, encoding="utf-8")
        cache_path.write_text(cache, encoding="utf-8")
        rows = read_sweep(str(sweep_path))
        cached = read_cache(str(cache_path))
        out, missing = joined(rows, "UP-USDT-SWAP", cached)
        assert missing == [] and out[0]["turnover_24h_usd"] == "2719187", (out, missing)
        assert out[1]["oi_change_24h_pct"] == "-2.10", out[1]
        # A cache written back and read again is the same cache: the file is the record, not this process's memory.
        write_cache(str(cache_path), cached)
        assert read_cache(str(cache_path)) == cached
        # A symbol the cache does not hold is named, and a blank column is blank rather than zero.
        out, missing = joined(rows, "NES-USDT-SWAP", cached)
        assert missing == ["2026-11-05", "2026-11-06"] and out[0]["turnover_24h_usd"] == "", (out, missing)
        # A row without a day cannot be joined to anything.
        broken = Path(scratch) / "broken.csv"
        broken.write_text("day,fills\n,42\n", encoding="utf-8")
        try:
            read_sweep(str(broken))
        except SystemExit as refused:
            assert "no `day`" in str(refused), refused
        else:
            raise AssertionError("a sweep row without a day was accepted")
        # An empty sweep is an error that says so, not a table of nothing.
        empty = Path(scratch) / "empty.csv"
        empty.write_text("day,fills\n", encoding="utf-8")
        try:
            read_sweep(str(empty))
        except SystemExit as refused:
            assert "header and no rows" in str(refused), refused
        else:
            raise AssertionError("an empty sweep was accepted")
        # A cache with other columns is refused by name: a join against the wrong file is a column of lies.
        wrong = Path(scratch) / "wrong.csv"
        wrong.write_text("day,turnover_24h_usd\n2026-11-05,1\n", encoding="utf-8")
        try:
            read_cache(str(wrong))
        except SystemExit as refused:
            assert "not" in str(refused), refused
        else:
            raise AssertionError("a cache with the wrong columns was accepted")
        # The window's instant, and the malformed day that is refused.
        assert window_start("2026-11-05", "12:30") == datetime(2026, 11, 5, 12, 30, tzinfo=timezone.utc)
        try:
            window_start("05-11-2026", "12:30")
        except SystemExit as refused:
            assert "not a date" in str(refused), refused
        else:
            raise AssertionError("a malformed day was accepted")
    print("env_columns self-test OK")
    return 0


def main():
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--sweep", required=False, help="the sweep CSV to join (a row must carry `day`)")
    parser.add_argument("--symbol", default="UP-USDT-SWAP", help="the contract the sweep ran on")
    parser.add_argument("--start", default="13:30", help="the sweep's window open, UTC (default: 13:30)")
    parser.add_argument("--cache", default="", help="the per-day cache (default: out/env/context-<symbol>.csv)")
    parser.add_argument("--fetch", action="store_true", help="fill the cache from the venue before joining")
    parser.add_argument("--out", default="", help="write the joined table here as CSV")
    parser.add_argument("--allow-missing", action="store_true",
                        help="write the table even when a day has no context, and say how many")
    parser.add_argument("--self-test", action="store_true")
    args = parser.parse_args()
    if args.self_test:
        return self_test()
    if not args.sweep:
        parser.error("--sweep names the CSV to join (or --self-test)")
    rows = read_sweep(args.sweep)
    cache_path = args.cache or str(Path("out") / "env" / f"context-{args.symbol}.csv")
    cached = read_cache(cache_path)
    if args.fetch:
        fetched = fetch([row["day"].strip() for row in rows], args.symbol, args.start, cached)
        write_cache(cache_path, cached)
        print(f"env_columns: {fetched} day(s) fetched -> {cache_path}")
    out, missing = joined(rows, args.symbol, cached)
    print_table(out)
    if args.out:
        Path(args.out).parent.mkdir(parents=True, exist_ok=True)
        with open(args.out, "w", newline="", encoding="utf-8") as handle:
            writer = csv.DictWriter(handle, fieldnames=list(out[0]))
            writer.writeheader()
            writer.writerows(out)
        print(f"env_columns: {len(out)} row(s) -> {args.out}")
    if missing:
        print(f"env_columns: {len(missing)} day(s) have no context: {', '.join(missing)}", file=sys.stderr)
        print("env_columns: the venue's hourly statistic reaches about thirty days back, so an older day stays empty",
              file=sys.stderr)
        if not args.allow_missing:
            return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
