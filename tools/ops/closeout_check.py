#!/usr/bin/env python3
"""The close-out review of a live window, as a check rather than a read.

A window closes into two files written by two processes: the ledger row, filled from the engine's own summary
lines (`[PORTFOLIO]`, `[PNL]`, `[EXECUTION]`), and the order record, written by the order leg. The A1 bar was
that the two reconcile -- fees equal on both sides, the fills add up (maker + taker), the cancels add up
(venue declines + own post-only), and `net = gross - fees`. This checks each clause and names the one that
broke, so a window is quoted only after its decomposition does.

    python3 tools/ops/closeout_check.py --ledger out/runtime/window_ledger-1.csv \
        --record out/runtime/record-1-20261201.csv --date 2026-12-01 --start 12:30 --end 15:30 \
        --journal out/runtime/up-1201-journal.log
    python3 tools/ops/closeout_check.py --self-test

Three verdicts, and the unknown one is not a pass: `pass` (0) when every clause reconciled, `fail` (1) when
one did not, `unknown` (2) when a clause had no number to compare. An empty ledger cell is "not measured",
never a zero, and a check that could not be made must not read like one that passed.
"""
import argparse
import csv
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools" / "live"))
import record_stats  # noqa: E402  (the record's own reader and classifier, one implementation)

PASS, FAIL, UNKNOWN = 0, 1, 2
# The ledger row prints six decimals, so a decomposition can be half a unit of the last place off on each of
# the numbers it subtracts, and the record's fee column carries the venue's own precision.
# The ledger writes five decimals; a difference of two rounded numbers can therefore be 5e-6 before any real break.
ROW_TOLERANCE = 1e-5
FEE_TOLERANCE = 1e-5


def number(text):
    """A ledger cell as a float, or None when the writer left it empty. An empty cell is not zero."""
    if text is None:
        return None
    text = str(text).strip()
    if text == "":
        return None
    try:
        return float(text)
    except ValueError:
        raise SystemExit(f"closeout_check: '{text}' is not a number")


def ledger_row(path, date):
    """The row for one window, by its start's date; the last one when the same window was written twice."""
    with open(path, newline="", encoding="utf-8", errors="replace") as handle:
        rows = list(csv.DictReader(handle))
    if not rows:
        raise SystemExit(f"closeout_check: {path} has a header and no rows -- no window was reported")
    if date:
        rows = [row for row in rows if (row.get("window_start_utc") or "").startswith(date)]
    if not rows:
        raise SystemExit(f"closeout_check: {path} has no row starting on {date or 'any date'}")
    return rows[-1], len(rows)


def record_facts(path):
    """What the record says, through the reader the tree already has: counts, the fill split and the fee sum."""
    rows = record_stats.load(path)
    stats = record_stats.stats(rows)
    fills = [row for row in rows if row["kind"] == "report" and row["exec_type"] == "trade"]
    maker = sum(1 for row in fills if row["liquidity_role"] == "maker")
    taker = sum(1 for row in fills if row["liquidity_role"] == "taker")
    fees = stats["session_fills"]["fee"]
    return {"submits": stats["submits"], "cancels": stats["cancels_requested"],
            "post_only": stats["venue_declines"] + stats["own_post_only"],
            "venue_declines": stats["venue_declines"], "own_post_only": stats["own_post_only"],
            "fills": len(fills), "maker": maker, "taker": taker, "fees": fees}


def recon_of(path):
    """The last two `[RECON] at=end` lines of a journal, split into their `key=value` fields."""
    if not path:
        return None
    try:
        text = Path(path).read_text(encoding="utf-8", errors="replace")
    except OSError as error:
        raise SystemExit(f"closeout_check: the journal {path} could not be read: {error}")
    lines = [line for line in text.splitlines() if "[RECON] at=end" in line]
    found = {}
    for line in lines:
        fields = dict(token.split("=", 1) for token in line.split() if "=" in token)
        if "position" in line:
            found["position"] = fields
        else:
            found["equity"] = fields
    return found or None


def compare(name, stated, measured, tolerance=0.0):
    """One clause: `pass`, `fail` or `unknown`, with both sides printed so a red line is actionable."""
    if stated is None or measured is None:
        return name, "unknown", (f"stated={'n/a' if stated is None else stated} "
                                 f"measured={'n/a' if measured is None else measured}")
    if abs(stated - measured) > tolerance:
        return name, "fail", f"stated={stated:g} measured={measured:g}"
    return name, "pass", f"stated={stated:g} measured={measured:g}"


def clauses(row, facts, recon, start, end, date):
    """The review: every clause the A1 bar names, plus the window's own label and the end-of-window recon."""
    out = []
    if start:
        expected = f"{date}T{start}Z" if date else start
        out.append(("label_start", "pass" if (row.get("window_start_utc") or "") == expected else "fail",
                    f"stated={row.get('window_start_utc') or 'n/a'} expected={expected}"))
    if end:
        stated_end = (row.get("window_end_utc") or "")
        expected_end = f"{end}Z"
        ok = stated_end == expected_end or stated_end.endswith(f"T{end}Z") or stated_end == end
        out.append(("label_end", "pass" if ok else "fail", f"stated={stated_end or 'n/a'} expected={expected_end}"))
    stated_sessions = number(row.get("sessions"))
    if stated_sessions is None:
        out.append(("sessions", "unknown", "the row names no session count"))
    elif stated_sessions > 1:
        # The recorder truncates its file at a restart, so a multi-session window's record is a suffix: the per-session
        # clauses below reconcile the recorded session, and the restart itself is the finding this clause reports.
        out.append(("sessions", "fail", f"stated={stated_sessions:g}: the window restarted {stated_sessions - 1:g} "
                                        f"time(s), and the record covers the last session only"))
    else:
        out.append(("sessions", "pass", "stated=1: one session"))
    out.append(compare("submitted_orders", number(row.get("submitted_orders")), facts["submits"]))
    out.append(compare("cancel_requests", number(row.get("cancel_requests")), facts["cancels"]))
    out.append(compare("post_only_cancels", number(row.get("post_only_cancels")), facts["post_only"]))
    out.append(compare("maker_trades", number(row.get("maker_trades")), facts["maker"]))
    out.append(compare("taker_trades", number(row.get("taker_trades")), facts["taker"]))
    stated_fills = None
    if number(row.get("maker_trades")) is not None and number(row.get("taker_trades")) is not None:
        stated_fills = number(row.get("maker_trades")) + number(row.get("taker_trades"))
    out.append(compare("fills", stated_fills, facts["fills"]))
    out.append(compare("fees_paid", number(row.get("fees_paid")), facts["fees"], FEE_TOLERANCE))
    # The dirty-lock trigger: a window that ends with a position carried is the one the next window must not open
    # itself. Both statements are read -- the report's row and the venue's own units -- and both have to be zero.
    stated_residual = number(row.get("residual_units"))
    recon_units = None
    if recon is not None:
        recon_units = number((recon.get("position") or {}).get("venue_units"))
    if stated_residual is None and recon_units is None:
        out.append(("residual", "unknown", "no residual_units in the row and no position in the recon"))
    else:
        carried = [v for v in (stated_residual, recon_units) if v is not None]
        out.append(("residual", "pass" if all(abs(v) < 1e-9 for v in carried) else "fail",
                    f"row_residual={'-' if stated_residual is None else f'{stated_residual:g}'} "
                    f"venue_units={'-' if recon_units is None else f'{recon_units:g}'}"))
    net, gross, fees = (number(row.get("net_pnl_usd")), number(row.get("gross_pnl_usd")),
                        number(row.get("fees_paid")))
    if None in (net, gross, fees):
        out.append(("net_vs_gross_fees", "unknown", "one of net_pnl_usd, gross_pnl_usd, fees_paid is empty"))
    else:
        out.append(compare("net_vs_gross_fees", net, gross - fees, ROW_TOLERANCE))
    if recon is None:
        out.append(("recon_at_end", "unknown", "no journal was given, so the venue comparison was not read"))
    else:
        for side, key in (("equity", "equity"), ("position", "position")):
            fields = recon.get(key) or {}
            status_ = fields.get("status", "missing")
            if key == "position":
                out.append((f"recon_{side}_status", "pass" if status_ == "ok" else
                            ("unknown" if status_ == "unknown" else "fail"),
                            f"status={status_} {fields.get('venue_units', '')}".strip()))
            else:
                out.append((f"recon_{side}_status", "pass" if status_ == "ok" else
                            ("unknown" if status_ == "unknown" else "fail"),
                            f"status={status_} break={fields.get('equity_break_usd', 'n/a')}".strip()))
    return out


def verdict(clauses_):
    if any(state == "fail" for _, state, _ in clauses_):
        return "fail", FAIL
    if any(state == "unknown" for _, state, _ in clauses_):
        return "unknown", UNKNOWN
    return "pass", PASS


def review(ledger, record, date, start, end, journal):
    row, matched = ledger_row(ledger, date)
    facts = record_facts(record)
    recon = recon_of(journal)
    clauses_ = clauses(row, facts, recon, start, end, date)
    for name, state, detail in clauses_:
        print(f"[CLOSEOUT] {name} {detail} verdict={state}", flush=True)
    print(f"[CLOSEOUT] record={record} window={row.get('window_start_utc')} "
          f"rows_matched={matched} venue_declines={facts['venue_declines']} "
          f"own_post_only={facts['own_post_only']}", flush=True)
    state, code = verdict(clauses_)
    passed = sum(1 for _, s, _ in clauses_ if s == "pass")
    print(f"[CLOSEOUT] verdict={state} clauses={passed}/{len(clauses_)}", flush=True)
    # The one line the close-out wrapper turns into a host lock: a residual that is not zero, or a missing end-of-window
    # recon, is what stops the seat's next window from starting itself. The other failing clauses are reportable but
    # are not a dirty venue.
    lock_bad = [f"{name}={s}" for name, s, _ in clauses_
                if name in ("residual", "recon_at_end") and s != "pass"]
    if lock_bad:
        print(f"[CLOSEOUT] LOCK {', '.join(lock_bad)}", flush=True)
    return code


def self_test():
    """The consistent window passes; each broken clause is caught by name; an empty cell is unknown, not a pass."""
    import tempfile

    header = ("seq,kind,order_id,symbol,side,price,qty,ts,exec_type,cancel_reason,reject_reason,liquidity_role,"
              "fee,owner,tif,local_us,mid")
    with tempfile.TemporaryDirectory() as tmp:
        record = Path(tmp) / "record.csv"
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
        ledger = Path(tmp) / "ledger.csv"
        ledger_header = ("window_start_utc,window_end_utc,sessions,maker_trades,taker_trades,fees_paid,"
                         "net_pnl_usd,gross_pnl_usd,residual_units,submitted_orders,cancel_requests,"
                         "post_only_cancels,rate_limited_orders,equity_usd\n")

        def row(**over):
            base = {"window_start_utc": "2026-12-01T12:30Z", "window_end_utc": "15:30Z", "sessions": "1",
                    "maker_trades": "1", "taker_trades": "1", "fees_paid": "0.03", "net_pnl_usd": "-0.05",
                    "gross_pnl_usd": "-0.02", "residual_units": "0", "submitted_orders": "3",
                    "cancel_requests": "1", "post_only_cancels": "2", "rate_limited_orders": "0",
                    "equity_usd": "100"}
            base.update(over)
            return ",".join(base[name] for name in ("window_start_utc", "window_end_utc", "sessions",
                                                    "maker_trades", "taker_trades", "fees_paid",
                                                    "net_pnl_usd", "gross_pnl_usd", "residual_units",
                                                    "submitted_orders", "cancel_requests",
                                                    "post_only_cancels", "rate_limited_orders", "equity_usd"))

        journal = Path(tmp) / "journal.log"
        journal.write_text(
            "[RECON] at=end venue_equity_usd=100 ledger_equity_usd=100 equity_break_usd=0 "
            "tolerance_usd=0.05 status=ok\n"
            "[RECON] at=end position venue_units=0 ledger_units=0 position_break=0 "
            "tolerance_units=0 status=ok\n", encoding="utf-8")

        def run(over=None):
            ledger.write_text(ledger_header + row(**(over or {})) + "\n", encoding="utf-8")
            return clauses(ledger_row(ledger, "2026-12-01")[0], record_facts(record), recon_of(journal),
                           "12:30", "15:30", "2026-12-01")

        good = run()
        assert verdict(good)[1] == PASS, good
        # Each break is caught by its own clause, and only that one.
        # A wrong fee breaks its own clause and the subtraction that uses it; every other break is caught alone.
        for expected, over in ((("fees_paid", "net_vs_gross_fees"), {"fees_paid": "0.04"}),
                               (("net_vs_gross_fees",), {"net_pnl_usd": "0"}),
                               (("submitted_orders",), {"submitted_orders": "4"}),
                               (("cancel_requests",), {"cancel_requests": "0"}),
                               (("post_only_cancels",), {"post_only_cancels": "1"}),
                               (("maker_trades", "fills"), {"maker_trades": "2"}),
                               (("label_start",), {"window_start_utc": "2026-12-01T13:30Z"})):
            broken = run(over)
            failed = [item[0] for item in broken if item[1] == "fail"]
            assert failed == list(expected), (expected, failed)
            assert verdict(broken)[1] == FAIL, (expected, broken)
        # A restarted window is caught by name: the ledger's session count is the window's, the record's is a suffix.
        restarted = run({"sessions": "2"})
        assert [item[0] for item in restarted if item[1] == "fail"] == ["sessions"], restarted
        assert verdict(restarted)[1] == FAIL, restarted
        # The lock trigger: a carried residual is the one clause that also prints LOCK.
        carried = run({"residual_units": "3"})
        assert [item[0] for item in carried if item[1] == "fail"] == ["residual"], carried
        assert verdict(carried)[1] == FAIL, carried
        # An empty cell is unmeasurable, and unmeasurable is not a pass.
        unknown = run({"fees_paid": ""})
        assert verdict(unknown)[1] == UNKNOWN, unknown
        print("closeout_check self-test OK (a reconciled window passes; seven breaks are each caught by name; an "
              "empty cell is unknown, not a pass)")
    return 0


def main(argv):
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--ledger", default="", help="the window series CSV the host writes (window_ledger*.csv)")
    parser.add_argument("--record", default="", help="the window's order record (record*.csv)")
    parser.add_argument("--date", default="", help="the window's start date, YYYY-MM-DD (UTC)")
    parser.add_argument("--start", default="12:30", help="the window's UTC start, HH:MM")
    parser.add_argument("--end", default="15:30", help="the window's UTC end, HH:MM")
    parser.add_argument("--journal", default="", help="a journal extract, for the [RECON] at=end lines")
    parser.add_argument("--self-test", action="store_true")
    args = parser.parse_args(argv)
    if args.self_test:
        return self_test()
    if not args.ledger or not args.record:
        parser.error("--ledger and --record are both required (or --self-test)")
    return review(args.ledger, args.record, args.date, args.start, args.end, args.journal)


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
