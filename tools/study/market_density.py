#!/usr/bin/env python3
"""Trade density of the whole OKX USDT-swap market: one row a symbol, one column a half hour of the UTC day.

Why this exists. Stage 0b's first gate refuses a symbol whose tape is too thin to pay a fee at any distance, and
the time-slot decision needs the same number at the seat's own hours. `okx_halfhour_profile.py` answers it one
symbol at a time from the per-symbol slices on disk; this reads the **venue-wide** `allswap-trades-<day>` file
once and cuts every instrument at once, so the whole market can be screened before any depth is downloaded.

Input. One or more `allswap-trades-<day>.csv` or `.zip` files, as the history endpoint serves them (the columns
are `instrument_name,trade_id,side,price,size,created_time`; a file whose header names those columns
differently is accepted through the aliases below). A zip is streamed member by member and is never unpacked
to disk. The metric only needs the instrument and the timestamp; `side`, `price` and `size` are validated as
part of the documented schema and otherwise unused.

**The day inside the file is UTC+8, not UTC.** The file named `<day>` covers `<day-1> 16:00Z` to `<day>
16:00Z`, so one file day carries the **morning** window of its own UTC day and the **evening** of the previous
one. Every column here is a UTC time of day, computed from the record's own timestamp and never from the file
name: the 04:30 bucket of one file is that file day's 04:30, while its 16:00-23:30 buckets are the previous
UTC day's evening. A full day file therefore touches every clock bucket, but its 15:30-23:30 window is stitched
from two UTC days -- the previous evening's 16:00-23:30 and this file day's 15:30-16:00. Several consecutive
files average each clock slot over several days, which is the quantity a recurring seat needs; the table is
not a per-calendar-day reading.

A rate is a count over the seconds the inputs actually cover: a bucket a stream touches counts as its full
1,800 seconds, a bucket no stream touches is uncovered, and a half hour inside a covered window with no print
is `n/a` rather than `0.000`. A zero here would read as a measured rate, and the density floor has no zero in
it. A window whose 16 buckets are not all covered is `n/a` too, so a truncated download cannot pass by
dividing by the part of the day it happened to keep. `--min-rate` compares the **best** of the two target
windows, because the seat takes one of them, and an `n/a` window never passes.

Output. `--out` gets the CSV, one row a symbol, with the two target windows' rates and their weakest bucket.
Standard output gets a top-N table ranked by the best target window. The tool is a screen, not an admission:
a symbol that passes it still faces the rest of the funnel.

Usage:
    python3 tools/study/market_density.py --self-test
    python3 tools/study/market_density.py \\
        data/v2/crypto/allswap-trades-2026-11-26.zip \\
        --min-rate 2.5 --top 30 --out out/study/market_density_2026-11-26.csv
    python3 tools/study/market_density.py \\
        data/v2/crypto/allswap-trades-2026-11-26.zip data/v2/crypto/allswap-trades-2026-11-27.zip \\
        --min-rate 2.5 --out out/study/market_density_2026-11-26_27.csv
"""

import argparse
import contextlib
import csv
import io
import math
import os
import sys
import tempfile
import zipfile
from datetime import datetime, timezone
from pathlib import Path

SECONDS_PER_DAY = 24 * 60 * 60
BUCKET_SECONDS = 30 * 60
BUCKETS_PER_DAY = SECONDS_PER_DAY // BUCKET_SECONDS
TOTAL_INDEX = BUCKETS_PER_DAY
MIN_EPOCH = 946_684_800       # 2000-01-01T00:00:00Z: outside this range a "timestamp" is a malformed record
MAX_EPOCH = 4_102_444_800     # 2100-01-01T00:00:00Z
# (CSV column stem, table label, first bucket, last bucket). 04:30 is bucket 9 and the window ends at the
# start of 12:30, so bucket 24 (12:00-12:30) is the last one inside it; 15:30 is 31 and 23:30 is the start
# of bucket 47, so bucket 46 (23:00-23:30) is the last one inside that window.
WINDOWS = (
    ("0430_1230", "04:30-12:30Z", 9, 24),
    ("1530_2330", "15:30-23:30Z", 31, 46),
)
BUCKET_COLUMNS = [f"h{index // 2:02d}{(index % 2) * 30:02d}" for index in range(BUCKETS_PER_DAY)]

INSTRUMENT_ALIASES = ("instrument_name", "instrument", "instrumentid", "instid", "inst_id", "symbol")
TIMESTAMP_ALIASES = ("created_time", "created_at", "timestamp", "ts", "time", "trade_time")
SIDE_ALIASES = ("side", "trade_side")
PRICE_ALIASES = ("price", "px")
SIZE_ALIASES = ("size", "sz", "qty", "quantity")
# role -> aliases, checked in this order so the refusal names the first missing column a reader can fix.
SCHEMA = (
    ("instrument", INSTRUMENT_ALIASES),
    ("side", SIDE_ALIASES),
    ("price", PRICE_ALIASES),
    ("size", SIZE_ALIASES),
    ("timestamp", TIMESTAMP_ALIASES),
)


class InputError(Exception):
    """A missing or malformed input, named by the file it came from."""


def stamp_seconds(text):
    """A record timestamp as whole UTC seconds, from seconds, milliseconds or microseconds.

    The history endpoint writes milliseconds, but the column is accepted in any of the three units: a value of
    1.7e9 is seconds, 1.7e12 milliseconds and 1.7e15 microseconds, and the magnitude decides. A value outside
    2000-2100 is refused rather than folded into bucket 0 of 1970.
    """
    text = str(text).strip()
    if not text:
        raise ValueError("empty timestamp")
    try:
        raw = int(text)
    except ValueError:
        try:
            raw = int(float(text))
        except (ValueError, OverflowError) as error:
            raise ValueError(f"{text!r} is not a number") from error
    if raw >= 100_000_000_000_000:
        seconds = raw // 1_000_000
    elif raw >= 100_000_000_000:
        seconds = raw // 1_000
    else:
        seconds = raw
    if not MIN_EPOCH <= seconds < MAX_EPOCH:
        raise ValueError(f"{text!r} is not an epoch within 2000-2100")
    return seconds


def bucket_of(seconds):
    """The half-hour bucket of the UTC day a timestamp belongs to."""
    return (seconds % SECONDS_PER_DAY) // BUCKET_SECONDS


def bucket_label(index):
    start = index * BUCKET_SECONDS
    return f"{start // 3600:02d}:{(start % 3600) // 60:02d}"


def resolve_columns(label, header):
    """The index of each documented column, through the aliases; a missing one is a refusal that names the file."""
    cells = [str(cell).strip().lower().lstrip("\ufeff").replace(" ", "_") for cell in header]
    columns = {}
    for role, aliases in SCHEMA:
        for alias in aliases:
            if alias in cells:
                columns[role] = cells.index(alias)
                break
        else:
            raise InputError(f"{label}: the header has no {role} column; found {','.join(header)}")
    return columns


def open_streams(path):
    """Yield (label, text stream) for a CSV, or for every CSV member of a zip, without unpacking it."""
    suffix = path.suffix.lower()
    if suffix == ".zip":
        try:
            with zipfile.ZipFile(path) as archive:
                members = [info for info in archive.infolist()
                           if not info.is_dir() and info.filename.lower().endswith(".csv")]
                if not members:
                    raise InputError(f"{path}: the zip has no .csv member")
                for info in members:
                    label = f"{path}!{info.filename}"
                    with archive.open(info) as raw:
                        with io.TextIOWrapper(raw, encoding="utf-8-sig", errors="strict", newline="") as text:
                            yield label, text
        except zipfile.BadZipFile as error:
            raise InputError(f"{path}: not a readable zip ({error})") from error
        except OSError as error:
            raise InputError(f"{path}: cannot read the zip ({error})") from error
    elif suffix == ".csv":
        try:
            with path.open("r", encoding="utf-8-sig", errors="strict", newline="") as text:
                yield str(path), text
        except OSError as error:
            raise InputError(f"{path}: cannot read the file ({error})") from error
    else:
        raise InputError(f"{path}: expected a .csv or .zip input, not {suffix or 'a file with no suffix'}")


def count_stream(label, text, symbols):
    """Count one stream into `symbols` and return the stream's own facts, with the span its buckets rest on."""
    rows = usdt_rows = other_rows = skipped = 0
    first = last = None
    instruments = set()
    try:
        reader = csv.reader(text)
        header = next(reader, None)
        while header is not None and not any(str(cell).strip() for cell in header):
            header = next(reader, None)
        if header is None:
            raise InputError(f"{label}: the file has no header")
        columns = resolve_columns(label, header)
        index_instrument = columns["instrument"]
        index_timestamp = columns["timestamp"]
        width = max(columns.values()) + 1
        for row in reader:
            if not row or not any(cell.strip() for cell in row):
                continue
            rows += 1
            if len(row) < width:
                skipped += 1
                continue
            instrument = row[index_instrument].strip()
            try:
                seconds = stamp_seconds(row[index_timestamp])
            except ValueError:
                skipped += 1
                continue
            if first is None or seconds < first:
                first = seconds
            if last is None or seconds > last:
                last = seconds
            instruments.add(instrument)
            if not instrument.endswith("-USDT-SWAP"):
                other_rows += 1
                continue
            usdt_rows += 1
            counts = symbols.get(instrument)
            if counts is None:
                counts = symbols[instrument] = [0] * (BUCKETS_PER_DAY + 1)
            counts[bucket_of(seconds)] += 1
            counts[TOTAL_INDEX] += 1
    except UnicodeDecodeError as error:
        raise InputError(f"{label}: not UTF-8 text ({error})") from error
    except csv.Error as error:
        raise InputError(f"{label}: CSV error ({error})") from error
    if first is None:
        raise InputError(f"{label}: no row carries a readable timestamp")
    if usdt_rows == 0:
        raise InputError(f"{label}: no -USDT-SWAP row")
    span = last - first
    if span > 25 * 3600:
        raise InputError(f"{label}: the rows span {span / 3600:.1f} h; one input is one venue day, not a "
                         f"concatenation of days")
    return {
        "rows": rows,
        "usdt_swap_rows": usdt_rows,
        "other_rows": other_rows,
        "skipped": skipped,
        "instruments": len(instruments),
        "first": first,
        "last": last,
    }


def rate_of(count, seconds):
    """A rate only where there is both a print and a measured second; every empty slice is `None` = n/a."""
    if count == 0 or seconds == 0:
        return None
    return count / seconds


def window_stats(counts, coverage, first, last):
    """(window rate, weakest bucket rate, its label) for the 16 buckets `first..last` inclusive.

    A window with an uncovered bucket is not measurable, and a window with no print is empty: both are
    `(None, None, None)`. A window with prints but an empty half hour keeps its rate and reports its weakest
    bucket as n/a, naming **which** bucket was empty rather than hiding it in a minimum over the others.
    """
    indices = range(first, last + 1)
    if any(coverage[index] == 0 for index in indices):
        return None, None, None
    exposure = sum(coverage[index] for index in indices)
    total = sum(counts[index] for index in indices)
    if total == 0:
        return None, None, None
    weakest = None
    weakest_bucket = None
    for index in indices:
        value = rate_of(counts[index], coverage[index])
        if value is None:
            return total / exposure, None, bucket_label(index)
        if weakest is None or value < weakest:
            weakest = value
            weakest_bucket = bucket_label(index)
    return total / exposure, weakest, weakest_bucket


def make_rows(symbols, coverage, min_rate):
    """One row a symbol, filtered on the best target window and ordered by it; n/a sorts last."""
    coverage_seconds = sum(coverage)
    rows = []
    for symbol in sorted(symbols):
        counts = symbols[symbol]
        buckets = [rate_of(counts[index], coverage[index]) for index in range(BUCKETS_PER_DAY)]
        window_values = {}
        best = None
        for name, _label, first, last in WINDOWS:
            window_rate, weakest, weakest_bucket = window_stats(counts, coverage, first, last)
            window_values[name] = (window_rate, weakest, weakest_bucket)
            if window_rate is not None and (best is None or window_rate > best):
                best = window_rate
        if min_rate is not None and (best is None or best < min_rate):
            continue
        rows.append({
            "symbol": symbol,
            "trades": counts[TOTAL_INDEX],
            "trades_per_s": rate_of(counts[TOTAL_INDEX], coverage_seconds),
            "buckets": buckets,
            "windows": window_values,
            "best": best,
        })
    rows.sort(key=lambda row: (row["best"] is None, -(row["best"] or 0.0), row["symbol"]))
    return rows


def csv_cell(value):
    return "n/a" if value is None else f"{value:.6f}"


def write_csv(path, rows):
    columns = ["symbol", "trades", "trades_per_s"] + BUCKET_COLUMNS
    for name, _label, _first, _last in WINDOWS:
        columns += [f"win_{name}_per_s", f"win_{name}_weakest_per_s", f"win_{name}_weakest_bucket"]
    try:
        path.parent.mkdir(parents=True, exist_ok=True)
        temporary = path.with_name(path.name + ".tmp")
        with temporary.open("w", encoding="utf-8", newline="") as handle:
            writer = csv.writer(handle, lineterminator="\n")
            writer.writerow(columns)
            for row in rows:
                values = [row["symbol"], row["trades"], csv_cell(row["trades_per_s"])]
                values += [csv_cell(value) for value in row["buckets"]]
                for name, _label, _first, _last in WINDOWS:
                    window_rate, weakest, weakest_bucket = row["windows"][name]
                    values += [csv_cell(window_rate), csv_cell(weakest), weakest_bucket or "n/a"]
                writer.writerow(values)
        os.replace(temporary, path)
    except OSError as error:
        raise InputError(f"{path}: cannot write the CSV ({error})") from error


def iso(seconds):
    return datetime.fromtimestamp(seconds, tz=timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")


def stream_line(label, stats):
    span = stats["last"] - stats["first"]
    return (f"# {label}: rows={stats['rows']} usdt_swap={stats['usdt_swap_rows']} "
            f"other={stats['other_rows']} skipped={stats['skipped']} instruments={stats['instruments']} "
            f"span={iso(stats['first'])}..{iso(stats['last'])} ({span / 3600:.3f} h)")


def summary_line(stats):
    covered = sum(1 for value in stats["coverage"] if value)
    min_rate = "none" if stats["min_rate"] is None else f"{stats['min_rate']:g}"
    return (f"inputs={stats['inputs']} rows={stats['rows']} usdt_swap_rows={stats['usdt_swap_rows']} "
            f"other_rows={stats['other_rows']} skipped={stats['skipped']} symbols={stats['symbols']} "
            f"coverage_s={sum(stats['coverage'])} ({sum(stats['coverage']) / 3600:.2f} h) "
            f"covered_buckets={covered}/{BUCKETS_PER_DAY} min_rate={min_rate} "
            f"kept={stats['kept']}/{stats['symbols']}")


def table_rate(value):
    """Three decimals unless that would turn a measured rate into `0.000`, which is the one thing n/a is for."""
    if value is None:
        return "n/a"
    if value != 0.0 and abs(value) < 0.001:
        return f"{value:.6f}"
    return f"{value:.3f}"


def print_table(rows, top, out_path):
    print(f"# csv={out_path} rows={len(rows)}")
    if not rows:
        print("# no symbol passed the filter")
        return
    selected = rows if top <= 0 else rows[:top]
    header = "| rank | symbol | trades | trades/s |"
    separator = "|---:|---|---:|---:|"
    for _name, label, _first, _last in WINDOWS:
        header += f" {label}/s | weakest |"
        separator += "---:|---:|"
    print(header)
    print(separator)
    for rank, row in enumerate(selected, start=1):
        values = [table_rate(row["trades_per_s"])]
        for name, _label, _first, _last in WINDOWS:
            window_rate, weakest, _weakest_bucket = row["windows"][name]
            values += [table_rate(window_rate), table_rate(weakest)]
        print(f"| {rank} | {row['symbol']} | {row['trades']} | " + " | ".join(values) + " |")
    if top > 0 and len(rows) > top:
        print(f"# {len(rows) - top} more row(s) in the CSV")


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("inputs", nargs="*", type=Path,
                        help="one venue day or more: allswap-trades-<day>.csv or .zip")
    parser.add_argument("--out", type=Path, help="the CSV artifact; required unless --self-test")
    parser.add_argument("--min-rate", type=float, default=None,
                        help="drop a symbol whose best target-window rate is below this many trades a second; "
                             "an n/a window never passes; default keeps every symbol")
    parser.add_argument("--top", type=int, default=20, help="rows in the printed table; 0 prints every row")
    parser.add_argument("--self-test", action="store_true",
                        help="run the synthetic arithmetic check and exit")
    args = parser.parse_args(argv)

    if args.self_test:
        return self_test()
    if not args.inputs:
        parser.error("give at least one allswap-trades-<day>.csv or .zip")
    if args.out is None:
        parser.error("--out is required for a real run (the CSV artifact); use --self-test for the arithmetic")

    symbols = {}
    coverage = [0] * BUCKETS_PER_DAY
    totals = {"inputs": 0, "rows": 0, "usdt_swap_rows": 0, "other_rows": 0, "skipped": 0}
    seen_paths = set()
    try:
        for path in args.inputs:
            resolved = path.resolve()
            if resolved in seen_paths:
                print(f"# warning: {path} given twice; counted once", file=sys.stderr)
                continue
            seen_paths.add(resolved)
            if not path.is_file():
                raise InputError(f"{path}: no such input")
            for label, text in open_streams(path):
                stats = count_stream(label, text, symbols)
                totals["inputs"] += 1
                totals["rows"] += stats["rows"]
                totals["usdt_swap_rows"] += stats["usdt_swap_rows"]
                totals["other_rows"] += stats["other_rows"]
                totals["skipped"] += stats["skipped"]
                span = stats["last"] - stats["first"]
                if span < 23 * 3600:
                    print(f"# warning: {label} spans {span / 3600:.2f} h, so only the clock slots it covers "
                          f"have a rate", file=sys.stderr)
                touched = set()
                cursor = stats["first"]
                while True:
                    touched.add(bucket_of(cursor))
                    boundary = (cursor // BUCKET_SECONDS + 1) * BUCKET_SECONDS
                    if boundary > stats["last"]:
                        break
                    cursor = boundary
                for bucket in touched:
                    coverage[bucket] += BUCKET_SECONDS
                print(stream_line(label, stats))
        rows = make_rows(symbols, coverage, args.min_rate)
        write_csv(args.out, rows)
    except InputError as error:
        print(f"market_density: {error}", file=sys.stderr)
        return 2

    stats = dict(totals)
    stats["symbols"] = len(symbols)
    stats["coverage"] = coverage
    stats["min_rate"] = args.min_rate
    stats["kept"] = len(rows)
    print(f"# {summary_line(stats)}")
    print_table(rows, args.top, args.out)
    return 0


SAMPLE_EPOCH = 1_677_628_800  # 2023-03-01T00:00:00Z: a real epoch, because the stamps are range-checked


def sample_csv(offset_seconds):
    """A synthetic venue day with hand-countable rates, two target windows, an empty bucket and an empty window.

    The markers at 00:00:00 and 23:59:59.999 make the stream cover every clock slot, so each bucket's
    denominator is the 1,800 seconds the tool is supposed to use. The three USDT symbols then carry:
    AAA 2,700 in 04:30-12:30 (one bucket empty) and 13,590 in 15:30-23:30 (one weak bucket), BBB 1,440 in
    04:30-12:30 only, CCC 7,200 in 15:30-23:30 only.
    """
    base = SAMPLE_EPOCH + offset_seconds
    rows = [("MARK-USDT", "marker-start", "buy", "1.0", "1", str(base * 1000)),
            ("MARK-USDT", "marker-end", "buy", "1.0", "1", str((base + 86399) * 1000 + 999))]

    def add(symbol, bucket, count):
        start = base + bucket * BUCKET_SECONDS
        for index in range(count):
            stamp = (start + index) * 1000 + 500
            rows.append((symbol, f"{symbol}-{bucket}-{index}", "buy", "1.0", "1", str(stamp)))

    for bucket in range(9, 25):
        if bucket != 20:
            add("AAA-USDT-SWAP", bucket, 180)
        add("BBB-USDT-SWAP", bucket, 90)
    for bucket in range(31, 46):
        add("AAA-USDT-SWAP", bucket, 900)
    add("AAA-USDT-SWAP", 46, 90)
    for bucket in range(31, 47):
        add("CCC-USDT-SWAP", bucket, 450)
    handle = io.StringIO()
    writer = csv.writer(handle, lineterminator="\n")
    writer.writerow(["instrument_name", "trade_id", "side", "price", "size", "created_time"])
    writer.writerows(rows)
    return handle.getvalue()


def read_output(path):
    with path.open(newline="", encoding="utf-8") as handle:
        return {row["symbol"]: row for row in csv.DictReader(handle)}


def run_cli(argv):
    output = io.StringIO()
    with contextlib.redirect_stdout(output):
        status = main(argv)
    if status != 0:
        raise AssertionError(f"main({argv!r}) returned {status}")
    return output.getvalue()


def expect_failure(argv, needle):
    stdout, stderr = io.StringIO(), io.StringIO()
    try:
        with contextlib.redirect_stdout(stdout), contextlib.redirect_stderr(stderr):
            status = main(argv)
    except SystemExit as error:
        status = error.code
    if status not in (1, 2):
        raise AssertionError(f"expected a refusal, got status {status}")
    text = stderr.getvalue()
    if needle not in text:
        raise AssertionError(f"the refusal does not name {needle!r}: {text!r}")


def check_rate(name, text, expected):
    if text == "n/a":
        raise AssertionError(f"{name}: got n/a, expected {expected!r}")
    value = float(text)
    if not math.isclose(value, expected, rel_tol=1e-9, abs_tol=1e-6):
        raise AssertionError(f"{name}: {value!r} != {expected!r}")


def check_equal(name, actual, expected):
    if actual != expected:
        raise AssertionError(f"{name}: {actual!r} != {expected!r}")


def self_test():
    """Three symbols, two target windows, one empty bucket, one empty window, a zip and a two-day run."""
    try:
        with tempfile.TemporaryDirectory(prefix="market_density_selftest_") as scratch_text:
            scratch = Path(scratch_text)
            day1 = scratch / "allswap-trades-2023-03-01.csv"
            day1.write_text(sample_csv(0), encoding="utf-8")
            day2 = scratch / "allswap-trades-2023-03-02.csv"
            day2.write_text(sample_csv(86_400), encoding="utf-8")
            archive = scratch / "allswap-trades-2023-03-01.zip"
            with zipfile.ZipFile(archive, "w", zipfile.ZIP_DEFLATED) as handle:
                handle.write(day1, arcname=day1.name)

            output = scratch / "density.csv"
            text = run_cli([str(archive), "--out", str(output), "--top", "10"])
            rows = read_output(output)
            check_equal("symbols", sorted(rows), ["AAA-USDT-SWAP", "BBB-USDT-SWAP", "CCC-USDT-SWAP"])
            aaa, bbb, ccc = rows["AAA-USDT-SWAP"], rows["BBB-USDT-SWAP"], rows["CCC-USDT-SWAP"]
            check_equal("AAA trades", int(aaa["trades"]), 16_290)
            check_rate("AAA overall", aaa["trades_per_s"], 16_290 / 86_400)
            check_rate("AAA 04:30 bucket", aaa["h0430"], 180 / 1_800)
            check_equal("AAA empty bucket", aaa["h1000"], "n/a")
            # The weakest bucket of 15:30-23:30 is 23:00, the one with 90 prints rather than 900.
            check_rate("AAA 23:00 bucket", aaa["h2300"], 90 / 1_800)
            # 04:30-12:30 has 15 x 180 = 2,700 prints over 8 h; its 10:00 bucket is empty, so the weakest is n/a.
            check_rate("AAA 04:30-12:30", aaa["win_0430_1230_per_s"], 2_700 / 28_800)
            check_equal("AAA 04:30-12:30 weakest", aaa["win_0430_1230_weakest_per_s"], "n/a")
            check_equal("AAA 04:30-12:30 weakest bucket", aaa["win_0430_1230_weakest_bucket"], "10:00")
            # 15 x 900 + 90 = 13,590 prints over 8 h; the weakest bucket is 90 / 1,800.
            check_rate("AAA 15:30-23:30", aaa["win_1530_2330_per_s"], 13_590 / 28_800)
            check_rate("AAA 15:30-23:30 weakest", aaa["win_1530_2330_weakest_per_s"], 90 / 1_800)
            check_equal("AAA 15:30-23:30 weakest bucket", aaa["win_1530_2330_weakest_bucket"], "23:00")
            check_equal("BBB trades", int(bbb["trades"]), 1_440)
            check_rate("BBB overall", bbb["trades_per_s"], 1_440 / 86_400)
            check_rate("BBB 04:30-12:30", bbb["win_0430_1230_per_s"], 1_440 / 28_800)
            check_equal("BBB empty window", bbb["win_1530_2330_per_s"], "n/a")
            check_equal("BBB empty window weakest", bbb["win_1530_2330_weakest_per_s"], "n/a")
            check_equal("CCC empty window", ccc["win_0430_1230_per_s"], "n/a")
            check_rate("CCC 15:30-23:30", ccc["win_1530_2330_per_s"], 7_200 / 28_800)
            check_equal("CCC trades", int(ccc["trades"]), 7_200)
            if "| 1 | AAA-USDT-SWAP | 16290 |" not in text:
                raise AssertionError(f"the top table does not start with AAA: {text!r}")
            if "n/a" not in text:
                raise AssertionError("the top table has no n/a cell for the empty window")

            filtered = scratch / "filtered.csv"
            filtered_text = run_cli([str(archive), "--out", str(filtered), "--min-rate", "0.4"])
            kept = read_output(filtered)
            check_equal("min-rate kept", list(kept), ["AAA-USDT-SWAP"])
            if "BBB-USDT-SWAP" in filtered_text or "CCC-USDT-SWAP" in filtered_text:
                raise AssertionError("the filtered table lists a symbol below the floor")

            combined = scratch / "combined.csv"
            run_cli([str(day1), str(day2), "--out", str(combined)])
            both = read_output(combined)["AAA-USDT-SWAP"]
            check_equal("two-day trades", int(both["trades"]), 2 * 16_290)
            check_rate("two-day overall", both["trades_per_s"], 16_290 / 86_400)
            check_rate("two-day 04:30-12:30", both["win_0430_1230_per_s"], 2_700 / 28_800)
            check_rate("two-day 15:30-23:30", both["win_1530_2330_per_s"], 13_590 / 28_800)

            bad = scratch / "bad.csv"
            bad.write_text("instrument_name,created_time\nAAA-USDT-SWAP,1764000000000\n", encoding="utf-8")
            expect_failure([str(bad), "--out", str(scratch / "bad-out.csv")], "no side column")
            expect_failure([str(scratch / "absent.zip"), "--out", str(scratch / "absent-out.csv")],
                           "no such input")
    except (AssertionError, OSError, zipfile.BadZipFile) as error:
        print(f"market_density self-test FAIL: {error}", file=sys.stderr)
        return 1
    print("market_density self-test OK: 3 symbols, 2 windows, 48 buckets; "
          "AAA 04:30-12:30 0.09375/s (weakest n/a) and 15:30-23:30 0.471875/s (weakest 0.050); empty window n/a")
    return 0


if __name__ == "__main__":
    sys.exit(main())
