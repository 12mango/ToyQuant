#!/usr/bin/env python3
"""The three public numbers a window is read against: turnover, open interest and funding.

A window's ledger row carries the strategy's own fills and P&L, and a row like that cannot tell a month in which the
instrument died from a month in which the strategy stopped working -- the NES row is the worked example: September and
October read one way and November reads the other, and the question "did the market change or did the engine" needs a
column the engine does not produce. Three public series answer it, all keyless and all re-derivable from the venue:

    turnover_24h_usd     the 24 hours **before** the window opens, summed from the venue's hourly volume statistic
    oi_change_24h_pct    the same interval's open interest, first point to last -- spot-driven or leverage pulse
    funding_rate         the rate in force at the window's first second, from the funding history

**Before the window, not after it.** The report runs at 15:35, so a live read at that moment is mostly the window itself
and answers a different question. Every number here is taken over `[at - 24h, at]`, where `at` is the window's start: a
backtest day and a live day therefore produce the same three columns, which is what makes a cross-month comparison
possible at all.

**A missing series is an empty cell, never a zero.** `context()` returns `None` per column and a `notes` list naming what
failed (`no hourly points in the interval`, `the venue answered code 50011`, `the funding history has no row before the
window`); the caller writes the empty cell and the mail says why. This is the rule `daily_report.py` already follows for
its own groups, and it matters more here: a `turnover_24h_usd=0` would read as a dead instrument.

    python3 tools/live/venue_context.py --instrument UP-USDT-SWAP --at 2026-11-28T13:30Z
    python3 tools/live/venue_context.py --instrument NES-USDT-SWAP --at 2026-11-28T13:30Z --row
    python3 tools/live/venue_context.py --self-test

`--row` prints one `key=value` line per metric (empty for a missing one) so a shell or a report can read it without a
second parser; `--csv` prints a header and one row, which is the shape `tools/study/env_columns.py` caches.
"""
import argparse
import json
import os
import sys
import urllib.error
import urllib.parse
import urllib.request
from datetime import datetime, timedelta, timezone

BASE = os.environ.get("VENUE", "https://www.okx.com")
# A browser's, not `urllib`'s: the venue's edge refuses the default agent with `error code: 1010`, which reads like a
# refusal of the request and is a refusal of its name (measured on `okx_probe.py`, same host, same edge).
UA = ("Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36 (KHTML, like Gecko) "
      "Chrome/120.0.0.0 Safari/537.36")
HOUR_MS = 3600 * 1000
DAY_MS = 24 * HOUR_MS
COLUMNS = ("turnover_24h_usd", "oi_change_24h_pct", "funding_rate")
# The fewest hourly points a 24-hour sum may be built from. The statistic is hourly and one missing stamp is a hole;
# twelve is half the interval, and below it the sum is not a day's turnover.
MIN_POINTS = 12


def public_json(path, timeout=20, simulated=False):
    """One unsigned public read, as decoded JSON, or `OSError` naming the path.

    `simulated` asks the same host as the venue's demo account: `x-simulated-trading: 1` is what
    `okx_probe.py` sends on every call, and the ticker and book endpoints answer for the demo's own
    market with it. It is a header and not a second base because the demo's REST is this host.
    """
    headers = {"User-Agent": UA}
    if simulated:
        headers["x-simulated-trading"] = "1"
    request = urllib.request.Request(BASE + path, headers=headers)
    try:
        with urllib.request.urlopen(request, timeout=timeout) as answer:
            payload = json.loads(answer.read().decode("utf-8"))
    except (urllib.error.URLError, TimeoutError, json.JSONDecodeError) as error:
        raise OSError(f"{path}: {error}")
    if str(payload.get("code")) != "0":
        raise OSError(f"{path}: the venue answered code {payload.get('code')} ({payload.get('msg', '')})")
    return payload


def base_currency(instrument):
    """`UP-USDT-SWAP` -> `UP`: the statistic is keyed on the coin, not on the contract."""
    return instrument.split("-", 1)[0].strip().upper()


def oi_volume(ccy, start, end):
    """The venue's hourly `[ts, open interest usd, volume usd]` rows inside `[start, end]`, oldest first."""
    query = urllib.parse.urlencode({"ccy": ccy, "period": "1H",
                                    "begin": int(start.timestamp() * 1000),
                                    "end": int(end.timestamp() * 1000)})
    rows = public_json("/api/v5/rubik/stat/contracts/open-interest-volume?" + query).get("data") or []
    parsed = []
    for row in rows:
        try:
            parsed.append((int(row[0]), float(row[1]), float(row[2])))
        except (IndexError, TypeError, ValueError):
            continue
    return sorted(parsed)


def funding_rate(instrument, at):
    """The funding rate in force at `at`: the newest row whose stamp is at or before it."""
    query = urllib.parse.urlencode({"instId": instrument, "limit": 100,
                                    "after": int(at.timestamp() * 1000)})
    rows = public_json("/api/v5/public/funding-rate-history?" + query).get("data") or []
    best = None
    for row in rows:
        try:
            stamp = int(row["fundingTime"])
            rate = float(row["fundingRate"])
        except (KeyError, TypeError, ValueError):
            continue
        if stamp <= int(at.timestamp() * 1000) and (best is None or stamp > best[0]):
            best = (stamp, rate)
    return best[1] if best else None


def metrics(series, funding, at):
    """The three columns from rows already fetched, so the arithmetic is testable without a network."""
    notes = []
    turnover = None
    oi_change = None
    end_ms = int(at.timestamp() * 1000)
    # Half-open on the right: the stamp at the window's own start is the window, not the day before it. Twenty-four
    # hourly stamps make a day, and the first is exactly 24 h before the open.
    window = [row for row in series if end_ms - DAY_MS <= row[0] < end_ms]
    if len(window) < MIN_POINTS:
        notes.append(f"no hourly volume series before the window ({len(window)} point(s), "
                     f"{MIN_POINTS} needed)")
    else:
        turnover = sum(row[2] for row in window)
        first, last = window[0][1], window[-1][1]
        if first > 0.0:
            oi_change = (last / first - 1.0) * 100.0
        else:
            notes.append("open interest was zero at the interval's first point")
    if funding is None:
        notes.append("the funding history has no row at or before the window")
    return {"turnover_24h_usd": turnover, "oi_change_24h_pct": oi_change, "funding_rate": funding,
            "notes": notes}


def context(instrument, at):
    """The three columns for a window that opens at `at`, with each failure named in `notes` and never zeroed."""
    notes = []
    series, funding = [], None
    try:
        series = oi_volume(base_currency(instrument), at - timedelta(hours=24), at)
    except OSError as error:
        notes.append(str(error))
    try:
        funding = funding_rate(instrument, at)
    except OSError as error:
        notes.append(str(error))
    found = metrics(series, funding, at)
    found["notes"] = notes + found["notes"]
    return found


def cell(value, fmt):
    return "" if value is None else format(value, fmt)


def row_of(found):
    """The one-line form: a fixed precision per column, so two rows compare as text and a blank stays blank."""
    return {"turnover_24h_usd": cell(found.get("turnover_24h_usd"), ".0f"),
            "oi_change_24h_pct": cell(found.get("oi_change_24h_pct"), "+.2f"),
            "funding_rate": cell(found.get("funding_rate"), ".8f")}


def self_test():
    """The arithmetic, both directions of a missing series, and the floor on a short series."""
    at = datetime(2026, 11, 28, 13, 30, tzinfo=timezone.utc)
    start_ms = int((at - timedelta(hours=24)).timestamp() * 1000)
    # Twenty-four hourly points, one an hour, open interest 1000 -> 1100 and 1000 usd of volume each: the sum is
    # 24,000 and the change is +10 percent. The stamp at the window's own start is excluded, so a day is 24 points.
    series = [(start_ms + index * HOUR_MS, 1000.0 + index * (100.0 / 23.0), 1000.0) for index in range(24)]
    found = metrics(series, 0.00024, at)
    assert found["turnover_24h_usd"] == 24000.0, found
    assert round(found["oi_change_24h_pct"], 6) == 10.0, found
    assert found["funding_rate"] == 0.00024 and found["notes"] == [], found
    # The rate just outside the window is not a point of the window: the first stamp is 24 h before `at`.
    outside = [(start_ms - index * HOUR_MS, 1000.0, 1000.0) for index in range(1, 30)]
    found = metrics(outside, None, at)
    assert found["turnover_24h_usd"] is None and found["oi_change_24h_pct"] is None, found
    assert any("no hourly volume series" in note for note in found["notes"]), found
    assert any("funding history" in note for note in found["notes"]), found
    # Eleven points is not half a day: the floor refuses it rather than summing what happened to arrive.
    assert metrics(series[:11], 0.0, at)["turnover_24h_usd"] is None, "the floor is a floor"
    # A zero open interest at the first point is a named note, not a division.
    zero = [(row[0], 0.0, row[2]) for row in series]
    assert metrics(zero, 0.0, at)["oi_change_24h_pct"] is None
    assert any("zero at the interval's first" in note for note in metrics(zero, 0.0, at)["notes"])
    # The row form: a blank column is an empty cell, and the signs and precisions are the report's.
    row = row_of({"turnover_24h_usd": 439609.0359, "oi_change_24h_pct": -3.5, "funding_rate": 0.0002401215})
    assert row == {"turnover_24h_usd": "439609", "oi_change_24h_pct": "-3.50",
                   "funding_rate": "0.00024012"}, row
    assert row_of({}) == {"turnover_24h_usd": "", "oi_change_24h_pct": "", "funding_rate": ""}
    # The instrument and its coin: the statistic's key is the coin, the funding's is the contract.
    assert base_currency("UP-USDT-SWAP") == "UP" and base_currency("nes-usdt-swap") == "NES"
    # A venue refusal inside `context` is a note on the row, not an exception that loses the other two columns.
    saved = (globals()["oi_volume"], globals()["funding_rate"])
    try:
        globals()["oi_volume"] = lambda ccy, start, end: (_ for _ in ()).throw(OSError("the venue answered code 50011"))
        globals()["funding_rate"] = lambda instrument, at: 0.0001
        found = context("UP-USDT-SWAP", at)
        assert found["turnover_24h_usd"] is None and found["funding_rate"] == 0.0001, found
        assert any("50011" in note for note in found["notes"]), found
    finally:
        globals()["oi_volume"], globals()["funding_rate"] = saved
    print("venue_context self-test OK")
    return 0


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--instrument", default="UP-USDT-SWAP", help="the contract (default: UP-USDT-SWAP)")
    parser.add_argument("--at", default="", help="the window's start, ISO UTC (default: now)")
    parser.add_argument("--row", action="store_true", help="one `key=value` line per column")
    parser.add_argument("--csv", action="store_true", help="a header line and one row")
    parser.add_argument("--json", action="store_true", help="the dict, notes included")
    parser.add_argument("--self-test", action="store_true")
    args = parser.parse_args()
    if args.self_test:
        return self_test()
    at = datetime.fromisoformat(args.at).replace(tzinfo=timezone.utc) if args.at else datetime.now(timezone.utc)
    found = context(args.instrument, at)
    row = row_of(found)
    if args.json:
        print(json.dumps({"instrument": args.instrument, "at": f"{at:%Y-%m-%dT%H:%MZ}", **row,
                          "notes": found["notes"]}))
    elif args.csv:
        print(",".join(COLUMNS))
        print(",".join(row[name] for name in COLUMNS))
    elif args.row:
        print(" ".join(f"{name}={row[name]}" for name in COLUMNS))
    else:
        print(f"{args.instrument} at {at:%Y-%m-%dT%H:%MZ} (the 24 h before the window)")
        print(f"  turnover_24h_usd   {row['turnover_24h_usd'] or 'unavailable'}")
        print(f"  oi_change_24h_pct  {row['oi_change_24h_pct'] or 'unavailable'}")
        print(f"  funding_rate       {row['funding_rate'] or 'unavailable'}")
    for note in found["notes"]:
        print(f"venue_context: {note}", file=sys.stderr)
    return 0 if all(row[name] for name in COLUMNS) else 1


if __name__ == "__main__":
    sys.exit(main())
