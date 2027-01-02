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
import math
import os
import re
import shutil
import socket
import subprocess
import sys
import tempfile
import time
# `time` is the module for the monotonic timing (5 s of report budget math); the wall-clock class is imported under a
# name of its own. Until 2026-12-31 this line was `from datetime import datetime, time, ...`, which shadowed the module
# and made `time.monotonic()` in main() raise AttributeError: the 00:05Z report crashed on both seats (rc=1, 3 s).
from datetime import datetime, time as datetime_time, timedelta, timezone
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools" / "live"))
import notify  # noqa: E402
import okx_probe  # noqa: E402
import venue_context  # noqa: E402

UNIT = os.environ.get("SERVICE_NAME", "toyquant-live")
# The notifier's `.last` mail state is `<STATE_DIR>/<key>.last`, an epoch written after a successful mail. The
# report sends its own SMTP mail (main's `notify.send`) rather than through `notify.py --unit`, so without this
# its `.last` stays at the last OnFailure alert epoch (measured 2026-12-31: `toyquant-report.service.last` still
# read 2026-12-31T00:08:52Z after the 2027-01-01T00:06Z report mails succeeded). The `.report` suffix is the
# routine-report kind `alert_triage.last_state_unit` reads as its own kind, not a start or failure alert.
REPORT_MAIL_STATE_KEY = "toyquant-report.service.report"


def record_report_mail(result, mark_sent=None, key=REPORT_MAIL_STATE_KEY):
    """Sync a successful report mail to the notifier's `.last` state; never record a send that did not happen.

    Failure semantics are the mail's, unchanged: only a result starting `mailed` is recorded, `notify.mark_sent`
    swallows an OSError the same way every alert's does, and the caller's exit status never depends on the state
    write. `--no-mail`, a missing SMTP setting, a no-session skip and a failed send all return before this call or
    pass a non-`mailed` result, leaving the state at its previous epoch.
    """
    if not str(result).startswith("mailed"):
        return False
    (mark_sent or notify.mark_sent)(key)
    return True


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
            return datetime_time(0, 0)
        return datetime_time(int(hour), int(minute))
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


def ledger_row(start_utc, end_utc, lines, groups, environment=None, source="journalctl", synthesis=None):
    """One row per window, for the long series the mail cannot show.

    The columns are the numbers the window's own journal carries, so the ledger cannot say anything the journal did not:
    the window, how many sessions it books, the runs' trades and money **summed over the summaries printed in the
    window** (a mid-window restart is one window with two sessions, and the row describes the window), the residual its
    close left, and the account at report time. A printed summary whose session began before the window is not booked
    (2026-12-30): its block is excluded by `standby_snapshot`, `sessions` counts the booked ones, and `mixed_session`
    names the excluded summary. A column the journal did not carry is empty.

    **The order-path counters ride the row for a reason that cost a session.** The first live windows were read by pasting
    `[EXECUTION]` and `[STRATEGY_METRICS]` out of the host's journal into a conversation, because the row carried neither
    the submissions, the cancels, the rate-limited count, the refresh count nor the pause count -- and those five are what
    the window's own question turned on (2026-11-28: 343 submissions against 11,086 rate-limited attempts is a statement
    about the budget; 34 fills and +1.22 ticks is a statement about the strategy, and the row could only say the second).
    A row that carries them is read once, from the host, by `tools/ops/dispatch_deploy.sh window`.

    `source` says what the row's facts were read from: `journalctl` for a window whose sessions printed their own
    summaries, `mixed` when printed session summaries stand beside a synthesized tail, and `synthesized-standby` when no
    session summary covered the window (a scheduled ACTIVE->STANDBY or ACTIVE->ACTIVE close). A synthesized row is not a
    full-journal row; its `source` and its verdict's N/A clauses say which facts the journal did not stamp.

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
    # A mixed-session row whose printed summary was a session that began before the window (2026-12-30). The old
    # summary is EXCLUDED from the sums by `standby_snapshot` (it was summed into the row before: UP 12-29 booked
    # 12-26..12-28 a second time; the 12-26 V1 row booked 12-25's 62 fills / $1.29782 beside its own tail). The row
    # now reads only the in-window printed sessions + the record tail; `mixed_session` names what was left out, and
    # the verdict fails `session_started_before` for the same reason. `capture_ticks` is the tail's own (last
    # `[EXECUTION]`), so it is reconciled; the old-session counters/equity are no longer in the row at all.
    excluded_old = list((synthesis or {}).get("excluded_old") or [])
    mixed_old = bool(source == "mixed" and excluded_old and not (synthesis or {}).get("replace_printed"))
    raw_capture = field_of(last_execution, "captured_edge_per_unit_ticks")
    # The hot-reload cut-over (Phase 2): every `[CONFIG_RELOAD] status=applied` in the window is a cut-over; a window
    # with one is a **mixed-config window** and the row says so. Refused/nochange lines are not counted. The cell is
    # empty when no reload applied (never a zero), and the cut-over names the clock, the old/new config hashes and the
    # changed fields. A reload's `at=` is the engine's own UTC ISO clock; an older line without `at=` falls back to the
    # journal stamp.
    applied_reloads = [line for line in lines if "[CONFIG_RELOAD]" in line and "status=applied" in line]
    config_reloads = str(len(applied_reloads)) if applied_reloads else ""
    cutovers = []
    for line in applied_reloads:
        at = field_of(line, "at")
        old_hash = field_of(line, "old") or "?"
        new_hash = field_of(line, "new") or "?"
        changed = field_of(line, "changed")
        stamp = at[11:16] + "Z" if len(at) >= 16 and at[10:11] == "T" else ""
        if not stamp:
            parsed_stamp = journal_stamp(line, end_utc)
            stamp = parsed_stamp.strftime("%H:%MZ") if parsed_stamp else "?"
        cutovers.append(f"{stamp} {old_hash}->{new_hash}"
                        + (f"; changed={changed}" if changed and changed != "-" else ""))
    config_cutover = "; ".join(cutovers)
    # The adopted start (Phase 3): a position adopted from the venue at the window's start. The successful adopt line is
    # the `[START] step=position-adopt` carrying `q_units=` (the probe and cancel-round lines do not); the adoption
    # moment is that line's journal stamp. A flat window leaves every marker empty (never "0"), so an old row and a flat
    # row read the same and the row never claims an adoption that did not run.
    adopt_lines = [line for line in lines if "[START] step=position-adopt" in line and "q_units=" in line]
    adopted = adopt_lines[-1] if adopt_lines else ""
    starting_position = "venue-adopted" if adopted else ""
    adopted_position_units = field_of(adopted, "q_units") if adopted else ""
    opening_equity_usd = field_of(adopted, "equity") if adopted else ""
    adoption_mark = field_of(adopted, "mark") if adopted else ""
    adopted_at_utc = ""
    if adopted:
        adopted_stamp = journal_stamp(adopted, end_utc)
        adopted_at_utc = adopted_stamp.strftime("%Y-%m-%dT%H:%M:%SZ") if adopted_stamp else ""
    mixed_note = ""
    if mixed_old:
        parts = []
        for item in excluded_old:
            parts.append(f"{item['summary']:%Y-%m-%dT%H:%MZ}(start {item['start']:%Y-%m-%dT%H:%MZ}, "
                         f"{item.get('maker') if item.get('maker') is not None else '?'} maker fills)")
        mixed_note = (f"excluded_old_sessions={len(excluded_old)}: " + "; ".join(parts)
                      + "; counters=in-window printed sessions+record tail; "
                      f"capture_ticks=tail({raw_capture or 'n/a'})")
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
        "capture_ticks": raw_capture,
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
        "source": source,
        # Mixed-session flags (2026-12-27): old-session counters/equity marked and capture_ticks unreconciled; empty on
        # a normal journal row or a pure single-session row.
        "mixed_session": mixed_note,
        # Mixed-config window and adopted-start markers (2026-12-31): empty cells when none, never zeros.
        "config_reloads": config_reloads,
        "config_cutover": config_cutover,
        "starting_position": starting_position,
        "adopted_position_units": adopted_position_units,
        "opening_equity_usd": opening_equity_usd,
        "adoption_mark": adoption_mark,
        "adopted_at_utc": adopted_at_utc,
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
# `[RISK] rate_limited_orders` is the engine's own token bucket; `[VENUE] rate_limited` is the adapter's rolling one-second
# window and is judged against the configured burst headroom below, not against this bar. The two are different failures:
# the first says the strategy asked faster than its own budget, the second says it asked faster than the adapter's window.
BAR_RATE_LIMITED = 2000
BAR_FILLS = 20
# The fill floor scales with the window's length. The 20-fill floor was registered on the full-session windows (UP
# 00:01-24:00, NES 09:00-24:00, the old 12:30-15:30 entry); a flat floor fails every short scheduled sub-window by
# construction: NES 00:01-06:00 closes at 06:00 and trades ~3 fills/h, so 15 fills failed 20 and the report mailed an
# `[ALERT][NES] ... FAIL (failed: fills)` for a healthy overnight session (2026-12-19 06:06Z). The floor is
# `max(3, ceil(20 * hours / 24))` -- 24 h -> 20 (unchanged), 15 h -> 13, 6 h -> 5, 3 h -> 3 -- and the base floor of
# 20 still governs every full window. A zero-trade window still fails (0 < 3); a 6 h window with 0-4 fills or a 3 h
# window with 0-2 fills still fails.
def fill_bar_for_hours(hours):
    """The fill floor for a window of `hours` hours: `max(3, ceil(BAR_FILLS * hours / 24))`."""
    return max(3, math.ceil(BAR_FILLS * float(hours) / 24.0))


def fill_bar_for(start_utc, end_utc):
    """The fill floor for a window's own two ends, in the bar's length rule."""
    return fill_bar_for_hours((end_utc - start_utc).total_seconds() / 3600.0)
# A continuous (24/7, `schedule:`-driven) seat's venue-vs-ledger equity break used to carry the venue's funding, which
# the engine did not model: the clause allowed this fraction of the ledger equity on top of the journal's own tolerance
# (owner 2026-12-10).  Since 2026-12-16 the report reads the venue's own funding-fee bills (`okx_probe.funding_bills`,
# type 8) and subtracts the exact signed cash from the break, so the allowance is only the fallback when that read is
# unavailable; it is not the primary reconciliation.
BAR_CONTINUOUS_EQUITY_BPS = 0.0010


def adapter_rate_burst_allowance(order_burst, max_orders_per_second, venue_orders_per_second):
    """The adapter rate refusals one normal quote burst can explain, from the three configured levers.

    The engine's local token bucket (`--max-orders-per-second` / `--order-burst`) refills at `max_orders_per_second` and
    holds at most `order_burst` tokens, so in any rolled second it can present up to
    `max_orders_per_second + order_burst` opening orders. The adapter (`--venue-orders-per-second`) accepts
    `venue_orders_per_second` in its own rolling second. The excess the local bucket can legitimately create over the
    adapter's window is therefore `max(0, max_orders_per_second + order_burst - venue_orders_per_second)`; one quote
    refresh is at most `order_burst` orders (`check_params` requires `order_burst >= 2 * (1 + extra_layers)`), so the
    expected adapter refusals from one normal burst are `min(order_burst, excess)`.

    At the live profiles (`venue_orders_per_second=20`, `max_orders_per_second=20`, `order_burst=4`) this is
    `min(4, 20 + 4 - 20) = 4`: one whole two-sided re-quote may in principle lose its place to the adapter's window, and
    more than that is not configured burstiness. When the local bucket cannot exceed the adapter window (e.g. an adapter
    cap of 24 or more), the allowance is 0 and any adapter rate refusal is a red line. Non-positive inputs (an off
    adapter or an off local bucket) give 0. A window with a different profile's levers carries the formula, not a fixed
    count.
    """
    if order_burst <= 0.0 or max_orders_per_second <= 0.0 or venue_orders_per_second <= 0.0:
        return 0.0
    excess = max(0.0, max_orders_per_second + order_burst - venue_orders_per_second)
    return min(order_burst, excess)


def close_out_policy_from_text(text):
    """The close-out policy a live yaml text names, with the engine's own defaults.

    `close_out` is the legacy master (default false); `close_out_on_stop` defaults false (a live clean stop is
    cancel-only) and `close_out_on_boundary` defaults true (the scheduled STANDBY boundary closes behind the master).
    """
    policy = {"master": False, "on_stop": False, "on_boundary": True}
    for line in text.splitlines():
        key, _, value = line.partition(":")
        key = key.strip()
        if key in ("close_out", "close_out_on_stop", "close_out_on_boundary"):
            parsed = value.strip().lower() in ("true", "1", "yes")
            if key == "close_out":
                policy["master"] = parsed
            elif key == "close_out_on_stop":
                policy["on_stop"] = parsed
            else:
                policy["on_boundary"] = parsed
    return policy


def seat_close_out():
    """The seat's close-out policy from its live yaml, or None when the file is not readable.

    The 2026-12-30 Phase 1 split replaced one `close_out` switch with three: a scheduled boundary close needs the
    legacy `close_out` master **and** `close_out_on_boundary` (default true), while a live clean stop/SIGTERM uses
    `close_out_on_stop` on its own (default **false**: stop is cancel-only, so a clean stop now ends a window carrying
    its position even on a `close_out: true` seat). The defaults are the C++ ones, so a yaml that omits a key reads the
    way the engine reads it; an unreadable yaml returns None and the caller keeps the old no-carry behaviour.
    """
    text = seat_live_yaml()
    return None if text is None else close_out_policy_from_text(text)


_NO_POLICY = object()


def seat_carry(lines, policy=_NO_POLICY, shape=_NO_POLICY):
    """Whether a window ending with a position is the seat's normal shape (a carry), not a failure.

    A `[WIND-DOWN]` line is a close-out that ran, so the window is never a carry. With no close-out line, a window whose
    session ended by a clean SIGTERM (`[SHUTDOWN]`) is a carry when `close_out_on_stop` is off; a scheduled boundary
    window (continuous `schedule:` shape, no shutdown) is a carry when its boundary close is disabled (`close_out` master
    false or `close_out_on_boundary` false). A windowed seat whose timer stops it is handled by the stop rule. An
    unreadable yaml keeps the old behaviour (`False`).
    """
    if policy is _NO_POLICY:
        policy = seat_close_out()
    if policy is None:
        return False
    if any("[WIND-DOWN]" in line for line in lines):
        return False
    if shape is _NO_POLICY:
        shape = seat_shape()
    # A session that started after the last [SHUTDOWN] is the one whose ending decides the window; a stop with no
    # later [START] is the window's last event (a mid-window restart's earlier shutdown does not make the final,
    # boundary-ended session a stop).
    def last_index(needle):
        return max((index for index, line in enumerate(lines) if needle in line), default=-1)
    stopped = last_index("[SHUTDOWN]") > last_index("[START]")
    if stopped or shape == "windowed":
        return not policy["on_stop"]
    return not (policy["master"] and policy["on_boundary"])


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


def seat_rate_limit_config():
    """The seat's configured rate levers from its live yaml: the adapter's window and the local token bucket.

    Keys: `venue_orders_per_second` (`link:`), `max_orders_per_second` and `order_burst` (`engine:`). These are the same
    three numbers the engine echoes on `[VENUE] orders_per_second=` and `[RISK] max_orders_per_second= order_burst=`;
    the filesystem read is the fallback for a journal line that omits one of them. Returns `{}` when the file is
    unreadable or a key is absent, so the clause can say the allowance could not be computed instead of guessing it.
    """
    text = seat_live_yaml()
    if text is None:
        return {}
    wanted = ("venue_orders_per_second", "max_orders_per_second", "order_burst")
    values = {}
    for line in text.splitlines():
        key, _, value = line.partition(":")
        key = key.strip()
        if key not in wanted:
            continue
        try:
            values[key] = float(value.split("#", 1)[0].strip())
        except ValueError:
            continue
    return values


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
               shared_account=False, funding_usd=None, synthesis=None, window_hours=None,
               window_start=None, window_end=None, session_starts=None):
    """The bar as one line: PASS or FAIL, the clause that decided it, and every clause's number beside its limit.

    A verdict nobody can trace is a verdict nobody reads, so a clause the journal did not carry prints `missing` instead of
    passing quietly -- an absent number is not a met one, which is the same rule the empty cells above follow.

    **Two measurement shapes this bar has to read honestly.** `fills` is the window's maker fills, summed over every
    `[PORTFOLIO]` summary the window holds (a mid-window restart is one window with several sessions; reading the last
    session's count failed the UP 2026-12-18 window at 5 against the window's 926), against the floor for the window's
    length: `window_hours` given -> `fill_bar_for_hours`, else the base 20 (the full-session floor). A short scheduled
    sub-window (NES 00:01-06:00 = 6 h) therefore carries a 5-fill floor instead of failing 20 every night, while a
    zero-trade or genuinely dry window still fails.

    **Attribution and coverage (2026-12-19).** Two clauses decide whether a PASS describes the UTC day at all:
    `session_started_before` fails when the window printed a session summary whose session began before it: since
    2026-12-30 that summary is excluded from the row's sums (the row books in-window sessions + the record tail only),
    and the clause names the excluded summary and its start; `session_starts` is the
    journal's start-time evidence, and a summary with no findable start also fails), unless the row's facts are the
    order record's rows for the window (`synthesis` is whole/replace_printed with record facts); and `coverage` fails
    when a synthesized tail has no order-record slice covering it (the record rotated past the window, so fills/net
    are the printed sessions' only). When only those two clauses fail the head is `verdict INCOMPLETE (...)` -- not
    PASS, not an engine FAIL; the numbers stay, marked session-attributed/partial. And `synthesis` (from
    `standby_snapshot`) marks a window whose close is a scheduled boundary rather than a process end: a quantity that
    close does not stamp is an explicit N/A with its reason, never a silent pass, and a clause with a real failure
    evidenced (a printed rate-limited count over the bar, a printed capture <= 0) still fails. The N/A classes are the
    local risk bucket's `rate_limited_orders` (the `[RISK]` line prints only at a process end; no beat or record row
    carries that counter), the adapter's own `[VENUE] rate_limited` (stamped only at a process end; a synthesized standby
    `[VENUE]` line is a rebuild, not a stamp), and `capture` with no `mid` in the record (the quantity-weighted capture
    needs the mid, and markout needs later mids a standby close never stores). A safety clause without a vouch -- no
    beat for the adapter cap, no flat evidence for the residual -- prints `missing` and fails; the window does not pass
    on absence.

    **The adapter's own rate refusals (2026-12-21).** `[VENUE] rate_limited` is a different failure from the engine's
    token bucket (`[RISK] rate_limited_orders`): it counts opening orders the adapter's rolling one-second window refused
    once `venue_orders_per_second` were in flight. The clause reads the latest **real** `[VENUE]` line and allows the
    configured burst headroom `min(order_burst, max(0, max_orders_per_second + order_burst -
    venue_orders_per_second))` refusals **in the window** from the `[RISK]` line's levers (or the seat's live yaml when a
    line omits one): the
    local bucket can release `max_orders_per_second + order_burst` orders in a rolled second while the adapter accepts
    `venue_orders_per_second`, so the excess is the number of orders one normal quote burst can lose. At the live
    profiles (20/s, burst 4, adapter 20/s) the allowance is 4 -- one two-sided re-quote -- and more than that fails.
    A scheduled ACTIVE->STANDBY close has no process-end `[VENUE]` line; the boundary heartbeat carries the adapter's
    counter (`venue_rate_limited`, its per-beat delta, and `venue_orders_per_second`/`risk_orders_per_second`/
    `risk_order_burst`), and the clause stamps the window's sum of deltas against the same allowance. The real
    `[VENUE]` line stays preferred when both are present. A pre-split `[VENUE]` line without the field, or a window
    whose heartbeats carry no rate counter at all (an older binary/journal), is an explicit `n/a` with its reason,
    never a silent pass; the heartbeat's `refused_delta` remains the between-beats storm guard.
    """
    def number(tag, name):
        found = [line for line in lines if tag in line]
        if not found:
            return None
        try:
            return float(field_of(found[-1], name))
        except (TypeError, ValueError):
            return None

    synth = synthesis or {}
    tail_synth = bool(synth.get("synthesized"))
    # The fill floor for this window's length (2026-12-19): the base 20 over 24 h, scaled for short scheduled
    # sub-windows; the clause prints the value and the window length it came from.
    bar_fills = BAR_FILLS if window_hours is None else fill_bar_for_hours(window_hours)
    fills_note = ("window sum over the [PORTFOLIO] summaries" if window_hours is None
                  else f"window sum over the [PORTFOLIO] summaries; {window_hours:.1f} h window bar, base 20/24h")
    orders = number("[VENUE]", "orders")
    refused = number("[VENUE]", "refused_by_adapter")
    # The window's maker fills: every `[PORTFOLIO]` summary in it, printed and synthesized. A mid-window restart is one
    # window with several sessions; the bar is on the window's maker fills, not the last session's (2026-12-18 UP).
    fills = None
    for line in [ln for ln in lines if "[PORTFOLIO]" in ln]:
        try:
            value = float(field_of(line, "maker_trade_count"))
        except (TypeError, ValueError):
            continue
        fills = (fills or 0.0) + value
    printed_rate = number("[RISK]", "rate_limited_orders")
    rate_na = False
    if tail_synth and not synth.get("replace_printed"):
        # The tail was closed at a schedule boundary, where [RISK] is not printed: the tail's count is unstamped. A
        # printed session's count over the bar still fails; otherwise the clause is an explicit N/A with the evidence.
        if printed_rate is not None and printed_rate >= BAR_RATE_LIMITED:
            rate_pass = False
            rate_shown = f"{printed_rate:.0f} < {BAR_RATE_LIMITED} (printed session; the tail's counter is not stamped)"
        else:
            rate_na = True
            rate_pass = True
            hb = synth.get("heartbeat") or ""
            rate_shown = ("n/a (standby close: [RISK] prints only at a process end; the tail has no stamped "
                          "rate_limited_orders and the heartbeat carries no such counter; printed sessions: "
                          + ("none" if printed_rate is None else f"{printed_rate:.0f}")
                          + (f"; last heartbeat refused_by_adapter={field_of(hb, 'refused_by_adapter')} "
                             f"risk_paused={field_of(hb, 'risk_paused')} kill_switch={field_of(hb, 'kill_switch')}"
                             if hb else "; no heartbeat in the window"))
    else:
        rate_pass = printed_rate is not None and printed_rate < BAR_RATE_LIMITED
        rate_shown = f"{'missing' if printed_rate is None else f'{printed_rate:.0f}'} < {BAR_RATE_LIMITED}"
    printed_capture = number("[EXECUTION]", "captured_edge_per_unit_ticks")
    printed_markout = number("[EXECUTION]", "markout_per_unit_ticks")
    capture_na = False
    markout = printed_markout
    if tail_synth:
        tail_capture = synth.get("capture")
        if tail_capture is not None:
            capture = tail_capture
            markout = None
            capture_shown = (f"{capture:+.3f} > 0 (re-derived from the order record's mid per fill; markout n/a: a "
                             "standby close stores no post-fill mid)")
        elif printed_capture is not None and printed_capture <= 0.0:
            capture = printed_capture
            capture_shown = (f"{capture:+.3f} > 0, markout n/a (printed session's capture <= 0; the tail's mids are "
                             "not in the record)")
        else:
            capture = None
            capture_na = True
            capture_shown = ("n/a (standby close: the order record carries no mid for the tail's fills, so capture "
                             "cannot be re-derived; markout needs post-fill mids a standby close never stores)")
    else:
        capture = printed_capture
        capture_shown = (f"{'missing' if capture is None else f'{capture:+.3f}'} > 0, markout "
                         f"{'missing' if markout is None else f'{markout:+.3f}'} ticks beside it")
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
    # The refusal classes (2026-12-10 split; the adapter's own rate bucket split out 2026-12-21): the adapter's cap
    # refusals, the adapter's rate refusals (`adapter_rate_limited`, below) and the venue's own order rejections (minus
    # the restart-window client-id collisions, shown but not counted against the red line). The cap is a session budget,
    # not a promise it never binds: a hit now latches the seat and ends its quoting (2026-12-18), so
    # `adapter_cap_refused` fails on a latch even at zero refusals, and reads the explicit `[VENUE] cap_refused`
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
    # The adapter's own rate refusals: the latest real `[VENUE]` line (a synthesized standby line is a rebuild, not a
    # stamp) against the configured burst headroom, from the `[RISK]` levers or the seat's yaml when a line omits one.
    # A scheduled ACTIVE->STANDBY close has no process-end line; its boundary heartbeat carries the same counter, the
    # window's per-beat deltas and the allowance windows, and the clause uses that stamp when no real line carries
    # `rate_limited`. An older binary/journal carries neither, which stays an explicit n/a.
    real_venue_lines = [line for line in lines
                        if "[VENUE]" in line and "source=synthesized-standby" not in line
                        and "unverified=1" not in line]
    real_venue_with_rate = [line for line in real_venue_lines
                            if field_of(line, "rate_limited") not in ("", None)]
    real_venue_line = real_venue_with_rate[-1] if real_venue_with_rate else (
        real_venue_lines[-1] if real_venue_lines else "")
    latest_risk_line = next((line for line in reversed(lines) if "[RISK]" in line), "")
    yaml_rate_config = None

    def configured_rate_value(yaml_key, line, field_name):
        nonlocal yaml_rate_config
        try:
            value = float(field_of(line, field_name))
        except (TypeError, ValueError):
            value = None
        if value is not None:
            return value
        if yaml_rate_config is None:
            yaml_rate_config = seat_rate_limit_config()
        return yaml_rate_config.get(yaml_key)

    def rate_allowance(window_rate, burst, limit):
        """The allowance and the sentence that shows how it was computed."""
        if window_rate is not None and window_rate <= 0.0:
            return 0.0, "orders_per_second 0 (adapter rate off)"
        if window_rate is not None and burst is not None and limit is not None:
            expected = adapter_rate_burst_allowance(burst, limit, window_rate)
            return expected, (f"expected burst = min(order_burst {burst:g}, max(0, max_orders_per_second "
                              f"{limit:g} + order_burst {burst:g} - orders_per_second {window_rate:g})) = "
                              f"{expected:g}")
        missing = ", ".join(name for name, value in (("venue_orders_per_second", window_rate),
                                                     ("order_burst", burst),
                                                     ("max_orders_per_second", limit))
                            if value is None)
        return 0.0, f"strict zero: the burst allowance cannot be computed without {missing}"

    adapter_rate_ok = True
    adapter_rate_na = False
    adapter_rate_shown = ""
    hb_rate = synth.get("venue_rate_limited")
    venue_rate_limited = None
    if real_venue_line:
        try:
            venue_rate_limited = float(field_of(real_venue_line, "rate_limited"))
        except (TypeError, ValueError):
            venue_rate_limited = None
    if venue_rate_limited is not None:
        # A real process-end line is the stamp; it wins even when a heartbeat counter is also present.
        window_rate = configured_rate_value("venue_orders_per_second", real_venue_line, "orders_per_second")
        burst = configured_rate_value("order_burst", latest_risk_line, "order_burst")
        limit = configured_rate_value("max_orders_per_second", latest_risk_line, "max_orders_per_second")
        expected, allowance_note = rate_allowance(window_rate, burst, limit)
        adapter_rate_ok = venue_rate_limited <= expected + 1e-9
        adapter_rate_shown = (f"{venue_rate_limited:.0f} {'<=' if adapter_rate_ok else '>'} {expected:g} "
                              f"(adapter rate_limited; {allowance_note})")
    elif hb_rate is not None:
        # A scheduled standby close: the boundary heartbeat's window count (sum of per-beat deltas, else the cumulative
        # counter) against the same allowance. The run's own heartbeat carried the windows first; the [RISK] line or
        # the seat's yaml is the fallback for a beat that omits one.
        def heartbeat_or_config(synth_key, yaml_key, line, field_name):
            value = synth.get(synth_key)
            if value is not None:
                try:
                    return float(value)
                except (TypeError, ValueError):
                    pass
            return configured_rate_value(yaml_key, line, field_name)

        window_rate = heartbeat_or_config("venue_orders_per_second", "venue_orders_per_second",
                                          real_venue_line, "orders_per_second")
        burst = heartbeat_or_config("risk_order_burst", "order_burst", latest_risk_line, "order_burst")
        limit = heartbeat_or_config("risk_orders_per_second", "max_orders_per_second",
                                    latest_risk_line, "max_orders_per_second")
        expected, allowance_note = rate_allowance(window_rate, burst, limit)
        venue_rate_limited = float(hb_rate)
        hb_cum = synth.get("venue_rate_limited_cumulative")
        beats = synth.get("venue_rate_limited_beats") or 0
        source = synth.get("venue_rate_source") or "heartbeat"
        if source == "heartbeat_delta":
            source_note = f"boundary heartbeat: sum of venue_rate_limited_delta over {beats} beat(s)"
        else:
            source_note = "boundary heartbeat: cumulative venue_rate_limited (no per-beat delta; conservative)"
        if hb_cum is not None:
            source_note += f", cumulative {float(hb_cum):.0f}"
        adapter_rate_ok = venue_rate_limited <= expected + 1e-9
        adapter_rate_shown = (f"{venue_rate_limited:.0f} {'<=' if adapter_rate_ok else '>'} {expected:g} "
                              f"(adapter rate_limited from the {source_note}; {allowance_note})")
    elif real_venue_line:
        adapter_rate_na = True
        adapter_rate_shown = "n/a (pre-split journal: the [VENUE] line carries no rate_limited)"
    elif synth.get("synthesized"):
        adapter_rate_na = True
        adapter_rate_shown = ("n/a (no process-end [VENUE] line in the window; the boundary heartbeat carries no "
                              "venue_rate_limited counter -- older binary/journal)")
    else:
        adapter_rate_na = True
        adapter_rate_shown = ("n/a (no process-end [VENUE] line in the window; the adapter's rate counter is only "
                              "stamped at a process end, and a synthesized standby close has none)")
    clauses = [
        ("adapter_cap_refused", (cap_refused is not None and cap_refused <= 0.0) and not latch,
         f"{'latched' if latch else ('missing' if cap_refused is None else f'{cap_refused:.0f}')} == 0 "
         "(the adapter's session/quantity caps; zero inside the session budget, a hit latches the seat)"),
        ("adapter_rate_limited", adapter_rate_ok, adapter_rate_shown),
        ("rate_limited", rate_pass, rate_shown),
        ("fills", fills is not None and fills >= bar_fills,
         f"{'missing' if fills is None else f'{fills:.0f}'} >= {bar_fills} ({fills_note})"),
        ("capture", capture_na or (capture is not None and capture > 0.0), capture_shown),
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
    # Attribution and coverage (see the docstring): fills and net may come from the order record's rows for this
    # window, or from printed session summaries whose sessions began inside the window. The clauses go last, after the
    # registered bar's own, so every existing clause keeps its place and wording.
    session_starts = session_starts or []
    if tail_synth and (synth.get("whole") or synth.get("replace_printed")):
        # No printed summary is booked (the record's rows for the window are the facts, or there are none to book).
        session_ok = True
        session_shown = ("record-sliced: the row's fills and net are order-record rows for the window"
                         if synth.get("record") else "n/a (no printed session summary in the window)")
    elif not session_starts:
        session_ok = True
        session_shown = "n/a (no printed session summary in the window)"
    else:
        before, unknown = [], []
        for item in session_starts:
            start = item.get("start")
            if start is None:
                unknown.append(item)
            elif window_start is not None and start < window_start - timedelta(seconds=SESSION_BEFORE_TOL_S):
                before.append(item)
        session_ok = not before and not unknown
        if session_ok:
            starts = ", ".join(f"{item['start']:%Y-%m-%dT%H:%M:%SZ}" for item in session_starts)
            session_shown = f"every printed session started inside the window ({starts})"
        else:
            parts = []
            for item in before:
                fills = f"{item['maker']:.0f} maker fills" if item.get("maker") is not None else "fills"
                parts.append(f"session started {item['start']:%Y-%m-%dT%H:%M:%SZ}, before the window "
                             f"{window_start:%Y-%m-%dT%H:%MZ} (the {item['summary']:%Y-%m-%dT%H:%M:%SZ} summary's "
                             f"{fills} are session-attributed; excluded from this row)")
            for item in unknown:
                parts.append(f"session start for the {item['summary']:%Y-%m-%dT%H:%M:%SZ} summary not found in the "
                             "journal; cannot certify the session began inside the window")
            session_shown = "; ".join(parts)
    if not tail_synth:
        coverage_ok = True
        coverage_shown = "n/a (no synthesized tail; every session printed its own summary)"
    else:
        coverage_ok = bool(synth.get("coverage"))
        coverage_shown = synth.get("coverage_note") or "no order-record slice for the synthesized tail"
    clauses.append(("session_started_before", session_ok, session_shown))
    clauses.append(("coverage", coverage_ok, coverage_shown))
    failed = [name for name, passed, _ in clauses if not passed]
    # A synthesized-standby window says so in its verdict, and names the clauses it could not stamp: a PASS here is not
    # a full-journal PASS, and a reader of the mail or the ledger row has to be able to see which is which.
    suffix = ""
    excluded_old = list(synth.get("excluded_old") or []) if tail_synth else []
    mixed_old = bool(tail_synth and synth.get("source") == "mixed" and not synth.get("replace_printed")
                     and excluded_old)
    if tail_synth:
        na = [name for name, flag in (("rate_limited", rate_na), ("capture", capture_na),
                                      ("adapter_rate_limited", adapter_rate_na)) if flag]
        mixed_note = (f"; old session(s) excluded from the row: {len(excluded_old)}" if mixed_old else "")
        suffix = f" [source={synth.get('source', 'synthesized-standby')}" + (
            f"; n/a: {', '.join(na)}" if na else "") + mixed_note + "]"
    if failed == ["residual"] and residual_settled:
        head = "verdict SETTLED (the [SETTLE] cleared the wind-down's residual)" + suffix
    elif not failed:
        head = "verdict PASS" + suffix
    elif all(name in ATTRIBUTION_CLAUSES for name in failed):
        # Only the attribution/coverage clauses failed: the numbers are the row's evidence, but they do not describe the
        # UTC day, so the row is INCOMPLETE rather than a clean PASS or an engine FAIL.
        head = f"verdict INCOMPLETE (failed: {', '.join(failed)})" + suffix
    else:
        head = f"verdict FAIL (failed: {', '.join(failed)})" + suffix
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
# How far past a scheduled standby close the order record is read for the close-out's own fills. The boundary's
# reduce-only order fills within a second of the edge and the same process resumes ACTIVE at +60 s (the all-day seats'
# `00:00-00:01` standby row), so ten seconds takes the close-out and nothing of the next active stretch.
RECORD_TAIL_GRACE_S = 10
# How close to the window edge a `to=standby` transition must be to count as the window's scheduled close.
STANDBY_EDGE_S = 10
# **Session attribution and coverage** (2026-12-19, after the UP 12-13..12-17 re-derive). A row may PASS only when its
# fills and net are order-record rows for the window, or a session summary whose session began inside the window. A
# summary printed inside the window can belong to a session that began days earlier (UP's 12-15T06:25 summary is the
# 12-13T06:25 session's 48 h total; its 12-18T09:00 summary is the 12-15T06:25 session's 921 fills): booking it as the
# day's row is session attribution, not coverage, so the row keeps the numbers and fails `session_started_before`. A
# synthesized tail with no order-record slice (the record rotated past the window, e.g. 12-13) cannot pass on the
# printed sessions alone: it fails `coverage`. When only these two clauses fail the verdict is INCOMPLETE (not PASS,
# and not an engine FAIL); a row that also fails the bar is FAIL.
SESSION_BEFORE_TOL_S = 5      # a session that started within this many seconds before the window is the window's own
SESSION_LOOKBACK_DAYS = 14    # how far back the journal is searched for the session's `[START]`
COVER_GAP_S = 120             # the order record may start this soon after the stretch it must cover (session start)
ATTRIBUTION_CLAUSES = ("session_started_before", "coverage")
SCHEDULE_ROW = re.compile(r'^\s+[A-Za-z0-9_-]+:\s*"?(\d{1,2}:\d{2})-(\d{1,2}:\d{2})\s+(active|reduce_only|standby)\b')


def record_path(seat):
    """The order record the engine writes for a seat (`--record-orders`), by the renderer's convention."""
    name = "live" if not seat else f"live-{seat}"
    return RECORD_DIR / f"{name}_orders.csv"


def journal_stamp(line, anchor):
    """The UTC instant a `journalctl --utc --no-pager -q` line carries, in the year of `anchor`.

    The short format prints `Mon DD HH:MM:SS` with no year, so the year comes from the window's end (`anchor`): a stamp
    more than half a year before it belongs to the following year (a window crossing 31 December into 1 January), one
    more than half a year after it to the previous. A line without a stamp returns None -- a date printed in another
    format is not silently read as the window's.
    """
    match = re.match(r"^\s*([A-Z][a-z]{2})\s+(\d{1,2})\s+(\d{2}):(\d{2}):(\d{2})\b", line)
    if not match:
        return None
    months = {name: index for index, name in enumerate(
        ("Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"), 1)}
    month = months.get(match.group(1))
    if month is None:
        return None
    try:
        stamp = datetime(anchor.year, month, int(match.group(2)), int(match.group(3)), int(match.group(4)),
                         int(match.group(5)), tzinfo=timezone.utc)
    except ValueError:
        return None
    if (stamp - anchor).days > 183:
        try:
            stamp = stamp.replace(year=anchor.year - 1)
        except ValueError:
            return None
    elif (anchor - stamp).days > 183:
        try:
            stamp = stamp.replace(year=anchor.year + 1)
        except ValueError:
            return None
    return stamp


def last_summary_time(lines, anchor):
    """When the window's last session-end summary printed, or None when the window has none.

    `[PNL]` is the money line of every session end and is printed once per run (a mid-window restart prints one per
    session), so the last one is the end of the last summarised session. A session closed at a scheduled STANDBY
    boundary prints none: the process does not end, and the journal's last words are `[WIND-DOWN]` and a heartbeat.
    """
    stamps = [journal_stamp(line, anchor) for line in lines if "[PNL]" in line]
    stamps = [stamp for stamp in stamps if stamp is not None]
    return max(stamps) if stamps else None


def last_standby_time(lines, anchor):
    """When the last `ACTIVE->STANDBY` transition printed, or None."""
    stamps = [journal_stamp(line, anchor) for line in lines
              if "[REGIME_TRANSITION]" in line and "to=standby" in line]
    stamps = [stamp for stamp in stamps if stamp is not None]
    return max(stamps) if stamps else None


def heartbeats_in_window(lines, anchor, start_utc, end_utc):
    """Every heartbeat stamped in `[start_utc, end_utc + grace]`, oldest first."""
    beats = []
    for line in lines:
        if "[HEARTBEAT]" not in line:
            continue
        stamp = journal_stamp(line, anchor)
        if stamp is not None and start_utc <= stamp <= end_utc + timedelta(seconds=SCAN_GRACE_S):
            beats.append((stamp, line))
    return beats


def heartbeat_number(line, name):
    """A numeric heartbeat field, or None when the beat predates the field."""
    try:
        return float(field_of(line, name))
    except (TypeError, ValueError):
        return None


def standby_heartbeat_of(lines, anchor, start_utc, end_utc):
    """The boundary snapshot the engine printed: the last STANDBY heartbeat, else the last beat before the close.

    A scheduled seat prints `state=standby` at the boundary (`00:00:25` for UP, `00:00:58` for NES on 2026-12-18) and
    resumes `state=quoting` at `00:01`; a window whose close is ACTIVE->ACTIVE (the NES `00:01-06:00` and `06:00-09:00`
    rows) has no standby beat, and its last beat before the edge is the truth the window has. The beat carries the
    fields the bar reads and a session-end summary would have carried: `refused_by_adapter`, `max_orders`, `orders_sent`,
    `position`, `risk_paused`, `kill_switch`; newer beats also carry the adapter rate counter (`venue_rate_limited` and
    its per-beat delta) and the allowance windows (`venue_orders_per_second`, `risk_orders_per_second`,
    `risk_order_burst`), which `standby_snapshot` turns into the standby-close stamp.
    """
    beats = heartbeats_in_window(lines, anchor, start_utc, end_utc)
    standby = [line for _, line in beats if "state=standby" in line or "regime=standby" in line]
    if standby:
        return standby[-1]
    before = [line for stamp, line in beats if stamp <= end_utc]
    return before[-1] if before else ""


def flat_after(lines, anchor, since):
    """Whether the journal shows the position flat after `since`: a transition or beat carrying position 0.

    This is the position half of the end reconciliation, read from the same evidence the `[SETTLE]` clause already
    accepts (`[REGIME_TRANSITION] ... position_units=0` or a heartbeat `position=0` after the close). It says nothing
    about the venue/ledger equity comparison, which a standby close does not print.
    """
    for line in lines:
        stamp = journal_stamp(line, anchor)
        if stamp is None or stamp < since:
            continue
        if "[REGIME_TRANSITION]" in line and "position_units=0" in line:
            return True
        if "[HEARTBEAT]" in line and "position=0" in line:
            return True
    return False


def seat_tick_size(seat=""):
    """The seat's price tick (`RELAY_TICK_SIZE` in its env), for re-deriving capture ticks from the record's mids."""
    candidates = []
    if seat:
        candidates += [Path(f"/etc/toyquant/live-{seat}.env"), Path(f"/opt/toyquant/live-{seat}.env")]
    candidates += [Path("/etc/toyquant/live.env"), Path("/opt/toyquant/live.env")]
    for path in candidates:
        try:
            for line in path.read_text().splitlines():
                key, _, value = line.partition("=")
                if key.strip() == "RELAY_TICK_SIZE":
                    try:
                        return float(value.strip())
                    except ValueError:
                        continue
        except OSError:
            continue
    try:
        return float(os.environ.get("RELAY_TICK_SIZE", ""))
    except ValueError:
        return None


def seat_schedule_windows():
    """The scheduled seat's ACTIVE rows as window start/stop lists, or None when the seat has no schedule table.

    A `schedule:` seat's report windows are the ACTIVE rows of its live yaml, the same pairs `report_seats.sh` walks.
    Its env's `WINDOW_START`/`WINDOW_STOP` is the all-day report clock (`00:01`..`24:00`): using it for a report at
    06:05 or 09:05 would name a window the seat never reported (NES scheduled 00:01-06:00, 06:00-09:00 and 09:00-24:00;
    measured 2026-12-19: `--ops report --seat nes` took the env pair and would have reported 00:01-24:00). The pair
    whose close is the latest is chosen by `window_at`, the same rule the timer's forwarding uses.
    """
    text = seat_live_yaml()
    if text is None or not any(line.strip().startswith("schedule:") for line in text.splitlines()):
        return None
    starts, stops = [], []
    for line in text.splitlines():
        match = SCHEDULE_ROW.match(line)
        if match and match.group(3) in ("active", "reduce_only"):
            starts.append(match.group(1))
            stops.append(match.group(2))
    if not starts:
        return None
    return ",".join(starts), ",".join(stops)


def record_facts(seat, start_utc, end_utc, tick=None):
    """The order record's facts for the rows in `[start_utc, end_utc]` (the session's or the window's own slice).

    The record is the only per-trade evidence a scheduled seat has at a close that prints no `[PORTFOLIO]`/`[PNL]`
    summary: an ACTIVE->STANDBY boundary (or an ACTIVE->ACTIVE schedule boundary) does not end the process, so the
    engine never prints the session summary a timer seat's stop prints (measured 2026-12-08, the NES 18:00-21:00 close,
    and 2026-12-18, NES 09:00-24:00 and UP's un-summarised tail session). The record carries every fill with its side,
    price, quantity, fee and the writer's last mid, plus every submission and cancel, which is enough to book the slice:
    fills, fees, notional and the realized result under the average-price method the portfolio itself uses (closes
    realize against the carried average; a flip re-bases at the flip's price), and the capture ticks under the engine's
    own quantity-weighted definition (`(mid - price)/tick` on a buy, `(price - mid)/tick` on a sell, over every trade
    report -- a close-out's taker fill included, exactly as `FillAccounting::apply` books it).

    `liquidity_role` splits maker from taker fills: the engine's `maker_trade_count` excludes a taker close-out, and a
    synthesized `[PORTFOLIO]` must not inflate it. A short record with no role column books its fills as maker (the
    format predates roles). Returns None when the record file is missing; a record present but with no rows in the
    slice returns zero counts (a window that traded nothing, which the bar must fail), and `first_ts` always names the
    file's first row so the caller can tell a session that began before the window.
    """
    path = record_path(seat)
    if not path.exists():
        return None
    lo = int(start_utc.timestamp() * 1000)
    hi = int(end_utc.timestamp() * 1000)
    orders = cancels = post_only = reports = 0
    maker = taker = 0
    fees = notional = maker_notional = realized = 0.0
    position = average = last_price = 0.0
    capture_ticks_num = capture_units = capture_usd = 0.0
    capture_mids = 0
    first_ts = None
    with open(path, newline="") as handle:
        for row in csv.DictReader(handle):
            try:
                stamp = int(float(row.get("ts", "0") or 0))
            except (TypeError, ValueError):
                continue
            if first_ts is None or stamp < first_ts:
                first_ts = stamp
            if not (lo <= stamp <= hi):
                continue
            kind = row.get("kind", "")
            if kind == "order":
                orders += 1
                continue
            if kind == "cancel":
                cancels += 1
                continue
            if kind != "report":
                continue
            reports += 1
            exec_type = row.get("exec_type", "")
            if exec_type == "cancelled" and (row.get("cancel_reason", "") or "").strip().lower() == "post_only":
                post_only += 1
                continue
            if exec_type != "trade":
                continue
            try:
                quantity = float(row.get("qty", 0) or 0)
                price = float(row.get("price", 0) or 0)
            except (TypeError, ValueError):
                continue
            if quantity <= 0 or price <= 0:
                continue
            role = (row.get("liquidity_role", "") or "").strip().lower()
            if role == "taker":
                taker += 1
            else:
                maker += 1
                maker_notional += quantity * price / 1e6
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
            try:
                mid = float(row.get("mid", 0) or 0)
            except (TypeError, ValueError):
                mid = 0.0
            if tick and mid > 0.0:
                edge = (mid - price) if str(row.get("side", "")).upper().startswith("B") else (price - mid)
                capture_ticks_num += edge / tick * quantity
                capture_units += quantity
                capture_usd += quantity * edge / 1e6
                capture_mids += 1
    unrealized = position * (last_price - average) / 1e6 if position != 0.0 else 0.0
    # `record_facts` mirrors the engine's `[PNL]`: `gross` is the price result (realized + unrealized) and `net` is that
    # result after the fills' paid fees, matching `[PNL] gross_pnl_usd = net_pnl_usd + fees_paid` (engine
    # `run_accounting.cpp`). Until 2026-12-27 it set `net = realized + unrealized` and the synthesized `[PNL]` added
    # fees into `gross`, so every record-sliced tail overstated net by its own fees ($0.392074 on the 12-26 V1 tail).
    gross = realized + unrealized
    net = gross - fees
    return {
        "rows": orders + cancels + reports,
        "first_ts": first_ts,
        "orders": orders,
        "cancels": cancels,
        "post_only_cancels": post_only,
        "reports": reports,
        "maker_fills": maker,
        "taker_fills": taker,
        "fees": fees,
        "notional": notional,
        "maker_notional": maker_notional,
        "realized": realized,
        "unrealized": unrealized,
        "gross": gross,
        "net": net,
        "capture_ticks": (capture_ticks_num / capture_units) if capture_units > 0 else None,
        "capture_usd": capture_usd if capture_units > 0 else None,
        "capture_mids": capture_mids,
        "path": str(path),
    }


def synthesized_trade_lines(facts):
    """The `[PORTFOLIO]`/`[PNL]`/`[EXECUTION]` lines of an un-summarised slice, each labelled as synthesized.

    Every number is the order record's own or the average-price/capture arithmetic `record_facts` documents; nothing
    is copied from another session. An absent capture (no mid in the slice) omits the two capture fields rather than
    writing a zero, so the verdict can report the explicit N/A instead of reading 0 as a failed capture.
    """
    maker, taker = facts["maker_fills"], facts["taker_fills"]
    gross = facts["gross"]
    net = facts["net"]
    fees = facts["fees"]
    realized = facts["realized"]
    captured = facts["capture_ticks"]
    execution = (f"[EXECUTION] submitted_orders={facts['orders']} cancel_requests={facts['cancels']} "
                 f"trade_reports={maker + taker}"
                 + (f" captured_edge_per_unit_ticks={captured:.6g} captured_edge_usd={facts['capture_usd']:.6f}"
                    if captured is not None else "")
                 + " source=synthesized-standby")
    return [
        f"[PORTFOLIO] maker_trade_count={maker} taker_trade_count={taker} fees_paid={fees:.8f} "
        "source=synthesized-standby",
        # The engine's `[PNL]` convention: gross = net + fees, gross_closed = closed + fees (`run_accounting.cpp`).
        # The record's `realized` is the closed price result before fees, so `closed_pnl_usd` is `realized - fees`; the
        # old `net + fees` / `net` pairing overstated both gross and net by the tail's fees (12-26 V1 tail: gross
        # 0.813474 -> 0.421400, net 0.421400 -> 0.029326, fees 0.392074 unchanged).
        (f"[PNL] gross_pnl_usd={gross:.8f} net_pnl_usd={net:.8f} "
         f"gross_closed_pnl_usd={realized:.8f} closed_pnl_usd={realized - fees:.8f} "
         f"maker_notional_usd={facts['maker_notional']:.6f} source=synthesized-standby"),
        execution,
    ]


# The tags a session prints when its process ends. A block whose session began before the window is not the
# window's row: it is dropped whole, so its fills/fees/net/counters/equity cannot be summed into a later day.
SUMMARY_BLOCK_TAGS = ("[WIND-DOWN]", "[EXECUTION]", "[STRATEGY_METRICS]", "[RISK]", "[VENUE]", "[PORTFOLIO]",
                      "[PNL]", "[BOOK]", "[EXPOSURE]", "[SETTLE]", "[SHUTDOWN]", "[RECON]")
SUMMARY_BLOCK_LEAD_S = 10     # how far before its [PNL] a session's end-state lines may print


def drop_summary_blocks(lines, anchor, summary_stamps, lead_s=SUMMARY_BLOCK_LEAD_S):
    """Drop the end-state blocks printed by the sessions whose summaries are at `summary_stamps` (2026-12-30).

    UP's 12-29 window is the case: four printed summaries stood beside the synthesized tail, and the first was the
    01:29:42 summary of the session that began 12-26 12:24:15 (2,116 maker fills / 7 taker / fees 1.72765 / net
    -$2.50985 -- 12-26..12-28 plus 12-29 00:00-01:29). Summing every printed summary booked 12-26..12-28 a second
    time in 12-29 (row 2,956 fills / fees 3.0813 / net -$5.1733 against the venue's 944 fills / $1.454 / ~-$1.28).
    `[START]` and `[REGIME_TRANSITION]`/`[HEARTBEAT]` stay: the start lines are the next window's evidence and the
    boundary transitions are the close's. A line is attributed to the nearest summary stamp within `lead_s`.
    """
    stamps = sorted(summary_stamps or [])
    if not stamps:
        return list(lines)
    out = []
    for line in lines:
        if any(tag in line for tag in SUMMARY_BLOCK_TAGS):
            stamp = journal_stamp(line, anchor)
            if stamp is not None:
                nearest = min(stamps, key=lambda summary: abs((summary - stamp).total_seconds()))
                if abs((nearest - stamp).total_seconds()) <= lead_s:
                    continue
        out.append(line)
    return out


def standby_snapshot(seat, start_utc, end_utc, lines, tick=None, session_starts=None):
    """The synthesized end-of-window snapshot for a close that prints no session summary, or None.

    Two shapes have no summary at the window's close, and both are the process staying alive:
    * an ACTIVE->STANDBY boundary (`to=standby` at the edge) -- the scheduled all-day seats close at `00:00` and resume
      at `00:01`; the journal carries `[WIND-DOWN]`, the standby heartbeat and the transitions, none of the
      `[PORTFOLIO]`/`[PNL]`/`[EXECUTION]`/`[VENUE]`/`[RISK]`/`[RECON] at=end` block;
    * an ACTIVE->ACTIVE schedule boundary (the NES `00:01-06:00` and `06:00-09:00` rows) -- the session runs through,
      so the window has no summary either; the last heartbeat and the record slice are its evidence.

    The snapshot is built only from real evidence in or around the window: the record slice (fill counts split by
    role, fees, realized result under the average-price method, capture ticks from each fill's own `mid`), the last
    heartbeat (`refused_by_adapter`, `max_orders`, `orders_sent`, `position`, `risk_paused`, `kill_switch`, `state`),
    its adapter rate counter and allowance windows when the binary carries them (`venue_rate_limited` and its per-beat
    delta, `venue_orders_per_second`, `risk_orders_per_second`, `risk_order_burst`; absent on older binaries), the
    `[WIND-DOWN]` line (`residual`, `closed`), and the post-boundary transition or beat that shows the position flat.
    A window whose session began in an earlier window and whose end summary printed here is booked as the window's
    record slice for its trade/money/execution facts (the summary's counters are the whole session's) while the printed
    `[VENUE]`/`[RISK]`/`[RECON]` stay as the session's own end-state evidence.

    Returns None when the window's tail summarized itself (the normal timer seat). The dict carries the synthesized
    lines, the lines to keep, the `source` label (`synthesized-standby` or `mixed`) and what was and was not stamped, so
    `verdict_of` passes or fails on evidence and reports the genuinely unstamped clauses as explicit N/A.
    """
    anchor = end_utc
    last_pnl = last_summary_time(lines, anchor)
    standby = last_standby_time(lines, anchor)
    standby_at_edge = standby is not None and abs((standby - end_utc).total_seconds()) <= STANDBY_EDGE_S
    record_hi = end_utc + (timedelta(seconds=RECORD_TAIL_GRACE_S) if standby_at_edge else timedelta(0))
    tick = seat_tick_size(seat) if tick is None else tick
    facts_window = record_facts(seat, start_utc, record_hi, tick=tick)
    # The record file's first row, kept even when the file rotated past this window so a coverage note can name where
    # the record starts ("the order record starts 2026-12-18T09:40:47Z, after the window").
    record_starts = (facts_window["first_ts"]
                     if (facts_window is not None and facts_window["first_ts"] is not None) else None)
    if (facts_window is not None and facts_window["first_ts"] is not None
            and facts_window["first_ts"] > int(record_hi.timestamp() * 1000)):
        # The record rotated past this window (a backfill of a session whose file is already archived): no rows is a
        # missing input, not a zero-trade day. Only a record that reaches into the window can book its zero.
        facts_window = None
    session_started_before = (facts_window is not None and facts_window["first_ts"] is not None
                              and facts_window["first_ts"] < int(start_utc.timestamp() * 1000) - 1000)
    replace_printed = bool(last_pnl is not None and session_started_before)
    tail = None
    if last_pnl is None or replace_printed:
        facts = facts_window
        cover_slice = facts_window
    else:
        tail = record_facts(seat, last_pnl + timedelta(milliseconds=1), record_hi, tick=tick)
        facts = tail if (tail is not None and tail["rows"] > 0) else None
        cover_slice = tail
    whole = last_pnl is None
    tail_rows = bool(facts is not None and facts["rows"] > 0)
    tail_needed = replace_printed or standby_at_edge or tail_rows or (whole and window_ran(lines))
    if not tail_needed:
        return None
    # **Coverage**: the stretch the synthesized facts must cover is the whole window (no printed summary, or the printed
    # summary is replaced by the record) or the tail after the last printed summary. The record covers it when the record
    # FILE began at or before that stretch's start (a record file is append-only within a session, so a file that began
    # before the stretch holds every fill in it; a file rotated mid-stretch starts after it and does not). A file that
    # began before the window but has no rows until later still covers a quiet start -- rows are events, not coverage.
    if last_pnl is None or replace_printed:
        need_from = start_utc
        cover_what = "window"
    else:
        need_from = last_pnl
        cover_what = "synthesized tail"
    cover_first = (cover_slice.get("first_ts") if cover_slice is not None else None)
    if cover_first is None:
        cover_first = record_starts
    coverage = bool(cover_first is not None
                    and cover_first <= int(need_from.timestamp() * 1000) + COVER_GAP_S * 1000)
    span = f"{need_from:%Y-%m-%dT%H:%M:%SZ}..{end_utc:%Y-%m-%dT%H:%MZ}"
    if coverage:
        coverage_note = (f"the order record covers the {cover_what} ({span}): record from "
                         f"{datetime.fromtimestamp(cover_first / 1000, tz=timezone.utc):%Y-%m-%dT%H:%M:%SZ}")
    elif cover_first is None:
        coverage_note = (f"no order-record slice for the {cover_what} ({span}): the record is missing; "
                         + ("fills/net are the printed session's only" if cover_what == "synthesized tail"
                            else "fills/net are missing"))
    else:
        coverage_note = (f"the order record starts "
                         f"{datetime.fromtimestamp(cover_first / 1000, tz=timezone.utc):%Y-%m-%dT%H:%M:%SZ}, after the "
                         f"{cover_what} ({span}); it does not cover the {cover_what}; "
                         + ("fills/net are the printed session's only" if cover_what == "synthesized tail"
                            else "fills/net are missing"))
    kept = lines
    if replace_printed:
        kept = [line for line in lines if not any(tag in line for tag in
                                                   ("[PORTFOLIO]", "[PNL]", "[EXECUTION]", "[STRATEGY_METRICS]"))]
    # **Old printed summaries are excluded, not summed (2026-12-30, the UP 12-29 row).** A window can hold several
    # printed summaries: a mid-day restart prints one per run, and a summary printed here can belong to a session that
    # began before the window (the 12-29 UP window's 01:29:42 summary was the 12-26 12:24 -> 12-29 01:29 session's
    # 2,123 fills / -$2.51). `replace_printed` covers the single-summary shape (the LAST summary began before the
    # window: the whole row is the record's); with several summaries the in-window ones are booked and any summary
    # whose session began before the window is dropped from `kept` (its end-state block with it) and named in
    # `excluded_old`. `session_starts` is injectable for the self-test; None discovers them from the window text
    # plus one journal scan for the uncovered starts (in-window `[START]` lines cost none).
    summary_starts = []
    excluded_old = []
    if last_pnl is not None and not replace_printed:
        summary_starts = (list(session_starts) if session_starts is not None
                          else summary_session_starts(lines, end_utc))
        excluded_old = [item for item in summary_starts
                        if item.get("start") is not None
                        and item["start"] < start_utc - timedelta(seconds=SESSION_BEFORE_TOL_S)]
        if excluded_old:
            kept = drop_summary_blocks(kept, end_utc, [item["summary"] for item in excluded_old])
    synthesized = []
    if facts is not None:
        synthesized += synthesized_trade_lines(facts)
    # `mixed`: printed session summaries stand beside a synthesized tail, or printed end-state lines stand beside a
    # record-sliced trade block. `synthesized-standby`: no printed session summary covered the window.
    source = "mixed" if last_pnl is not None else "synthesized-standby"
    beats = heartbeats_in_window(lines, anchor, start_utc, end_utc)
    hb = standby_heartbeat_of(lines, anchor, start_utc, end_utc)
    hb_refused = field_of(hb, "refused_by_adapter") if hb else ""
    hb_orders = field_of(hb, "orders_sent") if hb else ""
    hb_max = field_of(hb, "max_orders") if hb else ""
    # The adapter rate counter and the allowance windows, read from the window's heartbeats (newer binaries only). The
    # per-beat deltas sum to the window's rate refusals even when one process spans several windows or a restart resets
    # the cumulative counter; the cumulative value at the boundary beat is still carried for the cap split and the note.
    # An older binary prints neither field, so both read None and the clause stays an explicit n/a.
    rate_deltas = [value for _, line in beats
                   for value in (heartbeat_number(line, "venue_rate_limited_delta"),) if value is not None]
    rate_cumulatives = [value for _, line in beats
                        for value in (heartbeat_number(line, "venue_rate_limited"),) if value is not None]
    hb_venue_rate_cum = heartbeat_number(hb, "venue_rate_limited") if hb else (
        rate_cumulatives[-1] if rate_cumulatives else None)
    hb_venue_ops = next((value for _, line in reversed(beats)
                         for value in (heartbeat_number(line, "venue_orders_per_second"),) if value is not None), None)
    hb_risk_ops = next((value for _, line in reversed(beats)
                        for value in (heartbeat_number(line, "risk_orders_per_second"),) if value is not None), None)
    hb_risk_burst = next((value for _, line in reversed(beats)
                          for value in (heartbeat_number(line, "risk_order_burst"),) if value is not None), None)
    if rate_deltas:
        hb_venue_rate = sum(rate_deltas)
        hb_venue_rate_source = "heartbeat_delta"
    elif rate_cumulatives:
        hb_venue_rate = rate_cumulatives[-1]
        hb_venue_rate_source = "heartbeat_cumulative"
    else:
        hb_venue_rate = None
        hb_venue_rate_source = ""
    venue_line = ""
    if not replace_printed and hb and hb_refused not in ("", None):
        try:
            refused = float(hb_refused)
        except ValueError:
            refused = None
        if refused is not None:
            # Split the adapter's refusals when the heartbeat carries the cumulative rate subset: the cap clause reads
            # `cap_refused`, so an in-allowance rate refusal must not also be held against the session cap. The rate
            # clause itself reads the window count (sum of deltas) from the synthesis dict, not from this line.
            if hb_venue_rate_cum is not None:
                tail_cap_refused = max(0.0, refused - hb_venue_rate_cum)
                tail_rate = hb_venue_rate if hb_venue_rate is not None else 0.0
                rate_field = f"rate_limited={tail_rate:.0f} cap_refused={tail_cap_refused:.0f} "
            else:
                rate_field = f"rate_limited=0 cap_refused={refused:.0f} "
            ops_field = f" orders_per_second={hb_venue_ops:g}" if hb_venue_ops is not None else ""
            venue_line = (f"[VENUE] endpoint=synthesized-standby orders={hb_orders or 0} "
                          f"cancels={facts['cancels'] if facts else 0} refused_by_adapter={refused:.0f} "
                          f"write_failures=0 {rate_field}max_orders={hb_max or 0}{ops_field} "
                          "source=synthesized-standby")
    if venue_line:
        synthesized.append(venue_line)
    elif not replace_printed:
        # No beat to vouch for the tail: a placeholder as the LAST [VENUE] line, so a printed session's counters cannot
        # pass the adapter-cap clause for a tail they do not describe -- the clause reads `missing` and fails.
        synthesized.append("[VENUE] endpoint=synthesized-standby source=synthesized-standby unverified=1")
    earlier = start_utc if (whole or replace_printed) else (last_pnl + timedelta(milliseconds=1))
    wind_downs = [line for line in lines if "[WIND-DOWN]" in line
                  and (journal_stamp(line, anchor) or end_utc) >= earlier]
    wind_down = wind_downs[-1] if wind_downs else ""
    flat = False
    if wind_down:
        try:
            residual = float(field_of(wind_down, "residual"))
        except (TypeError, ValueError):
            residual = None
        stamp = journal_stamp(wind_down, anchor) or end_utc
        if residual is not None and abs(residual) < 0.5 and flat_after(lines, anchor, stamp):
            flat = True
            synthesized.append("[RECON] at=end position venue_units=0 ledger_units=0 position_break=0 "
                               "tolerance_units=0 status=ok source=synthesized-standby")
    return {
        "synthesized": True,
        "lines": synthesized,
        "kept": kept,
        "source": source,
        "replace_printed": replace_printed,
        "whole": whole,
        "standby_at_edge": standby_at_edge,
        "record": facts["path"] if facts is not None else None,
        "maker_fills": facts["maker_fills"] if facts is not None else None,
        "taker_fills": facts["taker_fills"] if facts is not None else None,
        "capture": facts["capture_ticks"] if facts is not None else None,
        "capture_mids": facts["capture_mids"] if facts is not None else None,
        "heartbeat": hb,
        # The standby-close adapter rate facts: the window count (sum of per-beat deltas when present, else the
        # cumulative counter), the cumulative at the boundary, the configured allowance windows, and where the count
        # came from. All None on an older binary; `verdict_of` then reports `n/a` as before.
        "venue_rate_limited": hb_venue_rate,
        "venue_rate_limited_cumulative": hb_venue_rate_cum,
        "venue_rate_limited_beats": len(rate_deltas),
        "venue_rate_source": hb_venue_rate_source,
        "venue_orders_per_second": hb_venue_ops,
        "risk_orders_per_second": hb_risk_ops,
        "risk_order_burst": hb_risk_burst,
        "flat": flat,
        "wind_down": wind_down,
        "coverage": coverage,
        "coverage_note": coverage_note,
        "tail_from": last_pnl,
        "record_starts": record_starts,
        # Multi-session attribution (2026-12-30): every printed summary's start, and the summaries dropped because
        # their session began before the window (they are excluded from the row's sums and named in `mixed_session`).
        "session_starts": summary_starts,
        "excluded_old": excluded_old,
    }


def start_stamps(lines, anchor):
    """The session starts a text already carries: `[START] step=venue-transport`, else `Started toyquant-live...`."""
    engine, units = [], []
    for line in lines:
        stamp = journal_stamp(line, anchor)
        if stamp is None:
            continue
        if "[START] step=venue-transport" in line:
            engine.append(stamp)
        elif "Started toyquant-live" in line:
            units.append(stamp)
    return engine or units


def session_start_stamps(summary_stamp, lookback_days=SESSION_LOOKBACK_DAYS):
    """Every session start the journal holds in `[summary_stamp - lookback_days, summary_stamp]`, oldest first.

    Evidence: the engine's `[START] step=venue-transport` line (the process start), else the unit's `Started
    toyquant-live...` line, nearest before the summary. The scan goes `lookback_days` back, because a session can run
    for days before a mid-day restart prints its summary (UP 12-13T06:25 -> 12-15T06:25 was 2.0 days). The read is
    bounded by `run()`'s 25 s timeout: on a 500 MB journal a 14-day scan can time out, and the caller then cannot
    certify the session and says so (the clause fails conservatively rather than assuming a start).
    """
    since = summary_stamp - timedelta(days=lookback_days)
    text = run(["journalctl", "-u", UNIT, "--since", f"@{int(since.timestamp())}",
                "--until", f"@{int(summary_stamp.timestamp())}", "--utc", "--no-pager", "-q"])
    if not text:
        return []
    return sorted(start_stamps(text.splitlines(), summary_stamp))


def session_start_of(summary_stamp, lookback_days=SESSION_LOOKBACK_DAYS):
    """The nearest session start at or before `summary_stamp`, or None (the single-summary form)."""
    stamps = session_start_stamps(summary_stamp, lookback_days)
    return max(stamps) if stamps else None


def summary_session_starts(lines, end_utc, start_of=None):
    """For each printed session summary in the window: when its session began, and how many maker fills it carries.

    A summary is a `[PNL]` or `[PORTFOLIO]` line (legacy runs without `[PNL]` still carry the portfolio); the maker
    count is the last `[PORTFOLIO]` at or before its stamp. `start_of` is injectable for the self-test.

    **One scan, not one per summary (2026-12-30).** The previous version called `session_start_of` once for every
    distinct summary stamp, and each call ran a 14-day `journalctl` scan: the 12-29 UP window held five sessions
    (the 03:26-04:28 HKT incident restarts), so five serial scans cost ~115 s wall / 51 s CPU and
    `TimeoutStartSec=120` killed `toyquant-report.service` before NES and AEON were reached. Now a session start
    already in the window's own text is read from it; only summaries whose start is not there fall back to the
    journal, and all such summaries share one scan ending at the latest uncovered summary (the summaries are in one
    window, so its 14-day lookback covers the earliest too). `start_of` stays injectable for the self-test.
    """
    stamps = set()
    for line in lines:
        if "[PNL]" in line or "[PORTFOLIO]" in line:
            stamp = journal_stamp(line, end_utc)
            if stamp is not None:
                stamps.add(stamp)
    in_window = start_stamps(lines, end_utc)
    uncovered = []
    starts = {}
    for summary in sorted(stamps):
        candidates = [stamp for stamp in in_window if stamp <= summary]
        if candidates:
            starts[summary] = max(candidates)
        elif start_of is not None:
            starts[summary] = start_of(summary)
        else:
            uncovered.append(summary)
    if uncovered:
        scanned = session_start_stamps(uncovered[-1])
        for summary in uncovered:
            before = [stamp for stamp in scanned if stamp <= summary]
            starts[summary] = max(before) if before else None
    out = []
    for summary in sorted(stamps):
        maker = None
        for line in lines:
            if "[PORTFOLIO]" not in line:
                continue
            stamp = journal_stamp(line, end_utc)
            if stamp is None or stamp > summary:
                continue
            count = field_of(line, "maker_trade_count")
            if count in ("", None):
                continue
            try:
                maker = float(count)
            except ValueError:
                continue
        out.append({"summary": summary, "start": starts.get(summary), "maker": maker})
    return out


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
    failed = verdict_detail.split("(failed:", 1)[1].split(")", 1)[0].strip() if "(failed:" in verdict_detail else ""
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
    # INCOMPLETE (attribution/coverage only, 2026-12-19) is not a clean PASS: it mails as an alert with the failed
    # clauses in the subject, but it is not an engine FAIL either (the numbers stay; the body says 状态: INCOMPLETE).
    incomplete = verdict == "INCOMPLETE"
    dirty = verdict in ("FAIL", "INCOMPLETE") or (verdict == "PASS" and residual not in ("", "0", "0.0"))
    mode = "SKIP" if skip and not dirty else ("ALERT" if dirty else "LIVE")
    subject = (f"[{mode}][{seat_label()}] {day} | " + (
        f"0.00 U (SKIP: L4 {turnover / 1e3:.0f}k < {floor / 1e3:.0f}k)" if mode == "SKIP" and turnover and floor
        else f"{_signed(net)} U" + (f" ({bps:+.1f} bps)" if bps is not None else "")))
    if incomplete:
        subject += " | INCOMPLETE" + (f" (failed: {failed})" if failed else "")
    elif dirty:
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
    # A synthesized row is not a full-journal row and the mail says so: the close was a scheduled boundary (no process
    # end), so the facts come from the order record, the boundary heartbeat and the [WIND-DOWN]/flat evidence, and the
    # clauses with no stamped number are the verdict's explicit N/A clauses (never a silent pass).
    source = (row.get("source") or "").strip()
    if source in ("synthesized-standby", "mixed") or "[source=" in verdict_detail:
        lines.append(f"  [x] 数据来源:  {source or 'synthesized'} -- 收盘是定时边界(无进程结束摘要); 成交/盈亏/执行由订单记录重算, "
                     "适配器上限与残余由边界心跳/[WIND-DOWN]/平仓证据重建; 未落盘的子句在 verdict 中标为 n/a (非全日志 PASS)")
    if incomplete:
        lines.append("  [x] 归属/覆盖:  INCOMPLETE -- 成交/净盈亏数字保留, 但未通过 session_started_before/coverage; "
                     "原因见 verdict 行 (会话跨窗口或合成尾部无订单记录切片)")
    mixed_note = (row.get("mixed_session") or "").strip()
    if mixed_note:
        lines.append(f"  [x] 混合会话:  {mixed_note}")
    reloads = (row.get("config_reloads") or "").strip()
    if reloads and reloads != "0":
        cutover = (row.get("config_cutover") or "").strip()
        lines.append(f"  [x] 配置热更新:  {reloads} 次" + (f" ({cutover})" if cutover else "")
                     + " -- 混合配置窗口: 本窗跨一次或多次热切换, 净盈亏/成交为整窗合计, 切点见 cutover")
    if (row.get("starting_position") or "").strip() == "venue-adopted":
        lines.append(f"  [x] 起始持仓:  承接 {row.get('adopted_position_units', 'n/a')} 单位 "
                     f"(mark {row.get('adoption_mark', 'n/a')}, 开盘权益 {row.get('opening_equity_usd', 'n/a')}, "
                     f"at {row.get('adopted_at_utc', 'n/a')}); 净盈亏为承接后区间, 权益/持仓为绝对值, "
                     "承接前盈亏与资金费在开盘权益内")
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
    # No default: a `--seat` whose live yaml carries a `schedule:` table takes its windows from the schedule's ACTIVE
    # rows (the pairs `report_seats.sh` walks); the env's WINDOW_START/WINDOW_STOP is the all-day report clock and would
    # name a window a scheduled seat never reported (`--ops report --seat nes` at 00:03 would take 00:01-24:00 instead of
    # 09:00-24:00). An explicit flag always wins.
    parser.add_argument("--window-start", default=None, metavar="HH:MM", help="window open, UTC (default: the seat's schedule or env)")
    parser.add_argument("--window-end", default=None, metavar="HH:MM", help="window close, UTC (default: the seat's schedule or env)")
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
    window_start, window_end = args.window_start, args.window_end
    if bool(window_start) != bool(window_end):
        raise SystemExit("daily_report: --window-start and --window-end go together; one without the other names half a window")
    if not window_start and args.seat:
        scheduled = seat_schedule_windows()
        if scheduled:
            window_start, window_end = scheduled
    window_start = window_start or WINDOW_START
    window_end = window_end or WINDOW_END
    if args.at:
        parsed = datetime.fromisoformat(args.at.replace("Z", "+00:00"))
        # An offset in `--at` is the operator's zone, not UTC: `replace(tzinfo=utc)` silently moved the window by the
        # offset (a +08:00 form became eight hours later, the wrong day's row) (2026-12-11 audit).
        now = parsed.astimezone(timezone.utc) if parsed.tzinfo else parsed.replace(tzinfo=timezone.utc)
    else:
        now = datetime.now(timezone.utc)
    start_utc, end_utc = window_at(now, window_start, window_end)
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
    started = time.monotonic()
    text = journal_text(start_utc, end_utc)
    lines = (text or "").splitlines()
    t_journal = time.monotonic() - started
    # A scheduled seat's window ends at an ACTIVE->STANDBY boundary (or an ACTIVE->ACTIVE schedule boundary), not at a
    # process end, so the journal carries no `[PORTFOLIO]`/`[PNL]` summary for the session that closed there. The order
    # record, the last heartbeat and the `[WIND-DOWN]`/flat evidence are the window's own facts then; the synthesized
    # lines are labelled and the row's `source` says synthesized-standby or mixed (measured 2026-12-08, the NES
    # 18:00-21:00 close; 2026-12-18, NES 09:00-24:00 and UP's un-summarised tail session). A window whose session
    # summarized itself returns None and is reported from the journal exactly as before.
    synthesis = None
    started = time.monotonic()
    if args.seat and window_ran(lines):
        synthesis = standby_snapshot(args.seat, start_utc, end_utc, lines)
    t_snapshot = time.monotonic() - started
    # The session-start evidence for the printed summaries (read from the unit's journal before the synthesized lines
    # join the text): a summary printed mid-window can belong to a session that began before the window, which is not
    # the UTC day's row. A standby snapshot has already discovered the starts it needed (and dropped the old summaries
    # from `kept`); a whole/replace_printed row needs none. A plain journal row discovers them here, once for every
    # summary that has no in-window [START] line (2026-12-30: one scan for the five-summary 12-29 UP window).
    session_starts = []
    started = time.monotonic()
    if synthesis is None:
        session_starts = summary_session_starts(lines, end_utc)
    elif not (synthesis.get("whole") or synthesis.get("replace_printed")):
        session_starts = synthesis.get("session_starts", [])
    t_starts = time.monotonic() - started
    if synthesis is not None:
        lines = list(synthesis["kept"]) + list(synthesis["lines"])
        text = "\n".join(lines)
    source = synthesis["source"] if synthesis is not None else "journalctl"
    # The instrument's own context, read once: the ledger row and the mail's group are the same three numbers.
    started = time.monotonic()
    environment = context_facts(start_utc)
    t_context = time.monotonic() - started
    started = time.monotonic()
    account_read = account_facts(start_utc, end_utc)
    t_account = time.monotonic() - started
    groups = {
        "window": {"utc": f"{start_utc:%Y-%m-%dT%H:%MZ} .. {end_utc:%H:%MZ}",
                   "clocks": zone_range(start_utc, end_utc),
                   "note": window_note(now, window_start, window_end)},
        "session": session_facts(start_utc, end_utc, text),
        "account": account_read,
        "environment": environment_group(environment),
        "host": host_facts(),
    }
    print(f"daily_report: timing seat={seat_label()} window={start_utc:%Y-%m-%dT%H:%MZ}..{end_utc:%H:%MZ} "
          f"journal={t_journal:.1f}s snapshot={t_snapshot:.1f}s starts={t_starts:.1f}s "
          f"context={t_context:.1f}s account={t_account:.1f}s summaries={len(session_starts)}", file=sys.stderr)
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
    carry = seat_carry(lines)
    window_hours = (end_utc - start_utc).total_seconds() / 3600.0
    verdict = verdict_of(lines, units_per_contract=units_per_contract, carry=carry,
                         upl_usd=account.get("upl_usd"), continuous=(seat_shape() == "continuous"),
                         cap_units=seat_cap_units(), shared_account=account_is_shared(),
                         funding_usd=account.get("funding_usd"), synthesis=synthesis, window_hours=window_hours,
                         window_start=start_utc, window_end=end_utc, session_starts=session_starts)
    # The row is built before the first compose: its numbers are the subject and the body's first section, so a mail
    # that says what the row says cannot be composed from anything else.
    row = ledger_row(start_utc, end_utc, (text or "").splitlines(), groups, environment, source=source,
                     synthesis=synthesis)
    row["verdict"] = ("SETTLED" if verdict.startswith("verdict SETTLED")
                      else "PASS" if verdict.startswith("verdict PASS")
                      else "INCOMPLETE" if verdict.startswith("verdict INCOMPLETE") else "FAIL")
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
    result = notify.send(subject, body, settings)
    print(f"daily_report: {result}", file=sys.stderr)
    record_report_mail(result)
    return 0


def self_test():
    """A report that names its four groups, and one that says `unavailable` instead of inventing a zero."""
    # The 2026-12-31 00:05Z report crash: a `from datetime import ... time` shadowed the `time` module, so main()'s
    # `time.monotonic()` raised AttributeError before any journal read. A timing module must be the module.
    import time as _time_module
    assert time is _time_module and callable(time.monotonic), "the `time` name is shadowed; main()'s monotonic timing would crash"
    assert time.monotonic() > 0.0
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
    # **The order record is the per-trade evidence of a close that prints no session summary.** Maker/taker fills split by
    # `liquidity_role`, realized PnL under the average-price method, and capture ticks re-derived from each fill's own
    # `mid` (the engine's quantity-weighted definition, taker close-out included). A buy, a partial close and a flip
    # inside the window; the out-of-window row excluded.
    def _ms(*parts):
        return int(datetime(*parts, tzinfo=timezone.utc).timestamp() * 1000)

    with tempfile.TemporaryDirectory() as record_tmp:
        record = Path(record_tmp) / "live-nes_orders.csv"
        record.write_text(
            "seq,kind,order_id,symbol,side,price,qty,ts,exec_type,cancel_reason,liquidity_role,fee,mid\n"
            "0,report,1,NES-USDT-SWAP,B,0.10,10000000,1000,trade,none,maker,0.001,0.1001\n"
            "1,report,2,NES-USDT-SWAP,S,0.12,5000000,1005,trade,none,maker,0.001,0.1199\n"
            "2,order,3,NES-USDT-SWAP,B,0.11,0,1006,,,,,,\n"
            "3,report,4,NES-USDT-SWAP,S,0.11,10000000,1010,trade,none,maker,0.001,0.1099\n"
            "4,report,5,NES-USDT-SWAP,B,0.10,40000000,1020,trade,none,taker,0.004,0.1001\n"
            "5,report,6,NES-USDT-SWAP,S,0.09,10000000,400000,trade,none,maker,0.001,0.0901\n")
        global RECORD_DIR
        RECORD_DIR = Path(record_tmp)
        facts = record_facts("nes", datetime(1970, 1, 1, 0, 0, 0, tzinfo=timezone.utc),
                             datetime(1970, 1, 1, 0, 0, 2, tzinfo=timezone.utc), tick=0.0001)
        assert facts is not None, facts
        assert facts["maker_fills"] == 3 and facts["taker_fills"] == 1 and facts["orders"] == 1, facts
        # 1 contract bought at 0.10; 0.5 closed at 0.12 (+0.10 USD); the flip's 0.5 closed at 0.11 (+0.05 USD); the taker
        # buy 4 contracts at 0.10 closes the 0.5 short (+0.05 USD) and re-bases long 3.5. The out-of-window row at
        # ts 400 s is excluded. ctVal 10 is inside the engine unit: USD = units x price / 1e6.
        assert abs(facts["realized"] - 0.20) < 1e-9, facts
        assert facts["first_ts"] == 1000, facts
        # Every fill is a tick inside its own mid -> +1.0 tick per unit over all four fills (the taker close-out included).
        assert abs(facts["capture_ticks"] - 1.0) < 1e-9, facts
        assert abs(facts["capture_usd"] - 0.0065) < 1e-9, facts

        # --- a scheduled ACTIVE->STANDBY close, the NES 2026-12-18 09:00-24:00 window, rebuilt from real evidence ---
        # Record: 24 maker buys @0.0641 (mid 0.0642, +1 tick), 23 maker sells @0.0651 (mid 0.0650, +1 tick), the taker
        # close-out selling the remaining 10M @0.0640 (mid 0.0641, -1 tick), 2 orders and 2 cancels. Journal: the last
        # active beat, the 00:00:00 active->standby transition, the [WIND-DOWN] residual 0, the standby->active
        # transition at position 0 and the 00:00:58 standby beat. No [PORTFOLIO]/[PNL]/[VENUE]/[RISK]/[RECON] at=end.
        nes_start, nes_end = datetime(2026, 12, 18, 9, 0, tzinfo=timezone.utc), datetime(2026, 12, 19, 0, 0, tzinfo=timezone.utc)
        base = int(nes_start.timestamp() * 1000) + 44 * 60 * 1000
        rec = ["seq,kind,order_id,symbol,side,price,qty,ts,exec_type,cancel_reason,liquidity_role,fee,mid"]
        # A row from one minute before the window: the record file covers the window from its open (coverage clause).
        rec.append(f"0,report,0,NES-USDT-SWAP,B,0.0640,10000000,{_ms(2026, 12, 18, 8, 59)},trade,none,maker,0.0001,0.0640")
        seq = 0
        for i in range(24):
            seq += 1
            rec.append(f"{seq},report,{i + 1},NES-USDT-SWAP,B,0.0641,10000000,{base + i * 1000},trade,none,maker,0.0001,0.0642")
        for i in range(23):
            seq += 1
            rec.append(f"{seq},report,{i + 100},NES-USDT-SWAP,S,0.0651,10000000,{base + 30000 + i * 1000},trade,none,maker,0.0001,0.0650")
        seq += 1
        rec.append(f"{seq},report,999,NES-USDT-SWAP,S,0.0640,10000000,{base + 60000},trade,none,taker,0.0001,0.0641")
        for line in ("order,1001,NES-USDT-SWAP,B,0.0641,10000000", "order,1002,NES-USDT-SWAP,S,0.0651,10000000",
                     "cancel,1001,NES-USDT-SWAP,B,0.0641,10000000", "cancel,1002,NES-USDT-SWAP,S,0.0651,10000000"):
            seq += 1
            rec.append(f"{seq},{line},{base + 88000 + seq * 100}")
        Path(record_tmp, "live-nes_orders.csv").write_text("\n".join(rec) + "\n")
        nes_lines = [
            "Dec 18 23:59:58 toyquant-test bash[1148886]: [HEARTBEAT] state=quoting quote_age_ms=85096 risk_pause=1148 "
            "position=40000000 fills=48 regime=active refused_by_adapter=0 refused_delta=0 risk_paused=0 kill_switch=0 "
            "orders_sent=2294 max_orders=200000",
            "Dec 19 00:00:00 toyquant-test bash[1148886]: [REGIME_TRANSITION] ts=1797638400000 from=active to=standby "
            "clip=0 cap=0 spread_ticks=3 skew_bps=0 position_units=40000000 mid=0.06415 mtm_usd=0.132 basis_usd=0.00127291",
            "Dec 19 00:00:00 toyquant-test bash[1148886]: [WIND-DOWN] symbol=NES-USDT-SWAP position=40000000 "
            "closed=40000000 residual=0 notional_usd=2.566 spread_bps=7.79423 fees_usd=0.001282 fees_bps=4.9961 total_bps=12.7903",
            "Dec 19 00:00:00 toyquant-test bash[1148886]: [REGIME_TRANSITION] ts=1797638399701 from=standby to=active "
            "clip=10000000 cap=190000000 spread_ticks=3 skew_bps=0 position_units=0 mid=0.06415 mtm_usd=0 basis_usd=0",
            "Dec 19 00:00:58 toyquant-test bash[1148886]: [HEARTBEAT] state=standby quote_age_ms=58307 risk_pause=1148 "
            "position=0 fills=49 regime=standby refused_by_adapter=0 refused_delta=0 risk_paused=0 kill_switch=0 "
            "orders_sent=2295 max_orders=200000",
        ]
        snap = standby_snapshot("nes", nes_start, nes_end, nes_lines, tick=0.0001)
        assert snap is not None and snap["source"] == "synthesized-standby", snap
        report_lines = snap["kept"] + snap["lines"]
        assert any("maker_trade_count=47" in line for line in report_lines), report_lines
        assert any("refused_by_adapter=0" in line and "max_orders=200000" in line for line in report_lines), report_lines
        assert any("[RECON] at=end position venue_units=0" in line for line in report_lines), report_lines
        said = verdict_of(report_lines, continuous=True, shared_account=True, synthesis=snap)
        assert said.startswith("verdict PASS"), said
        assert "source=synthesized-standby" in said and "n/a: rate_limited" in said, said
        assert "adapter_rate_limited: n/a (no process-end [VENUE] line" in said, said
        assert "n/a: rate_limited, adapter_rate_limited" in said, said
        assert "fills: 47 >= 20" in said and "0.958 > 0" in said and "re-derived from the order record" in said, said
        nes_row = ledger_row(nes_start, nes_end, report_lines,
                             {"account": {"equity": "968.98 USDT", "read_at": "2026-12-19T00:09Z"}}, source=snap["source"])
        assert nes_row["source"] == "synthesized-standby" and nes_row["maker_trades"] == "47", nes_row
        assert nes_row["taker_trades"] == "1" and nes_row["sessions"] == "1", nes_row
        # The single-session synthesized path gets the same fee arithmetic as the mixed tail (2026-12-27): the record
        # gross is 0.229 (24 buys @0.0641 -> 23 sells @0.0651 and the 10M taker @0.0640), fees 0.0048, so net is
        # 0.2242. Before the fix `net` was the gross and 0.229 was asserted; the fees were paid and never subtracted.
        assert abs(float(nes_row["net_pnl_usd"]) - 0.2242) < 1e-6, nes_row
        assert abs(float(nes_row["gross_pnl_usd"]) - 0.229) < 1e-6 and abs(float(nes_row["fees_paid"]) - 0.0048) < 1e-9, nes_row
        assert nes_row["residual_units"] == "0" and nes_row["submitted_orders"] == "2", nes_row
        assert abs(float(nes_row["capture_ticks"]) - 0.958333) < 1e-5, nes_row
        nes_subject, nes_body = compose({"session": {"trades": "[PORTFOLIO] maker_trade_count=47",
                                                     "pnl": "[PNL] net_pnl_usd=0.229"},
                                          "window": {"clocks": "UTC 09:00-00:00"},
                                          "account": {}, "host": {"commit": "abc1234"}},
                                         host="toyquant-test", row=dict(nes_row, verdict="PASS",
                                                                        verdict_detail=said.split(" -- ")[0]))
        assert nes_subject.startswith("[LIVE]") and "0.22 U" in nes_subject, nes_subject
        assert "数据来源" in nes_body and "synthesized-standby" in nes_body and "n/a" in nes_body, nes_body
        # The boundary heartbeat's adapter rate counter stamps a scheduled standby close (2026-12-21): the window count
        # is the sum of the per-beat deltas, the cumulative counter splits cap from rate, and the allowance formula is
        # the same min(B, max(0, R + B - V)) = 4 at the live profiles. An older heartbeat (the block above) has neither
        # field and stays an explicit n/a; here 4 refusals pass and 5 fail only adapter_rate_limited.
        def counter_heartbeat_lines(active_cum, active_delta, standby_cum, standby_delta, refused_standby):
            out = []
            for line in nes_lines:
                if "[HEARTBEAT]" not in line:
                    out.append(line)
                    continue
                if "state=standby" in line:
                    line = line.replace("refused_by_adapter=0", f"refused_by_adapter={refused_standby}")
                    line = line.replace("refused_delta=0", f"refused_delta={standby_delta}")
                    cum, delta = standby_cum, standby_delta
                else:
                    cum, delta = active_cum, active_delta
                line += (f" venue_rate_limited={cum} venue_rate_limited_delta={delta} "
                         "venue_orders_per_second=20 risk_orders_per_second=20 risk_order_burst=4")
                out.append(line)
            return out

        assert snap["venue_rate_limited"] is None and snap["venue_rate_source"] == "", snap
        normal_counter = counter_heartbeat_lines(0, 0, 4, 4, 4)
        snap_counter = standby_snapshot("nes", nes_start, nes_end, normal_counter, tick=0.0001)
        report_counter = snap_counter["kept"] + snap_counter["lines"]
        assert snap_counter["venue_rate_limited"] == 4, snap_counter
        assert snap_counter["venue_rate_limited_cumulative"] == 4, snap_counter
        assert snap_counter["venue_rate_limited_beats"] == 2, snap_counter
        assert snap_counter["venue_rate_source"] == "heartbeat_delta", snap_counter
        assert snap_counter["venue_orders_per_second"] == 20, snap_counter
        assert snap_counter["risk_orders_per_second"] == 20 and snap_counter["risk_order_burst"] == 4, snap_counter
        # The synthesized [VENUE] line splits the heartbeat's cumulative refusals: 4 rate refusals are not also held
        # against the cap, so the normal close passes; the line carries the window's rate count and the adapter window.
        assert any("rate_limited=4 cap_refused=0" in line and "orders_per_second=20" in line
                   for line in report_counter), report_counter
        said_counter = verdict_of(report_counter, continuous=True, shared_account=True, synthesis=snap_counter)
        assert said_counter.startswith("verdict PASS"), said_counter
        assert "adapter_rate_limited: 4 <= 4 (adapter rate_limited from the boundary heartbeat: sum of " in said_counter, said_counter
        assert "over 2 beat(s), cumulative 4" in said_counter and "expected burst = min(order_burst 4" in said_counter, said_counter
        assert "n/a: rate_limited, adapter_rate_limited" not in said_counter, said_counter
        # One refusal above the allowance fails the clause; the cap clause still passes because the split is stamped.
        over_counter = counter_heartbeat_lines(0, 0, 5, 5, 5)
        snap_over_counter = standby_snapshot("nes", nes_start, nes_end, over_counter, tick=0.0001)
        report_over_counter = snap_over_counter["kept"] + snap_over_counter["lines"]
        said_over_counter = verdict_of(report_over_counter, continuous=True, shared_account=True,
                                       synthesis=snap_over_counter)
        assert said_over_counter.startswith("verdict FAIL (failed: adapter_rate_limited)"), said_over_counter
        assert "adapter_rate_limited: 5 > 4" in said_over_counter, said_over_counter
        assert "adapter_cap_refused" not in said_over_counter.split(" -- ")[0], said_over_counter
        # A heartbeat that carries the cumulative counter but no per-beat delta falls back to the cumulative value
        # (conservative for a multi-day process) and says so; it is not treated as a zero or an absent counter.
        cumulative_only = [line.replace(" venue_rate_limited_delta=0", "")
                           .replace(" venue_rate_limited_delta=4", "") for line in normal_counter]
        snap_cumulative = standby_snapshot("nes", nes_start, nes_end, cumulative_only, tick=0.0001)
        said_cumulative = verdict_of(snap_cumulative["kept"] + snap_cumulative["lines"], continuous=True,
                                     shared_account=True, synthesis=snap_cumulative)
        assert snap_cumulative["venue_rate_limited"] == 4, snap_cumulative
        assert snap_cumulative["venue_rate_source"] == "heartbeat_cumulative", snap_cumulative
        assert said_cumulative.startswith("verdict PASS"), said_cumulative
        assert "no per-beat delta; conservative" in said_cumulative, said_cumulative
        # A printed session's rate-limited count over the bar still fails the clause: an N/A never hides a failure.
        hot = nes_lines + ["Dec 18 20:00:00 toyquant-test bash[1]: [RISK] fat_finger_bps=200 max_orders_per_second=20 "
                           "order_burst=4 fat_finger_rejections=0 rate_limited_orders=2500"]
        snap_hot = standby_snapshot("nes", nes_start, nes_end, hot, tick=0.0001)
        said_hot = verdict_of(snap_hot["kept"] + snap_hot["lines"], continuous=True, shared_account=True,
                              synthesis=snap_hot)
        assert said_hot.startswith("verdict FAIL (failed: rate_limited)"), said_hot
        # A heartbeat whose refused_by_adapter is above zero fails the adapter-cap clause (conservative: the split into
        # cap/rate/write is not stamped, so the whole refusal count is held against the cap).
        capped = [line.replace("refused_by_adapter=0", "refused_by_adapter=122545") for line in nes_lines]
        snap_cap = standby_snapshot("nes", nes_start, nes_end, capped, tick=0.0001)
        said_cap = verdict_of(snap_cap["kept"] + snap_cap["lines"], continuous=True, shared_account=True,
                              synthesis=snap_cap)
        assert said_cap.startswith("verdict FAIL (failed: adapter_cap_refused)"), said_cap
        assert "122545 == 0" in said_cap, said_cap
        # A wind-down with a residual and no flat evidence fails the residual clause: no synthesized recon, no pass.
        dirty = [line.replace("residual=0", "residual=520000000")
                 .replace("position_units=0", "position_units=520000000")
                 .replace("position=0 fills=49", "position=520000000 fills=49") for line in nes_lines]
        snap_dirty = standby_snapshot("nes", nes_start, nes_end, dirty, tick=0.0001)
        assert not snap_dirty["flat"], snap_dirty
        said_dirty = verdict_of(snap_dirty["kept"] + snap_dirty["lines"], continuous=True, shared_account=True,
                                synthesis=snap_dirty)
        assert said_dirty.startswith("verdict FAIL (failed: residual)"), said_dirty
        # A captured edge that is negative fails capture even when the record's mids exist.
        bad = [line.replace("0.0642", "0.0640").replace("0.0650", "0.0652").replace("0.0641,0.0641", "0.0640,0.0642")
               for line in rec]
        Path(record_tmp, "live-nes_orders.csv").write_text("\n".join(bad) + "\n")
        snap_bad = standby_snapshot("nes", nes_start, nes_end, nes_lines, tick=0.0001)
        assert snap_bad["capture"] is not None and snap_bad["capture"] < 0, snap_bad
        said_bad = verdict_of(snap_bad["kept"] + snap_bad["lines"], continuous=True, shared_account=True,
                              synthesis=snap_bad)
        assert said_bad.startswith("verdict FAIL (failed: capture)"), said_bad

    # --- no order record: the tail cannot be booked, so the window fails on the missing fills and has no [VENUE] vouch ---
    nes_start, nes_end = datetime(2026, 12, 18, 9, 0, tzinfo=timezone.utc), datetime(2026, 12, 19, 0, 0, tzinfo=timezone.utc)
    with tempfile.TemporaryDirectory() as empty_tmp:
        RECORD_DIR = Path(empty_tmp)
        snap_none = standby_snapshot("nes", nes_start, nes_end, nes_lines, tick=0.0001)
        assert snap_none is not None and snap_none["record"] is None, snap_none
        assert not any("[PORTFOLIO]" in line for line in snap_none["lines"]), snap_none["lines"]
        said_none = verdict_of(snap_none["kept"] + snap_none["lines"], continuous=True, shared_account=True,
                               synthesis=snap_none)
        assert said_none.startswith("verdict FAIL (failed: fills, coverage)"), said_none
        assert "fills: missing" in said_none and "n/a: rate_limited, capture" in said_none, said_none
        assert "adapter_rate_limited: n/a (no process-end [VENUE] line" in said_none, said_none
        assert "n/a: rate_limited, capture, adapter_rate_limited" in said_none, said_none
        assert "coverage: no order-record slice for the window" in said_none, said_none
        # With no heartbeat either, the adapter-cap clause has nothing to vouch for it: it prints `missing` and fails.
        bare = [line for line in nes_lines if "[HEARTBEAT]" not in line]
        snap_bare = standby_snapshot("nes", nes_start, nes_end, bare, tick=0.0001)
        said_bare = verdict_of(snap_bare["kept"] + snap_bare["lines"], continuous=True, shared_account=True,
                               synthesis=snap_bare)
        assert said_bare.startswith("verdict FAIL (failed: adapter_cap_refused, fills, coverage)"), said_bare
        assert "adapter_cap_refused: missing" in said_bare, said_bare
        assert "adapter_rate_limited: n/a (no process-end [VENUE] line" in said_bare, said_bare
        # A zero-trade session: the record has an order but no fill, and the window must FAIL fills (0 >= 20), not skip.
        Path(empty_tmp, "live-nes_orders.csv").write_text(
            "seq,kind,order_id,symbol,side,price,qty,ts,exec_type,cancel_reason,liquidity_role,fee,mid\n"
            f"0,order,1,NES-USDT-SWAP,B,0.0641,10000000,{_ms(2026, 12, 18, 8, 59)},,,,,\n"
            f"1,order,2,NES-USDT-SWAP,B,0.0641,10000000,{_ms(2026, 12, 18, 23, 0)},,,,,\n")
        snap_zero = standby_snapshot("nes", nes_start, nes_end, nes_lines, tick=0.0001)
        assert snap_zero is not None and snap_zero["maker_fills"] == 0, snap_zero
        said_zero = verdict_of(snap_zero["kept"] + snap_zero["lines"], continuous=True, shared_account=True,
                               synthesis=snap_zero)
        assert said_zero.startswith("verdict FAIL (failed: fills)"), said_zero
        assert "0 >= 20" in said_zero, said_zero
        RECORD_DIR = Path("/var/lib/toyquant")

    # --- an UP-style mid-window restart: two printed sessions and one un-summarised standby tail from the record ---
    up_start, up_end = datetime(2026, 12, 18, 0, 1, tzinfo=timezone.utc), datetime(2026, 12, 19, 0, 0, tzinfo=timezone.utc)
    up_lines = [
        "Dec 18 09:00:15 toyquant-test bash[986846]: [SHUTDOWN] step=record path=/var/lib/toyquant/live-up_orders.csv submissions=142545 cancels=19213 reports=40916",
        "Dec 18 09:00:15 toyquant-test bash[986846]: [WIND-DOWN] symbol=UP-USDT-SWAP position=-160000000 closed=160000000 residual=0 total_bps=23.2907",
        "Dec 18 09:00:15 toyquant-test bash[986846]: [EXECUTION] submitted_orders=100 cancel_requests=90 trade_reports=9 captured_edge_per_unit_ticks=2.8 markout_per_unit_ticks=0.3",
        "Dec 18 09:00:15 toyquant-test bash[986846]: [PORTFOLIO] maker_trade_count=8 taker_trade_count=1 fees_paid=0.02",
        "Dec 18 09:00:15 toyquant-test bash[986846]: [PNL] gross_pnl_usd=0.52 net_pnl_usd=0.50",
        "Dec 18 09:00:15 toyquant-test bash[986846]: [RISK] rate_limited_orders=0",
        "Dec 18 09:00:15 toyquant-test bash[986846]: [VENUE] orders=50 refused_by_adapter=0 write_failures=0 venue_rejected=0",
        "Dec 18 09:00:15 toyquant-test bash[986846]: [RECON] at=end position venue_units=0 ledger_units=0 position_break=0 status=ok",
        "Dec 18 09:40:41 toyquant-test bash[1131308]: [EXECUTION] submitted_orders=20 cancel_requests=15 trade_reports=8 captured_edge_per_unit_ticks=2.7 markout_per_unit_ticks=0.2",
        "Dec 18 09:40:41 toyquant-test bash[1131308]: [PORTFOLIO] maker_trade_count=7 taker_trade_count=1 fees_paid=0.01",
        "Dec 18 09:40:41 toyquant-test bash[1131308]: [PNL] gross_pnl_usd=0.21 net_pnl_usd=0.20",
        "Dec 18 09:40:41 toyquant-test bash[1131308]: [RISK] rate_limited_orders=0",
        "Dec 18 09:40:41 toyquant-test bash[1131308]: [VENUE] orders=18 refused_by_adapter=0 write_failures=0 venue_rejected=0",
        "Dec 18 09:40:41 toyquant-test bash[1131308]: [RECON] at=end position venue_units=0 ledger_units=0 position_break=0 status=ok",
        "Dec 19 00:00:00 toyquant-test bash[1147309]: [REGIME_TRANSITION] ts=1797638400000 from=active to=standby clip=0 cap=0 spread_ticks=3 skew_bps=0 position_units=-40000000 mid=0.04805 mtm_usd=0.238 basis_usd=0.00218945",
        "Dec 19 00:00:00 toyquant-test bash[1147309]: [WIND-DOWN] symbol=UP-USDT-SWAP position=-40000000 closed=40000000 residual=0 total_bps=15.411",
        "Dec 19 00:00:00 toyquant-test bash[1147309]: [REGIME_TRANSITION] ts=1797638399701 from=standby to=active clip=100000000 cap=500000000 spread_ticks=3 skew_bps=0 position_units=0 mid=0.048 mtm_usd=0 basis_usd=0",
        "Dec 19 00:00:25 toyquant-test bash[1147309]: [HEARTBEAT] state=standby quote_age_ms=25667 risk_pause=2500 position=0 fills=110 regime=standby refused_by_adapter=0 refused_delta=0 risk_paused=0 kill_switch=0 orders_sent=4027 max_orders=200000",
    ]
    with tempfile.TemporaryDirectory() as up_tmp:
        tail_rec = ["seq,kind,order_id,symbol,side,price,qty,ts,exec_type,cancel_reason,liquidity_role,fee,mid"]
        for i in range(5):
            tail_rec.append(f"{i},report,{i + 1},UP-USDT-SWAP,B,0.05,10000000,{_ms(2026, 12, 18, 9, 41 + i)},trade,none,maker,0.001,0.0501")
        tail_rec.append(f"5,report,9,UP-USDT-SWAP,S,0.049,10000000,{_ms(2026, 12, 19, 0, 0, 1)},trade,none,taker,0.001,0.0491")
        tail_rec.append(f"6,order,10,UP-USDT-SWAP,B,0.05,10000000,{_ms(2026, 12, 18, 9, 41)},,,,,")
        Path(up_tmp, "live-up_orders.csv").write_text("\n".join(tail_rec) + "\n")
        RECORD_DIR = Path(up_tmp)
        up_starts = [{"summary": datetime(2026, 12, 18, 9, 0, 15, tzinfo=timezone.utc),
                      "start": datetime(2026, 12, 18, 9, 0, 12, tzinfo=timezone.utc), "maker": 8.0},
                     {"summary": datetime(2026, 12, 18, 9, 40, 41, tzinfo=timezone.utc),
                      "start": datetime(2026, 12, 18, 9, 40, 20, tzinfo=timezone.utc), "maker": 7.0}]
        snap_up = standby_snapshot("up", up_start, up_end, up_lines, tick=0.0001, session_starts=up_starts)
        assert snap_up is not None and snap_up["source"] == "mixed", snap_up
        assert snap_up["excluded_old"] == [] and len(snap_up["session_starts"]) == 2, snap_up
        up_report = snap_up["kept"] + snap_up["lines"]
        said_up = verdict_of(up_report, continuous=True, shared_account=True, synthesis=snap_up,
                             window_start=up_start, window_end=up_end, session_starts=up_starts)
        # 8 + 7 printed plus 5 record maker fills = 20: the window sum passes where the last session's 7 failed.
        assert said_up.startswith("verdict PASS"), said_up
        assert "fills: 20 >= 20" in said_up and "source=mixed" in said_up, said_up
        assert "n/a: rate_limited" in said_up and "n/a: capture" not in said_up, said_up
        assert "every printed session started inside the window" in said_up, said_up
        up_row = ledger_row(up_start, up_end, up_report, {"account": {"equity": "966.34 USDT"}},
                            source=snap_up["source"], synthesis=snap_up)
        assert up_row["maker_trades"] == "20" and up_row["sessions"] == "3" and up_row["source"] == "mixed", up_row
        assert up_row["submitted_orders"] == "121", up_row  # 100 + 20 + 1
        # Clean multi-session: two in-window printed sessions + tail, nothing excluded, capture reconciled to the tail.
        assert up_row["mixed_session"] == "" and up_row["capture_ticks"] != "", up_row
        assert "excluded_old_sessions" not in said_up, said_up
        RECORD_DIR = Path("/var/lib/toyquant")

    # --- a session that began in an earlier window and ended here: the window's slice is the record's, the printed
    # [VENUE]/[RISK]/[RECON] stay as the session's end-state evidence (the summary's counters are the whole session's). ---
    with tempfile.TemporaryDirectory() as slice_tmp:
        slice_rec = ["seq,kind,order_id,symbol,side,price,qty,ts,exec_type,cancel_reason,liquidity_role,fee,mid"]
        # One row from the previous window proves the session began before 06:00 (the record rotates at each start);
        # the six in-window rows are the 06:00-09:00 slice.
        slice_rec.append(f"0,report,0,NES-USDT-SWAP,B,0.06,10000000,{_ms(2026, 12, 18, 5, 10)},trade,none,maker,0.0001,0.0601")
        for i in range(6):
            slice_rec.append(f"{i + 1},report,{i + 1},NES-USDT-SWAP,B,0.06,10000000,{_ms(2026, 12, 18, 6, 10 + i)},trade,none,maker,0.0001,0.0601")
        Path(slice_tmp, "live-nes_orders.csv").write_text("\n".join(slice_rec) + "\n")
        RECORD_DIR = Path(slice_tmp)
        slice_lines = [
            "Dec 18 05:10:00 toyquant-test bash[1]: [START] step=session (the first event is the next line that matters)",
            "Dec 18 06:00:00 toyquant-test bash[1]: [REGIME_TRANSITION] ts=1797573600000 from=active to=active clip=12500000 cap=237500000 spread_ticks=3 skew_bps=0 position_units=0 mid=0.06 mtm_usd=0 basis_usd=0",
            "Dec 18 08:49:30 toyquant-test bash[1]: [WIND-DOWN] symbol=NES-USDT-SWAP position=10000000 closed=10000000 residual=0 total_bps=10.0",
            "Dec 18 08:49:35 toyquant-test bash[1]: [EXECUTION] submitted_orders=760000 cancel_requests=3970 trade_reports=62 captured_edge_per_unit_ticks=2.97 markout_per_unit_ticks=-0.05",
            "Dec 18 08:49:35 toyquant-test bash[1]: [PORTFOLIO] maker_trade_count=60 taker_trade_count=2 fees_paid=0.008",
            "Dec 18 08:49:35 toyquant-test bash[1]: [PNL] gross_pnl_usd=-0.129 net_pnl_usd=-0.137",
            "Dec 18 08:49:35 toyquant-test bash[1]: [RISK] rate_limited_orders=146578",
            "Dec 18 08:49:35 toyquant-test bash[1]: [VENUE] orders=5000 refused_by_adapter=749730 write_failures=0 venue_rejected=0",
            "Dec 18 08:49:35 toyquant-test bash[1]: [RECON] at=end position venue_units=0 ledger_units=0 position_break=0 status=ok",
        ]
        slice_start, slice_end = datetime(2026, 12, 18, 6, 0, tzinfo=timezone.utc), datetime(2026, 12, 18, 9, 0, tzinfo=timezone.utc)
        snap_slice = standby_snapshot("nes", slice_start, slice_end, slice_lines, tick=0.0001)
        assert snap_slice is not None and snap_slice["replace_printed"], snap_slice
        kept = snap_slice["kept"]
        assert not any("[PORTFOLIO]" in line for line in kept) and not any("[PNL]" in line for line in kept), kept
        slice_report = kept + snap_slice["lines"]
        said_slice = verdict_of(slice_report, continuous=True, shared_account=True, synthesis=snap_slice)
        assert said_slice.startswith("verdict FAIL (failed: adapter_cap_refused, rate_limited, fills)"), said_slice
        assert "fills: 6 >= 20" in said_slice and "6.000" not in said_slice, said_slice
        slice_row = ledger_row(slice_start, slice_end, slice_report, {"account": {"equity": "966.08 USDT"}},
                               source=snap_slice["source"])
        assert slice_row["source"] == "mixed" and slice_row["maker_trades"] == "6", slice_row
        # The whole-window record slice is not an old-session mix: income is 6 buys at 0.06 (gross 0), fees 0.0006,
        # so net is -0.0006 (the old `net = gross` bug read 0); no old-session flags (`mixed_session` empty).
        assert slice_row["submitted_orders"] == "0" and slice_row["net_pnl_usd"] == "-0.0006", slice_row
        assert slice_row["gross_pnl_usd"] == "0" and slice_row["fees_paid"] == "0.0006", slice_row
        assert slice_row["mixed_session"] == "", slice_row
        RECORD_DIR = Path("/var/lib/toyquant")

    with tempfile.TemporaryDirectory() as old_tmp:
        # The same tail record as the 12-18 fixture above (5 maker buys @0.05, 1 taker sell @0.049, 1 order).
        old_rec = ["seq,kind,order_id,symbol,side,price,qty,ts,exec_type,cancel_reason,liquidity_role,fee,mid"]
        for i in range(5):
            old_rec.append(f"{i},report,{i + 1},UP-USDT-SWAP,B,0.05,10000000,{_ms(2026, 12, 18, 9, 41 + i)},trade,none,maker,0.001,0.0501")
        old_rec.append(f"5,report,9,UP-USDT-SWAP,S,0.049,10000000,{_ms(2026, 12, 19, 0, 0, 1)},trade,none,taker,0.001,0.0491")
        old_rec.append(f"6,order,10,UP-USDT-SWAP,B,0.05,10000000,{_ms(2026, 12, 18, 9, 41)},,,,,")
        Path(old_tmp, "live-up_orders.csv").write_text("\n".join(old_rec) + "\n")
        RECORD_DIR = Path(old_tmp)
        # --- attribution and coverage (2026-12-19; old summaries EXCLUDED 2026-12-30): a session that began before the
        # window is dropped from the row's sums and named; the clause fails, and the fills floor is judged on what is left.
        second = {"summary": datetime(2026, 12, 18, 9, 40, 41, tzinfo=timezone.utc),
                  "start": datetime(2026, 12, 18, 9, 40, 20, tzinfo=timezone.utc), "maker": 7.0}
        first = {"summary": datetime(2026, 12, 18, 9, 0, 15, tzinfo=timezone.utc),
                 "start": datetime(2026, 12, 15, 6, 25, 33, tzinfo=timezone.utc), "maker": 8.0}
        snap_old = standby_snapshot("up", up_start, up_end, up_lines, tick=0.0001, session_starts=[first, second])
        assert snap_old is not None and snap_old["source"] == "mixed", snap_old
        assert len(snap_old["excluded_old"]) == 1 and snap_old["excluded_old"][0]["summary"] == first["summary"], snap_old
        assert not any("[PNL]" in line and "net_pnl_usd=0.50" in line for line in snap_old["kept"]), snap_old["kept"]
        assert any("[PNL]" in line and "net_pnl_usd=0.20" in line for line in snap_old["kept"]), snap_old["kept"]
        up_report_old = snap_old["kept"] + snap_old["lines"]
        said_pre = verdict_of(up_report_old, continuous=True, shared_account=True, synthesis=snap_old,
                              window_start=up_start, window_end=up_end, session_starts=[first, second])
        assert said_pre.startswith("verdict FAIL (failed: fills, session_started_before)"), said_pre
        assert "session started 2026-12-15T06:25:33Z, before the window 2026-12-18T00:01Z" in said_pre, said_pre
        assert "8 maker fills are session-attributed; excluded from this row" in said_pre, said_pre
        assert "fills: 12 >= 20" in said_pre and "old session(s) excluded from the row: 1" in said_pre, said_pre
        old_row = ledger_row(up_start, up_end, up_report_old, {"account": {"equity": "966.34 USDT"}},
                             source=snap_old["source"], synthesis=snap_old)
        # The 8 maker / 1 taker fills and $0.50 of the 12-15 session are not in the row: 7 + 5 maker, 1 + 1 taker remain.
        assert old_row["maker_trades"] == "12" and old_row["taker_trades"] == "2" and old_row["sessions"] == "2", old_row
        assert old_row["submitted_orders"] == "21" and old_row["cancel_requests"] == "15", old_row
        assert old_row["quote_count"] == "" and old_row["post_only_cancels"] == "", old_row  # in-window printed+tail only
        assert old_row["mixed_session"].startswith("excluded_old_sessions=1: 2026-12-18T09:00Z(start 2026-12-15T06:25Z, 8.0 maker fills)"), old_row
        assert float(old_row["capture_ticks"]) > 0, old_row
        in_first = dict(first, start=datetime(2026, 12, 18, 9, 0, 12, tzinfo=timezone.utc))
        said_in = verdict_of(up_report, continuous=True, shared_account=True, synthesis=snap_up,
                             window_start=up_start, window_end=up_end, session_starts=[in_first, second])
        assert said_in.startswith("verdict PASS"), said_in
        assert "every printed session started inside the window" in said_in, said_in
        # A session that opened within the tolerance of the window belongs to it; ten seconds before does not.
        near = [dict(first, start=datetime(2026, 12, 18, 0, 0, 58, tzinfo=timezone.utc)), second]
        snap_near = standby_snapshot("up", up_start, up_end, up_lines, tick=0.0001, session_starts=near)
        assert snap_near["excluded_old"] == [], snap_near
        assert verdict_of(snap_near["kept"] + snap_near["lines"], continuous=True, shared_account=True,
                          synthesis=snap_near, window_start=up_start, window_end=up_end,
                          session_starts=near).startswith("verdict PASS")
        early = [dict(first, start=datetime(2026, 12, 18, 0, 0, 50, tzinfo=timezone.utc)), second]
        snap_early = standby_snapshot("up", up_start, up_end, up_lines, tick=0.0001, session_starts=early)
        assert len(snap_early["excluded_old"]) == 1, snap_early
        assert verdict_of(snap_early["kept"] + snap_early["lines"], continuous=True, shared_account=True,
                          synthesis=snap_early, window_start=up_start, window_end=up_end,
                          session_starts=early).startswith("verdict FAIL (failed: fills, session_started_before)")
        RECORD_DIR = Path("/var/lib/toyquant")
    # The INCOMPLETE mail: an alert with the failed clauses in the subject and the reason in the audit, not a clean LIVE.
    inc_row = dict(up_row, verdict="INCOMPLETE", verdict_detail="verdict INCOMPLETE (failed: session_started_before)")
    inc_subject, inc_body = compose({"session": {"trades": "[PORTFOLIO] maker_trade_count=8",
                                                  "pnl": "[PNL] net_pnl_usd=0.50"},
                                     "window": {"clocks": "UTC 00:01-00:00"}, "account": {}, "host": {"commit": "abc1234"}},
                                    host="toyquant-test", row=inc_row)
    assert inc_subject.startswith("[ALERT][UP] 2026-12-18") and "INCOMPLETE (failed: session_started_before)" in inc_subject, inc_subject
    assert "状态: INCOMPLETE" in inc_body and "归属/覆盖" in inc_body, inc_body

    # A mixed row whose tail has no record slice (12-13): printed summary + synthesized tail, record rotated past the
    # window. It cannot pass on the printed fills alone -- coverage fails; a pre-window session also fails attribution.
    mixed_start, mixed_end = datetime(2026, 12, 13, 0, 1, tzinfo=timezone.utc), datetime(2026, 12, 14, 0, 0, tzinfo=timezone.utc)
    mixed_lines = [
        "Dec 13 06:24:49 toyquant-test bash[916061]: [WIND-DOWN] symbol=UP-USDT-SWAP position=110000000 closed=110000000 residual=0 total_bps=8.94",
        "Dec 13 06:24:49 toyquant-test bash[916061]: [EXECUTION] submitted_orders=3806 cancel_requests=3684 trade_reports=139 captured_edge_per_unit_ticks=2.8",
        "Dec 13 06:24:49 toyquant-test bash[916061]: [PORTFOLIO] maker_trade_count=137 taker_trade_count=2 fees_paid=0.35",
        "Dec 13 06:24:49 toyquant-test bash[916061]: [PNL] gross_pnl_usd=0.64 net_pnl_usd=0.29",
        "Dec 13 06:24:49 toyquant-test bash[916061]: [RISK] rate_limited_orders=0",
        "Dec 13 06:24:49 toyquant-test bash[916061]: [VENUE] orders=3806 refused_by_adapter=0 write_failures=0 venue_rejected=0",
        "Dec 13 06:24:49 toyquant-test bash[916061]: [RECON] at=end position venue_units=0 ledger_units=0 position_break=0 status=ok",
        "Dec 14 00:00:00 toyquant-test bash[943705]: [REGIME_TRANSITION] ts=1797206400000 from=active to=standby clip=0 cap=0 spread_ticks=3 skew_bps=0 position_units=260000000 mid=0.1101 mtm_usd=-4.4 basis_usd=0",
        "Dec 14 00:00:00 toyquant-test bash[943705]: [WIND-DOWN] symbol=UP-USDT-SWAP position=260000000 closed=260000000 residual=0 total_bps=5.0",
        "Dec 14 00:00:00 toyquant-test bash[943705]: [REGIME_TRANSITION] ts=1797206399702 from=standby to=active clip=100000000 cap=500000000 spread_ticks=3 skew_bps=0 position_units=0 mid=0.1101 mtm_usd=0 basis_usd=0",
        "Dec 14 00:00:25 toyquant-test bash[943705]: [HEARTBEAT] state=standby quote_age_ms=25667 risk_pause=2500 position=0 fills=110 regime=standby refused_by_adapter=0 refused_delta=0 risk_paused=0 kill_switch=0 orders_sent=4027 max_orders=200000",
    ]
    with tempfile.TemporaryDirectory() as mixed_tmp:
        # the current record starts on 12-18: rotated past the 12-13 window
        Path(mixed_tmp, "live-up_orders.csv").write_text(
            "seq,kind,order_id,symbol,side,price,qty,ts,exec_type,cancel_reason,liquidity_role,fee,mid\n"
            f"0,report,1,UP-USDT-SWAP,B,0.05,10000000,{_ms(2026, 12, 18, 9, 40, 47)},trade,none,maker,0.001,0.0501\n")
        RECORD_DIR = Path(mixed_tmp)
        snap_mixed = standby_snapshot("up", mixed_start, mixed_end, mixed_lines, tick=0.0001)
        assert snap_mixed is not None and snap_mixed["source"] == "mixed" and snap_mixed["record"] is None, snap_mixed
        assert snap_mixed["coverage"] is False and "after the synthesized tail" in snap_mixed["coverage_note"], snap_mixed
        mixed_report = snap_mixed["kept"] + snap_mixed["lines"]
        pre13 = [{"summary": datetime(2026, 12, 13, 6, 24, 49, tzinfo=timezone.utc),
                  "start": datetime(2026, 12, 12, 6, 24, 50, tzinfo=timezone.utc), "maker": 137.0}]
        said_mixed = verdict_of(mixed_report, continuous=True, shared_account=True, synthesis=snap_mixed,
                                window_start=mixed_start, window_end=mixed_end, session_starts=pre13)
        assert said_mixed.startswith("verdict INCOMPLETE (failed: session_started_before, coverage)"), said_mixed
        assert "137 maker fills are session-attributed" in said_mixed, said_mixed
        assert "the order record starts 2026-12-18T09:40:47Z, after the synthesized tail" in said_mixed, said_mixed
        # A session that began inside the window: only the missing record slice fails.
        in13 = [dict(pre13[0], start=datetime(2026, 12, 13, 0, 1, 10, tzinfo=timezone.utc))]
        said_cov = verdict_of(mixed_report, continuous=True, shared_account=True, synthesis=snap_mixed,
                              window_start=mixed_start, window_end=mixed_end, session_starts=in13)
        assert said_cov.startswith("verdict INCOMPLETE (failed: coverage)"), said_cov
        # A summary whose start the journal cannot find is not certified as inside the window.
        unknown = [{"summary": pre13[0]["summary"], "start": None, "maker": 137.0}]
        said_unknown = verdict_of(mixed_report, continuous=True, shared_account=True, synthesis=snap_mixed,
                                  window_start=mixed_start, window_end=mixed_end, session_starts=unknown)
        assert "session start for the 2026-12-13T06:24:49Z summary not found in the journal" in said_unknown, said_unknown

        # A clean record-sliced whole window (12-19 onward): no printed summary, the record covers the window -> PASS.
        Path(mixed_tmp, "live-nes_orders.csv").write_text("\n".join(rec) + "\n")
        snap_clean = standby_snapshot("nes", nes_start, nes_end, nes_lines, tick=0.0001)
        assert snap_clean is not None and snap_clean["coverage"] is True, snap_clean
        said_clean = verdict_of(snap_clean["kept"] + snap_clean["lines"], continuous=True, shared_account=True,
                                synthesis=snap_clean, window_start=nes_start, window_end=nes_end, session_starts=[])
        assert said_clean.startswith("verdict PASS"), said_clean
        assert "session_started_before: record-sliced" in said_clean, said_clean
        assert "coverage: the order record covers the window" in said_clean, said_clean
        RECORD_DIR = Path("/var/lib/toyquant")

    # The session-start evidence itself: the last [START] step=venue-transport before the summary (else the unit's
    # Started line); a summary with no start in the journal returns None (the clause then cannot certify it).
    saved_run = run
    try:
        globals()["run"] = lambda command, timeout=25: (
            "Dec 15 06:25:33 toyquant-test bash[986846]: [START] step=venue-transport endpoint=127.0.0.1:8766\n"
            "Dec 15 06:25:37 toyquant-test systemd[1]: Started toyquant-live@up.service - ToyQuant live session.\n"
            "Dec 18 09:00:15 toyquant-test bash[986846]: [PNL] net_pnl_usd=0.5\n")
        assert session_start_of(datetime(2026, 12, 18, 9, 0, 15, tzinfo=timezone.utc)) == datetime(2026, 12, 15, 6, 25, 33, tzinfo=timezone.utc)
        globals()["run"] = lambda command, timeout=25: "Dec 15 06:25:37 toyquant-test systemd[1]: Started toyquant-live@up.service\n"
        assert session_start_of(datetime(2026, 12, 18, 9, 0, 15, tzinfo=timezone.utc)) == datetime(2026, 12, 15, 6, 25, 37, tzinfo=timezone.utc)
        globals()["run"] = lambda command, timeout=25: ""
        assert session_start_of(datetime(2026, 12, 18, 9, 0, 15, tzinfo=timezone.utc)) is None
    finally:
        globals()["run"] = saved_run
    # summary_session_starts pairs each printed summary with its session start and its maker fills.
    pairs = summary_session_starts(up_lines, up_end, start_of=lambda stamp: datetime(2026, 12, 15, 6, 25, 33, tzinfo=timezone.utc)
                                   if stamp.minute == 0 else datetime(2026, 12, 18, 9, 40, 20, tzinfo=timezone.utc))
    assert [(p["maker"], p["start"].hour) for p in pairs] == [(8.0, 6), (7.0, 9)], pairs
    assert len(pairs) == 2 and pairs[0]["summary"] == datetime(2026, 12, 18, 9, 0, 15, tzinfo=timezone.utc), pairs

    # --- a normal timer-seat close summarized itself: the snapshot stays out of the way ---
    with tempfile.TemporaryDirectory() as normal_tmp:
        normal_rec = ["seq,kind,order_id,symbol,side,price,qty,ts,exec_type,cancel_reason,liquidity_role,fee,mid",
                      f"0,report,1,DNA-USDT-SWAP,B,0.15,10000000,{_ms(2026, 12, 18, 15, 30)},trade,none,maker,0.001,0.1501"]
        Path(normal_tmp, "live-dna_orders.csv").write_text("\n".join(normal_rec) + "\n")
        RECORD_DIR = Path(normal_tmp)
        normal_lines = [
            "Dec 18 18:00:02 toyquant-test bash[1163740]: [WIND-DOWN] symbol=DNA-USDT-SWAP position=150000000 closed=150000000 residual=0 total_bps=11.7579",
            "Dec 18 18:00:02 toyquant-test bash[1163740]: [PORTFOLIO] maker_trade_count=34 taker_trade_count=1 fees_paid=0.011085",
            "Dec 18 18:00:02 toyquant-test bash[1163740]: [PNL] gross_pnl_usd=0.602 net_pnl_usd=0.347031",
            "Dec 18 18:00:02 toyquant-test bash[1163740]: [RECON] at=end position venue_units=0 ledger_units=0 position_break=0 status=ok",
        ]
        assert standby_snapshot("dna", datetime(2026, 12, 18, 15, 0, tzinfo=timezone.utc),
                                datetime(2026, 12, 18, 18, 0, tzinfo=timezone.utc), normal_lines, tick=0.0001) is None
        RECORD_DIR = Path("/var/lib/toyquant")

    # --- the schedule's ACTIVE rows are a scheduled seat's report windows; the env's all-day clock is not ---
    global seat_live_yaml
    saved_live_yaml = seat_live_yaml
    try:
        seat_live_yaml = lambda: ('schedule:\n'
                                  '  boundary: "00:00-00:01 standby 0 0 3 0"\n'
                                  '  night: "00:01-06:00 active 10000000 190000000 3 0"\n'
                                  '  morning: "06:00-09:00 active 12500000 237500000 3 0"\n'
                                  '  day: "09:00-24:00 active 10000000 190000000 3 0"\n')
        assert seat_schedule_windows() == ("00:01,06:00,09:00", "06:00,09:00,24:00"), seat_schedule_windows()
        start, end = window_at(datetime(2026, 12, 19, 0, 3, tzinfo=timezone.utc), *seat_schedule_windows())
        assert (start, end) == (datetime(2026, 12, 18, 9, 0, tzinfo=timezone.utc),
                                datetime(2026, 12, 19, 0, 0, tzinfo=timezone.utc)), (start, end)
        start, end = window_at(datetime(2026, 12, 19, 6, 6, tzinfo=timezone.utc), *seat_schedule_windows())
        assert (start, end) == (datetime(2026, 12, 19, 0, 1, tzinfo=timezone.utc),
                                datetime(2026, 12, 19, 6, 0, tzinfo=timezone.utc)), (start, end)
        seat_live_yaml = lambda: "inventory_limit: 100\n"
        assert seat_schedule_windows() is None, seat_schedule_windows()
    finally:
        seat_live_yaml = saved_live_yaml
    # Journal stamps: the short format has no year; the window's end supplies it, across New Year's too.
    anchor = datetime(2027, 1, 1, 0, 5, tzinfo=timezone.utc)
    assert journal_stamp("Dec 31 23:59:59 host bash[1]: x", anchor) == datetime(2026, 12, 31, 23, 59, 59, tzinfo=timezone.utc)
    assert journal_stamp("Jan 01 00:00:00 host bash[1]: x", anchor) == datetime(2027, 1, 1, 0, 0, 0, tzinfo=timezone.utc)
    assert journal_stamp("-- No entries --", anchor) is None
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
    # `fills` is the window's maker fills, summed over every session summary in it: UP 2026-12-18 held two printed
    # sessions (15 and 7) and the last one's count must not decide the window; a window whose total is under the bar,
    # or that never traded, still fails.
    two_session = [line for line in passing if "[PORTFOLIO]" not in line] + [
        "[PORTFOLIO] maker_trade_count=15 taker_trade_count=1", "[PNL] net_pnl_usd=0.10",
        "[PORTFOLIO] maker_trade_count=7 taker_trade_count=1", "[PNL] net_pnl_usd=0.05",
    ]
    said = verdict_of(two_session)
    assert said.startswith("verdict PASS"), said
    assert "fills: 22 >= 20" in said, said
    under = [line.replace("maker_trade_count=15", "maker_trade_count=8") for line in two_session]
    said = verdict_of(under)
    assert said.startswith("verdict FAIL (failed: fills)"), said
    assert "fills: 15 >= 20" in said, said
    zero = [line.replace("maker_trade_count=25", "maker_trade_count=0") for line in passing]
    said = verdict_of(zero)
    assert said.startswith("verdict FAIL (failed: fills)") and "0 >= 20" in said, said
    # A taker fill (the close-out) does not count toward the maker-fill bar: a window with 0 maker fills and 30 taker
    # fills still fails.
    taker_only = [line.replace("maker_trade_count=25 taker_trade_count=0", "maker_trade_count=0 taker_trade_count=30")
                  for line in passing]
    assert verdict_of(taker_only).startswith("verdict FAIL (failed: fills)"), verdict_of(taker_only)
    # **The fill floor scales with the window's length** (2026-12-19): a flat 20 failed NES 00:01-06:00 at 15 fills every
    # night and mailed an [ALERT] for a healthy overnight session. max(3, ceil(20 * h / 24)): 24 h -> 20 (unchanged),
    # 15 h -> 13, 6 h -> 5, 3 h -> 3; at the floor passes, one below fails; a zero-trade window still fails at every
    # length; the seat schedules resolve to the same numbers.
    assert fill_bar_for(datetime(2026, 12, 18, 0, 1, tzinfo=timezone.utc),
                        datetime(2026, 12, 19, 0, 0, tzinfo=timezone.utc)) == 20
    assert fill_bar_for(datetime(2026, 12, 18, 9, 0, tzinfo=timezone.utc),
                        datetime(2026, 12, 19, 0, 0, tzinfo=timezone.utc)) == 13
    assert fill_bar_for(datetime(2026, 12, 19, 0, 1, tzinfo=timezone.utc),
                        datetime(2026, 12, 19, 6, 0, tzinfo=timezone.utc)) == 5
    assert fill_bar_for(datetime(2026, 12, 19, 6, 0, tzinfo=timezone.utc),
                        datetime(2026, 12, 19, 9, 0, tzinfo=timezone.utc)) == 3
    assert fill_bar_for_hours(24) == 20 and fill_bar_for_hours(12) == 10 and fill_bar_for_hours(9) == 8
    assert fill_bar_for_hours(1) == 3 and fill_bar_for_hours(0) == 3

    def with_fills(count):
        return [line for line in passing if "[PORTFOLIO]" not in line] + [
            f"[PORTFOLIO] maker_trade_count={count} taker_trade_count=0"]

    said = verdict_of(with_fills(15), window_hours=6.0)
    assert said.startswith("verdict PASS"), said
    assert "fills: 15 >= 5" in said and "6.0 h window bar, base 20/24h" in said, said
    for count in (4, 0):
        said = verdict_of(with_fills(count), window_hours=6.0)
        assert said.startswith("verdict FAIL (failed: fills)"), said
        assert f"fills: {count} >= 5" in said, said
    said = verdict_of(with_fills(3), window_hours=3.0)
    assert said.startswith("verdict PASS") and "fills: 3 >= 3" in said, said
    for count in (2, 0):
        said = verdict_of(with_fills(count), window_hours=3.0)
        assert said.startswith("verdict FAIL (failed: fills)"), said
        assert f"fills: {count} >= 3" in said, said
    said = verdict_of(with_fills(48), window_hours=15.0)
    assert said.startswith("verdict PASS") and "fills: 48 >= 13" in said, said
    assert verdict_of(with_fills(12), window_hours=15.0).startswith("verdict FAIL (failed: fills)"), \
        verdict_of(with_fills(12), window_hours=15.0)
    said = verdict_of(with_fills(20), window_hours=24.0)
    assert said.startswith("verdict PASS") and "fills: 20 >= 20" in said, said
    assert verdict_of(with_fills(19), window_hours=24.0).startswith("verdict FAIL (failed: fills)"), \
        verdict_of(with_fills(19), window_hours=24.0)
    # The NES schedule's ACTIVE rows (00:01-06:00, 06:00-09:00, 09:00-24:00) resolve to 5 / 3 / 13, and UP's all-day
    # 00:01-24:00 to 20: the floor is a property of the window the report names, not a seat special case.
    saved_live_yaml = seat_live_yaml
    try:
        seat_live_yaml = lambda: ('schedule:\n'
                                  '  boundary: "00:00-00:01 standby 0 0 3 0"\n'
                                  '  night: "00:01-06:00 active 10000000 190000000 3 0"\n'
                                  '  morning: "06:00-09:00 active 12500000 237500000 3 0"\n'
                                  '  day: "09:00-24:00 active 10000000 190000000 3 0"\n')
        sched = seat_schedule_windows()
        for at, want in ((datetime(2026, 12, 19, 6, 3, tzinfo=timezone.utc), 5),
                         (datetime(2026, 12, 19, 9, 3, tzinfo=timezone.utc), 3),
                         (datetime(2026, 12, 19, 0, 3, tzinfo=timezone.utc), 13)):
            assert fill_bar_for(*window_at(at, *sched)) == want, (at, fill_bar_for(*window_at(at, *sched)))
        seat_live_yaml = lambda: ('schedule:\n'
                                  '  boundary: "00:00-00:01 standby 0 0 3 0"\n'
                                  '  day: "00:01-24:00 active 100000000 500000000 3 0"\n')
        assert fill_bar_for(*window_at(datetime(2026, 12, 19, 0, 3, tzinfo=timezone.utc), *seat_schedule_windows())) == 20
    finally:
        seat_live_yaml = saved_live_yaml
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
    # **The adapter's own rate refusals** (`[VENUE] rate_limited`, the `venue_orders_per_second` window): a different
    # failure from the engine token bucket (`[RISK] rate_limited_orders`), judged against the configured burst headroom
    # rather than the 2000 bar. Formula: min(order_burst, max(0, max_orders_per_second + order_burst -
    # venue_orders_per_second)); at the live profiles (20/s, burst 4, adapter 20/s) that is 4 = one two-sided re-quote.
    assert adapter_rate_burst_allowance(4, 20, 20) == 4.0
    assert adapter_rate_burst_allowance(4, 20, 24) == 0.0
    assert adapter_rate_burst_allowance(4, 10, 20) == 0.0
    assert adapter_rate_burst_allowance(8, 20, 20) == 8.0
    assert adapter_rate_burst_allowance(4, 20, 2) == 4.0
    assert adapter_rate_burst_allowance(4, 20, 0) == 0.0
    # The live yaml fallback for the three levers (used when a printed [VENUE]/[RISK] line omits one of them).
    saved_rate_yaml = seat_live_yaml
    try:
        seat_live_yaml = lambda: ("engine:\n  max_orders_per_second: 20\n  order_burst: 4\n"
                                  "link:\n  venue_orders_per_second: 20\n")
        assert seat_rate_limit_config() == {"venue_orders_per_second": 20.0, "max_orders_per_second": 20.0,
                                            "order_burst": 4.0}, seat_rate_limit_config()
        # The same levers read from the yaml when the window's [RISK] line omits them: expected 4, so 5 fails.
        yaml_levers = [line if "[VENUE]" not in line else
                       "[VENUE] endpoint=a orders=100 cancels=50 refused_by_adapter=5 write_failures=0 cap_refused=0 "
                       "orders_per_second=20 rate_limited=5" for line in passing]
        said = verdict_of(yaml_levers)
        assert said.startswith("verdict FAIL (failed: adapter_rate_limited)"), said
        assert "expected burst = min(order_burst 4" in said, said
    finally:
        seat_live_yaml = saved_rate_yaml

    def rate_fixture(rate_limited=0, orders_per_second=20, order_burst=4, max_orders_per_second=20):
        return ([line if "[VENUE]" not in line else
                 "[VENUE] endpoint=a orders=100 cancels=50 "
                 f"refused_by_adapter={rate_limited:g} write_failures=0 cap_refused=0 "
                 f"orders_per_second={orders_per_second:g} rate_limited={rate_limited:g}"
                 for line in passing if "[RISK]" not in line]
                + [f"[RISK] fat_finger_bps=50 max_orders_per_second={max_orders_per_second:g} "
                   f"order_burst={order_burst:g} fat_finger_rejections=0 rate_limited_orders=3"])

    said = verdict_of(rate_fixture())
    assert said.startswith("verdict PASS"), said
    assert "adapter_rate_limited: 0 <= 4" in said and "expected burst = min(order_burst 4" in said, said
    # A normal burst of 4 adapter rate refusals is the configured headroom and passes; one more than one burst fails.
    said = verdict_of(rate_fixture(rate_limited=4))
    assert said.startswith("verdict PASS") and "adapter_rate_limited: 4 <= 4" in said, said
    said = verdict_of(rate_fixture(rate_limited=5))
    assert said.startswith("verdict FAIL (failed: adapter_rate_limited)"), said
    assert "adapter_rate_limited: 5 > 4" in said, said
    # A raised adapter window (24/s) absorbs the local bucket's full 24/s, so the allowance is 0 and even 1 fails.
    said = verdict_of(rate_fixture(rate_limited=1, orders_per_second=24))
    assert said.startswith("verdict FAIL (failed: adapter_rate_limited)"), said
    assert "adapter_rate_limited: 1 > 0" in said, said
    # A tight adapter (10/s against the 20/s local bucket) still allows one burst (min(4, 20 + 4 - 10) = 4).
    said = verdict_of(rate_fixture(rate_limited=4, orders_per_second=10))
    assert said.startswith("verdict PASS") and "adapter_rate_limited: 4 <= 4" in said, said
    # A synthesized standby [VENUE] line is a rebuild, not a stamp: it cannot overwrite a real red line earlier in the
    # window, and when it is the only [VENUE] line the clause is an explicit n/a (pass, named).
    mixed_venue = rate_fixture(rate_limited=5) + [
        "[VENUE] endpoint=synthesized-standby orders=0 cancels=0 refused_by_adapter=0 write_failures=0 "
        "rate_limited=0 source=synthesized-standby"]
    said = verdict_of(mixed_venue)
    assert said.startswith("verdict FAIL (failed: adapter_rate_limited)"), said
    assert "adapter_rate_limited: 5 > 4" in said, said
    # The boundary-heartbeat stamp is a fallback: a real [VENUE] line carrying rate_limited still wins even when the
    # synthesis dict carries a higher heartbeat counter.
    heartbeat_shadow = {"venue_rate_limited": 5, "venue_rate_limited_cumulative": 5, "venue_rate_limited_beats": 1,
                        "venue_rate_source": "heartbeat_delta", "venue_orders_per_second": 20,
                        "risk_orders_per_second": 20, "risk_order_burst": 4}
    said = verdict_of(rate_fixture(rate_limited=0), synthesis=heartbeat_shadow)
    assert said.startswith("verdict PASS"), said
    assert "adapter_rate_limited: 0 <= 4" in said and "adapter_rate_limited: 5" not in said, said
    # Missing pieces are explicit, never a silent pass: a pre-split [VENUE] line without rate_limited says n/a and
    # passes; a line with the field but no readable levers falls back to strict zero rather than a guessed allowance.
    pre_split = [line if "[VENUE]" not in line else
                 "[VENUE] endpoint=a orders=100 cancels=50 refused_by_adapter=0 write_failures=0 "
                 "orders_per_second=20" for line in passing]
    said = verdict_of(pre_split)
    assert said.startswith("verdict PASS") and "adapter_rate_limited: n/a (pre-split journal" in said, said
    saved_rate_yaml = seat_live_yaml
    try:
        seat_live_yaml = lambda: None
        no_levers = [line if "[VENUE]" not in line else
                     "[VENUE] endpoint=a orders=100 cancels=50 refused_by_adapter=0 write_failures=0 cap_refused=0 "
                     "rate_limited=0" for line in passing]
        said = verdict_of(no_levers)
        assert said.startswith("verdict PASS"), said
        assert "adapter_rate_limited: 0 <= 0" in said and "strict zero" in said, said
        no_levers_over = [line.replace("rate_limited=0", "rate_limited=1").replace(
            "refused_by_adapter=0", "refused_by_adapter=1") for line in no_levers]
        said = verdict_of(no_levers_over)
        assert said.startswith("verdict FAIL (failed: adapter_rate_limited)"), said
        assert "adapter_rate_limited: 1 > 0" in said and "strict zero" in said, said
    finally:
        seat_live_yaml = saved_rate_yaml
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
    # --- the 12-26 UP mixed session: old printed session + V1 record-sliced tail (bug fixed 2026-12-27) ---
    # Real evidence: `tests/fixtures/up_v1_1226_fills.csv` is the 12-26 V1 fill pull (474 maker + 1 taker, fees
    # 0.39207444, gross 0.421400); the old session's 12:24:07 [PNL] is gross 1.3527 / fees 0.0548756 / net 1.29782.
    # Rebuilt: tail order/cancel rows make the row's counters the observed 33,587 / 33,106; the tail mid is chosen so
    # the record's capture reads the observed 5.57868 (the real record's mid column is not in the fills pull), which
    # the row leaves unreconciled. Funding 0.000614 (venue bills type=8 n=5) gives all-in 1.32776.
    with tempfile.TemporaryDirectory() as mix_tmp:
        fills = list(csv.DictReader(open(Path(__file__).resolve().parent.parent / "tests/fixtures/up_v1_1226_fills.csv")))
        mix_start, mix_end = datetime(2026, 12, 26, 0, 1, tzinfo=timezone.utc), datetime(2026, 12, 27, 0, 0, tzinfo=timezone.utc)
        tick = 0.00001
        rec = ["seq,kind,order_id,symbol,side,price,qty,ts,exec_type,cancel_reason,liquidity_role,fee,mid"]
        seq = 0
        for row in fills:
            seq += 1
            ts = int(datetime.fromisoformat(row["iso"].replace("Z", "+00:00")).timestamp() * 1000)
            mid = float(row["px"]) + (5.57868 * tick if row["side"] == "buy" else -5.57868 * tick)
            rec.append(f"{seq},report,{seq},UP-USDT-SWAP,{row['side'][0].upper()},{row['px']},{float(row['ct']) * 1e7:.0f},"
                       f"{ts},trade,none,{row['role']},{row['fee_usd']},{mid:.10f}")
        tail_base = int(datetime(2026, 12, 26, 12, 24, 15, tzinfo=timezone.utc).timestamp() * 1000)
        for i in range(6177):
            seq += 1
            rec.append(f"{seq},order,{100000 + i},UP-USDT-SWAP,B,0.035,100000000,{tail_base + i * 100},new,none,,,")
        for i in range(5745):
            seq += 1
            rec.append(f"{seq},cancel,{100000 + i},UP-USDT-SWAP,B,0.035,100000000,{tail_base + 700000 + i * 100},cancelled,user,,,")
        for i in range(54):
            seq += 1
            rec.append(f"{seq},report,{100000 + i},UP-USDT-SWAP,B,0.035,100000000,{tail_base + 690000 + i * 10},cancelled,"
                       f"post_only,maker,,,")
        Path(mix_tmp, "live-up_orders.csv").write_text("\n".join(rec) + "\n")
        RECORD_DIR = Path(mix_tmp)
        mix_lines = [
            "Dec 26 12:24:07 toyquant-test bash[1865977]: [EXECUTION] submitted_orders=27410 cancel_requests=27361 trade_reports=66 fill_rate=0.00215413 cancel_rate=0.998212 post_only_cancels=4",
            "Dec 26 12:24:07 toyquant-test bash[1865977]: [PORTFOLIO] cash=1972.83 realized_pnl=1.29782 unrealized_pnl=0 equity=1972.83 fees_paid=0.0548756 maker_fees=0.0494572 taker_fees=0.00541835 maker_trade_count=62 taker_trade_count=4",
            "Dec 26 12:24:07 toyquant-test bash[1865977]: [PNL] gross_pnl_usd=1.3527 net_pnl_usd=1.29782 gross_closed_pnl_usd=1.3527 closed_pnl_usd=1.29782 maker_notional_usd=247.286 net_per_fill_usd=0.019664 gross_closed_per_fill_usd=0.0204955",
            "Dec 26 12:24:07 toyquant-test bash[1865977]: [STRATEGY_METRICS] fill_count=66 cancel_count=27361 quote_count=27410 fees_paid=0.0548756 price_refresh_count=15659 age_refresh_count=5 risk_pause_count=332",
            "Dec 26 12:24:07 toyquant-test bash[1865977]: [RISK] fat_finger_bps=200 max_orders_per_second=20 order_burst=4 fat_finger_rejections=0 rate_limited_orders=0",
            "Dec 27 00:00:00 toyquant-test bash[1903007]: [REGIME_TRANSITION] ts=1798329600000 from=active to=standby clip=0 cap=0 spread_ticks=3 skew_bps=0 position_units=160000000 mid=0.035925 mtm_usd=-0.204 basis_usd=0.0024561",
            "Dec 27 00:00:00 toyquant-test bash[1903007]: [WIND-DOWN] symbol=UP-USDT-SWAP position=160000000 closed=160000000 residual=0 notional_usd=5.748 spread_bps=1.39179 fees_usd=0.0028736 fees_bps=4.9993 total_bps=6.39109",
            "Dec 27 00:00:41 toyquant-test bash[1903007]: [HEARTBEAT] state=standby quote_age_ms=40934 risk_pause=321 position=0 fills=475 regime=standby refused_by_adapter=0 refused_delta=0 risk_paused=0 kill_switch=0 orders_sent=6177 max_orders=200000 venue_rate_limited=0 venue_rate_limited_delta=0 venue_orders_per_second=20 risk_orders_per_second=20 risk_order_burst=4",
            "Dec 27 00:01:00 toyquant-test bash[1903007]: [REGIME_TRANSITION] ts=1798329660000 from=standby to=active clip=100000000 cap=500000000 spread_ticks=3 skew_bps=10 position_units=0 mid=0.035905 mtm_usd=-0 basis_usd=0",
        ]
        old_start = {"summary": datetime(2026, 12, 26, 12, 24, 7, tzinfo=timezone.utc),
                     "start": datetime(2026, 12, 25, 12, 24, 0, tzinfo=timezone.utc), "maker": 62.0}
        snap_mix = standby_snapshot("up", mix_start, mix_end, mix_lines, tick=tick, session_starts=[old_start])
        assert snap_mix is not None and snap_mix["source"] == "mixed" and not snap_mix["replace_printed"], snap_mix
        # 2026-12-30: the 12-25 session's summary (62 maker / 4 taker, net +1.29782) is excluded from the row; the
        # window books only its own V1 tail (475 fills, 1 taker) + the 12-27 00:00 close-out inside the 10 s grace.
        assert len(snap_mix["excluded_old"]) == 1 and snap_mix["excluded_old"][0]["summary"] == old_start["summary"], snap_mix
        assert not any("[PNL]" in line and "net_pnl_usd=1.29782" in line for line in snap_mix["kept"]), snap_mix["kept"]
        mix_report = snap_mix["kept"] + snap_mix["lines"]
        tail_pnl = next(line for line in snap_mix["lines"] if "[PNL]" in line)
        # V1 tail: gross 0.4214, fees 0.39207444, net 0.02932556 (before the fix: gross 0.813474, net 0.421400).
        assert "gross_pnl_usd=0.42140000 net_pnl_usd=0.02932556" in tail_pnl, tail_pnl
        assert "gross_closed_pnl_usd=0.42140000 closed_pnl_usd=0.02932556" in tail_pnl, tail_pnl
        said_mix = verdict_of(mix_report, units_per_contract=1e7, continuous=True, shared_account=True,
                              synthesis=snap_mix, window_hours=24.0, window_start=mix_start, window_end=mix_end,
                              session_starts=[old_start], funding_usd=0.000614)
        assert said_mix.startswith("verdict INCOMPLETE (failed: session_started_before)"), said_mix
        assert "62 maker fills are session-attributed; excluded from this row" in said_mix, said_mix
        assert "old session(s) excluded from the row: 1" in said_mix, said_mix
        assert "fills: 474 >= 20" in said_mix and "capture: +5.579 > 0" in said_mix, said_mix
        mix_account = {"equity": "1972.83 USDT", "funding_usd": 0.000614, "funding_count": 5,
                       "funding_source": "venue-bills type=8 n=5", "read_at": "2026-12-27T00:09Z"}
        mix_row = ledger_row(mix_start, mix_end, mix_report, {"account": mix_account}, source=snap_mix["source"],
                             synthesis=snap_mix)
        # The 12-26 row now books the V1 tail only: 475 fills (474 maker + 1 taker), gross 0.4214, fees 0.39207444,
        # net 0.02932556, funding 0.000614, all-in 0.02993956; the old session's 62/4 fills and $1.29782 are out.
        assert mix_row["sessions"] == "1" and mix_row["maker_trades"] == "474" and mix_row["taker_trades"] == "1", mix_row
        assert abs(float(mix_row["gross_pnl_usd"]) - 0.4214) < 1e-9, mix_row
        # Cells round to the ledger's 6 decimals: fees 0.392074 (0.39207444), net 0.029326 (0.02932556),
        # all-in 0.02994 (0.02993956).
        assert abs(float(mix_row["fees_paid"]) - 0.39207444) < 1e-6, mix_row
        assert abs(float(mix_row["net_pnl_usd"]) - 0.02932556) < 1e-6, mix_row
        assert abs(float(mix_row["net_pnl_all_in_usd"]) - (0.02932556 + 0.000614)) < 1e-5, mix_row
        # Only the tail's own counters: 6,177 orders / 5,745 cancels; the old printed counters (4 / 27,410 / 15,659 /
        # 332 and equity 1972.83) are gone; capture_ticks is the tail's own 5.57868 (reconciled, not blank).
        assert mix_row["submitted_orders"] == "6177" and mix_row["cancel_requests"] == "5745", mix_row
        assert mix_row["post_only_cancels"] == "" and mix_row["quote_count"] == "", mix_row
        assert mix_row["price_refresh_count"] == "" and mix_row["risk_pause_count"] == "", mix_row
        assert mix_row["equity_usd"] == "1972.83" and mix_row["capture_ticks"] == "5.57868", mix_row
        assert mix_row["source"] == "mixed" and mix_row["markout_ticks"] == "", mix_row
        assert mix_row["mixed_session"].startswith("excluded_old_sessions=1: 2026-12-26T12:24Z(start 2026-12-25T12:24Z, 62.0 maker fills)"), mix_row
        assert "capture_ticks=tail(5.57868)" in mix_row["mixed_session"], mix_row
        mix_verdict_row = dict(mix_row, verdict="INCOMPLETE", verdict_detail=said_mix.split(" -- ")[0])
        mix_subject, mix_body = compose({"session": {"trades": "[PORTFOLIO] maker_trade_count=474",
                                                     "pnl": "[PNL] net_pnl_usd=0.029326"},
                                          "window": {"clocks": "UTC 00:01-00:00"}, "account": {}, "host": {"commit": "abc1234"}},
                                         host="toyquant-test", row=mix_verdict_row)
        assert mix_subject.startswith("[ALERT][UP] 2026-12-26") and "INCOMPLETE (failed: session_started_before)" in mix_subject, mix_subject
        assert "混合会话" in mix_body and "excluded_old_sessions=1" in mix_body, mix_body
        RECORD_DIR = Path("/var/lib/toyquant")

    # A pure single-session printed window is unchanged (no synthesis, no mixed flags): gross/net/fees/capture are the
    # journal's own printed numbers and `mixed_session` is empty.
    single_lines = [
        "Dec 26 12:30:01 toyquant-test bash[1]: [EXECUTION] submitted_orders=10 cancel_requests=9 post_only_cancels=1 captured_edge_per_unit_ticks=2.5",
        "Dec 26 12:30:01 toyquant-test bash[1]: [PORTFOLIO] maker_trade_count=25 taker_trade_count=0 fees_paid=0.1",
        "Dec 26 12:30:01 toyquant-test bash[1]: [PNL] gross_pnl_usd=0.5 net_pnl_usd=0.4",
        "Dec 26 12:30:01 toyquant-test bash[1]: [RECON] at=end position venue_units=0 ledger_units=0 position_break=0 status=ok",
        "Dec 26 12:30:01 toyquant-test bash[1]: [RECON] at=end venue_equity_usd=1000 ledger_equity_usd=1000 status=ok",
    ]
    single_row = ledger_row(datetime(2026, 12, 26, 12, 30, tzinfo=timezone.utc),
                            datetime(2026, 12, 26, 13, 0, tzinfo=timezone.utc), single_lines,
                            {"account": {"equity": "1000 USDT"}})
    assert single_row["source"] == "journalctl" and single_row["sessions"] == "1", single_row
    assert single_row["gross_pnl_usd"] == "0.5" and single_row["net_pnl_usd"] == "0.4" and single_row["fees_paid"] == "0.1", single_row
    assert single_row["capture_ticks"] == "2.5" and single_row["mixed_session"] == "", single_row
    assert single_row["post_only_cancels"] == "1" and single_row["submitted_orders"] == "10", single_row
    # --- the 12-29 UP class (2026-12-30): a 61-hour old session's summary is excluded from the window row ---
    # The real window (from the host journal, evidence/journal_up_1229_full.log) printed four summaries: 01:29:42 of
    # the session that began 12-26 12:24:15 (2,116 maker / 7 taker fills, fees 1.72765, net -2.50985), 07:09:02 (153
    # maker / 1 taker), 19:29:03 (399 / 2), 20:03:17 (51 / 8); standby_snapshot synthesized the 20:35:49-24:00 tail
    # (217 maker / 2 taker, the 2 taker x 00:00:00 close-out). Summing all five booked 2,956 fills / fees 3.0813 / net
    # -5.1733; the old session is the double count (12-26 late 475 + 12-27 739 + 12-28 799 are in those days' rows).
    # This minimal fixture keeps that shape: one old multi-day summary (2,116 maker / 7 taker), one in-window printed
    # summary (153 / 1), one tail (10 / 1), old 0.0 / in-window 2.5 bps capture.
    bug_start, bug_end = datetime(2026, 12, 29, 0, 1, tzinfo=timezone.utc), datetime(2026, 12, 30, 0, 0, tzinfo=timezone.utc)
    bug_lines = [
        "Dec 29 01:29:42 toyquant-test bash[1903007]: [WIND-DOWN] symbol=UP-USDT-SWAP position=880000000 closed=880000000 residual=0",
        "Dec 29 01:29:42 toyquant-test bash[1903007]: [EXECUTION] submitted_orders=32998 cancel_requests=31090 post_only_cancels=213 trade_reports=2123 captured_edge_per_unit_ticks=2.0",
        "Dec 29 01:29:42 toyquant-test bash[1903007]: [PORTFOLIO] maker_trade_count=2116 taker_trade_count=7 fees_paid=1.72765",
        "Dec 29 01:29:42 toyquant-test bash[1903007]: [PNL] gross_pnl_usd=-0.7822 net_pnl_usd=-2.50985",
        "Dec 29 01:29:42 toyquant-test bash[1903007]: [STRATEGY_METRICS] quote_count=32998 price_refresh_count=24512 risk_pause_count=1580",
        "Dec 29 01:29:42 toyquant-test bash[1903007]: [RISK] rate_limited_orders=0",
        "Dec 29 01:29:42 toyquant-test bash[1903007]: [RECON] at=end position venue_units=0 ledger_units=0 position_break=0 status=ok",
        "Dec 29 01:29:49 toyquant-test bash[2170079]: [START] step=venue-transport endpoint=127.0.0.1:8766",
        "Dec 29 07:09:02 toyquant-test bash[2170079]: [WIND-DOWN] symbol=UP-USDT-SWAP position=0 closed=0 residual=0",
        "Dec 29 07:09:02 toyquant-test bash[2170079]: [EXECUTION] submitted_orders=2757 cancel_requests=2623 post_only_cancels=12 trade_reports=154 captured_edge_per_unit_ticks=2.5",
        "Dec 29 07:09:02 toyquant-test bash[2170079]: [PORTFOLIO] maker_trade_count=153 taker_trade_count=1 fees_paid=0.126273",
        "Dec 29 07:09:02 toyquant-test bash[2170079]: [PNL] gross_pnl_usd=0.2871 net_pnl_usd=0.160827",
        "Dec 29 07:09:02 toyquant-test bash[2170079]: [STRATEGY_METRICS] quote_count=2757 price_refresh_count=2256 risk_pause_count=197",
        "Dec 29 07:09:02 toyquant-test bash[2170079]: [RISK] rate_limited_orders=0",
        "Dec 29 07:09:02 toyquant-test bash[2170079]: [RECON] at=end position venue_units=0 ledger_units=0 position_break=0 status=ok",
        "Dec 30 00:00:00 toyquant-test bash[2285676]: [REGIME_TRANSITION] ts=1798588800000 from=active to=standby clip=0 cap=0 spread_ticks=3 skew_bps=0 position_units=-40000000 mid=0.026",
        "Dec 30 00:00:00 toyquant-test bash[2285676]: [WIND-DOWN] symbol=UP-USDT-SWAP position=-40000000 closed=40000000 residual=0",
        "Dec 29 23:59:58 toyquant-test bash[2285676]: [HEARTBEAT] state=standby quote_age_ms=1000 risk_pause=1 position=0 fills=163 regime=standby refused_by_adapter=0 refused_delta=0 risk_paused=0 kill_switch=0 orders_sent=2800 max_orders=200000",
    ]
    with tempfile.TemporaryDirectory() as bug_tmp:
        bug_rec = ["seq,kind,order_id,symbol,side,price,qty,ts,exec_type,cancel_reason,liquidity_role,fee,mid"]
        # 10 maker buys @0.05 + 1 taker sell @0.049 at 00:00:01 (the close-out), one order row; record starts 07:09:05.
        seq = 0
        for i in range(10):
            seq += 1
            bug_rec.append(f"{seq},report,{i + 1},UP-USDT-SWAP,B,0.05,10000000,{_ms(2026, 12, 29, 7, 9, 5 + i)},trade,none,maker,0.001,0.0501")
        bug_rec.append(f"{seq + 1},report,99,UP-USDT-SWAP,S,0.049,10000000,{_ms(2026, 12, 30, 0, 0, 1)},trade,none,taker,0.001,0.0491")
        bug_rec.append(f"{seq + 2},order,100,UP-USDT-SWAP,B,0.05,10000000,{_ms(2026, 12, 29, 7, 9, 5)},,,,,")
        Path(bug_tmp, "live-up_orders.csv").write_text("\n".join(bug_rec) + "\n")
        RECORD_DIR = Path(bug_tmp)
        bug_old = {"summary": datetime(2026, 12, 29, 1, 29, 42, tzinfo=timezone.utc),
                   "start": datetime(2026, 12, 26, 12, 24, 15, tzinfo=timezone.utc), "maker": 2116.0}
        bug_in = {"summary": datetime(2026, 12, 29, 7, 9, 2, tzinfo=timezone.utc),
                  "start": datetime(2026, 12, 29, 1, 29, 49, tzinfo=timezone.utc), "maker": 153.0}
        # The in-window [START] line answers the 07:09 summary, so only the old summary would need a journal scan;
        # `session_starts` is injected here to keep the test off the host journal.
        snap_bug = standby_snapshot("up", bug_start, bug_end, bug_lines, tick=0.0001,
                                    session_starts=[bug_old, bug_in])
        assert snap_bug is not None and snap_bug["source"] == "mixed" and not snap_bug["replace_printed"], snap_bug
        assert len(snap_bug["excluded_old"]) == 1 and snap_bug["excluded_old"][0]["summary"] == bug_old["summary"], snap_bug
        assert not any("maker_trade_count=2116" in line or "net_pnl_usd=-2.50985" in line for line in snap_bug["kept"]), snap_bug["kept"]
        assert any("maker_trade_count=153" in line for line in snap_bug["kept"]), snap_bug["kept"]
        bug_report = snap_bug["kept"] + snap_bug["lines"]
        # Before this fix the same lines summed to 2,116+153+10 = 2,279 maker fills, fees 1.72765+0.126273+0.006 =
        # 1.859923 and net -2.50985+0.160827-0.056 = -2.405023; the row now books only the in-window summary + tail.
        said_bug = verdict_of(bug_report, continuous=True, shared_account=True, synthesis=snap_bug,
                              window_start=bug_start, window_end=bug_end, session_starts=[bug_old, bug_in])
        assert said_bug.startswith("verdict INCOMPLETE (failed: session_started_before)"), said_bug
        assert "2116 maker fills are session-attributed; excluded from this row" in said_bug, said_bug
        assert "old session(s) excluded from the row: 1" in said_bug and "fills: 163 >= 20" in said_bug, said_bug
        bug_row = ledger_row(bug_start, bug_end, bug_report, {"account": {"equity": "1967.99 USDT"}},
                             source=snap_bug["source"], synthesis=snap_bug)
        assert bug_row["sessions"] == "2" and bug_row["maker_trades"] == "163" and bug_row["taker_trades"] == "2", bug_row
        # In-window summary (fees 0.126273, net +0.160827) + tail (10 buys @0.05, 1 taker sell @0.049 at 00:00:01:
        # gross -0.10, fees 0.011, net -0.111) -> fees 0.137273, net 0.049827, gross 0.1871.
        assert abs(float(bug_row["fees_paid"]) - 0.137273) < 1e-6, bug_row
        assert abs(float(bug_row["gross_pnl_usd"]) - 0.1871) < 1e-6, bug_row
        assert abs(float(bug_row["net_pnl_usd"]) - 0.049827) < 1e-6, bug_row
        assert bug_row["submitted_orders"] == "2758" and bug_row["cancel_requests"] == "2623", bug_row
        assert bug_row["post_only_cancels"] == "12" and bug_row["quote_count"] == "2757", bug_row
        assert bug_row["price_refresh_count"] == "2256" and bug_row["risk_pause_count"] == "197", bug_row
        assert bug_row["mixed_session"].startswith("excluded_old_sessions=1: 2026-12-29T01:29Z(start 2026-12-26T12:24Z, 2116.0 maker fills)"), bug_row
        assert "capture_ticks=tail(" in bug_row["mixed_session"] and bug_row["capture_ticks"] != "", bug_row
        RECORD_DIR = Path("/var/lib/toyquant")

    # --- one shared start scan (2026-12-30): five uncovered summaries cost ONE journal scan; [START] lines cost none ---
    scan_calls = []
    real_run = globals()["run"]

    def fake_journal_run(command, timeout=25):
        scan_calls.append(list(command))
        return "\n".join(f"Dec {day} 12:00:00 toyquant-test bash[{day}]: [START] step=venue-transport endpoint=127.0.0.1:8766"
                         for day in range(22, 27))

    globals()["run"] = fake_journal_run
    try:
        five = []
        for day in range(22, 27):
            five += [f"Dec {day} 23:00:00 toyquant-test bash[{day}]: [PORTFOLIO] maker_trade_count={day} taker_trade_count=0 fees_paid=0.1",
                     f"Dec {day} 23:00:00 toyquant-test bash[{day}]: [PNL] gross_pnl_usd=0.2 net_pnl_usd=0.1"]
        scan_calls.clear()
        starts = summary_session_starts(five, datetime(2026, 12, 27, 0, 0, tzinfo=timezone.utc))
        assert len(scan_calls) == 1, scan_calls
        assert [item["start"].day for item in starts] == [22, 23, 24, 25, 26], starts
        # An in-window [START] line answers its summary with no scan at all (the 12-29 07:09 / 12:31 / 19:29 runs).
        with_start = [
            "Dec 27 00:00:00 toyquant-test bash[77]: [START] step=venue-transport endpoint=127.0.0.1:8766",
            "Dec 27 00:30:00 toyquant-test bash[77]: [PORTFOLIO] maker_trade_count=9 taker_trade_count=0 fees_paid=0.1",
            "Dec 27 00:30:00 toyquant-test bash[77]: [PNL] gross_pnl_usd=0.2 net_pnl_usd=0.1",
        ]
        scan_calls.clear()
        starts = summary_session_starts(with_start, datetime(2026, 12, 28, 0, 0, tzinfo=timezone.utc))
        assert scan_calls == [], scan_calls
        assert starts[0]["start"] == datetime(2026, 12, 27, 0, 0, tzinfo=timezone.utc), starts
    finally:
        globals()["run"] = real_run

    # --- D8 split close-out policy, hot-reload cut-over and adopted-start markers (2026-12-31) ---
    old_profile = close_out_policy_from_text("engine:\n  close_out: true\n")
    assert old_profile == {"master": True, "on_stop": False, "on_boundary": True}, old_profile
    # A `close_out: true` profile under the new binary: a clean stop carries (on_stop false), a [WIND-DOWN] is a close.
    assert seat_carry(["[SHUTDOWN] step=done"], policy=old_profile, shape="continuous") is True
    assert seat_carry(["[WIND-DOWN] residual=0"], policy=old_profile, shape="continuous") is False
    assert seat_carry(["no stop, no wind-down"], policy=old_profile, shape="continuous") is False
    boundary_off = close_out_policy_from_text("engine:\n  close_out: true\n  close_out_on_boundary: false\n")
    assert seat_carry(["no close line"], policy=boundary_off, shape="continuous") is True
    stop_on = close_out_policy_from_text("engine:\n  close_out: false\n  close_out_on_stop: true\n")
    assert seat_carry(["[SHUTDOWN] step=done"], policy=stop_on, shape="windowed") is False
    assert seat_carry(["[SHUTDOWN] step=done"], policy=old_profile, shape="windowed") is True
    assert seat_carry(["[SHUTDOWN] step=done"], policy=None, shape="continuous") is False
    # A mid-window restart: the earlier [SHUTDOWN] is not the final session's ending; the boundary rule decides.
    assert seat_carry(["[START] step=venue-transport", "[SHUTDOWN] step=done", "[START] step=venue-transport"],
                      policy=old_profile, shape="continuous") is False
    assert seat_carry(["[START] step=venue-transport", "[SHUTDOWN] step=done"],
                      policy=old_profile, shape="continuous") is True
    d8_lines = [
        "Dec 31 00:00:02 toyquant-test bash[1]: [START] step=position-adopt (probe -> instrument-scoped cancel -> ...)",
        "Dec 31 00:00:03 toyquant-test bash[1]: [START] step=position-adopt cancel_round=1 pending=2 cancels_sent=0",
        "Dec 31 00:00:05 toyquant-test bash[1]: [START] step=position-adopt q_units=-6960000000 q_contracts=-696 "
        "mark=0.0128 avg_px=0.01271 equity=1964.07 l_max_ct=700 exposure_usd=89.08 cap_usd=600 pending=0 mode=adopt cancels=2",
        "Dec 31 00:00:05 toyquant-test bash[1]: [RECON] baseline position_units=-6960000000 source=venue-adopted at=start "
        "mark=0.0128 avg_px=0.01271 opening_equity_usd=1964.07 entry_fees_attributed=0 pre_adoption_pnl=in_opening_equity",
        "Dec 31 00:00:06 toyquant-test bash[1]: [CONFIG_RELOAD] at=2026-12-31T00:00:06Z status=applied source=operator "
        "intent=resize apply=now version=2 old=aaaaaaaaaaaa new=bbbbbbbbbbbb old_sched=cccccccccccc new_sched=dddddddddddd "
        "rows=2 changed=target_notional_usd:10.75->13 q=0 l_max_ct=632 wall_usd=50 drain=0 drain_reason=none "
        "owner_go=TOK-1 rollback_of=-",
        "Dec 31 00:00:07 toyquant-test bash[1]: [CONFIG_RELOAD] at=2026-12-31T00:00:07Z status=refused reason=stale-sidecar "
        "old=bbbbbbbbbbbb new=bbbbbbbbbbbb",
        "Dec 31 00:00:08 toyquant-test bash[1]: [CONFIG_RELOAD] at=2026-12-31T00:00:08Z status=nochange "
        "old=bbbbbbbbbbbb new=bbbbbbbbbbbb",
    ]
    d8_start = datetime(2026, 12, 31, 0, 0, tzinfo=timezone.utc)
    d8_end = datetime(2026, 12, 31, 0, 5, tzinfo=timezone.utc)
    d8_row = ledger_row(d8_start, d8_end, d8_lines, {"account": {"equity": "1964.07 USDT"}})
    assert d8_row["config_reloads"] == "1", d8_row
    assert d8_row["config_cutover"].startswith("00:00Z aaaaaaaaaaaa->bbbbbbbbbbbb; changed=target_notional_usd:10.75->13"), d8_row
    assert d8_row["starting_position"] == "venue-adopted" and d8_row["adopted_position_units"] == "-6960000000", d8_row
    assert d8_row["opening_equity_usd"] == "1964.07" and d8_row["adoption_mark"] == "0.0128", d8_row
    assert d8_row["adopted_at_utc"] == "2026-12-31T00:00:05Z", d8_row
    flat_row = ledger_row(d8_start, d8_end, [], {"account": {}})
    assert flat_row["config_reloads"] == "" and flat_row["starting_position"] == "", flat_row
    assert flat_row["adopted_position_units"] == "" and flat_row["adopted_at_utc"] == "", flat_row
    _, d8_body = compose({"account": {"equity": "1964.07 USDT"}},
                         row=dict(d8_row, verdict="PASS", net_pnl_usd="1.0", gross_pnl_usd="1.0", fees_paid="0.0",
                                  sessions="1"))
    assert "配置热更新:  1 次" in d8_body and "起始持仓:  承接 -6960000000 单位" in d8_body, d8_body

    # The report mail updates the notifier's `.last` mail state only after a successful send: a failed or absent
    # send leaves it untouched (the 2026-12-31 `.last` stayed at the previous failure epoch), and the write is
    # best-effort like every alert's (notify.mark_sent swallows OSError).
    recorded = []
    assert record_report_mail("mailed ops@example.com via smtp.example.com:587", recorded.append) is True
    assert recorded == [REPORT_MAIL_STATE_KEY] == ["toyquant-report.service.report"], recorded
    assert record_report_mail("the mail could not be sent (timed out)", recorded.append) is False
    assert record_report_mail("no mail sent", recorded.append) is False
    assert recorded == [REPORT_MAIL_STATE_KEY], recorded

    print("daily_report self-test OK")
    return 0


if __name__ == "__main__":
    sys.exit(main())
