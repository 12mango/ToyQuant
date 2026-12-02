#!/usr/bin/env python3
"""One verdict per seat-day: `PASS | SKIP | DIRTY | UNKNOWN`, one line, the reason beside it.

The N-seat plan's second item. A routine check used to be three `--ops` calls -- `seats` (the ceiling and the
`[RECON]`), `orders` (the record), `tail-logs` (the journal) -- and a verdict read by eye. This reads the same three
saved artifacts and prints one line a seat-day:

    up  2026-12-01 PASS  15/15 clauses reconciled
    nes 2026-12-01 SKIP reason=instrument=NES-USDT-SWAP turnover_24h_usd=38000 floor_usd=50000 verdict=skip
    up  2026-12-02 DIRTY reason=residual

`PASS` is `closeout_check`'s `pass` (every clause reconciled, no carried residual), `DIRTY` its `fail`, `UNKNOWN` its
`unknown`. `SKIP` is a window that never opened -- the journal names the gate that refused it (`verdict=skip`, the
calendar's skip, the dirty lock), and a journal with no session lines at all is a skip with that for its reason. The
reconciliation is `closeout_check`'s, imported, so "reconciled" has one definition, not two.

    python3 tools/ops/seat_day.py --seat up --day 2026-12-01 \
        --ledger out/runtime/window_ledger-1.csv --record out/runtime/record-1-20261201.csv \
        --journal out/runtime/up-1201-journal.log --write out/runtime/seat_day.txt
    python3 tools/ops/seat_day.py --self-test

`--write` appends the line to a seat-day ledger (one line per seat-day), which is the durable record the mail and the
EOD sync read rather than a transcript.
"""
import argparse
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools" / "ops"))
import closeout_check as cc  # noqa: E402


def skip_reason(journal):
    """The line that says the window never opened, or `None` when the session ran.

    A window that ran leaves `[RECON] at=start`, a `[HEARTBEAT]` or a `[SHUTDOWN]` line; without any of them the
    session never started, and the reason is the gate line the journal kept (the L4 `verdict=skip` row, the calendar's
    skip, the dirty lock) -- or the absence itself.
    """
    if not journal:
        return None
    try:
        text = Path(journal).read_text(encoding="utf-8", errors="replace")
    except OSError:
        return None
    for ran in ("[RECON] at=start", "[HEARTBEAT]", "[SHUTDOWN]"):
        if ran in text:
            return None
    for line in text.splitlines():
        if "verdict=skip" in line or "calendar" in line.lower() or "lock" in line.lower():
            return line.strip()
    return "the window did not open (no session lines)"


def one_line(seat, day, ledger, record, journal, start, end):
    """One `PASS|SKIP|DIRTY|UNKNOWN` line for a seat-day, with the reason."""
    reason = skip_reason(journal)
    if reason:
        return f"{seat} {day} SKIP reason={reason}"
    row, _matched = cc.ledger_row(ledger, day)
    facts = cc.record_facts(record)
    recon = cc.recon_of(journal)
    clauses_ = cc.clauses(row, facts, recon, start, end, day)
    state, _code = cc.verdict(clauses_)
    names = [name for name, s, _ in clauses_ if s == state]
    if state == "pass":
        return f"{seat} {day} PASS {len(clauses_)}/{len(clauses_)} clauses reconciled"
    if state == "fail":
        return f"{seat} {day} DIRTY reason={', '.join(names)}"
    return f"{seat} {day} UNKNOWN reason={', '.join(names) or 'no number to compare'}"


def self_test():
    """A clean window passes; a carried residual is dirty; a skip line and an empty journal are skips; a hole is unknown."""
    import tempfile

    header = ("seq,kind,order_id,symbol,side,price,qty,ts,exec_type,cancel_reason,reject_reason,liquidity_role,"
              "fee,owner,tif,local_us,mid")
    ledger_header = ("window_start_utc,window_end_utc,sessions,maker_trades,taker_trades,fees_paid,"
                     "net_pnl_usd,gross_pnl_usd,residual_units,submitted_orders,cancel_requests,"
                     "post_only_cancels,rate_limited_orders,equity_usd")
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        record = root / "record.csv"
        record.write_text(
            header + "\n"
            "0,order,1,UP-USDT-SWAP,B,0.21,100,100,,,,,,mm,gtc,1000,0.21\n"
            "1,report,1,UP-USDT-SWAP,B,0.21,100,110,resting,none,none,unknown,0,mm,,1010,0.21\n"
            "2,report,1,UP-USDT-SWAP,B,0.21,100,120,trade,none,none,maker,0.01,mm,,1020,0.21\n"
            "3,order,2,UP-USDT-SWAP,S,0.22,100,130,,,,,,mm,gtc,1030,0.21\n"
            "4,cancel,2,UP-USDT-SWAP,S,0.22,100,140,,,,,,mm,gtc,1040,0.21\n"
            "5,report,2,UP-USDT-SWAP,S,0.22,100,150,canceled,post_only,none,unknown,0,mm,,1050,0.21\n"
            "6,order,3,UP-USDT-SWAP,S,0.22,100,160,,,,,,mm,gtc,1060,0.21\n"
            "7,report,3,UP-USDT-SWAP,S,0.22,100,170,canceled,post_only,none,unknown,0,mm,,1070,0.21\n"
            "8,report,3,UP-USDT-SWAP,S,0.22,100,180,trade,none,none,taker,0.02,mm,,1080,0.21\n",
            encoding="utf-8")
        ledger = root / "ledger.csv"

        def row(residual="0", fees="0.03"):
            return f"2026-12-01T12:30Z,15:30Z,1,1,1,{fees},-0.05,-0.02,{residual},3,1,2,0,100"

        def write_ledger(text):
            ledger.write_text(ledger_header + "\n" + text + "\n", encoding="utf-8")

        journal = root / "journal.log"
        journal.write_text(
            "[RECON] at=start equity=100 status=ok\n"
            "[RECON] at=end venue_equity_usd=100 ledger_equity_usd=100 equity_break_usd=0 tolerance_usd=0.05 status=ok\n"
            "[RECON] at=end position venue_units=0 ledger_units=0 position_break=0 tolerance_units=0 status=ok\n",
            encoding="utf-8")
        write_ledger(row())
        assert one_line("up", "2026-12-01", ledger, record, journal, "12:30", "15:30").startswith(
            "up 2026-12-01 PASS"), one_line("up", "2026-12-01", ledger, record, journal, "12:30", "15:30")
        # A carried residual is DIRTY, and the reason names it.
        write_ledger(row(residual="3"))
        dirty = one_line("up", "2026-12-01", ledger, record, journal, "12:30", "15:30")
        assert dirty.startswith("up 2026-12-01 DIRTY") and "residual" in dirty, dirty
        # A journal that names a skip is SKIP.
        write_ledger(row())
        skip_journal = root / "skip.log"
        skip_journal.write_text("instrument=UP-USDT-SWAP turnover_24h_usd=38000 floor_usd=50000 verdict=skip\n",
                                encoding="utf-8")
        skip = one_line("up", "2026-12-01", ledger, record, skip_journal, "12:30", "15:30")
        assert skip.startswith("up 2026-12-01 SKIP") and "verdict=skip" in skip, skip
        # A journal with no session lines is a skip -- the window never opened -- with the absence for its reason.
        no_session = root / "no-session.log"
        no_session.write_text("", encoding="utf-8")
        assert one_line("up", "2026-12-01", ledger, record, no_session, "12:30", "15:30").startswith(
            "up 2026-12-01 SKIP")
        # A hole in the ledger is UNKNOWN, not a pass.
        write_ledger(row(fees=""))
        assert one_line("up", "2026-12-01", ledger, record, journal, "12:30", "15:30").startswith(
            "up 2026-12-01 UNKNOWN")
        # The --write appends the verdict to a durable seat-day ledger (the helper the CLI calls), one line per seat-day.
        seat_ledger = root / "seat_day_ledger.txt"
        append(seat_ledger, "up 2026-12-01 PASS 15/15 clauses reconciled")
        append(seat_ledger, "nes 2026-12-01 SKIP reason=verdict=skip")
        assert seat_ledger.read_text() == ("up 2026-12-01 PASS 15/15 clauses reconciled\n"
                                           "nes 2026-12-01 SKIP reason=verdict=skip\n"), seat_ledger.read_text()
    print("seat_day self-test OK (pass, dirty residual, a named skip, an empty-journal skip, an unknown hole, and "
          "the append to the seat-day ledger)")
    return 0


def append(path, line):
    """Append the verdict line to the seat-day ledger, so the mail and the EOD sync read a durable record."""
    with open(path, "a", encoding="utf-8") as handle:
        handle.write(line + "\n")


def main(argv):
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--seat", default="1", help="the seat name the line is prefixed with")
    parser.add_argument("--day", default="", help="the window's start date, YYYY-MM-DD (UTC)")
    parser.add_argument("--ledger", default="", help="the window series CSV (window_ledger*.csv)")
    parser.add_argument("--record", default="", help="the window's order record (record*.csv)")
    parser.add_argument("--journal", default="", help="a journal extract, for the skip line and the [RECON] at=end")
    parser.add_argument("--start", default="12:30", help="the window's UTC start, HH:MM")
    parser.add_argument("--end", default="15:30", help="the window's UTC end, HH:MM")
    parser.add_argument("--write", default="", help="append the verdict line to this seat-day ledger")
    parser.add_argument("--self-test", action="store_true")
    args = parser.parse_args(argv)
    if args.self_test:
        return self_test()
    if not args.day or not args.ledger or not args.record:
        parser.error("--day, --ledger and --record are required (or --self-test)")
    line = one_line(args.seat, args.day, args.ledger, args.record, args.journal, args.start, args.end)
    print(line)
    if args.write:
        append(args.write, line)
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
