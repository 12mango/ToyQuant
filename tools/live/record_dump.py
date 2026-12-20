#!/usr/bin/env python3
"""The whole order record of one window, out of an `--ops record` job log.

`--ops record` prints the recorder's own CSV (one row per submission, cancel and report) bounded by the window's
instants. That text arrives as a *job log*, where every line carries the runner's timestamp, so it cannot be saved as a
file by hand without someone stripping the prefixes -- and a hand-stripped record is a second copy of the host's state
that no gate re-derives. This tool is that step: the header is found by the fifteen names it starts with (the recorder
gained `local_us` and `mid` on 2026-11-30), each following line has its timestamp removed, and the result is written as
the file `tools/live/record_stats.py` reads -- **with the columns the record actually carried**, because a dump that
wrote its own fifteen would drop the clock and the mid the record exists to hold.

    python3 tools/live/record_dump.py --from-log /tmp/tq/joblog.txt --save out/runtime/record-1129.csv
    python3 tools/live/record_dump.py --self-test

A log with no recorder header, or a header with nothing under it, is an **error**: an artifact present but empty reads
as a quiet window, which is the failure this path exists to rule out (2026-11-28: four CSVs with one header line each,
read as four arms that "succeeded").
"""
import argparse
import csv
import re
import sys
from pathlib import Path

HEADER = ("seq", "kind", "order_id", "symbol", "side", "price", "qty", "ts", "exec_type", "cancel_reason",
          "reject_reason", "liquidity_role", "fee", "owner", "tif")
HEADER_LINE = ",".join(HEADER)
# The runner's own prefix on every line, and the two spaces `jobs.py tail` adds; either may be absent.
PREFIX = re.compile(r"^\ufeff?\s*(?:\d{4}-\d{2}-\d{2}T[\d:.]+Z\s+)?")


def rows_from_log(text):
    """The header line and the rows of the record, out of a job log, as the file's own lines."""
    lines = text.splitlines()
    start = None
    for index, line in enumerate(lines):
        if HEADER_LINE in line:
            start = index
            break
    if start is None:
        raise SystemExit(f"record_dump: no recorder header in that log -- the ops `record` action prints a header "
                         f"starting `{HEADER_LINE}`, and a log without one is a different action's output")
    header = PREFIX.sub("", lines[start]).strip()
    # The width comes from the header rather than from this file's constant: the recorder gained two columns on
    # 2026-11-30, and a dump that assumed fifteen either dropped them or refused every row of a new record.
    width = len(header.split(","))
    rows = []
    broke_at = None
    for index, line in enumerate(lines[start + 1:], start=start + 1):
        clean = PREFIX.sub("", line).strip()
        if HEADER_LINE in clean:      # the header printed twice by a re-run is not a row
            continue
        try:
            fields = next(csv.reader([clean]))
        except (csv.Error, StopIteration):
            broke_at = index
            break
        # A row is the recorder's: as many fields as the header declares and a sequence number in the first. The first
        # line that is not one ends the record -- the log's epilogue follows it, and a partial row is the parser's
        # objection, not the file's.
        if len(fields) != width or not fields[0].isdigit():
            broke_at = index
            break
        rows.append(clean)
    if not rows:
        raise SystemExit("record_dump: the header is there and no row follows it -- an empty dump reads as a window "
                         "that never reached the venue")
    # A log is not always one clean stream: the runner's chunk boundary can glue a timestamp prefix directly onto a
    # row's first field (a BOM or a missing newline). The BOM is stripped above; anything else that breaks the stream
    # while rows still follow is a HOLE, and a record with a hole must be refused rather than saved as a shorter one
    # (measured 2026-12-20: the 12-19 record dump stopped at row 12,886 of 27,095 -- 12-19 12:24Z -- and reported
    # success, because the first non-row line ended the record and the epilogue check could not tell).
    if broke_at is not None:
        later = 0
        for line in lines[broke_at + 1:]:
            clean = PREFIX.sub("", line).strip()
            try:
                fields = next(csv.reader([clean]))
            except (csv.Error, StopIteration):
                continue
            if len(fields) == width and fields[0].isdigit():
                later += 1
        if later:
            raise SystemExit(f"record_dump: the row stream breaks at line {broke_at + 1} and {later} more row(s) "
                             f"follow -- a log chunk boundary or a hole; refusing to save {len(rows)} rows as the "
                             f"record")
    return header, rows


def save(header, rows, target):
    """Write the record as the file it was, header and rows, and answer how many rows it holds."""
    path = Path(target)
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(header + "\n" + "\n".join(rows) + "\n", encoding="utf-8")
    return path, len(rows)


def self_test():
    """A log with timestamps, a repeated header and an epilogue; and the two refusals."""
    line = "2026-11-30T05:32:58.7168347Z "
    body = [
        line + "record: /var/lib/toyquant/live_orders.csv since=2026-11-29T13:30:00Z until=2026-11-29T15:30:00Z",
        line + HEADER_LINE,
        line + "1,order,7,UP-USDT-SWAP,B,0.21741,70000000,1796000000000,,,,,0,1,Gtc",
        line + "2,report,7,UP-USDT-SWAP,B,0.21741,70000000,1796000000100,accepted,,,maker,0,1,Gtc",
        line + HEADER_LINE,
        line + "3,report,8,UP-USDT-SWAP,S,0.2177,70000000,1796000000200,trade,,,taker,0.0076,1,Ioc",
        "",
        line + "Cleaning up job",
    ]
    header, rows = rows_from_log("\n".join(body))
    assert header == HEADER_LINE, header
    # A chunk boundary can glue a BOM + runner timestamp onto a row's first field (measured 2026-12-20): stripped, the
    # row parses and the rows after it are kept.
    bom_body = [line + HEADER_LINE,
                line + "1,order,7,UP-USDT-SWAP,B,0.21741,70000000,1796000000000,,,,,0,1,Gtc",
                "\ufeff" + line + "2,order,8,UP-USDT-SWAP,S,0.2175,70000000,1796000000100,,,,,0,1,Gtc",
                line + "3,report,8,UP-USDT-SWAP,S,0.2175,70000000,1796000000200,accepted,,,maker,0,1,Gtc"]
    bom_header, bom_rows = rows_from_log("\n".join(bom_body))
    assert bom_header == HEADER_LINE and [r.split(",", 1)[0] for r in bom_rows] == ["1", "2", "3"], bom_rows
    # A hole (a non-row line with rows after it) is refused, naming the line and the rows that follow.
    hole_body = [line + HEADER_LINE,
                 line + "1,order,7,UP-USDT-SWAP,B,0.21741,70000000,1796000000000,,,,,0,1,Gtc",
                 line + "some runner notice in the middle",
                 line + "3,order,8,UP-USDT-SWAP,S,0.2175,70000000,1796000000100,,,,,0,1,Gtc"]
    try:
        rows_from_log("\n".join(hole_body))
    except SystemExit as refused:
        assert "breaks at line" in str(refused) and "1 more row" in str(refused), refused
    else:
        raise AssertionError("a log with a hole was accepted")
    assert len(rows) == 3 and rows[2].startswith("3,report,8,"), rows
    assert not any("Cleaning" in row for row in rows), rows
    # A record from the binary that carries the writer's clock and the mid: the header is preserved rather than replaced
    # by this file's fifteen, because a dump is supposed to be the file the session wrote and not a narrower copy of it.
    wide = HEADER_LINE + ",local_us,mid"
    wide_log = "\n".join([line + wide,
                          line + "1,order,1,UP-USDT-SWAP,B,0.21,10000000,1000,,,,,,,Gtc,1700000000000010,0.2105",
                          line + "2,report,1,UP-USDT-SWAP,B,0.21,10000000,1000,trade,,,maker,0.0001,,,1700000000000020,0.2105"])
    wide_header, wide_rows = rows_from_log(wide_log)
    assert wide_header == wide, wide_header
    assert len(wide_rows) == 2 and wide_rows[1].endswith(",0.2105"), wide_rows
    # A log with no header, and a header with nothing under it: both are refusals that name the reason.
    for broken, needle in (("no record here\n", "no recorder header"),
                           (HEADER_LINE + "\n" + line + "Cleaning up job\n", "no row follows it")):
        try:
            rows_from_log(broken)
        except SystemExit as refused:
            assert needle in str(refused), refused
        else:
            raise AssertionError(f"a log was accepted: {broken!r}")
    print("record_dump self-test OK")
    return 0


def main(argv):
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--from-log", metavar="PATH", help="the text of an `--ops record` job log ('-' for stdin)")
    parser.add_argument("--save", metavar="PATH", help="where the record is written")
    parser.add_argument("--self-test", action="store_true")
    args = parser.parse_args(argv)
    if args.self_test:
        return self_test()
    if not args.from_log or not args.save:
        parser.error("--from-log and --save name the log and the file (or --self-test)")
    text = sys.stdin.read() if args.from_log == "-" else Path(args.from_log).read_text(encoding="utf-8",
                                                                                        errors="replace")
    header, rows = rows_from_log(text)
    path, count = save(header, rows, args.save)
    print(f"record_dump: rows={count} -> {path}")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
