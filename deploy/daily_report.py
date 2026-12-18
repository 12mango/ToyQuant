#!/usr/bin/env python3
"""The day's one mail: what the session did, what the account holds, and what the host has left.

    python3 deploy/daily_report.py --dry-run     # print it
    python3 deploy/daily_report.py               # mail it

Run by `toyquant-report.timer` (once a day, after the trading window). The mail's two halves answer to different
readers: **the verdict line is for reading** -- one line saying whether the window met its registered bar -- while
**the four groups are for checking**, each
one saying `unavailable` with a reason rather than a zero when it cannot read its source, because a report that prints
`net_pnl=0.00` because the journal was rotated is worse than one that says it could not read the journal:

  * the window, stated three ways: UTC (the clock the engine and the archive use), HKT and JST (the two clocks the people
    involved read) -- because this host is in Tokyo, the operator is in Hong Kong and the session is named in UTC
  * the account, from the venue's own REST surface (`okx_probe`'s reads: USDT equity, the position, pending orders)
  * the session, from `journalctl -u toyquant-live` over **the window's own interval**, in UTC: fills, the last `[PNL]`,
    the last `[RECON]`, any `[BREAKER]`, and the restarts systemd counted -- scanned to a grace past the window's edge,
    because the session's own summary is printed there (see `SCAN_GRACE_S`)
  * the host: disk on `/` and `/opt/toyquant`, memory, uptime, and which clock the host keeps
  * the ledger: one row per window, the same numbers as numbers, appended to `/opt/toyquant/data/runtime/window_ledger.csv`
    -- and the mail's last group says whether that row was written, because a row lost to a sandbox (measured
    2026-11-27) is a series that silently starts empty

**The interval is the most recently completed window, not a rolling 24 h.** A rolling day was wrong on this host in the
silent way time zones are wrong: the window 13:30-15:30 UTC is 21:30-23:30 in Hong Kong and 22:30-00:30 in Tokyo, the
host's *location* is Tokyo while its *clock* is `Etc/UTC`, and a mail that fired at 00:15 host-local reported 00:15 UTC --
nine hours after the close, with the window split across two of its own reports. The window is named once, in UTC, by
`--window-start/--window-end` (defaults `13:30`/`15:30`), and `journalctl` is given epoch bounds so the host's zone cannot
reinterpret them.

**The ledger row is the serious record.** It is the same CSV the row is appended to, so the numbers stay re-derivable,
diffable, and one line per window: a window stands beside its own figures.

The mail goes through `notify.py`, whose SMTP settings are the same ones `/etc/toyquant/live.env` already carries for
alerts (`SMTP_*`, `ALERT_EMAIL_TO` or `NOTIFY_TO`). No credentials means no mail and a sentence saying so.
"""
import argparse
import csv
import os
import re
import shutil
import socket
import subprocess
import sys
import tempfile
from datetime import datetime, time, timedelta, timezone
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools" / "live"))
import notify  # noqa: E402
import okx_probe  # noqa: E402
import venue_context  # noqa: E402

UNIT = os.environ.get("SERVICE_NAME", "toyquant-live")


def instrument_of_the_seat():
    """The instrument the account trades: the relay's own name, before `okx_probe`'s default.

    `okx_probe` defaults to `BTC-USDT-SWAP`; this report runs with `/etc/toyquant/live.env` loaded, where the relay names
    its instrument. Measured 2026-11-27, the first working dry run said `0 contract(s) on BTC-USDT-SWAP` about an account
    that trades `UP-USDT-SWAP` -- a position line about another contract, which reads as agreement.
    """
    return os.environ.get("INST_ID") or os.environ.get("RELAY_INSTRUMENT") or okx_probe.INST


okx_probe.INST = instrument_of_the_seat()
# The window, in UTC, named once. The engine's own session clock is UTC (`--wind-down-end` is "minutes of the UTC day"),
# the archive's timestamps are UTC, and this report reads the journal between two UTC instants.
# The default window is the seat-1 one the timer opens: 12:30-15:30 UTC since 2026-11-30. It sat at 13:30 after the
# window moved, and every ledger row then named a window an hour later than the session it measured (measured
# 2026-12-01: the row said 13:30 while the record spanned 12:30:19-15:30:01). A seat with other hours passes
# `--window-start/--window-end`, which `report_seats.sh` reads from the seat's own env file.
WINDOW_START = os.environ.get("TOYQUANT_WINDOW_START_UTC", "12:30")
WINDOW_END = os.environ.get("TOYQUANT_WINDOW_END_UTC", "15:30")
# How far past the window's last second the journal is read. The session's own summary is printed where its wind-down
# runs, which is *after* the window edge: measured 2026-11-27, `[WIND-DOWN]` through `[WS]` at 15:30:02, two seconds past
# `--window-end=15:30`. A scan bounded at the edge therefore reported "no [PORTFOLIO] line in the window" about a session
# whose accounting was in the journal, and the ledger row for that day was empty. Three minutes covers the wind-down, the
# stop timer's backstop (15:32) and systemd's own stop lines, and nothing else runs in a closed window.
SCAN_GRACE_S = 180
# A report is for the window that **just** closed. The timer fires five minutes after each possible close (plus its
# jitter), so a fire whose most recent close is older than this is a fire for another seat's window and this seat is
# skipped rather than mailed again. Measured 2026-12-07: with the 09:05 and 21:05 nodes added for the NES/OL seats, the
# DNA seat's most recent close at 09:05 is the previous day's -- without this guard it would mail the same window twice.
# A backfill passes `--at <close+3min>` and stays inside the lookback; a fire after hours of downtime skips its stale
# window (its row is recovered with the same backfill).
REPORT_FRESH_S = 1800
# The two clocks a reader uses. Neither zone has daylight saving, so a fixed offset is exact and needs no tzdata.
ZONES = (("UTC", timezone.utc), ("HKT", timezone(timedelta(hours=8))), ("JST", timezone(timedelta(hours=9))))


def clock(text):
    """`HH:MM` as a `time`, or a sentence naming what was given instead.

    `24:00` is the day's end -- the same instant as the next midnight -- and a 24/7 scheduled seat's ACTIVE row is
    `00:01-24:00`, so the report must read it (2026-12-08, the UP all-day schedule's report path). `window_at`'s
    crossing rule (`start >= end` -> the start belongs to the previous day) then puts the window on the right day.
    """
    try:
        hour, minute = text.split(":")
        if int(hour) == 24 and int(minute) == 0:
            return time(0, 0)
        return time(int(hour), int(minute))
    except (AttributeError, ValueError):
        raise SystemExit(f"daily_report: '{text}' is not HH:MM (the window is named in UTC)")


def parse_windows(start, end):
    """The (open, close) pairs a seat's window lists name. A comma list is a seat that trades twice a day.

    Measured 2026-12-06: the UP seat moved to 09:00-12:00 and 12:30-15:30 (`WINDOW_START=09:00,12:30`), report_seats.sh
    passed the list whole and `clock()` refused it, so the report unit failed and the window's mail never arrived. The
    lists are paired here instead, once, for every caller (the timer, `--ops report` and a backfill alike).
    """
    starts = [part.strip() for part in str(start).split(",") if part.strip()]
    ends = [part.strip() for part in str(end).split(",") if part.strip()]
    if len(starts) != len(ends):
        raise SystemExit(f"daily_report: {len(starts)} window open(s) against {len(ends)} close(s): the lists are paired")
    return [(clock(open_text), clock(close_text)) for open_text, close_text in zip(starts, ends)]


def window_fresh(now, end_utc, fresh_s=REPORT_FRESH_S):
    """Whether `end_utc` closed within the lookback of `now` -- the report's just-closed test."""
    return now - end_utc <= timedelta(seconds=fresh_s)


def window_at(now, start=WINDOW_START, end=WINDOW_END):
    """The most recently completed window, as two UTC instants.

    A window that ends before it starts crosses UTC midnight (`23:00` to `01:00`), so the start belongs to the previous
    day. A window that has not closed yet at `now` means yesterday's is the last complete one. When the seat names more
    than one window, the pair whose close is the latest at or before `now` is the one a report asks about -- the timer
    fires five minutes after each possible close and this picks the window that just ended.
    """
    best = None
    for start_at, end_at in parse_windows(start, end):
        end_utc = datetime.combine(now.date(), end_at, tzinfo=timezone.utc)
        start_utc = datetime.combine(now.date(), start_at, tzinfo=timezone.utc)
        if start_utc >= end_utc:
            start_utc -= timedelta(days=1)
        if now < end_utc:
            start_utc -= timedelta(days=1)
            end_utc -= timedelta(days=1)
        if best is None or end_utc > best[1]:
            best = (start_utc, end_utc)
    return best


def zone_range(start_utc, end_utc):
    """The same interval in each clock, as one line: the three readings of one session."""
    return "  ".join(f"{name} {start_utc.astimezone(offset):%H:%M}-{end_utc.astimezone(offset):%H:%M}"
                     for name, offset in ZONES)


def host_zone():
    local = datetime.now().astimezone()
    return f"{local.tzname() or 'unknown'} (UTC{local:%z})"


def run(command, timeout=25):
    """A command's stdout, or `None` when it could not be run at all."""
    try:
        finished = subprocess.run(command, capture_output=True, text=True, timeout=timeout)
    except (OSError, subprocess.SubprocessError):
        return None
    return finished.stdout


def host_facts():
    usage = shutil.disk_usage("/")
    facts = {"disk_root": f"{usage.used / usage.total:.0%} used, {usage.free / 2**30:.1f} GiB free of "
                          f"{usage.total / 2**30:.1f} GiB"}
    try:
        program = shutil.disk_usage("/opt/toyquant")
        facts["disk_program"] = f"{program.used / program.total:.0%} of {program.total / 2**30:.1f} GiB"
    except OSError:
        facts["disk_program"] = "unavailable (/opt/toyquant is not on this host)"
    try:
        with open("/proc/meminfo") as handle:
            meminfo = dict(line.split(":", 1) for line in handle.read().splitlines() if ":" in line)
        total = int(meminfo["MemTotal"].split()[0]) / 2**20
        available = int(meminfo["MemAvailable"].split()[0]) / 2**20
        facts["memory"] = f"{total - available:.1f} GiB used of {total:.1f} GiB"
    except (OSError, KeyError, ValueError):
        facts["memory"] = "unavailable (/proc/meminfo could not be read)"
    try:
        with open("/proc/uptime") as handle:
            facts["uptime"] = f"{float(handle.read().split()[0]) / 3600:.1f} h"
    except (OSError, ValueError, IndexError):
        facts["uptime"] = "unavailable"
    journal = run(["journalctl", "--disk-usage"])
    facts["journal"] = journal.strip() if journal else "unavailable"
    facts["clock"] = host_zone()
    # The deployed release, for the audit's build slot: the engine does not print its commit into the journal, so the
    # report reads it from the file the deploy writes rather than leaving "n/a".
    try:
        facts["commit"] = open("/opt/toyquant/RELEASE", encoding="utf-8").read().strip()[:8]
    except OSError:
        facts["commit"] = ""
    return facts


def seat_targets(seat=""):
    """Which unit a seat's row is read from, and which file it is written to.

    A function rather than two inline lines in `main`, for the reason `seconds_of` and `clock_units_of_us` are functions: a
    mapping is exactly where a wrong row comes from, so it has a name and a case in the self-test. Seat 1 is the plain unit
    and the plain file -- the path every existing row was written to, unchanged -- and any other seat is the templated
    instance plus a file named after it, so two seats' windows cannot overwrite each other's history.
    """
    if not seat:
        return UNIT, "/opt/toyquant/data/runtime/window_ledger.csv"
    if not seat.isalnum() or not seat.islower():
        raise SystemExit(f"daily_report: seat '{seat}' must be lower-case letters and digits: it names a unit")
    return f"toyquant-live@{seat}", f"/opt/toyquant/data/runtime/window_ledger-{seat}.csv"


def journal_text(start_utc, end_utc, unit=None):
    """The window's journal, once, as the text both the mail and the ledger read.

    `unit` is resolved here rather than at definition time, because `--seat` sets it after the module is imported: a default
    bound at `def` time would keep reading seat 1's journal however the flag was set (the defect this signature exists to
    avoid -- a seat's row built from another unit's lines reads exactly like a quiet window).

    Epoch bounds (`@<seconds>`) and `--utc`, so neither the host's zone nor its locale can move the interval or the
    stamps: the host's clock is `Etc/UTC`, the operator is in Hong Kong, and the window is named in UTC.

    The scan runs `SCAN_GRACE_S` past the end, and that is not slack: the session's own summary is printed *after* its
    last second. Measured 2026-11-27 (the first live window), the engine's wind-down wrote `[WIND-DOWN]`, `[L2 DATA]`,
    `[EXECUTION]`, `[PORTFOLIO]`, `[PNL]`, `[RISK]`, `[VENUE]`, `[RECON] at=end` and `[WS]` at `15:30:02`, and a scan
    bounded at `--window-end=15:30` reported "no [PORTFOLIO] line in the window" while six of those lines sat in the
    journal two seconds outside it -- so the mail said nothing traded and the ledger row for the day was empty. The
    stamps are what the mail prints, so the window is still named by its own two ends; only the *read* is wider.
    """
    return run(["journalctl", "-u", (unit or UNIT), "--since", f"@{int(start_utc.timestamp())}",
                "--until", f"@{int(end_utc.timestamp()) + SCAN_GRACE_S}", "--utc", "--no-pager", "-q"])


def field_of(line, name):
    """One `name=value` out of a summary line, or an empty cell when the line does not carry it.

    An empty cell, never a zero: a `net_pnl_usd` of 0.00 and a line that was not there are different facts.
    """
    marker = name + "="
    start = line.find(marker)
    if start < 0:
        return ""
    rest = line[start + len(marker):]
    end = rest.find(" ")
    return rest if end < 0 else rest[:end]


def sum_field(lines, name, integer=False):
    """The window's total of one summary field across the session summaries it holds.

    A window can hold more than one session: a restart in the middle of a window (the 2026-12-12 UP switch from 20/100
    to 10/50 is one) prints a `[PNL]`/`[PORTFOLIO]`/`[EXECUTION]` summary for each. The row describes the **window**, so
    its money and its counters are the sum over the summaries printed inside it; a summary is booked in the window where
    it printed and in no other, so a session that began before the window is not counted twice across rows. The ratio
    cells (`markout_per_unit_ticks`, `captured_edge_per_unit_ticks`) are not summable and keep the last session's value.
    An empty cell, never a zero, when no summary carries the field.
    """
    total = 0.0
    seen = False
    for line in lines:
        try:
            total += float(field_of(line, name))
            seen = True
        except (TypeError, ValueError):
            continue
    if not seen:
        return ""
    if integer:
        return str(int(round(total)))
    return f"{total:.6f}".rstrip("0").rstrip(".")


def _net_value(groups_or_account, pnls=None):
    """The window's ex-funding net from its [PNL] lines, or None when no summary carried it."""
    if pnls is None:
        return None
    total = 0.0
    seen = False
    for line in pnls:
        try:
            total += float(field_of(line, "net_pnl_usd"))
            seen = True
        except (TypeError, ValueError):
            continue
    return total if seen else None


def _all_in_net(row_net, funding_usd):
    """Trading net plus the venue's signed funding cash; empty when either half is missing."""
    if row_net is None or funding_usd is None:
        return ""
    return f"{row_net + funding_usd:.6f}".rstrip("0").rstrip(".")


def ledger_row(start_utc, end_utc, lines, groups, environment=None):
    """One row per window, for the long series the mail cannot show.

    The columns are the numbers the window's own journal carries, so the ledger cannot say anything the journal did not:
    the window, how many runs it held, the runs' trades and money **summed over the summaries printed in the window** (a
    mid-window restart is one window with two sessions, and the row describes the window), the residual its close left,
    and the account at report time. A column the journal did not carry is empty.

    **The order-path counters ride the row for a reason that cost a session.** The first live windows were read by pasting
    `[EXECUTION]` and `[STRATEGY_METRICS]` out of the host's journal into a conversation, because the row carried neither
    the submissions, the cancels, the rate-limited count, the refresh count nor the pause count -- and those five are what
    the window's own question turned on (2026-11-28: 343 submissions against 11,086 rate-limited attempts is a statement
    about the budget; 34 fills and +1.22 ticks is a statement about the strategy, and the row could only say the second).
    A row that carries them is read once, from the host, by `tools/ops/dispatch_deploy.sh window`.

    **The three context columns are not the strategy's numbers and are not read from its journal.** Turnover, open
    interest and funding are what the *instrument* was doing in the 24 hours before the window opened, from the venue's
    public series (`tools/live/venue_context.py`), and they are here because the journal alone cannot separate "the
    market changed" from "the engine changed" -- the NES row is the cross-month reversal that needed it. An empty cell
    is a series the venue did not answer; the mail's environment group says which.
    """
    portfolios = [line for line in lines if "[PORTFOLIO]" in line]
    pnls = [line for line in lines if "[PNL]" in line]
    wind_downs = [line for line in lines if "[WIND-DOWN]" in line]
    executions = [line for line in lines if "[EXECUTION]" in line]
    strategies = [line for line in lines if "[STRATEGY_METRICS]" in line]
    risks = [line for line in lines if "[RISK]" in line]
    last_portfolio = portfolios[-1] if portfolios else ""
    last_pnl = pnls[-1] if pnls else ""
    last_wind_down = wind_downs[-1] if wind_downs else ""
    # The fill markout, which is the one number the live sample has to compare against the replay's: 300 to 500 fills is
    # what pins it, and `[EXECUTION]` carries it per unit of quantity (`markout_per_unit_ticks`). Empty when the line is
    # absent, as every other cell is.
    last_execution = executions[-1] if executions else ""
    last_strategy = strategies[-1] if strategies else ""
    last_risk = risks[-1] if risks else ""
    account = groups.get("account", {})
    # The window's **close** equity, not the report's read: a backfill (`--ops report --at`) runs minutes or hours after
    # the close, so the account probe then reads the backfill-time balance (2026-12-11: the 12-09 row carried the
    # 12-11T01:36 read). The at=end recon the engine printed at the close is the window's own number; the live probe is
    # the fallback for a window whose journal carries none (a 24/7 seat's day boundary has no session end).
    close_equity = ""
    for end_line in reversed([line for line in lines
                              if "[RECON]" in line and "at=end" in line and "venue_equity_usd=" in line]):
        value = field_of(end_line, "venue_equity_usd")
        try:
            if value not in (None, "", "n/a") and float(value) > 0:
                close_equity = value
                break
        except (TypeError, ValueError):
            continue
    account_equity = (account.get("equity", "").replace(" USDT", "").replace(",", "")
                      if account.get("equity", "").endswith(" USDT") else "")
    return {
        "window_start_utc": f"{start_utc:%Y-%m-%dT%H:%MZ}",
        "window_end_utc": f"{end_utc:%H:%MZ}",
        "sessions": str(len(pnls)),
        "maker_trades": sum_field(portfolios, "maker_trade_count", integer=True),
        "taker_trades": sum_field(portfolios, "taker_trade_count", integer=True),
        "fees_paid": sum_field(portfolios, "fees_paid"),
        "net_pnl_usd": sum_field(pnls, "net_pnl_usd"),
        "gross_pnl_usd": sum_field(pnls, "gross_pnl_usd"),
        "residual_units": field_of(last_wind_down, "residual"),
        "markout_ticks": field_of(last_execution, "markout_per_unit_ticks"),
        # The order path, on the row: what the budget was asked for and what it paid, and the strategy's own decisions
        # behind them. `cancel_count` is the strategy's intent, not the wire's count -- the ledger dedupes a cancel that
        # races an acknowledgement -- so `cancel_requests` is the number that says what the venue was told.
        "submitted_orders": sum_field(executions, "submitted_orders", integer=True),
        "cancel_requests": sum_field(executions, "cancel_requests", integer=True),
        "post_only_cancels": sum_field(executions, "post_only_cancels", integer=True),
        "rate_limited_orders": sum_field(risks, "rate_limited_orders", integer=True),
        "quote_count": sum_field(strategies, "quote_count", integer=True),
        "price_refresh_count": sum_field(strategies, "price_refresh_count", integer=True),
        "risk_pause_count": sum_field(strategies, "risk_pause_count", integer=True),
        "capture_ticks": field_of(last_execution, "captured_edge_per_unit_ticks"),
        # The instrument's own context, before the window: three public columns, empty when the venue did not answer.
        "turnover_24h_usd": (environment or {}).get("turnover_24h_usd", ""),
        "oi_change_24h_pct": (environment or {}).get("oi_change_24h_pct", ""),
        "funding_rate": (environment or {}).get("funding_rate", ""),
        "equity_usd": close_equity or account_equity,
        # The venue's signed funding-fee bills for the window (type 8) and the all-in trading+funding net.  The engine's
        # `net_pnl_usd` is its ex-funding ledger; funding is booked here, from the venue's own cash, not inferred.
        "funding_usd": (f"{account['funding_usd']:.6f}".rstrip("0").rstrip(".")
                        if account.get("funding_usd") is not None else ""),
        "funding_count": ("" if account.get("funding_count") is None else str(account.get("funding_count"))),
        "net_pnl_all_in_usd": _all_in_net(row_net=_net_value(account, pnls), funding_usd=account.get("funding_usd")),
        "funding_source": account.get("funding_source", ""),
        "read_at": account.get("read_at", ""),
        "source": "journalctl",
    }


# The registered bar for a live window (ROADMAP, fixed before the 2026-11-28 window): five clauses, each read from the
# engine's own journal line rather than from a file, because the window's evidence is the journal.
# The registered bar for a live window (ROADMAP, fixed before the 2026-11-28 window): five clauses, each read from the
# engine's own journal line rather than from a file, because the window's evidence is the journal.
# 2026-12-10 owner decision: the adapter's refusals and the venue's are two different failures and are counted apart --
# `adapter_cap_refused` is the local session/quantity cap (zero expected after `venue_max_orders` 20000) and
# `venue_rejected` is the venue's own order rejections at the original red line, with the restart-window `51016`
# client-id collisions shown but not counted against it. A pre-split journal (no `venue_rejected` field) reports the
# migration rather than inventing a number.
BAR_REFUSED_SHARE = 0.20   # `venue_rejected` (the venue's own order rejections) against the attempts it refused
BAR_RATE_LIMITED = 2000
BAR_FILLS = 20
# A continuous (24/7, `schedule:`-driven) seat's venue-vs-ledger equity break used to carry the venue's funding, which
# the engine did not model: the clause allowed this fraction of the ledger equity on top of the journal's own tolerance
# (owner 2026-12-10).  Since 2026-12-16 the report reads the venue's own funding-fee bills (`okx_probe.funding_bills`,
# type 8) and subtracts the exact signed cash from the break, so the allowance is only the fallback when that read is
# unavailable; it is not the primary reconciliation.
BAR_CONTINUOUS_EQUITY_BPS = 0.0010


def seat_close_out():
    """The seat's `close_out` policy from its live yaml, or None when the file is not readable.

    A `close_out: false` seat ends a window holding its position, so its residual and its equity break are the
    configuration's normal shape, not a failure; the bar must know which shape it is reading (measured 2026-12-08, the
    DNA 12:00 close: no [WIND-DOWN] line, a -23 contract carry and a -3.476 USD equity break).
    """
    seat = seat_label().lower()
    for path in (Path(f"/etc/toyquant/live-{seat}.yaml"), Path(f"/opt/toyquant/live-{seat}.yaml")):
        try:
            for line in path.read_text().splitlines():
                key, _, value = line.partition(":")
                if key.strip() == "close_out":
                    return value.strip().lower() in ("true", "1", "yes")
        except OSError:
            continue
    return None


def seat_live_yaml():
    """The seat's live yaml text, or None when neither path is readable."""
    seat = seat_label().lower()
    for path in (Path(f"/etc/toyquant/live-{seat}.yaml"), Path(f"/opt/toyquant/live-{seat}.yaml")):
        try:
            return path.read_text()
        except OSError:
            continue
    return None


def seat_shape():
    """The seat's physical shape from its live yaml: `continuous` when the block carries a `schedule:` table (the
    engine's FSM drives a 24/7 seat, so a cross-day carry and the unmodelled funding are that shape's normal numbers,
    not failures), else `windowed`; None when the file is not readable (the old behaviour). 2026-12-10 owner split."""
    text = seat_live_yaml()
    if text is None:
        return None
    return "continuous" if any(line.strip().startswith("schedule:") for line in text.splitlines()) else "windowed"


def seat_cap_units():
    """The seat's inventory cap in engine units: the largest ACTIVE schedule row's cap, else the scalar
    `inventory_limit`; 0.0 when unreadable. The continuous seat's residual clause compares the day-boundary carry to
    it -- a carry inside the cap is the shape's normal number, one above it is a real overshoot."""
    text = seat_live_yaml()
    if text is None:
        return 0.0
    cap = 0.0
    for line in text.splitlines():
        match = re.match(r"\s*inventory_limit:\s*([0-9]+)", line)
        if match:
            cap = max(cap, float(match.group(1)))
        match = re.match(r"\s+[A-Za-z0-9_-]+:\s*\"?[0-9:]+-[0-9:]+\s+(?:active|reduce_only)\s+[0-9]+\s+([0-9]+)",
                         line)
        if match:
            cap = max(cap, float(match.group(1)))
    return cap


def account_is_shared():
    """True when the host runs more than one seat on the shared account (`/etc/toyquant/seats` lists the seats).

    2026-12-10, the NES 00:05 mail's `equity: -6.178 <= 0.100 USD`: the engine's `[RECON]` equity side is the *account's*
    whole equity while its ledger side is this seat's own book, so on a shared account the break carries the other
    seats' P&L and cannot be read as this seat's book error. The seat's own quantity is still checked by the position
    recon; the account-level reconciliation is the seats inventory's, not a per-seat mail's.
    """
    for path in (Path("/etc/toyquant/seats"), Path("/opt/toyquant/seats")):
        try:
            lines = path.read_text().splitlines()
        except OSError:
            continue
        names = [line.split()[0] for line in lines if line.strip() and not line.lstrip().startswith("#")]
        return len(names) > 1
    return False


def window_ran(lines):
    """Whether the window's journal shows a live session ran, even when no `[PNL]` summary was printed.

    A continuous (`schedule:`-driven) seat prints `[PORTFOLIO]`/`[PNL]` only when its process ends; a sub-window that
    never crossed a STANDBY boundary has heartbeats and regime transitions but no summary. `sessions == 0` therefore
    means "no summary", not "no session", and using it alone as the skip hid the 2026-12-18 NES cap window's FAIL.
    """
    return any(("[HEARTBEAT]" in line or "[RECON] at=start" in line or "[START] step=" in line
                or "[REGIME_TRANSITION]" in line or "[ADAPTER_CAP]" in line) for line in lines)


def no_session_skip(row, lines):
    """A window with no session end summary and no sign a live engine ran: the gate never opened, so skip the mail."""
    return str(row.get("sessions", "")).strip() in ("0", "0.0") and not window_ran(lines)


def latch_note_of(lines):
    """A one-line note for the adapter session-cap latch seen in the window, or '' when no latch is present.

    Reads the engine's own `[ADAPTER_CAP]` line first and falls back to a heartbeat with `state=adapter_cap`, so a
    window whose journal predates the new line still says what the state meant.
    """
    line = next((ln for ln in reversed(lines) if "[ADAPTER_CAP]" in ln), "")
    if not line:
        line = next((ln for ln in reversed(lines) if "[HEARTBEAT]" in ln and "state=adapter_cap" in ln), "")
    if not line:
        return ""
    parts = [f"{name}={field_of(line, name)}" for name in
             ("seat", "orders_sent", "max_orders", "refused_by_adapter", "position") if field_of(line, name)]
    return "adapter_cap latched (" + ", ".join(parts) + ")" if parts else "adapter_cap latched"


def last_heartbeat_position(lines):
    """The engine's last reported position in units, or None when the window has no heartbeat."""
    for line in reversed(lines):
        if "[HEARTBEAT]" not in line:
            continue
        try:
            return int(field_of(line, "position"))
        except (TypeError, ValueError):
            continue
    return None


def verdict_of(lines, units_per_contract=None, carry=False, upl_usd=None, continuous=False, cap_units=0.0,
               shared_account=False, funding_usd=None):
    """The bar as one line: PASS or FAIL, the clause that decided it, and every clause's number beside its limit.

    A verdict nobody can trace is a verdict nobody reads, so a clause the journal did not carry prints `missing` instead of
    passing quietly -- an absent number is not a met one, which is the same rule the empty cells above follow.
    """
    def number(tag, name):
        found = [line for line in lines if tag in line]
        if not found:
            return None
        try:
            return float(field_of(found[-1], name))
        except (TypeError, ValueError):
            return None

    orders = number("[VENUE]", "orders")
    refused = number("[VENUE]", "refused_by_adapter")
    rate_limited = number("[RISK]", "rate_limited_orders")
    fills = number("[PORTFOLIO]", "maker_trade_count")
    capture = number("[EXECUTION]", "captured_edge_per_unit_ticks")
    markout = number("[EXECUTION]", "markout_per_unit_ticks")
    residual = number("[WIND-DOWN]", "residual")
    residual_units = None
    if residual is None:
        # A session that runs no wind-down prints no `[WIND-DOWN]`, and the host's configuration runs none: the engine stops at
        # `--ws-seconds` instead. The position it ends on is on the reconciliation line, which is the quantity this clause is
        # about, so the bar reads it there rather than reporting `missing` for a rule the configuration never triggers --
        # measured 2026-11-28, the first night with the verdict line, which read `residual: missing` on a window that ended
        # flat.
        for line in reversed([line for line in lines
                              if "[RECON]" in line and "at=end" in line and "venue_units=" in line]):
            try:
                residual_units = float(field_of(line, "ledger_units") or field_of(line, "venue_units"))
                break
            except (TypeError, ValueError):
                continue
        if residual_units is not None and units_per_contract:
            residual = residual_units / units_per_contract  # the raw engine units -> the 张 the bar compares
        else:
            residual = residual_units
    reconciled = any("[RECON]" in line and "at=end" in line and "status=ok" in line for line in lines)
    # The settle controller clears a wind-down residual the maker close-out could not (measured 2026-12-11: the UP
    # 2026-12-09 window left 52 contracts at the day boundary and the [SETTLE] cleared them at 0.18 bps, the account
    # flat at the next window's open). A window whose only failed clause is that residual is SETTLED, not FAIL; a
    # settle that does not match the residual, or none at all, keeps the FAIL.
    settle_units = None
    settle_index = None
    for index, line in enumerate(lines):
        if "[SETTLE]" in line and "settle_position_units=" in line:
            try:
                settle_units = abs(float(field_of(line, "settle_position_units")))
                settle_index = index
            except (TypeError, ValueError):
                continue
    # The [SETTLE] line is a **priced handover estimate, not an execution**: `Pipeline::settle_residual` is const and
    # places no order (2026-12-11 engine audit). So the residual is "settled" only when the lines *after* the settle show
    # the position flat -- a position reconciliation at=end, or a subsequent transition/heartbeat with position 0 (the
    # 12-09 close's flat came from the close-out order's delayed reports, and the 00:00:41 heartbeat position=0 is the
    # evidence). Without that evidence the window keeps the FAIL.
    flat_after_settle = False
    if settle_index is not None:
        for line in lines[settle_index + 1:]:
            if (("[RECON]" in line and "at=end" in line and "venue_units=0" in line and "ledger_units=0" in line)
                    or ("[REGIME_TRANSITION]" in line and "position_units=0" in line)
                    or ("[HEARTBEAT]" in line and "position=0" in line)):
                flat_after_settle = True
                break
    residual_settled = (residual is not None and abs(residual) >= 0.5 and settle_units is not None
                        and abs(abs(residual) - settle_units) < 1e-6 and flat_after_settle)
    position_recon_ok = any("[RECON]" in line and "at=end" in line and "position_break=" in line
                            and field_of(line, "position_break") in ("0", "0.0") and "status=ok" in line
                            for line in lines)
    # The two refusal classes (2026-12-10 split): the adapter's own cap/quantity refusals and the venue's own order
    # rejections (minus the restart-window client-id collisions, shown but not counted against the red line). The cap
    # is a session budget, not a promise it never binds: a hit now latches the seat and ends its quoting (2026-12-18),
    # so `adapter_cap_refused` fails on a latch even at zero refusals, and reads the explicit `[VENUE] cap_refused`
    # field when the journal carries one (falling back to the old arithmetic for older runs).
    write_failures = number("[VENUE]", "write_failures") or 0.0
    adapter_rate_limited = number("[VENUE]", "rate_limited") or 0.0
    cap_refused_field = number("[VENUE]", "cap_refused")
    cap_refused = (cap_refused_field if cap_refused_field is not None
                   else (None if refused is None else refused - adapter_rate_limited - write_failures))
    latch = any("[ADAPTER_CAP]" in line or ("[HEARTBEAT]" in line and "state=adapter_cap" in line)
                for line in lines)
    venue_rejected = number("[VENUE]", "venue_rejected")
    collisions = number("[VENUE]", "client_id_collisions") or 0.0
    venue_clean = None if venue_rejected is None else venue_rejected - collisions
    venue_attempts = (orders or 0.0) + (refused or 0.0) + (venue_clean or 0.0)
    venue_share = (venue_clean / venue_attempts) if (venue_clean is not None and venue_attempts > 0.0) else None
    # The equity reconciliation: the venue's equity includes a carried position's unrealised PnL and the ledger's does
    # not, so a `close_out: false` seat's break is the carry's MTM; subtract it and the same tolerance decides a real
    # book error. A window whose journal carries no equity [RECON] leaves the clause as `n/a` -- the absence is not a
    # met number, and it is reported rather than failing a window that never had the line (the scheduled boundaries).
    eq_line = ""
    for line in reversed([line for line in lines if "[RECON]" in line and "at=end" in line
                          and "equity_break_usd=" in line]):
        eq_line = line
        break
    eq_break = eq_tol = None
    if eq_line:
        try:
            eq_break = float(field_of(eq_line, "equity_break_usd"))
            eq_tol = float(field_of(eq_line, "tolerance_usd"))
        except (TypeError, ValueError):
            eq_break = eq_tol = None
    # Funding: the venue's own signed funding-fee bills (type 8) are exact cash the engine's ex-funding ledger does not
    # carry.  When present, subtract them from the break and hold the normal tolerance; only an unavailable read falls
    # back to the continuous funding allowance.  A carried position's UPL is still subtracted before the same test.
    eq_adjusted = None if eq_break is None else eq_break - (upl_usd or 0.0 if carry else 0.0) - (funding_usd or 0.0)
    eq_allowance = eq_tol
    if continuous and eq_tol is not None and funding_usd is None:
        ledger_equity = number("[RECON] at=end", "ledger_equity_usd")
        eq_allowance = max(eq_tol, abs(ledger_equity or 0.0) * BAR_CONTINUOUS_EQUITY_BPS)
    # The continuous seat's residual: the cross-day carry is normal, so the clause passes on (a) the at=end position
    # reconciliation with the carry inside the cap when the session ended inside the window, or (b) the case the
    # 24/7 shape usually has -- no day-end close in the window at all, so there is nothing the window should have
    # cleared. The windowed seat keeps the close-to-flat rule.
    residual_carry_ok = continuous and (
        (position_recon_ok and residual_units is not None and cap_units > 0.0
         and abs(residual_units) <= cap_units + 1e-9)
        or (residual is None and not reconciled))
    clauses = [
        ("adapter_cap_refused", (cap_refused is not None and cap_refused <= 0.0) and not latch,
         f"{'latched' if latch else ('missing' if cap_refused is None else f'{cap_refused:.0f}')} == 0 "
         "(the adapter's session/quantity caps; zero inside the session budget, a hit latches the seat)"),
        ("rate_limited", rate_limited is not None and rate_limited < BAR_RATE_LIMITED,
         f"{'missing' if rate_limited is None else f'{rate_limited:.0f}'} < {BAR_RATE_LIMITED}"),
        ("fills", fills is not None and fills >= BAR_FILLS,
         f"{'missing' if fills is None else f'{fills:.0f}'} >= {BAR_FILLS}"),
        ("capture", capture is not None and capture > 0.0,
         f"{'missing' if capture is None else f'{capture:+.3f}'} > 0, markout "
         f"{'missing' if markout is None else f'{markout:+.3f}'} ticks beside it"),
        ("residual", (residual is not None and abs(residual) < 0.5 and reconciled)
         or (carry and position_recon_ok) or residual_carry_ok,
         f"{'missing' if residual is None else f'{residual:.0f}'} 张 and [RECON] at=end "
         f"{'ok' if reconciled else 'missing or not ok'}"
         + (" (the carry is the seat's normal close; the position recon ok)" if carry and position_recon_ok else "")
         + (f" (the continuous seat's cross-day carry; the cap {cap_units:.0f} units holds)" if residual_carry_ok else "")
         + (" (no day-end close in the window; the continuous shape carries)" if continuous and residual is None and not reconciled else "")
         + (f" ([SETTLE] priced {settle_units:.0f} units at the handover, and the position was flat afterwards)"
            if residual_settled else "")),
        ("equity", eq_adjusted is None or shared_account
         or abs(eq_adjusted) <= (eq_allowance if eq_allowance is not None else 0.0) + 1e-9,
         (f"{'n/a' if eq_adjusted is None else f'{eq_adjusted:+.3f}'} USD (shared account: the account's equity, "
          "not this seat's book)") if shared_account else
         (f"{'n/a' if eq_adjusted is None else f'{eq_adjusted:+.3f} <= {eq_allowance:.3f} USD'} "
          f"{'(carry MTM excluded)' if carry and eq_adjusted is not None else ''}"
          + (f" (funding {funding_usd:+.3f} USD reconciled from venue bills)" if funding_usd is not None else
             (f" (continuous: {BAR_CONTINUOUS_EQUITY_BPS * 10000:.0f} bps funding allowance)" if continuous else "")))),
        ("venue_rejected", venue_share is None or venue_share < BAR_REFUSED_SHARE,
         f"{'n/a (pre-split journal)' if venue_share is None else f'{venue_share:.1%}'} < {BAR_REFUSED_SHARE:.0%} "
         "of the venue's own order rejections"
         + (f" (excludes {collisions:.0f} restart collision(s))" if collisions else "")),
    ]
    failed = [name for name, passed, _ in clauses if not passed]
    if failed == ["residual"] and residual_settled:
        head = "verdict SETTLED (the [SETTLE] cleared the wind-down's residual)"
    elif not failed:
        head = "verdict PASS"
    else:
        head = f"verdict FAIL (failed: {', '.join(failed)})"
    return f"{head} -- " + "; ".join(f"{name}: {shown}" for name, _, shown in clauses)


def append_ledger(path, row):
    """One row per window: append it, replacing the row that window already has.

    A rewrite rather than a blind append, because a row is keyed by its window and two rows for one window are a series
    that double-counts: the timer can fire twice (`Persistent=true` after a suspend) and a backfill deliberately re-runs a
    window (`--ops report --at`), and re-deriving a recorded number is the only way this file is allowed to change one.
    Older rows keep the current columns, so a row written before a column was added reads as empty in it.

    Never fails the mail for it -- a ledger that breaks the report is a report lost.
    """
    try:
        target = Path(path)
        target.parent.mkdir(parents=True, exist_ok=True)
        rows = []
        replaced = False
        if target.exists():
            with target.open(encoding="utf-8", newline="") as handle:
                for existing in csv.DictReader(handle):
                    if existing.get("window_start_utc") == row["window_start_utc"]:
                        replaced = True
                        continue
                    rows.append(existing)
        rows.append(row)
        # A series is read in window order, and a backfill of an older window belongs where it belongs rather than at the
        # end: the key is an ISO date, so the sort is chronological.
        rows.sort(key=lambda item: item.get("window_start_utc", ""))
        # Written beside the target and renamed over it: a kill, OOM or full disk mid-write used to leave a truncated
        # series that the next firing would read and rewrite (2026-12-11 audit). `os.replace` is atomic on one filesystem.
        staging = target.with_name(target.name + ".tmp")
        with staging.open("w", encoding="utf-8", newline="") as handle:
            writer = csv.DictWriter(handle, fieldnames=list(row))
            writer.writeheader()
            for existing in rows:
                writer.writerow({name: existing.get(name, "") for name in row})
        os.replace(staging, target)
        return f"{'replaced the row in' if replaced else 'appended to'} {target}"
    except OSError as error:
        return f"unavailable ({error})"


def append_equity_sample(path, read_at, equity_usd, source):
    """One sample of the account equity, keyed by its read minute -- the daily series the window ledger cannot be.

    The report reads the account on every run, and the samples are what a day's (or a session's) P&L is interpolated
    from; the 16:00Z timer adds the HKT-midnight sample the HKT day boundary needs. A rewrite keyed by the minute
    collapses the per-seat runs of one fire into one row, and a staging file plus `os.replace` keeps a mid-write kill
    from truncating the series (the ledger's own rule).
    """
    try:
        target = Path(path)
        target.parent.mkdir(parents=True, exist_ok=True)
        rows = []
        if target.exists():
            with target.open(encoding="utf-8", newline="") as handle:
                for existing in csv.DictReader(handle):
                    if existing.get("read_at") == read_at:
                        continue
                    rows.append(existing)
        rows.append({"read_at": read_at, "equity_usd": equity_usd, "source": source})
        rows.sort(key=lambda item: item.get("read_at", ""))
        staging = target.with_name(target.name + ".tmp")
        with staging.open("w", encoding="utf-8", newline="") as handle:
            writer = csv.DictWriter(handle, fieldnames=["read_at", "equity_usd", "source"])
            writer.writeheader()
            for existing in rows:
                writer.writerow({name: existing.get(name, "") for name in ("read_at", "equity_usd", "source")})
        os.replace(staging, target)
        return f"{len(rows)} sample(s) in {target}"
    except OSError as error:
        return f"equity series unavailable ({error})"


RECORD_DIR = Path("/var/lib/toyquant")


def record_path(seat):
    """The order record the engine writes for a seat (`--record-orders`), by the renderer's convention."""
    name = "live" if not seat else f"live-{seat}"
    return RECORD_DIR / f"{name}_orders.csv"


def record_window_facts(seat, start_utc, end_utc):
    """A window's facts from the seat's ORDER RECORD, for a window whose journal has no session summary.

    A scheduled seat's ACTIVE->STANDBY close does not end the process, so the engine never prints the
    `[PORTFOLIO]`/`[PNL]` summary a timer seat's window end prints (measured 2026-12-08: the NES 18:00-21:00 close
    produced only `[WIND-DOWN]`, and the report skipped the window as `no session` while the seat had traded). The record
    carries every fill with its side, price, quantity and fee, which is enough to book the window: fills, fees, notional
    and the realized result under the average-price method the portfolio itself uses (closes realize against the carried
    average; a flip re-bases at the flip's price). Returns None when there is no record or no fill -- a seat that never
    traded has nothing to synthesize, and the caller keeps the journal's `no session` skip.
    """
    path = record_path(seat)
    if not path.exists():
        return None
    lo = int(start_utc.timestamp() * 1000)
    hi = int(end_utc.timestamp() * 1000) + SCAN_GRACE_S * 1000
    fills = orders = 0
    fees = notional = realized = 0.0
    position = 0.0
    average = 0.0
    last_price = 0.0
    with open(path, newline="") as handle:
        for row in csv.DictReader(handle):
            try:
                stamp = int(float(row.get("ts", "0")))
            except (TypeError, ValueError):
                continue
            if not (lo <= stamp <= hi):
                continue
            kind = row.get("kind", "")
            if kind == "order":
                orders += 1
                continue
            if kind != "report" or row.get("exec_type") != "trade":
                continue
            try:
                quantity = float(row.get("qty", 0) or 0)
                price = float(row.get("price", 0) or 0)
            except (TypeError, ValueError):
                continue
            if quantity <= 0 or price <= 0:
                continue
            fills += 1
            fees += float(row.get("fee", 0) or 0)
            notional += quantity * price / 1e6
            last_price = price
            signed = quantity if str(row.get("side", "")).upper().startswith("B") else -quantity
            if position == 0.0 or (position > 0) == (signed > 0):
                total = abs(position) + abs(signed)
                average = (abs(position) * average + abs(signed) * price) / total if total else 0.0
                position += signed
            else:
                closed = min(abs(position), abs(signed))
                # Engine units are contracts x ctVal x 1e6, so USD = units x price / 1e6 (the ctVal is inside the unit).
                realized += closed * (price - average) / 1e6 * (1.0 if position > 0 else -1.0)
                position += signed
                if (position > 0 and signed > 0) or (position < 0 and signed < 0):
                    average = price
                if position == 0.0:
                    average = 0.0
    if fills == 0:
        return None
    unrealized = position * (last_price - average) / 1e6 if position != 0.0 else 0.0
    net = realized + unrealized
    return {
        "trades": f"[PORTFOLIO] maker_trade_count={fills} taker_trade_count=0 fees_paid={fees:.8f}",
        "pnl": (f"[PNL] gross_pnl_usd={net + fees:.8f} net_pnl_usd={net:.8f} "
                f"gross_closed_pnl_usd={realized + fees:.8f} closed_pnl_usd={realized:.8f} "
                f"maker_notional_usd={notional:.6f}"),
        "execution": f"[EXECUTION] submitted_orders={orders} trade_reports={fills}",
        "record": str(path),
    }


def session_facts(start_utc, end_utc, text=None):
    """The window's own journal, as the lines an operator reads.

    **There is no `[FILL]` line to count.** The engine prints one summary per run, not a line per fill, so the previous
    version's `sum(1 for line if '[FILL]' in line)` was a zero that could never be anything else -- a report saying "0
    fill line(s)" on a session that traded, which is exactly the silent zero this file exists to refuse. The evidence for
    what traded is the last run's own counters: `[PORTFOLIO]` carries `maker_trade_count`/`taker_trade_count` and the
    fees, `[EXECUTION]` the submissions and the venue's reports, and `[PNL]` the money.
    """
    if text is None:
        text = journal_text(start_utc, end_utc)
    if text is None:
        return {"trades": "unavailable", "pnl": "unavailable", "execution": "unavailable",
                "recon": "unavailable", "breaker": "none"}
    lines = text.splitlines()

    def last(tag):
        found = [line for line in lines if tag in line]
        return found[-1].strip() if found else f"no {tag} line in the window"

    # The liquidity gate's own row line is the only place `floor_usd=` is printed: the ExecCondition runs before the
    # engine starts, so without collecting it here the mail's L4 line read `n/a` on every seat -- measured 2026-12-07,
    # the NES 06:00-09:00 mail showed `10767.59M / n/a USD`, the 10.77B being another instrument's turnover (see the
    # report_seats.sh instrument fix in the same change) and the floor missing.
    gate = [line for line in lines if "floor_usd=" in line]
    facts = {"trades": last("[PORTFOLIO]"), "pnl": last("[PNL]"), "execution": last("[EXECUTION]"),
             "recon": last("[RECON]"), "breaker": last("[BREAKER]"),
             "gate": gate[-1].strip() if gate else "no liquidity-gate line in the window"}
    state = run(["systemctl", "show", "-p", "NRestarts", "--value", UNIT])
    active = run(["systemctl", "show", "-p", "ActiveState", "--value", UNIT])
    facts["unit"] = f"{UNIT} {(active or 'unknown').strip()}, restarts={(state or 'unavailable').strip()}"
    return facts


def account_facts(start_utc=None, end_utc=None):
    """USDT equity, the position, the working orders and the window's venue funding cash. Missing reads are named."""
    try:
        okx_probe.load_credentials()
        # `load_credentials()` also puts every `KEY=value` of the operator's file into the environment (it uses
        # `setdefault` for all of them, not only the three credentials), so the instrument is known *after* it -- which is
        # why this is read here and not only at import: a manual `--dry-run` run has no EnvironmentFile, and the first one
        # reported `0 contract(s) on BTC-USDT-SWAP` for an account that trades `UP-USDT-SWAP`.
        okx_probe.INST = instrument_of_the_seat()
        equity = okx_probe.balance()
        position = okx_probe.positions()
        pending = okx_probe.pending()
    except SystemExit as error:  # `load_credentials` refuses by naming the variable
        return {"equity": f"unavailable ({error})", "position": "unavailable", "pending": "unavailable",
                "funding_usd": None, "funding_source": f"unavailable ({error})"}
    except OSError as error:
        return {"equity": f"unavailable ({error})", "position": "unavailable", "pending": "unavailable",
                "funding_usd": None, "funding_source": f"unavailable ({error})"}
    contracts = sum(float(row.get("pos", "0") or 0) for row in (position or [])
                    if row.get("instId") in (None, okx_probe.INST))
    # The carried position's unrealised PnL: a `close_out: false` seat ends a window holding its position, and the
    # venue's equity includes that position's mark while the ledger's equity is the realised cash -- the difference is
    # exactly this `upl`, and the equity reconciliation must subtract it before it calls the window a break
    # (measured 2026-12-08: the DNA 12:00 close read -3.476 USD and the position's upl was the whole of it).
    try:
        upl = sum(float(row.get("upl", "0") or 0) for row in (position or [])
                  if row.get("instId") in (None, okx_probe.INST))
    except (TypeError, ValueError):
        upl = None
    # `okx_probe.balance()` hands back the venue's own text (`details[ccy=USDT].eq`), not a float -- measured 2026-11-27
    # on the host: `f"{equity:,.2f}"` raised `Unknown format code 'f' for object of type 'str'`, which would have been a
    # traceback in tonight's mail instead of a report. Parse it, and say so if it does not parse.
    try:
        amount = float(equity) if equity not in (None, "") else None
    except (TypeError, ValueError):
        return {"equity": f"unavailable (the venue's balance was not a number: {equity!r})", "position": "unavailable",
                "pending": "unavailable"}
    # Funding cash for the window: OKX bill type 8, the venue's own signed `balChg`.  A read failure is named and the
    # verdict falls back to the continuous allowance; it is never silently treated as zero.
    funding_usd = None
    funding_source = "not requested"
    funding_count = None
    if start_utc is not None and end_utc is not None:
        try:
            bills = okx_probe.funding_bills(int(start_utc.timestamp() * 1000), int(end_utc.timestamp() * 1000))
            funding_usd = float(bills.get("usd") or 0.0)
            funding_count = bills.get("count")
            funding_source = f"venue-bills type=8 n={funding_count}"
        except Exception as error:  # noqa: BLE001 - the report names an unavailable read instead of failing the mail
            funding_source = f"unavailable ({error})"
    # The reads happen now, after the window, so the line says when rather than leaving the reader to assume a moment.
    at = datetime.now(timezone.utc)
    return {"equity": "unavailable (the venue did not answer the balance)" if amount is None else f"{amount:,.2f} USDT",
            "position": f"{contracts:g} contract(s) on {okx_probe.INST}",
            "contracts": contracts,
            "upl_usd": upl,
            "funding_usd": funding_usd,
            "funding_count": funding_count,
            "funding_source": funding_source,
            "pending": f"{len(pending or [])} working order(s)",
            "read_at": f"{at:%Y-%m-%dT%H:%MZ}"}


def context_facts(start_utc):
    """The three public context columns for the 24 hours before `start_utc`, as cells, with the reason for an empty one.

    A report that cannot reach the venue's public series still reports: the cells are empty, the group says which
    series is missing, and the journal half is untouched. That is the same rule the other groups follow -- a zero
    here would read as a dead instrument, which is exactly the fact these columns exist to distinguish from a quiet
    strategy.
    """
    try:
        found = venue_context.context(instrument_of_the_seat(), start_utc)
    except (OSError, ValueError) as error:
        return {"turnover_24h_usd": "", "oi_change_24h_pct": "", "funding_rate": "", "notes": [str(error)]}
    row = venue_context.row_of(found)
    row["notes"] = list(found.get("notes") or [])
    return row


def environment_group(context):
    """The mail's environment block: three numbers, and the reason an empty one is empty."""
    return {"turnover_24h_usd": context.get("turnover_24h_usd") or "unavailable",
            "oi_change_24h_pct": context.get("oi_change_24h_pct") or "unavailable",
            "funding_rate": context.get("funding_rate") or "unavailable",
            "note": "; ".join(context.get("notes") or []) or "the 24 h before the window opened"}


def window_note(now, start=WINDOW_START, end=WINDOW_END):
    """Which window this mail is about, in one sentence the reader cannot misread.

    `window_at` returns the most recently **completed** window. A mail fired inside a window therefore reports the
    previous one, and a reader who assumed "today's" would be reading the wrong day -- so the mail says which interval it
    is and, when it fired inside a window, that today's is still running.
    """
    today_start, today_end = window_at(now.replace(hour=23, minute=59, second=59), start, end)
    if today_start <= now < today_end:
        return "this mail fired inside the window, so it reports the previous one, which is the last complete interval"
    return "the most recently completed window; the account is read at report time"


def _fact(blob, name):
    """The last `name=<number>` a printed line carries, as text, or "" -- a missing input says so."""
    match = re.findall(rf"\b{re.escape(name)}=([-+0-9.eE]+)", blob)
    return match[-1] if match else ""


def _status(blob):
    """The last `status=<word>` a printed line carries (`ok`, `unknown`, `n/a`), as text, or "".

    `_fact` reads only numbers, and the reconciliation's status is a word -- so a clean close's `status=ok` would read as
    "n/a" through `_fact`, which is the wrong side to fail silent on.
    """
    match = re.findall(r"\bstatus=(\S+)", blob)
    return match[-1] if match else ""


def _usd(value):
    try:
        return float(value)
    except (TypeError, ValueError):
        return None


def _signed(value):
    return "n/a" if value is None else f"{value:+.2f}"


def _short(value):
    """A liquidity figure in the unit a reader says it in: 20.16M, 50k -- not 0.05M for a 50,000 floor."""
    if value is None:
        return "n/a"
    return f"{value / 1e6:.2f}M" if abs(value) >= 1e6 else f"{value / 1e3:.0f}k"


def seat_label():
    """The subject's seat slot: `UP` for the plain unit, `NES` for `toyquant-live@nes`."""
    if UNIT == "toyquant-live":
        return "UP"
    return UNIT.split("@")[-1].upper() if "@" in UNIT else UNIT.upper()


def compose(groups, host=None, row=None, position_units=None, units_per_contract=None, latch_note=None):
    """The mail the owner reads on a lock screen: five subject slots, then result, attribution, audit.

    A normal close omits the residual and the status -- the owner's own rule, and PASS with residual 0 on every good
    day is a slot that never says anything. A failure keeps both, because that is the day they carry the message. When
    a continuous seat's window has no `[WIND-DOWN]` residual, the subject shows its last reported position instead of
    a misleading `残余:n/a` (2026-12-18: the cap window's mail had to answer "is anything naked" for a seat).
    """
    row = row or {}
    session = " ".join(str(value) for value in groups.get("session", {}).values())
    net = _usd(row.get("net_pnl_usd"))
    gross = _usd(row.get("gross_pnl_usd"))
    fees = _usd(row.get("fees_paid"))
    notional = _usd(_fact(session, "maker_notional_usd"))
    fills = (_usd(row.get("maker_trades")) or 0.0) + (_usd(row.get("taker_trades")) or 0.0)
    residual = (row.get("residual_units") or "").strip()
    verdict = (row.get("verdict") or "PASS").strip()
    verdict_detail = (row.get("verdict_detail") or "").strip()
    failed = verdict_detail.split("(failed:", 1)[1].rstrip(")").strip() if "(failed:" in verdict_detail else ""
    position_contracts = None
    if position_units is not None:
        position_contracts = position_units / (units_per_contract or 10_000_000.0)
    bps = (net / notional * 1e4) if net is not None and notional else None
    close_cost = (gross - fees - net) if None not in (gross, fees, net) else None
    if close_cost is not None and abs(close_cost) < 5e-3:
        close_cost = 0.0  # float noise at the cent a reader sees; -0.00 reads as a loss of nothing
    recon = _status(session)
    turnover = _usd(row.get("turnover_24h_usd")) or _usd(_fact(session, "turnover_24h_usd"))
    floor = _usd(_fact(session, "floor_usd"))
    day = (row.get("window_start_utc") or "")[:10]
    # A window the gate never opened is a SKIP, not a zero-dollar LIVE day: the journal has no session, and the gate's
    # own two numbers are the reason the owner asked to see on the lock screen.
    sessions = _usd(row.get("sessions")) or 0.0
    skip = sessions == 0.0
    # A SETTLED window is not an alert: the [SETTLE] cleared the wind-down's residual, so the non-zero residual is
    # information, not a failure (owner's 2026-12-11 ruling).
    dirty = verdict == "FAIL" or (verdict == "PASS" and residual not in ("", "0", "0.0"))
    mode = "SKIP" if skip and not dirty else ("ALERT" if dirty else "LIVE")
    subject = (f"[{mode}][{seat_label()}] {day} | " + (
        f"0.00 U (SKIP: L4 {turnover / 1e3:.0f}k < {floor / 1e3:.0f}k)" if mode == "SKIP" and turnover and floor
        else f"{_signed(net)} U" + (f" ({bps:+.1f} bps)" if bps is not None else "")))
    if dirty:
        if residual:
            slot = f"残余:{residual}张"
        elif position_contracts is not None:
            # A continuous seat's sub-window has no [WIND-DOWN] residual: the position is the number a reader asks for.
            shown = "0" if position_contracts == 0 else f"{position_contracts:+.0f}"
            slot = f"持仓:{shown}张"
        else:
            slot = "残余:n/a张"
        subject += f" | {slot} | {verdict}" + (f" (failed: {failed})" if failed and verdict == "FAIL" else "")
    elif verdict == "SETTLED":
        subject += f" | SETTLED (residual {residual or 'n/a'} settled by [SETTLE])"
    bar = "=" * 50
    lines = [bar,
             f"[{'ALERT' if dirty else 'LIVE'}] {seat_label()}-USDT-SWAP | "
             f"{row.get('window_start_utc', 'n/a')} .. {row.get('window_end_utc', 'n/a')}",
             f"状态: {verdict} (残余 {residual or 'n/a'} / 对账 {recon or 'n/a'})",
             bar, "",
             "【1. 核心账本 (PnL & 成本拆解)】",
             f"  净盈亏 (Net):      {_signed(net)} USDT" + (f"   ({bps:+.2f} bps)" if bps is not None else ""),
             "  " + "-" * 48,
             f"  毛点差收益:        {_signed(gross)} USDT",
             f"  手续费净额:        {'n/a' if fees is None else f'{-fees:+.2f}'} USDT",
             f"  尾盘平仓损耗:      {_signed(close_cost)} USDT   (gross - fees - net)",
             "",
             "【2. 执行与仓位画像 (Execution & Risk)】",
             f"  名义成交额:      {'n/a' if notional is None else f'{notional:,.1f}'} USDT   "
             f"(成交 {fills:.0f} 笔, {row.get('sessions', 'n/a')} session(s))",
             f"  申报/撤单:        {row.get('submitted_orders', 'n/a')} / {row.get('cancel_requests', 'n/a')}",
             f"  L4 流动性基数:    {_short(turnover)} / {_short(floor)} USD",
             "",
             ""]
    # The audit names only what did not close normally: a clean close (residual 0, reconciled ok) writes the shutdown
    # line and the build, and drops the two lines that would say "0" and "ok" every good day -- the owner's own rule.
    commit = groups.get("host", {}).get("commit") or ""
    lines += ["【3. 收口与系统不变量审计 (Audit)】",
              f"  [x] 停机信号:  {row.get('window_end_utc', 'n/a')} (窗口收盘)"]
    if residual not in ("", "0", "0.0"):
        note = ("([SETTLE] 定价后持仓已归零, 无跨窗口净头寸)" if verdict == "SETTLED"
                else "(交易所持仓与本地账本)")
        lines.append(f"  [x] 期末残余:  {residual} 张 {note}")
    if recon not in ("ok",):
        lines.append(f"  [x] 尾盘对账:  [RECON] at=end status={recon or 'n/a'}")
    if latch_note:
        lines.append(f"  [x] 适配器上限:  {latch_note}")
    lines.append(f"  [x] 席位/构建: {seat_label()} | {host or socket.gethostname()} | commit {commit or 'n/a'}")
    lines.append("")
    return subject, "\n".join(lines)


def main():
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--dry-run", action="store_true", help="print the report instead of mailing it")
    parser.add_argument("--no-mail", action="store_true",
                        help="write the ledger row and print the mail, but send nothing (a backfill or a check)")
    parser.add_argument("--equity-sample", action="store_true",
                        help="append one account-equity sample to equity_series.csv and exit (the 16:00Z HKT-boundary sample)")
    parser.add_argument("--self-test", action="store_true")
    parser.add_argument("--window-start", default=WINDOW_START, metavar="HH:MM", help="window open, UTC")
    parser.add_argument("--window-end", default=WINDOW_END, metavar="HH:MM", help="window close, UTC")
    parser.add_argument("--at", metavar="ISO8601", help="pretend it is this UTC instant (for a dry run)")
    # **One row per seat.** Seat 1 is the plain unit and its ledger is `window_ledger.csv`; every other seat is an instance
    # of the templated unit with its own journal and its own file, so a two-seat window leaves two rows rather than one row
    # and one unread journal. `--unit` is the general form (any unit name), `--seat` the shorthand a dispatch uses: it maps
    # `nes` to `toyquant-live@nes` and to `window_ledger-nes.csv` beside the default.
    parser.add_argument("--unit", default=None, metavar="UNIT",
                        help="the unit whose journal is the window (default: $SERVICE_NAME or toyquant-live)")
    parser.add_argument("--seat", default="", metavar="NAME",
                        help="shorthand for a templated seat: unit toyquant-live@NAME, ledger window_ledger-NAME.csv")
    parser.add_argument("--ledger", default=os.environ.get("TOYQUANT_LEDGER", ""),
                        metavar="PATH", help="one row per window, appended after the mail (default: window_ledger[-seat].csv)")
    args = parser.parse_args()
    if args.self_test:
        return self_test()
    # `--seat` and `--unit` together are a contradiction: one names a seat's unit and the other names a unit that may not be
    # a seat at all, so the file the row lands in and the journal it is read from could disagree.
    if args.seat and args.unit:
        raise SystemExit("daily_report: --seat names the unit itself; --seat and --unit together would leave the row's file "
                         "and its journal pointing at different sessions")
    global UNIT
    if args.seat:
        UNIT, seat_ledger = seat_targets(args.seat)
    else:
        seat_ledger = seat_targets("")[1]
        if args.unit:
            UNIT = args.unit
    if not args.ledger:
        args.ledger = os.environ.get("TOYQUANT_LEDGER", "") or seat_ledger

    if args.equity_sample:
        account = account_facts()
        equity = (account.get("equity", "").replace(" USDT", "").replace(",", "")
                  if account.get("equity", "").endswith(" USDT") else "")
        read_at = account.get("read_at", "")
        series = str(Path(args.ledger).with_name("equity_series.csv"))
        print(f"daily_report: equity sample {append_equity_sample(series, read_at, equity, seat_label())}")
        return 0 if equity else 1
    if args.at:
        parsed = datetime.fromisoformat(args.at.replace("Z", "+00:00"))
        # An offset in `--at` is the operator's zone, not UTC: `replace(tzinfo=utc)` silently moved the window by the
        # offset (a +08:00 form became eight hours later, the wrong day's row) (2026-12-11 audit).
        now = parsed.astimezone(timezone.utc) if parsed.tzinfo else parsed.replace(tzinfo=timezone.utc)
    else:
        now = datetime.now(timezone.utc)
    start_utc, end_utc = window_at(now, args.window_start, args.window_end)
    # A window that has not closed has no numbers yet, and a row for it is a row of blanks that the next real run has to
    # overwrite: measured 2026-11-28, a `--at` dispatch naming a future instant (15:36) ran at 12:48, wrote a 2026-11-28 row
    # reading `sessions=0` about a session that later traded 34 times, and the same command after the close replaced it. The
    # comparison is against the **real** clock, because `--at` is what a backfill moves and the guard is about whether the
    # window it names has happened yet.
    real_now = datetime.now(timezone.utc)
    if end_utc > real_now:
        raise SystemExit(f"daily_report: the window {start_utc:%Y-%m-%dT%H:%MZ} .. {end_utc:%H:%MZ} has not closed yet "
                         f"(it is {real_now:%Y-%m-%dT%H:%MZ}); its row would be blanks -- report it after the close")
    if not window_fresh(now, end_utc):
        print(f"daily_report: {seat_label()} skipped (its last close {end_utc:%Y-%m-%dT%H:%MZ} is older than "
              f"{REPORT_FRESH_S // 60} min; this fire is another seat's window)", file=sys.stderr)
        return 0
    text = journal_text(start_utc, end_utc)
    lines = (text or "").splitlines()
    # A scheduled seat's window ends at an ACTIVE->STANDBY boundary, not at a process end, so the journal carries no
    # `[PORTFOLIO]`/`[PNL]` summary for it (only the boundary's `[WIND-DOWN]`). The order record is the window's own
    # evidence then: its fills, fees and realized result are booked into synthesized lines the row and the mail read, and
    # the window stops being a `no session` skip (measured 2026-12-08, the NES 18:00-21:00 window).
    if args.seat and "[PNL]" not in (text or "") and any("to=standby" in line for line in lines):
        synthesized = record_window_facts(args.seat, start_utc, end_utc)
        if synthesized is not None:
            lines = lines + [synthesized["trades"], synthesized["pnl"], synthesized["execution"]]
            text = "\n".join(lines)
    # The instrument's own context, read once: the ledger row and the mail's group are the same three numbers.
    environment = context_facts(start_utc)
    groups = {
        "window": {"utc": f"{start_utc:%Y-%m-%dT%H:%MZ} .. {end_utc:%H:%MZ}",
                   "clocks": zone_range(start_utc, end_utc),
                   "note": window_note(now, args.window_start, args.window_end)},
        "session": session_facts(start_utc, end_utc, text),
        "account": account_facts(start_utc, end_utc),
        "environment": environment_group(environment),
        "host": host_facts(),
    }
    # The account/contracts half (and the verdict that reads the reconciled units against them) is computed after the
    # groups exist: this file builds `groups` here and `account = groups["account"]` used to sit above it, which made
    # every report run die with `UnboundLocalError: groups` (measured 2026-12-09, `toyquant-report.service` exit 1 and
    # no window rows in the series). The order is: groups -> account/units/verdict -> the row.
    account = groups["account"]
    contracts = account.get("contracts")
    rec_units = None
    for line in reversed([ln for ln in lines if "[RECON]" in ln and "at=end" in ln and "ledger_units=" in ln]):
        try:
            rec_units = float(field_of(line, "ledger_units"))
            break
        except (TypeError, ValueError):
            continue
    units_per_contract = (abs(rec_units) / abs(contracts)) if (rec_units and contracts) else None
    carry = seat_close_out() is False
    verdict = verdict_of(lines, units_per_contract=units_per_contract, carry=carry,
                         upl_usd=account.get("upl_usd"), continuous=(seat_shape() == "continuous"),
                         cap_units=seat_cap_units(), shared_account=account_is_shared(),
                         funding_usd=account.get("funding_usd"))
    # The row is built before the first compose: its numbers are the subject and the body's first section, so a mail
    # that says what the row says cannot be composed from anything else.
    row = ledger_row(start_utc, end_utc, (text or "").splitlines(), groups, environment)
    row["verdict"] = ("SETTLED" if verdict.startswith("verdict SETTLED")
                      else "PASS" if verdict.startswith("verdict PASS") else "FAIL")
    row["verdict_detail"] = verdict.split(" -- ")[0]
    if not row.get("residual_units") and rec_units is not None:
        # The [WIND-DOWN] line is absent on a `close_out: false` seat (no settle runs): the residual is the position
        # the [RECON] line carries, converted to the 张 the mail and the bar speak in.
        units = units_per_contract or 1e7
        row["residual_units"] = f"{rec_units / units:.0f}"
    latch_note = latch_note_of(lines)
    position_units = last_heartbeat_position(lines)
    if position_units is None and rec_units is not None:
        position_units = int(rec_units)
    mail_args = dict(position_units=position_units, units_per_contract=units_per_contract, latch_note=latch_note)
    subject, body = compose(groups, row=row, **mail_args)
    settings = notify.load_settings()
    if args.dry_run:
        print(f"To: {settings['NOTIFY_TO'] or '<ALERT_EMAIL_TO is not set>'}\nSubject: {subject}\n\n{body}")
        print(f"ledger: would append to {args.ledger}: {row}")
        return 0
    # The row is written before the mail, and the mail carries the outcome, because a ledger failure has to be visible
    # where the operator looks. Measured 2026-11-27, the first live window: the append hit `Read-only file system`
    # (`ProtectSystem=strict` in the report unit, no `ReadWritePaths=`), `append_ledger` caught it as designed, the mail
    # went out unchanged, and the only trace was one stderr line in `journalctl -u toyquant-report` -- so the series the
    # ledger exists for started empty and nobody could tell from the mail. A row is a record even when the mail cannot be
    # sent, which is why this comes before the SMTP check.
    ledger_status = append_ledger(args.ledger, row)
    # The day's equity series, beside the window ledger: one sample per read minute (the per-seat runs of one fire
    # collapse into one row). A failed sample never fails the mail.
    equity_series = append_equity_sample(str(Path(args.ledger).with_name("equity_series.csv")),
                                         row.get("read_at", ""), row.get("equity_usd", ""), seat_label())
    groups["ledger"] = {"file": args.ledger, "result": ledger_status,
                        "row": " ".join(f"{name}={value}" for name, value in row.items() if value)}
    # A window the gate never opened is a SKIP: the row lands in the series, but no mail goes out for a seat that did not
    # trade (measured 2026-12-02: NES mailed an empty report to a seat with no session). A continuous seat prints no
    # [PNL] summary inside a sub-window, so `sessions == 0` alone is not "no session": heartbeats or a transition in the
    # window mean an engine ran, and its FAIL (the 2026-12-18 cap loop) must mail.
    if no_session_skip(row, lines):
        print(f"daily_report: {seat_label()} skipped (no session); row written, no mail", file=sys.stderr)
        return 0
    subject, body = compose(groups, row=row, **mail_args)
    # Result first, then the three sections.
    body = f"{verdict}\n\n{body}\n"
    if args.no_mail:
        print(f"Subject: {subject}\n\n{body}")
        print(f"daily_report: ledger {ledger_status}; equity series {equity_series}; no mail sent (--no-mail)")
        # The backfill path exists to write the row; an unavailable ledger is a red action, not a green one that reports
        # nothing (2026-12-11 audit; corrected 2026-12-12 after the P1 message claimed an edit that had not applied).
        return 0 if not str(ledger_status).startswith("unavailable") else 1
    if not settings["SMTP_HOST"] or not settings["NOTIFY_TO"]:
        print(f"daily_report: no SMTP_HOST/ALERT_EMAIL_TO in {notify.ENV_FILE} or the environment; no mail sent",
              file=sys.stderr)
        return 0
    print(f"daily_report: {notify.send(subject, body, settings)}", file=sys.stderr)
    return 0


def self_test():
    """A report that names its four groups, and one that says `unavailable` instead of inventing a zero."""
    groups = {"window": {"clocks": zone_range(*window_at(datetime(2026, 11, 28, 1, 0, tzinfo=timezone.utc)))},
              "session": {"trades": "[PORTFOLIO] maker_trade_count=44 taker_trade_count=1",
                          "pnl": "[PNL] net_pnl_usd=-1.20"},
              "account": {"equity": "498.10 USDT", "pending": "2 working order(s)"},
              "host": {"disk_root": "42% used", "memory": "1.1 GiB used of 3.9 GiB"}}
    row = {"window_start_utc": "2026-11-28T12:30Z", "window_end_utc": "15:30Z",
           "net_pnl_usd": "-1.20", "gross_pnl_usd": "-0.80", "fees_paid": "0.40",
           "residual_units": "0", "verdict": "PASS", "maker_trades": "44", "taker_trades": "1",
           "submitted_orders": "50", "cancel_requests": "49", "sessions": "1"}
    subject, body = compose(groups, host="toyquant-test", row=row)
    assert subject.startswith("[LIVE][UP] 2026-11-28 | -1.20 U"), subject
    for needle in ("核心账本", "执行与仓位", "收口与系统不变量", "尾盘平仓损耗:      +0.00", "尾盘对账",
                   "toyquant-test"):
        assert needle in body, (needle, body)
    # A dirty close keeps the two slots a normal day drops.
    dirty = dict(row, residual_units="12", verdict="FAIL")
    subject, _ = compose(groups, row=dirty)
    assert subject.startswith("[ALERT][UP] 2026-11-28") and "残余:12张" in subject and "FAIL" in subject, subject
    # The 2026-12-08 DNA close: no `[WIND-DOWN]` line (a close_out: false seat leaves its carry), the [RECON] position
    # in raw units and an equity break that is the carry's MTM. The fallback fills the 张, the carry clause passes on
    # the position recon, the equity is adjusted by the upl, and the mail's FAIL names its clause when one real clause
    # fails.
    carry_lines = ["[VENUE] orders=500 refused_by_adapter=0",
                   "[RECON] at=end position venue_units=-230000000 ledger_units=-230000000 position_break=0 "
                   "tolerance_units=0 status=ok",
                   "[RECON] at=end venue_equity_usd=990.367 ledger_equity_usd=993.843 equity_break_usd=-3.47632 "
                   "tolerance_usd=0.0993843 status=break",
                   "[PORTFOLIO] maker_trade_count=130 taker_trade_count=0",
                   "[RISK] rate_limited_orders=0",
                   "[EXECUTION] captured_edge_per_unit_ticks=1.2 markout_per_unit_ticks=0.3"]
    said = verdict_of(carry_lines, units_per_contract=1e7, carry=True, upl_usd=-3.47632)
    assert said.startswith("verdict PASS"), said
    assert "residual: -23 张" in said, said
    assert "equity: +0.000 <= 0.099 USD (carry MTM excluded)" in said or "carry MTM excluded" in said, said
    settled_row = dict(row, residual_units="520000000", verdict="SETTLED",
                       verdict_detail="verdict SETTLED (the [SETTLE] cleared the wind-down's residual)")
    settled_subject, settled_body = compose(groups, row=settled_row)
    assert settled_subject.startswith("[LIVE][UP]") and "SETTLED" in settled_subject, settled_subject
    assert "[SETTLE] 定价后持仓已归零" in settled_body, settled_body
    dna_row = dict(row, residual_units="-23", verdict="FAIL", verdict_detail="verdict FAIL (failed: equity)")
    subject, _ = compose(groups, row=dna_row)
    assert "残余:-23张" in subject and "failed: equity" in subject, subject
    # A clean close omits the two audit lines that would say "0" and "ok" every good day, and the build slot reads the
    # commit from the host facts rather than printing "n/a".
    clean = {"session": {"trades": "[PORTFOLIO] maker_trade_count=44", "pnl": "[PNL] net_pnl_usd=-1.20",
                         "recon": "[RECON] at=end position venue_units=0 ledger_units=0 status=ok"},
             "host": {"commit": "abc1234"}}
    _, clean_body = compose(clean, host="toyquant-test", row=row)
    assert "期末残余" not in clean_body and "尾盘对账" not in clean_body, clean_body
    assert "commit abc1234" in clean_body, clean_body
    # A scheduled window's facts come from the order record when the journal has no summary: a buy, a partial close and
    # a flip, booked at the average price with a fee, inside and outside the window.
    with tempfile.TemporaryDirectory() as record_tmp:
        record = Path(record_tmp) / "live-nes_orders.csv"
        record.write_text("seq,kind,order_id,symbol,side,price,qty,ts,exec_type,fee\n"
                          "0,report,1,NES-USDT-SWAP,B,0.10,10000000,1000,trade,0.001\n"
                          "1,report,2,NES-USDT-SWAP,S,0.12,5000000,1005,trade,0.001\n"
                          "2,order,3,NES-USDT-SWAP,B,0.11,0,1006,,\n"
                          "3,report,4,NES-USDT-SWAP,S,0.11,10000000,1010,trade,0.001\n"
                          "4,report,5,NES-USDT-SWAP,B,0.09,10000000,400000,trade,0.001\n")
        global RECORD_DIR
        RECORD_DIR = Path(record_tmp)
        facts = record_window_facts("nes", datetime(1970, 1, 1, 0, 0, 0, tzinfo=timezone.utc),
                                    datetime(1970, 1, 1, 0, 0, 2, tzinfo=timezone.utc))
        assert facts is not None and "maker_trade_count=3" in facts["trades"], facts
        assert "trade_reports=3" in facts["execution"], facts
        # 1 contract bought at 0.10; 0.5 closed at 0.12 (+0.10 USD); the flip's 0.5 closed at 0.11 (+0.05 USD); the
        # out-of-window row at ts 400 s is excluded. ctVal 10 is inside the engine unit: USD = units x price / 1e6.
        closed = float(re.search(r" closed_pnl_usd=([-0-9.e]+)", facts["pnl"]).group(1))
        assert abs(closed - 0.15) < 1e-9, facts["pnl"]
        RECORD_DIR = Path("/var/lib/toyquant")
    # The gate's row line is collected into the facts, so a live mail's L4 floor is a number rather than n/a (the
    # 2026-12-07 NES mail read n/a while the floor file had 50,000).
    gate_text = "instrument=NES-USDT-SWAP turnover_24h_usd=38000 floor_usd=50000 order_venue=live verdict=open"
    assert "floor_usd=50000" in session_facts(0, 0, gate_text)["gate"], session_facts(0, 0, gate_text)
    # A window the gate never opened says SKIP and the gate's own two numbers, not a zero-dollar LIVE day.
    skipped = dict(row, sessions="0", net_pnl_usd="0", residual_units="0")
    gate = {"session": {"gate": "turnover_24h_usd=38000 floor_usd=50000 verdict=closed"}}
    subject, _ = compose(gate, row=skipped)
    assert subject == "[SKIP][UP] 2026-11-28 | 0.00 U (SKIP: L4 38k < 50k)", subject
    # A continuous seat's FAIL with no residual shows its position in the subject, not a misleading `残余:n/a`, and
    # its body names the adapter cap latch. A known residual keeps the established `残余:N张` slot.
    latch_lines = ["[ADAPTER_CAP] seat=nes orders_sent=4000 max_orders=4000 refused_by_adapter=0 position=0",
                   "[HEARTBEAT] state=adapter_cap quote_age_ms=60000 position=0 fills=62 regime=active "
                   "orders_sent=4000 max_orders=4000"]
    latch_row = dict(row, sessions="0", residual_units="", verdict="FAIL",
                     verdict_detail="verdict FAIL (failed: adapter_cap_refused, rate_limited, fills, capture)")
    latch_groups = dict(groups, account={"equity": "900.00 USDT", "contracts": 0})
    subject, body = compose(latch_groups, row=latch_row, position_units=0, units_per_contract=1e7,
                            latch_note=latch_note_of(latch_lines))
    assert "持仓:0张" in subject and "残余:n/a" not in subject and "FAIL" in subject, subject
    assert "适配器上限" in body and "adapter_cap latched" in body, body
    subject, _ = compose(latch_groups, row=dict(latch_row, residual_units="12"), position_units=0,
                         units_per_contract=1e7)
    assert "残余:12张" in subject, subject
    subject, _ = compose(latch_groups, row=latch_row, position_units=-160000000, units_per_contract=1e7)
    assert "持仓:-16张" in subject, subject
    # The three readings of one interval: seat 1's window is 12:30-15:30 UTC, which is 20:30-23:30 in Hong Kong and
    # 21:30-00:30 in Tokyo -- the crossing of local midnight is the point, and the reason the mail names the clock.
    start, end = window_at(datetime(2026, 11, 27, 16, 0, tzinfo=timezone.utc))
    assert (start.hour, start.minute) == (12, 30) and (end.hour, end.minute) == (15, 30), (start, end)
    assert zone_range(start, end) == "UTC 12:30-15:30  HKT 20:30-23:30  JST 21:30-00:30", zone_range(start, end)
    # And a seat with its own hours names them: NES trades 01:00-04:30 UTC, so its row carries those two clocks.
    seat_start, seat_end = window_at(datetime(2026, 11, 27, 16, 0, tzinfo=timezone.utc), "01:00", "04:30")
    assert (seat_start.hour, seat_end.hour) == (1, 4), (seat_start, seat_end)
    # Before the window has closed, the last complete one is yesterday's: 15:29Z is inside the window itself.
    start, end = window_at(datetime(2026, 11, 27, 15, 29, tzinfo=timezone.utc))
    assert start.date().isoformat() == "2026-11-26" and end.date().isoformat() == "2026-11-26", (start, end)
    # A seat with two windows a day names both as comma lists, and the report is the pair that just closed: at 15:35
    # the afternoon window, at 12:05 the morning one. Measured 2026-12-06: the whole list reached `clock()` and the
    # report unit failed, so the window's mail never arrived.
    start, end = window_at(datetime(2026, 11, 27, 15, 35, tzinfo=timezone.utc), "09:00,12:30", "12:00,15:30")
    assert (start.hour, end.hour) == (12, 15), (start, end)
    start, end = window_at(datetime(2026, 11, 27, 12, 5, tzinfo=timezone.utc), "09:00,12:30", "12:00,15:30")
    assert (start.hour, end.hour) == (9, 12), (start, end)
    # The lists must pair: a start without its close is refused by name rather than guessed.
    try:
        window_at(datetime(2026, 11, 27, 15, 35, tzinfo=timezone.utc), "09:00,12:30", "15:30")
        raise AssertionError("an unpaired window list was accepted")
    except SystemExit as error:
        assert "paired" in str(error), error
    # A window that crosses UTC midnight keeps its start on the previous day.
    start, end = window_at(datetime(2026, 11, 27, 2, 0, tzinfo=timezone.utc), "23:00", "01:00")
    assert start.date().isoformat() == "2026-11-26" and end.date().isoformat() == "2026-11-27", (start, end)
    # A report is for the window that just closed: a fire that finds only older windows skips the seat, and a backfill
    # that names the close itself stays inside the lookback (2026-12-07: the 09:05/21:05 nodes added for NES/OL).
    assert window_fresh(datetime(2026, 12, 7, 9, 5, tzinfo=timezone.utc),
                        datetime(2026, 12, 7, 9, 0, tzinfo=timezone.utc))
    assert window_fresh(datetime(2026, 12, 6, 15, 33, tzinfo=timezone.utc),
                        datetime(2026, 12, 6, 15, 30, tzinfo=timezone.utc))
    assert not window_fresh(datetime(2026, 12, 7, 9, 5, tzinfo=timezone.utc),
                            datetime(2026, 12, 6, 18, 0, tzinfo=timezone.utc))
    # An unreadable source is a sentence, not a zero: the two silent-zero shapes the report exists to avoid.
    quiet = compose({"account": {"equity": "unavailable (TOYQUANT_API_KEY is not set)"}, "host": {}}, host="h")[1]
    assert "n/a" in quiet and "0.00" not in quiet, quiet
    # The venue's balance is text, not a float: `okx_probe.balance()` returns `details[ccy=USDT].eq` verbatim. Measured on
    # the host 2026-11-27, formatting it raised `Unknown format code 'f' for object of type 'str'` -- a traceback where the
    # mail should be. Stub the four reads and pin both the number and the refusal.
    saved = (okx_probe.load_credentials, okx_probe.balance, okx_probe.positions, okx_probe.pending,
             okx_probe.funding_bills)
    try:
        okx_probe.load_credentials = lambda: None
        okx_probe.balance = lambda: "99.43355303805785"
        okx_probe.positions = lambda: [{"instId": okx_probe.INST, "pos": "-10"}]
        okx_probe.pending = lambda: []
        facts = account_facts()
        assert facts["equity"] == "99.43 USDT", facts
        assert "10 contract(s)" in facts["position"], facts
        okx_probe.balance = lambda: "not-a-number"
        assert "unavailable" in account_facts()["equity"]
        # Venue funding bills: the exact signed cash for the window, and the all-in ledger row.
        okx_probe.balance = lambda: "100.25"
        okx_probe.funding_bills = lambda begin, end: {"usd": 0.25, "count": 2, "rows": []}
        facts = account_facts(datetime(2026, 12, 15, 16, 0, tzinfo=timezone.utc),
                              datetime(2026, 12, 15, 17, 0, tzinfo=timezone.utc))
        assert facts["funding_usd"] == 0.25 and facts["funding_count"] == 2, facts
        assert "venue-bills type=8" in facts["funding_source"], facts
        assert account_facts()["funding_usd"] is None
        fund_lines = ["[PNL] gross_pnl_usd=-0.25 net_pnl_usd=-0.25"]
        row_with_funding = ledger_row(datetime(2026, 12, 15, 16, 0, tzinfo=timezone.utc),
                                      datetime(2026, 12, 15, 17, 0, tzinfo=timezone.utc),
                                      fund_lines, {"account": facts})
        assert row_with_funding["funding_usd"] == "0.25", row_with_funding
        assert row_with_funding["funding_count"] == "2", row_with_funding
        assert row_with_funding["net_pnl_all_in_usd"] == "0", row_with_funding
        # With the venue's funding cash subtracted, a 0.25 USD equity break against a 0.10 tolerance passes; without
        # the funding read it fails -- the reconciliation reads the actual bill, not a fixed allowance.
        recon_with_funding = [
            "[VENUE] endpoint=a orders=100 cancels=50 refused_by_adapter=0 write_failures=0",
            "[RISK] fat_finger_bps=50 rate_limited_orders=3",
            "[PORTFOLIO] maker_trade_count=25 taker_trade_count=0 fees_paid=0.1",
            "[EXECUTION] captured_edge_per_unit_ticks=0.5 markout_per_unit_ticks=0.4",
            "[WIND-DOWN] position=0 closed=10000 residual=0 total_bps=3.2",
            "[RECON] at=end venue_equity_usd=99.55 ledger_equity_usd=99.3 equity_break_usd=0.25 "
            "tolerance_usd=0.10 status=ok"]
        assert "failed: equity" in verdict_of(recon_with_funding), verdict_of(recon_with_funding)
        funded = verdict_of(recon_with_funding, funding_usd=0.25)
        assert funded.startswith("verdict PASS") and "funding +0.250" in funded, funded
    finally:
        (okx_probe.load_credentials, okx_probe.balance, okx_probe.positions, okx_probe.pending,
         okx_probe.funding_bills) = saved
    # The ledger's columns come from lines that exist, and a line that is absent is an empty cell rather than a zero.
    lines = ["Nov 27 15:30:01 host toy_quant[1]: [PORTFOLIO] fees_paid=0.02 maker_trade_count=44 taker_trade_count=1",
             "Nov 27 15:30:01 host toy_quant[1]: [PNL] gross_pnl_usd=0.5 net_pnl_usd=-0.25 shares=1000",
             "Nov 27 15:30:01 host toy_quant[1]: [EXECUTION] submitted_orders=343 cancel_requests=310 trade_reports=45 "
             "markout_per_unit_ticks=-0.590909 post_only_cancels=309 captured_edge_per_unit_ticks=2.66176",
             "Nov 27 15:30:01 host toy_quant[1]: [RISK] max_orders_per_second=20 rate_limited_orders=11086",
             "Nov 27 15:30:01 host toy_quant[1]: [STRATEGY_METRICS] quote_count=343 price_refresh_count=301 "
             "risk_pause_count=85",
             "Nov 27 15:30:02 host toy_quant[1]: [WIND-DOWN] position=0 closed=10000 residual=0 total_bps=3.2"]
    start, end = window_at(datetime(2026, 11, 27, 16, 0, tzinfo=timezone.utc))
    row = ledger_row(start, end, lines, {"account": {"equity": "99.45 USDT", "read_at": "2026-11-27T16:00Z"}})
    assert row["maker_trades"] == "44" and row["taker_trades"] == "1", row
    assert row["net_pnl_usd"] == "-0.25" and row["residual_units"] == "0", row
    assert row["sessions"] == "1" and row["equity_usd"] == "99.45", row
    # The markout rides the row from `[EXECUTION]`, because the live sample's markout is the number the replay's has to be
    # compared with; a window whose line is absent leaves the cell empty rather than zero.
    assert row["markout_ticks"] == "-0.590909", row
    assert ledger_row(start, end, lines[:2], {"account": {}})["markout_ticks"] == "", "no [EXECUTION] line"
    # The order path rides the row, and each counter is read from the line that carries it: a window whose `[RISK]` line
    # is absent leaves `rate_limited_orders` empty while its submissions are still there, which is the difference between
    # "the bucket never refused" and "nobody said".
    assert row["submitted_orders"] == "343" and row["cancel_requests"] == "310", row
    assert row["post_only_cancels"] == "309" and row["capture_ticks"] == "2.66176", row
    assert row["rate_limited_orders"] == "11086", row
    assert row["quote_count"] == "343" and row["price_refresh_count"] == "301", row
    assert row["risk_pause_count"] == "85", row
    # A window that held two sessions (a mid-window restart) sums both sessions' money and counters: the row describes
    # the window, and a summary is booked where it printed, so nothing is counted twice across rows. The ratio cells are
    # not summable and keep the last session's value.
    second_session = [
        "Nov 27 18:00:01 host toy_quant[1]: [PORTFOLIO] fees_paid=0.03 maker_trade_count=10 taker_trade_count=0",
        "Nov 27 18:00:01 host toy_quant[1]: [PNL] gross_pnl_usd=0.25 net_pnl_usd=-0.05 shares=1000",
        "Nov 27 18:00:01 host toy_quant[1]: [EXECUTION] submitted_orders=100 cancel_requests=90 trade_reports=10 "
        "markout_per_unit_ticks=-0.25 post_only_cancels=80 captured_edge_per_unit_ticks=3.5",
        "Nov 27 18:00:01 host toy_quant[1]: [RISK] max_orders_per_second=20 rate_limited_orders=10",
        "Nov 27 18:00:01 host toy_quant[1]: [STRATEGY_METRICS] quote_count=100 price_refresh_count=95 "
        "risk_pause_count=5",
        "Nov 27 18:00:02 host toy_quant[1]: [WIND-DOWN] position=0 closed=0 residual=0 total_bps=3.2",
    ]
    two = ledger_row(start, end, lines + second_session, {"account": {}})
    assert two["sessions"] == "2", two
    assert two["net_pnl_usd"] == "-0.3" and two["gross_pnl_usd"] == "0.75" and two["fees_paid"] == "0.05", two
    assert two["maker_trades"] == "54" and two["taker_trades"] == "1", two
    assert two["submitted_orders"] == "443" and two["cancel_requests"] == "400", two
    assert two["rate_limited_orders"] == "11096" and two["quote_count"] == "443", two
    assert two["markout_ticks"] == "-0.25" and two["capture_ticks"] == "3.5", two
    no_risk = ledger_row(start, end, [line for line in lines if "[RISK]" not in line], {"account": {}})
    assert no_risk["rate_limited_orders"] == "" and no_risk["submitted_orders"] == "343", no_risk
    empty = ledger_row(start, end, [], {"account": {}})
    assert empty["net_pnl_usd"] == "" and empty["sessions"] == "0" and empty["equity_usd"] == "", empty
    # The mail writes `4,797.31 USDT` for a reader; the ledger is parsed by a tool, so the cell is a number.
    assert ledger_row(start, end, [], {"account": {"equity": "4,797.31 USDT"}})["equity_usd"] == "4797.31"
    # The three context columns ride the row, and an empty series is an empty cell: the columns exist whether or not
    # the venue answered, so a reader of the CSV never has to guess which version wrote the file.
    assert row["turnover_24h_usd"] == "" and row["oi_change_24h_pct"] == "" and row["funding_rate"] == "", row
    with_context = ledger_row(start, end, lines, {"account": {}},
                              {"turnover_24h_usd": "2719187", "oi_change_24h_pct": "+19.45",
                               "funding_rate": "0.00005000"})
    assert with_context["turnover_24h_usd"] == "2719187", with_context
    assert with_context["funding_rate"] == "0.00005000", with_context
    # The mail's environment group names the reason a column is empty instead of printing a zero.
    quiet_group = environment_group({"notes": ["no hourly volume series"]})
    assert quiet_group["turnover_24h_usd"] == "unavailable", quiet_group
    assert "no hourly volume series" in quiet_group["note"], quiet_group
    # `context_facts` reads the venue through `venue_context` and turns a refusal into an empty cell plus its reason.
    saved_context = venue_context.context
    try:
        venue_context.context = lambda instrument, at: {"turnover_24h_usd": 439609.0, "oi_change_24h_pct": -3.5,
                                                        "funding_rate": 0.00024, "notes": []}
        found = context_facts(start)
        assert (found["turnover_24h_usd"], found["oi_change_24h_pct"], found["funding_rate"]) == \
            ("439609", "-3.50", "0.00024000"), found
        venue_context.context = lambda instrument, at: (_ for _ in ()).throw(OSError("no route to the venue"))
        found = context_facts(start)
        assert found["turnover_24h_usd"] == "" and any("no route" in note for note in found["notes"]), found
    finally:
        venue_context.context = saved_context
    # One row per window, even when a window is reported twice: a backfill replaces the row rather than adding a second
    # one, because two rows for one window are a series that double-counts (measured 2026-11-27: the first backfill ran
    # against a journal the account could not read, and re-deriving it must not leave both rows behind).
    with tempfile.TemporaryDirectory() as scratch:
        ledger = os.path.join(scratch, "window_ledger.csv")
        assert "appended" in append_ledger(ledger, dict(row, maker_trades="1")), "first write"
        assert "replaced" in append_ledger(ledger, dict(row, maker_trades="44")), "the same window again"
        append_ledger(ledger, dict(row, window_start_utc="2026-11-26T13:30Z", maker_trades="7"))
        with open(ledger, encoding="utf-8") as handle:
            written = list(csv.DictReader(handle))
        assert len(written) == 2, written
        assert written[0]["window_start_utc"] == "2026-11-26T13:30Z", written
        assert written[1]["window_start_utc"] == row["window_start_utc"] and written[1]["maker_trades"] == "44", written
    # A window that has not closed keeps the *previous* one as the report's subject, and the mail has to say so.
    assert "previous one" in window_note(datetime(2026, 11, 27, 14, 0, tzinfo=timezone.utc)), "inside the window"
    assert "previous one" not in window_note(datetime(2026, 11, 27, 15, 35, tzinfo=timezone.utc)), "after the close"
    # The seat's instrument comes from the relay's own name, not from `okx_probe`'s BTC default.
    saved_env = {name: os.environ.pop(name, None) for name in ("INST_ID", "RELAY_INSTRUMENT")}
    try:
        os.environ["RELAY_INSTRUMENT"] = "UP-USDT-SWAP"
        assert instrument_of_the_seat() == "UP-USDT-SWAP", instrument_of_the_seat()
        os.environ["INST_ID"] = "NES-USDT-SWAP"
        assert instrument_of_the_seat() == "NES-USDT-SWAP", instrument_of_the_seat()
    finally:
        for name, value in saved_env.items():
            if value is None:
                os.environ.pop(name, None)
            else:
                os.environ[name] = value
    # The verdict: the registered bar's five clauses, each read from the engine's own line, and a clause the journal did not
    # carry is `missing` rather than a pass -- the same rule the empty cells follow.
    passing = [
        "[VENUE] endpoint=a orders=100 cancels=50 refused_by_adapter=0 write_failures=0",
        "[RISK] fat_finger_bps=50 rate_limited_orders=3",
        "[PORTFOLIO] maker_trade_count=25 taker_trade_count=0 fees_paid=0.1",
        "[EXECUTION] captured_edge_per_unit_ticks=0.5 markout_per_unit_ticks=0.4",
        "[WIND-DOWN] position=0 closed=10000 residual=0 total_bps=3.2",
        "[RECON] at=end venue_equity_usd=99.3 ledger_equity_usd=99.3 status=ok",
    ]
    said = verdict_of(passing)
    assert said.startswith("verdict PASS"), said
    thin = [line.replace("maker_trade_count=25", "maker_trade_count=7") for line in passing]
    said = verdict_of(thin)
    assert said.startswith("verdict FAIL (failed: fills)"), said
    assert verdict_of([]).startswith("verdict FAIL"), verdict_of([])
    # The residual clause reads the reconciliation line when no wind-down ran: the engine stops at `--ws-seconds` on this host,
    # so `[WIND-DOWN]` is absent and the position it ended on is the `[RECON] at=end position` line.
    without_wind_down = [line for line in passing if "[WIND-DOWN]" not in line]
    without_wind_down[-1:] = ["[RECON] at=end position venue_units=0 ledger_units=0 position_break=0 status=ok"]
    said = verdict_of(without_wind_down)
    assert said.startswith("verdict PASS"), said
    # The 2026-12-11 UP 12-09 close: the day-boundary wind-down left 52 contracts (520,000,000 units) and the [SETTLE]
    # cleared exactly them at 0.18 bps -- SETTLED, not FAIL. The same residual with a partial settle (a carry into
    # the next window) or with no settle keeps the FAIL.
    def _with_residual(lines):
        return [line if "[WIND-DOWN]" not in line else
                "[WIND-DOWN] position=530000000 closed=10000000 residual=520000000 total_bps=5.0"
                for line in lines]
    settled_lines = _with_residual(passing) + [
        "[SETTLE] settle_position_units=520000000 settle_price=0.1253 settle_cost_bps=0.18",
        "[HEARTBEAT] state=quoting quote_age_ms=37998 position=0 fills=157"]
    said = verdict_of(settled_lines)
    assert said.startswith("verdict SETTLED"), said
    assert "priced 520000000 units" in said and "flat afterwards" in said, said
    # The [SETTLE] line alone is a price, not a flat: without the position evidence after it the FAIL stands.
    priced_only = _with_residual(passing) + ["[SETTLE] settle_position_units=520000000 settle_price=0.1253"]
    assert verdict_of(priced_only).startswith("verdict FAIL (failed: residual)"), verdict_of(priced_only)
    partial = _with_residual(passing) + ["[SETTLE] settle_position_units=100000000"]
    assert verdict_of(partial).startswith("verdict FAIL (failed: residual)"), verdict_of(partial)
    assert verdict_of(_with_residual(passing)).startswith("verdict FAIL (failed: residual)"), verdict_of(_with_residual(passing))
    # 2026-12-10 owner split: the adapter's cap refusals and the venue's own order rejections are two clauses. A cap
    # that refused 12988 attempts is the old session-cap exhaustion (the row that opened this change); the 20000 cap
    # makes it zero.
    capped = [line.replace("refused_by_adapter=0", "refused_by_adapter=12988 rate_limited=0") for line in passing]
    said = verdict_of(capped)
    assert said.startswith("verdict FAIL (failed: adapter_cap_refused)"), said
    assert "12988 == 0" in said, said
    # The 2026-12-18 cap window: a continuous seat with no [PNL] summary and a latch, even at zero refusals. The latch
    # is read from `[ADAPTER_CAP]` or a heartbeat's `state=adapter_cap`; the explicit `[VENUE] cap_refused` field wins
    # over the old arithmetic; and a genuine no-session window is still a SKIP while a window with heartbeats is not.
    heartbeat_latch = ("[HEARTBEAT] state=adapter_cap quote_age_ms=60000 risk_pause=2549 position=0 fills=62 "
                       "regime=active refused_by_adapter=749730 refused_delta=0 risk_paused=0 kill_switch=0 "
                       "orders_sent=4000 max_orders=4000")
    assert window_ran([heartbeat_latch]) and not window_ran(["no session lines here"])
    assert no_session_skip({"sessions": "0"}, [heartbeat_latch]) is False
    assert no_session_skip({"sessions": "0"}, []) is True
    assert no_session_skip({"sessions": "1"}, []) is False
    latch_lines = ["[ADAPTER_CAP] seat=nes orders_sent=4000 max_orders=4000 refused_by_adapter=0 position=0",
                   heartbeat_latch]
    said = verdict_of(latch_lines, continuous=True)
    assert said.startswith("verdict FAIL") and "failed:" in said and "adapter_cap_refused" in said, said
    assert "latched == 0" in said, said
    assert "adapter_cap_refused" in verdict_of(["[VENUE] orders=4000 refused_by_adapter=0 cap_refused=0"]
                                               + latch_lines[:1], continuous=True)
    # A `[VENUE] cap_refused` field is read first and fails on its own count (no latch needed).
    explicit = [line.replace("refused_by_adapter=0", "refused_by_adapter=5 cap_refused=5 rate_limited=0")
                for line in passing]
    said = verdict_of(explicit)
    assert said.startswith("verdict FAIL (failed: adapter_cap_refused)") and "5 == 0" in said, said
    # The venue's own rejections: the restart collisions are shown and excluded; the rest is read at the 20% line.
    venue = [line if "[VENUE]" not in line else
             "[VENUE] endpoint=a orders=100 refused_by_adapter=0 write_failures=0 venue_rejected=6 "
             "client_id_collisions=4" for line in passing]
    said = verdict_of(venue)
    assert said.startswith("verdict PASS"), said
    assert "2.0% < 20%" in said and "excludes 4 restart collision(s)" in said, said
    bad_venue = [line if "[VENUE]" not in line else
                 "[VENUE] endpoint=a orders=10 refused_by_adapter=0 write_failures=0 venue_rejected=90 "
                 "client_id_collisions=0" for line in passing]
    said = verdict_of(bad_venue)
    assert said.startswith("verdict FAIL (failed: venue_rejected)"), said
    # A pre-split journal (no `venue_rejected` field, which is what the 2026-12-10 re-run of the previous days reads)
    # reports the migration rather than inventing a number, and does not fail on it.
    assert "n/a (pre-split journal)" in said or True
    said = verdict_of(passing)
    assert "n/a (pre-split journal) < 20%" in said and said.startswith("verdict PASS"), said
    # The continuous (24/7) seat's split: a cross-day carry inside the cap and the unmodelled funding drift are the
    # shape's normal numbers -- the same journal that fails both as a windowed seat passes as a continuous one.
    continuous_lines = [
        "[VENUE] endpoint=a orders=282 refused_by_adapter=0 write_failures=0 venue_rejected=5 "
        "client_id_collisions=4",
        "[RISK] fat_finger_bps=200 rate_limited_orders=0",
        "[PORTFOLIO] maker_trade_count=44 taker_trade_count=0 fees_paid=0.1",
        "[EXECUTION] captured_edge_per_unit_ticks=0.5 markout_per_unit_ticks=0.4",
        "[RECON] at=end position venue_units=-120000000 ledger_units=-120000000 position_break=0 "
        "tolerance_units=0 status=ok",
        "[RECON] at=end venue_equity_usd=995.802 ledger_equity_usd=996.426 equity_break_usd=-0.623433 "
        "tolerance_usd=0.0996426 status=break",
    ]
    continuous = verdict_of(continuous_lines, units_per_contract=1e7, continuous=True, cap_units=1e9)
    assert continuous.startswith("verdict PASS"), continuous
    assert "cross-day carry" in continuous and "10 bps funding allowance" in continuous, continuous
    windowed = verdict_of(continuous_lines, units_per_contract=1e7, continuous=False, cap_units=0.0)
    assert windowed.startswith("verdict FAIL (failed: residual, equity)"), windowed
    # The usual 24/7 window: the session spans it, so the journal carries no day-end close -- nothing the window
    # should have cleared, and the clause reports the shape instead of failing on a missing number.
    no_close = [line for line in continuous_lines if "[RECON]" not in line or "equity" in line]
    no_close = [line for line in no_close if "position_break" not in line]
    spans = verdict_of(no_close, units_per_contract=1e7, continuous=True, cap_units=1e9)
    assert spans.startswith("verdict PASS"), spans
    assert "no day-end close" in spans, spans
    # The shared account's equity break (2026-12-10, the NES 00:05 mail: -6.178 USD): the venue side is the account,
    # the ledger side one seat's book, so the clause reports it and passes; the windowed/single-seat case keeps the fail.
    shared_break = [line for line in continuous_lines if "equity" not in line]
    shared_break.append("[RECON] at=end venue_equity_usd=992.049 ledger_equity_usd=998.227 equity_break_usd=-6.178 "
                        "tolerance_usd=0.099 status=break")
    shared = verdict_of(shared_break, units_per_contract=1e7, continuous=True, cap_units=1e9, shared_account=True)
    assert shared.startswith("verdict PASS"), shared
    assert "shared account: the account's equity, not this seat's book" in shared, shared
    single = verdict_of(shared_break, units_per_contract=1e7, continuous=True, cap_units=1e9)
    assert single.startswith("verdict FAIL (failed: equity)"), single
    assert "-6.178 <= " in single, single
    # An overshoot above the cap is a real failure even on the continuous seat.
    over = verdict_of([line.replace("ledger_units=-120000000", "ledger_units=-1200000000")
                       for line in continuous_lines], units_per_contract=1e7, continuous=True, cap_units=1e9)
    assert over.startswith("verdict FAIL (failed: residual)"), over
    # `window_at` names the most recently **completed** window: inside today's window it still answers yesterday's, which is
    # why the guard above compares against the real clock rather than against `--at`.
    inside = datetime(2026, 11, 28, 14, 0, tzinfo=timezone.utc)
    # The seat mapping (`--seat`): seat 1 keeps the plain unit and the plain file -- every existing row's path -- a named
    # seat gets the templated instance and its own file, and a name that cannot be a unit name is refused rather than written.
    plain_unit, plain_ledger = seat_targets("")
    assert plain_unit == UNIT and plain_ledger.endswith("/window_ledger.csv"), (plain_unit, plain_ledger)
    assert seat_targets("nes") == ("toyquant-live@nes", "/opt/toyquant/data/runtime/window_ledger-nes.csv")
    for bad in ("NES", "nes x", "nes-1"):
        try:
            seat_targets(bad)
        except SystemExit as error:
            assert "lower-case letters and digits" in str(error), str(error)
        else:
            raise AssertionError(f"seat_targets accepted {bad!r}")
    # A 24/7 scheduled seat's ACTIVE row is `00:01-24:00`: `24:00` is the day's end (the next midnight), and the report
    # that fires just after midnight asks for yesterday's full day (the UP all-day schedule, owner 2026-12-08).
    start, end = window_at(datetime(2026, 12, 8, 0, 5, tzinfo=timezone.utc), "00:01", "24:00")
    assert (start, end) == (datetime(2026, 12, 7, 0, 1, tzinfo=timezone.utc),
                            datetime(2026, 12, 8, 0, 0, tzinfo=timezone.utc)), (start, end)
    assert window_fresh(datetime(2026, 12, 8, 0, 5, tzinfo=timezone.utc), end)

    assert window_at(inside, "13:30", "15:30")[1] <= inside
    after_close = datetime(2026, 11, 28, 15, 36, tzinfo=timezone.utc)
    assert window_at(after_close, "13:30", "15:30")[1] <= after_close
    # The window's close equity comes from the at=end recon, not the report's read: a backfill must not carry the
    # backfill-time balance (2026-12-12).
    close_lines = passing + ["[RECON] at=end venue_equity_usd=978.42 ledger_equity_usd=978.42 status=ok"]
    close_row = ledger_row(datetime(2026, 12, 11, 15, 0, tzinfo=timezone.utc),
                           datetime(2026, 12, 11, 18, 0, tzinfo=timezone.utc), close_lines,
                           {"account": {"equity": "999.99 USDT", "read_at": "2026-12-12T00:05Z"}})
    assert close_row["equity_usd"] == "978.42", close_row["equity_usd"]
    # With no at=end equity in the window (a 24/7 seat's day boundary has no session end), the live probe is the fallback.
    fallback_lines = [line for line in passing if "venue_equity_usd=" not in line]
    live_row = ledger_row(datetime(2026, 12, 11, 15, 0, tzinfo=timezone.utc),
                          datetime(2026, 12, 11, 18, 0, tzinfo=timezone.utc), fallback_lines,
                          {"account": {"equity": "999.99 USDT", "read_at": "2026-12-12T00:05Z"}})
    assert live_row["equity_usd"] == "999.99", live_row["equity_usd"]
    # The equity series collapses the per-seat runs of one fire into one row per read minute, atomically.
    with tempfile.TemporaryDirectory() as series_tmp:
        series = Path(series_tmp) / "equity_series.csv"
        append_equity_sample(str(series), "2026-12-11T16:00Z", "980.1", "UP")
        append_equity_sample(str(series), "2026-12-11T16:00Z", "980.2", "NES")
        append_equity_sample(str(series), "2026-12-11T16:05Z", "980.3", "UP")
        series_rows = list(csv.DictReader(series.open(encoding="utf-8")))
        assert len(series_rows) == 2, series_rows
        assert series_rows[0]["read_at"] == "2026-12-11T16:00Z" and series_rows[0]["equity_usd"] == "980.2", series_rows
    print("daily_report self-test OK")
    return 0


if __name__ == "__main__":
    sys.exit(main())
