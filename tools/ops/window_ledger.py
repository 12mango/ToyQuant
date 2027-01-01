#!/usr/bin/env python3
"""The window series: what each closed window did, and how far the live sample is from being big enough to believe.

`deploy/daily_report.py` appends one row per closed window to `/opt/toyquant/data/runtime/window_ledger.csv`. Read it
with `--ops ledger`, save it, or pipe it in with `--file -`:

    python3 tools/ops/window_ledger.py --file - --table --progress 300
    python3 tools/ops/window_ledger.py --file ledger.csv --context
    python3 tools/ops/window_ledger.py --file ledger.csv --emit docs/_figures/windows.svg

**And it reads the row out of a job log, which is how the series reaches this tree without a paste.** The host is the
only machine that can see the ledger, so `--from-log` takes the text of an `--ops ledger` run and rebuilds the CSV from
it, `--save` writes that CSV where the tree can read it, and `tools/ops/dispatch_deploy.sh window` is the one command
that does the dispatch, the wait, the log and this read in order. Before it existed the numbers were copied out of a
journal by hand, one line at a time, and a window read that way is read differently by every reader.

**Why the progress line exists.** The question the live sample has to answer is whether its fills' markout matches the
replay's, and the replay's own twenty-eight days read a `markout_ticks` median of +0.416 with a worst day of -0.808 --
so one window anywhere in that range says nothing. Three hundred to five hundred fills is what would pin it, and at the
first window's rate that is a month, so the count is reported every day instead of estimated once.

An empty cell is a line the journal did not carry, never a zero: a window with `sessions=0` has no fill count, and a
progress line that added zeroes would make the sample look larger than it is.
"""
import argparse
import csv
import io
import math
import re
import statistics
import sys
import tempfile
from pathlib import Path

FILLS = ("maker_trades", "taker_trades")
# Columns that are words rather than numbers. `verdict` joined them on 2026-11-28 and this reader did not know it, so
# `float("PASS")` would have raised the first time anybody pointed `--table` at a real ledger; the list is the file's
# text columns and a new one belongs here in the same edit that writes it. `funding_source` joined the row with the
# funding columns (2026-12-19) and was missed here: the 12-19 row's `venue-bills type=8 n=5` cell raised in `--table`
# on 2026-12-20 00:29Z (fixed here).
TEXT_COLUMNS = ("window_start_utc", "window_end_utc", "read_at", "source", "funding_source", "verdict", "verdict_detail",
                # Phase 2/3 columns (2026-12-31): the hot-reload cut-over (empty or `HH:MMZ old->new; changed=...`), an
                # adopted window's `venue-adopted` marker, and the adoption moment; a flat/old row reads them empty.
                "config_cutover", "starting_position", "adopted_at_utc",
                # 2027-01-01: a multi-session/mixed-config row's excluded-old-session note (`excluded_old_sessions=1:
                # ...; old_session=...; counters=...`), a word cell written by the 2026-12-31 report; unlisted it
                # reached float() and crashed `window --seat up` on the 12-31 row at 00:15Z (measured).
                "mixed_session")
# What the ops `ledger` action prints: the CSV's header, then up to twenty rows, each behind the runner's own prefix.
HEADER = "window_start_utc,"
ROW = re.compile(r"([0-9]{4}-[0-9]{2}-[0-9]{2}T[0-9]{2}:[0-9]{2}Z,[^\n]*)$")


def parse_rows(handle):
    """CSV text as dicts, numbers parsed."""
    rows = []
    for row in csv.DictReader(handle):
        parsed = dict(row)
        for key, value in row.items():
            if key in TEXT_COLUMNS:
                continue
            parsed[key] = None if value in (None, "") else float(value)
        rows.append(parsed)
    return rows


def read_rows(source):
    """Rows as dicts, numbers parsed, from a path or from stdin."""
    handle = sys.stdin if source == "-" else open(source, encoding="utf-8")
    try:
        return parse_rows(handle)
    finally:
        if handle is not sys.stdin:
            handle.close()


def _fields(text):
    """One CSV line's fields, quotes respected: a cell holding a comma is one field, not two."""
    return next(csv.reader([text]))


def rows_from_log(text):
    """The ledger CSV out of a job log, as `--ops ledger` printed it.

    The log is not the file: every line carries the runner's timestamp and step prefix, and the action prints the header
    once and then the last twenty rows -- so a short ledger repeats rows between the `head -1` and the `tail -n 20`, and
    the same window therefore arrives twice. Rows are keyed by their window and sorted, which is the shape `--check`
    reads, and a log with no CSV in it is an error rather than an empty file: an artifact present but empty is the
    failure this function exists to refuse (the 2026-11-28 lesson -- a driver echoed `exit=0` over four CSVs holding one
    header line each).

    Fields are split with `csv.reader`, not on commas: a quoted cell carrying a comma is one field. Measured
    2026-12-09 15:04Z, the first row the deployed report wrote for the DNA 06-12 window carried
    `verdict_detail="verdict FAIL (failed: residual, equity)"`, whose comma made the naive count read 27 columns
    against the header's 26 and `dispatch_deploy.sh window` refused the whole series.
    """
    header = None
    found = {}
    for line in text.splitlines():
        start = line.find(HEADER)
        if start >= 0:
            header = line[start:].rstrip()
            continue
        match = ROW.search(line)
        if header is None or match is None:
            continue
        row = match.group(1).rstrip()
        found[_fields(row)[0]] = row
    if header is None or not found:
        raise SystemExit("window_ledger: no ledger CSV in that log -- the ops `ledger` action prints a header starting "
                         f"`{HEADER}` and up to twenty rows; a log without them is a different action's output")
    width = len(_fields(header))
    for row in found.values():
        fields = _fields(row)
        if len(fields) != width:
            raise SystemExit(f"window_ledger: {fields[0]} has {len(fields)} columns against the header's {width} -- "
                             f"a cell holding a comma, or a header and a row from two versions")
    return header, [found[key] for key in sorted(found)]


def fills_of(row):
    """Maker plus taker trades, or None when the row's session reported neither."""
    values = [row.get(name) for name in FILLS]
    if all(value is None for value in values):
        return None
    return sum(value or 0.0 for value in values)


def cell(value, fmt):
    return "" if value is None else format(value, fmt)


def table(rows):
    print(f"{'window start':>18} {'fills':>6} {'fees':>10} {'net usd':>9} {'gross':>8} {'residual':>10} "
          f"{'equity':>8} {'markout t':>9}")
    for row in rows:
        print(f"{row['window_start_utc']:>18} {cell(fills_of(row), '.0f'):>6} "
              f"{cell(row.get('fees_paid'), '.5f'):>10} {cell(row.get('net_pnl_usd'), '+.4f'):>9} "
              f"{cell(row.get('gross_pnl_usd'), '+.4f'):>8} {cell(row.get('residual_units'), '.0f'):>10} "
              f"{cell(row.get('equity_usd'), '.2f'):>8} {cell(row.get('markout_ticks'), '+.3f'):>9}")


def context_table(rows):
    """The instrument's own series beside the window: what the market was doing in the 24 hours before each open.

    A second table rather than three more columns on the first, because it answers a different question: the first is
    what the strategy did, this one is what it was trading into. `daily_report.py` writes the three from
    `tools/live/venue_context.py`; a row from before the columns existed prints `-`, and `-` is not a zero.
    """
    def cell(value, fmt):
        return "-" if value is None else format(value, fmt)

    print(f"{'window start':>18} {'turnover usd':>12} {'oi chg %':>9} {'funding':>11}")
    for row in rows:
        print(f"{row['window_start_utc']:>18} {cell(row.get('turnover_24h_usd'), '.0f'):>12} "
              f"{cell(row.get('oi_change_24h_pct'), '+.2f'):>9} {cell(row.get('funding_rate'), '.8f'):>11}")


def progress(rows, target):
    """Cumulative fills, the rate they arrive at, and the windows left to the target."""
    counted = [value for value in (fills_of(row) for row in rows) if value is not None]
    if not counted:
        print("progress: no closed window has reported a fill count yet")
        return 1
    total = sum(counted)
    median = statistics.median(counted)
    remaining = max(0.0, target - total)
    windows = math.ceil(remaining / median) if median > 0 else None
    print(f"windows={len(counted)} fills={total:.0f} target={target} median_per_window={median:.0f} "
          f"remaining={remaining:.0f}"
          + (f" windows_to_target={windows} (about {windows / 7:.1f} weeks at one a day)" if windows is not None
             else " windows_to_target=never, the windows are not trading"))
    return 0


def check(rows):
    """A series that cannot lie about itself: monotone windows, one row each, a count where a session ran."""
    problems = []
    seen = set()
    previous = None
    for row in rows:
        start = row["window_start_utc"]
        if start in seen:
            problems.append(f"{start}: two rows for one window")
        seen.add(start)
        if previous is not None and start <= previous:
            problems.append(f"{start}: windows are not in ascending order after {previous}")
        previous = start
        if (row.get("sessions") or 0) > 0 and fills_of(row) is None:
            problems.append(f"{start}: the session reported but no fill count is on the row")
    return problems


def emit(rows, path):
    """A two-line SVG: cumulative fills and cumulative net dollars, one point a window."""
    counted = [value for value in (fills_of(row) for row in rows) if value is not None]
    if not counted:
        return 1
    width, height, pad = 720, 240, 30
    running, total = [], 0.0
    for value in counted:
        total += value
        running.append(total)
    peak = max(running) or 1.0
    net, accumulated = [], 0.0
    for row in rows:
        accumulated += row.get("net_pnl_usd") or 0.0
        net.append(accumulated)
    span = max(abs(min(net)), abs(max(net)), 1e-9)
    step = (width - 2 * pad) / max(1, len(running) - 1)

    def line(values, scale):
        return " ".join(f"{pad + index * step:.1f},{height - pad - scale * (value / (peak if scale == 170 else span)):.1f}"
                        for index, value in enumerate(values))

    Path(path).parent.mkdir(parents=True, exist_ok=True)
    Path(path).write_text(
        f'<svg xmlns="http://www.w3.org/2000/svg" width="{width}" height="{height}" '
        f'viewBox="0 0 {width} {height}"><rect width="{width}" height="{height}" fill="white"/>'
        f'<polyline fill="none" stroke="#1f77b4" stroke-width="2" points="{line(running, 170)}"/>'
        f'<polyline fill="none" stroke="#d62728" stroke-width="1.5" stroke-dasharray="4 3" '
        f'points="{line(net, 60)}"/>'
        f'<text x="{pad}" y="18" font-family="sans-serif" font-size="12">cumulative fills (blue, peak {peak:.0f}) '
        f'and cumulative net usd (red, span {span:.3f}) over {len(counted)} window(s)</text></svg>\n',
        encoding="utf-8")
    return 0


def self_test():
    """Two windows with counts, one without, the duplicate `check` has to refuse, and a log rebuilt into the CSV."""
    text = ("window_start_utc,window_end_utc,sessions,maker_trades,taker_trades,fees_paid,net_pnl_usd,"
            "gross_pnl_usd,residual_units,equity_usd,markout_ticks,read_at,source\n"
            "2026-11-27T13:30Z,15:30Z,1,11,1,0.0050681,-0.154068,-0.149,0,99.29,-0.590909,2026-11-27T16:48Z,journalctl\n"
            "2026-11-28T13:30Z,15:30Z,1,26,1,0.004,-0.02,-0.015,0,99.27,0.35,2026-11-28T16:48Z,journalctl\n"
            "2026-11-29T13:30Z,15:30Z,0,,,,,,,99.27,,2026-11-29T16:48Z,journalctl\n")
    with tempfile.TemporaryDirectory() as scratch:
        path = Path(scratch) / "ledger.csv"
        path.write_text(text, encoding="utf-8")
        rows = read_rows(str(path))
    assert [fills_of(row) for row in rows] == [12.0, 27.0, None], [fills_of(row) for row in rows]
    assert check(rows) == [], check(rows)
    assert sum(value for value in (fills_of(row) for row in rows) if value is not None) == 39
    # The three context columns are numbers like the rest, and an empty one is None rather than zero: a window from
    # before the columns existed reads as blank, not as a dead market.
    with_context = parse_rows(io.StringIO(
        "window_start_utc,turnover_24h_usd,oi_change_24h_pct,funding_rate\n"
        "2026-11-28T13:30Z,2719187,+19.45,0.00005\n"
        "2026-11-29T13:30Z,,,\n"))
    assert with_context[0]["oi_change_24h_pct"] == 19.45 and with_context[0]["funding_rate"] == 0.00005
    assert with_context[1]["turnover_24h_usd"] is None
    context_table(with_context)
    # The funding columns (live-fix, 2026-12-19): `funding_source` is a word cell and the numeric ones still parse.
    with_funding = parse_rows(io.StringIO(
        "window_start_utc,net_pnl_usd,funding_usd,funding_count,net_pnl_all_in_usd,funding_source,verdict\n"
        "2026-12-19T00:01Z,1.928,-0.000952,5,1.927048,venue-bills type=8 n=5,PASS\n"))
    assert with_funding[0]["funding_source"] == "venue-bills type=8 n=5", with_funding[0]
    assert with_funding[0]["funding_usd"] == -0.000952 and with_funding[0]["verdict"] == "PASS"
    assert any("two rows for one window" in problem for problem in check(rows + [dict(rows[0])]))
    assert any("no fill count" in problem for problem in check([dict(rows[2], sessions=1.0)]))
    assert progress(rows, 300) == 0
    with tempfile.TemporaryDirectory() as scratch:
        svg = Path(scratch) / "chart.svg"
        assert emit(rows, svg) == 0 and "<svg" in svg.read_text(encoding="utf-8")
    # The log is the shape the host actually prints: a runner prefix on every line, the header once, then the rows the
    # action echoed -- and the same window twice, because `head -1` and `tail -n 20` overlap on a short ledger. The
    # rebuilt rows are one per window, in window order, with the verdict column read as a word rather than a number.
    header = ("window_start_utc,window_end_utc,sessions,maker_trades,verdict,submitted_orders,rate_limited_orders\n")
    log = ("2026-11-28T16:48:01.0000000Z ##[group]Run sudo head -1\n"
           "2026-11-28T16:48:01.0000000Z " + header.rstrip("\n") + "\n"
           "2026-11-28T16:48:01.0000000Z 2026-11-28T13:30Z,15:30Z,1,34,PASS,343,11086\n"
           "2026-11-28T16:48:02.0000000Z ##[endgroup]\n"
           "2026-11-28T16:48:02.0000000Z 2026-11-27T13:30Z,15:30Z,1,12,FAIL,343,11086\n"
           "2026-11-28T16:48:02.0000000Z 2026-11-28T13:30Z,15:30Z,1,34,PASS,343,11086\n"
           "2026-11-28T16:48:02.0000000Z ledger: 3 line(s) with the header\n")
    rebuilt_header, rebuilt = rows_from_log(log)
    assert rebuilt_header.startswith("window_start_utc,"), rebuilt_header
    assert [row.split(",", 1)[0] for row in rebuilt] == ["2026-11-27T13:30Z", "2026-11-28T13:30Z"], rebuilt
    rebuilt_rows = parse_rows(io.StringIO(rebuilt_header + "\n" + "".join(row + "\n" for row in rebuilt)))
    assert rebuilt_rows[1]["verdict"] == "PASS" and rebuilt_rows[1]["submitted_orders"] == 343.0, rebuilt_rows[1]
    assert [fills_of(row) for row in rebuilt_rows] == [12.0, 34.0], rebuilt_rows
    # A quoted cell holding a comma is one field, not two: measured 2026-12-09 15:04Z, the DNA 06-12 row's
    # `verdict_detail="verdict FAIL (failed: residual, equity)"` made the naive comma count read 27 columns against a
    # header of 26, and the `window` verb refused the whole series on its first row from the deployed report.
    quoted_header = "window_start_utc,window_end_utc,sessions,verdict,verdict_detail\n"
    quoted_log = ("2026-12-09T15:04:00.0000000Z " + quoted_header.rstrip("\n") + "\n"
                  "2026-12-09T15:04:00.0000000Z 2026-12-09T06:00Z,12:00Z,3,FAIL,"
                  "\"verdict FAIL (failed: residual, equity)\"\n")
    quoted_header_out, quoted_rows = rows_from_log(quoted_log)
    quoted_fields = _fields(quoted_rows[0])
    assert len(quoted_fields) == len(_fields(quoted_header_out)) == 5, quoted_fields
    assert quoted_fields[4] == "verdict FAIL (failed: residual, equity)", quoted_fields
    quoted_parsed = parse_rows(io.StringIO(quoted_header_out + "\n" + quoted_rows[0] + "\n"))
    assert quoted_parsed[0]["verdict_detail"] == "verdict FAIL (failed: residual, equity)", quoted_parsed
    # A log without the CSV is refused, not written empty: the failure mode of a pull that silently succeeds.
    try:
        rows_from_log("2026-11-28T16:48:01.0000000Z hello\n")
    except SystemExit as refused:
        assert "no ledger CSV" in str(refused), refused
    else:
        raise AssertionError("a log with no CSV was accepted")
    # Phase 2/3 columns (2026-12-31): the cut-over is a word cell (not a float), the adoption markers parse, and an old
    # row without the columns still reads (empty, not a missing-column error).
    new_cols = parse_rows(io.StringIO(
        "window_start_utc,config_reloads,config_cutover,starting_position,adopted_position_units,opening_equity_usd,"
        "adoption_mark,adopted_at_utc\n"
        "2026-12-31T00:00Z,1,00:00Z aaaaaaaaaaaa->bbbbbbbbbbbb; changed=target_notional_usd:10.75->13,venue-adopted,"
        "-6960000000,1964.07,0.0128,2026-12-31T00:00:05Z\n"
        "2026-12-30T00:00Z,,,,,,,\n"))
    assert new_cols[0]["config_reloads"] == 1.0 and new_cols[0]["config_cutover"].startswith("00:00Z aaaaaaaaaaaa->"), new_cols
    assert new_cols[0]["starting_position"] == "venue-adopted" and new_cols[0]["adopted_at_utc"] == "2026-12-31T00:00:05Z", new_cols
    assert new_cols[0]["adopted_position_units"] == -6960000000.0 and new_cols[1]["starting_position"] == "", new_cols
    # A multi-session/mixed-config row's `mixed_session` note is a word cell beside the numbers (2027-01-01 12-31 row).
    mixed_cols = parse_rows(io.StringIO(
        "window_start_utc,sessions,net_pnl_usd,mixed_session,config_reloads,starting_position\n"
        "2026-12-31T00:01Z,2,4.398259,\"excluded_old_sessions=1: 2026-12-31T05:55Z(start 2026-12-29T20:37Z, 480.0 maker fills)\",1,venue-adopted\n"))
    assert mixed_cols[0]["sessions"] == 2.0 and mixed_cols[0]["net_pnl_usd"] == 4.398259, mixed_cols
    assert mixed_cols[0]["mixed_session"].startswith("excluded_old_sessions=1:") and mixed_cols[0]["config_reloads"] == 1.0, mixed_cols
    print("window_ledger self-test OK")
    return 0


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--file", default="-", help="the ledger CSV, or - for stdin")
    parser.add_argument("--from-log", metavar="PATH",
                        help="read the CSV out of an `--ops ledger` job log (or - for stdin) instead of --file")
    parser.add_argument("--save", type=Path, metavar="CSV", help="write the rows a --from-log read rebuilt")
    parser.add_argument("--table", action="store_true", help="one line a window")
    parser.add_argument("--context", action="store_true",
                        help="the three public columns beside the window (turnover, open interest, funding)")
    parser.add_argument("--progress", type=int, metavar="N", help="cumulative fills against a target of N")
    parser.add_argument("--check", action="store_true",
                        help="monotone windows, one row each, a count where a session ran")
    parser.add_argument("--emit", type=Path, metavar="SVG", help="a two-line chart of the series")
    parser.add_argument("--self-test", action="store_true")
    args = parser.parse_args()
    if args.self_test:
        return self_test()
    if args.from_log:
        handle = sys.stdin if args.from_log == "-" else open(args.from_log, encoding="utf-8", errors="replace")
        try:
            text = handle.read()
        finally:
            if handle is not sys.stdin:
                handle.close()
        header, rebuilt = rows_from_log(text)
        csv_text = header + "\n" + "".join(row + "\n" for row in rebuilt)
        if args.save:
            args.save.parent.mkdir(parents=True, exist_ok=True)
            args.save.write_text(csv_text, encoding="utf-8")
            print(f"window_ledger: {len(rebuilt)} row(s) -> {args.save}")
        rows = parse_rows(io.StringIO(csv_text))
    else:
        rows = read_rows(args.file)
    status = 0
    if args.table:
        table(rows)
    if args.context:
        context_table(rows)
    if args.progress:
        status = progress(rows, args.progress) or status
    if args.emit:
        status = emit(rows, args.emit) or status
    if args.check:
        problems = check(rows)
        for problem in problems:
            print(f"window_ledger: {problem}", file=sys.stderr)
        print(f"window_ledger: {len(rows)} row(s), {len(problems)} problem(s)")
        status = 1 if problems else status
    return status


if __name__ == "__main__":
    sys.exit(main())
