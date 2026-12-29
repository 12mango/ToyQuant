#!/usr/bin/env python3
"""Whether a seat's window may open today: the token layer and the macro layer, read from one calendar.

A cliff release and a macro print are both *scheduled* events, and both take a passive quoter by surprise in the same
way -- the book moves before the strategy can price it. The two differ in what the calendar knows about them: a token
unlock is a day (the venue publishes the date, not the hour), while a macro release is an instant (08:30 ET, 14:00 ET).
So the file has two sections and this reader gives each the rule its facts support:

    tokens:   closed from `date 00:00 UTC - band_hours` to `date 00:00 UTC + 24h + band_hours` -- the release day plus
              the band on each side. `band_hours: 48` is therefore the two days before, the day, and the two after.
    macro:    closed when the instant falls inside the window, with the row's own `lead_minutes` before it.

**The window is the one that is about to start.** `now` is the timer's own clock (13:30 UTC), so the window is
`[now, now + window_minutes]`; `--window-start/--window-end/--date` name one explicitly for a preflight or a restart.
The engine's clock is UTC and so is this file's arithmetic: a BLS release is written as `08:30 us-eastern` and converted
here, because 08:30 is 13:30 UTC in winter and 12:30 UTC in summer, and a calendar that stored the UTC instant would be
wrong for half the year unless somebody re-derived it.

**Two policies, and the reason `verified` exists.** `skip` refuses the window (exit 3, which is what an `ExecStartPre`
needs to keep the session down); `warn` allows it and prints one line naming the event, so the journal carries the
context of a bad day. A macro row whose date has not been confirmed against its source (`verified: false`) is
**downgraded to a warning**: a seat closed on a guessed date loses a window, and a seat open on a guessed date is the
tail this file exists to avoid -- so the guess is made visible in every run instead of being acted on silently.

    python3 tools/live/calendar_gate.py --config /etc/toyquant/live-nes.yaml --calendar /etc/toyquant/calendar.yaml
    python3 tools/live/calendar_gate.py --instrument UP-USDT-SWAP --at 2026-12-10T13:30Z
    python3 tools/live/calendar_gate.py --list --days 60

Exit codes: 0 open, 3 closed, 1 no calendar (it names the path and the bootstrap line), 2 a file this reader refuses.
"""
import argparse
import re
import sys
from datetime import date, datetime, timedelta, timezone
from pathlib import Path

# The host's copy. The bootstrap seeds it from `deploy/calendar.yaml`; a checkout reads the tracked file.
PRECEDENCE = ("/etc/toyquant/calendar.yaml", "deploy/calendar.yaml")
_LG_PARENTS = Path(__file__).resolve().parents
# The ops workflow scp's this reader to /tmp/toyquant-calendar-gate.py for its pre-deploy --status precheck; a
# /tmp copy has only two parents, so parents[2] raised IndexError (2026-12-30 03:14Z restart refusal). Fall back
# to the deployed tree's calendar when the source tree is not on disk; PRECEDENCE still prefers /etc/toyquant.
_LG_ROOT = _LG_PARENTS[2] if len(_LG_PARENTS) > 2 else Path("/opt/toyquant")
REPO_CALENDAR = _LG_ROOT / "deploy" / "calendar.yaml"

SECTIONS = {"tokens": ("instrument", "kind", "date", "band_hours", "size", "pct_circulating", "policy",
                       "source", "note"),
            "macro": ("name", "date", "time", "zone", "lead_minutes", "policy", "verified", "source", "note"),
            # The venue's own maintenance windows, written by `tools/live/sync_venue_calendar.py`. An interval, not an
            # instant: a window that overlaps an upgrade is refused even when neither of its ends is inside the window.
            "maintenance": ("title", "begin", "end", "policy", "source", "note"),
            # Everything an auto file says about *itself*: when it was fetched, from where, and whether that worked. The
            # gate reads it only for `--audit`; no meta row can close or open a window.
            "meta": ("fetched_at", "source", "result", "rows", "note", "cross_check")}
REQUIRED = {"tokens": ("instrument", "date"), "macro": ("name", "date", "time"),
            "maintenance": ("title", "begin", "end"), "meta": ("fetched_at", "source", "result")}
POLICIES = ("skip", "warn")
ZONES = ("us-eastern", "utc")
DEFAULT_BAND_HOURS = 48
DEFAULT_LEAD_MINUTES = 0


class Refused(Exception):
    """The calendar or its file cannot be read as written. A message, never a traceback."""


def _scalar(text, where):
    """One YAML scalar as its text: a trailing comment and quotes stripped, `true`/`false` kept as words."""
    value = text.split(" #", 1)[0].strip()
    if len(value) >= 2 and value[0] == value[-1] and value[0] in "\"'":
        value = value[1:-1]
    if not value:
        raise Refused(f"{where}: an empty value; a key with nothing after it is a typo, not a default")
    return value


def parse_calendar(text, source="<calendar>"):
    """The two layers as lists of dicts, or `Refused` naming the line.

    A restricted YAML on purpose: two sections, a list of `- key: value` blocks, no nesting and no anchors. An unknown
    key is refused rather than ignored -- `verifed: true` would otherwise leave a macro row unverified and a window
    open, which is the silent direction of this file's only dangerous typo.
    """
    events = {name: [] for name in SECTIONS}
    section = ""
    current = None
    for number, raw in enumerate(text.splitlines(), start=1):
        line = raw.split("#", 1)[0].rstrip()
        if not line.strip():
            continue
        where = f"{source}:{number}"
        if not line.startswith(" ") and line.rstrip().endswith(":"):
            section = line.strip().rstrip(":")
            if section not in SECTIONS:
                raise Refused(f"{where}: '{section}' is not a section this calendar has "
                              f"({', '.join(SECTIONS)})")
            current = None
            continue
        if not section:
            raise Refused(f"{where}: '{line.strip()}' comes before any section")
        stripped = line.lstrip()
        if stripped.startswith("- "):
            current = {}
            events[section].append(current)
            stripped = stripped[2:]
        elif current is None:
            raise Refused(f"{where}: '{stripped}' is not inside a '- ' entry")
        key, colon, value = stripped.partition(":")
        if not colon:
            raise Refused(f"{where}: '{stripped}' is not `key: value`")
        key = key.strip()
        if key not in SECTIONS[section]:
            raise Refused(f"{where}: '{key}' is not a key of the {section} layer "
                          f"({', '.join(SECTIONS[section])})")
        if key in current:
            raise Refused(f"{where}: '{key}' is written twice in one entry")
        current[key] = _scalar(value, where)
    for name, keys in REQUIRED.items():
        for index, event in enumerate(events[name], start=1):
            missing = [key for key in keys if key not in event]
            if missing:
                raise Refused(f"{source}: {name} entry {index} is missing {', '.join(missing)}")
    for layer in ("tokens", "macro"):
        for event in events[layer]:
            # The date and the clock are checked when the file is read, not when a window happens to touch the row: a
            # typo in a date is a row that never fires, which is the silent failure this file cannot have.
            _day(event["date"], source)
            if layer == "macro":
                if not re.fullmatch(r"\d{1,2}:\d{2}", event["time"]):
                    raise Refused(f"{source}: macro {event['name']} has time '{event['time']}', not HH:MM")
                hour, minute = (int(part) for part in event["time"].split(":"))
                if hour > 23 or minute > 59:
                    raise Refused(f"{source}: macro {event['name']} has time '{event['time']}', not a clock time")
            policy = event.get("policy", "skip")
            if policy not in POLICIES:
                raise Refused(f"{source}: {layer} {event.get('instrument') or event.get('name')} has policy "
                              f"'{policy}' ({' or '.join(POLICIES)})")
            zone = event.get("zone", "us-eastern")
            if layer == "macro" and zone not in ZONES:
                raise Refused(f"{source}: macro {event['name']} has zone '{zone}' ({' or '.join(ZONES)})")
    for event in events["maintenance"]:
        policy = event.get("policy", "skip")
        if policy not in POLICIES:
            raise Refused(f"{source}: maintenance {event['title']} has policy '{policy}' ({' or '.join(POLICIES)})")
        begin = _instant(event["begin"], source)
        end = _instant(event["end"], source)
        if end <= begin:
            raise Refused(f"{source}: maintenance {event['title']} ends at {event['end']}, not after {event['begin']}")
    return events


def _day(text, source):
    try:
        return datetime.strptime(text, "%Y-%m-%d").date()
    except ValueError:
        raise Refused(f"{source}: '{text}' is not a YYYY-MM-DD date")


def _instant(text, source):
    """An ISO UTC instant (`2026-12-01T06:00:00Z`), or `Refused` naming it."""
    try:
        parsed = datetime.fromisoformat(text.replace("Z", "+00:00"))
    except (AttributeError, ValueError):
        raise Refused(f"{source}: '{text}' is not an ISO-8601 instant")
    if parsed.tzinfo is None:
        raise Refused(f"{source}: '{text}' carries no zone; the calendar's instants are UTC")
    return parsed.astimezone(timezone.utc)


def _number(event, key, default, source):
    if key not in event:
        return default
    try:
        return float(event[key])
    except ValueError:
        raise Refused(f"{source}: {event.get('instrument') or event.get('name')} has {key}='{event[key]}', "
                      f"not a number")


def _truthy(event, key):
    return str(event.get(key, "false")).strip().lower() in ("true", "yes", "on", "1")


def second_sunday(year, month):
    """The day of the month of the second Sunday -- the US daylight-saving switch in March."""
    first = date(year, month, 1)
    return 1 + (6 - first.weekday()) % 7 + 7


def first_sunday(year, month):
    first = date(year, month, 1)
    return 1 + (6 - first.weekday()) % 7


def eastern_offset_hours(day):
    """4 for EDT, 5 for EST, by the US rule rather than by a table of dates.

    `zoneinfo` is avoided deliberately: this host's two reporting zones have no DST and `daily_report.py` already says
    so, and a live unit that refuses to start because a tz database is missing is a worse failure than twenty lines of
    arithmetic with its switch days pinned in the self-test. A release at 08:30 or 14:00 local is never inside the
    02:00 switch, so testing the date against the two Sundays is exact.
    """
    start = date(day.year, 3, second_sunday(day.year, 3))
    end = date(day.year, 11, first_sunday(day.year, 11))
    return 4 if start <= day < end else 5


def eastern_to_utc(day, clock_text, source):
    """`2026-12-10 08:30 us-eastern` -> the UTC instant that release happens at."""
    match = re.fullmatch(r"(\d{1,2}):(\d{2})", clock_text.strip())
    if not match:
        raise Refused(f"{source}: '{clock_text}' is not HH:MM")
    hour, minute = int(match.group(1)), int(match.group(2))
    if hour > 23 or minute > 59:
        raise Refused(f"{source}: '{clock_text}' is not a clock time")
    return (datetime(day.year, day.month, day.day, hour, minute, tzinfo=timezone.utc)
            + timedelta(hours=eastern_offset_hours(day)))


def token_band(event, source):
    """The closed interval a cliff release closes: the release day plus `band_hours` either side."""
    day = _day(event["date"], source)
    band = timedelta(hours=_number(event, "band_hours", DEFAULT_BAND_HOURS, source))
    start = datetime(day.year, day.month, day.day, tzinfo=timezone.utc) - band
    end = datetime(day.year, day.month, day.day, tzinfo=timezone.utc) + timedelta(days=1) + band
    return start, end


def macro_instant(event, source):
    """When a macro release happens, in UTC, from its own zone and clock."""
    day = _day(event["date"], source)
    zone = event.get("zone", "us-eastern")
    if zone == "utc":
        match = re.fullmatch(r"(\d{1,2}):(\d{2})", event["time"].strip())
        if not match:
            raise Refused(f"{source}: '{event['time']}' is not HH:MM")
        return datetime(day.year, day.month, day.day, int(match.group(1)), int(match.group(2)),
                        tzinfo=timezone.utc)
    return eastern_to_utc(day, event["time"], source)


def hits(events, instrument, window_start, window_end, source="<calendar>"):
    """Every event the window touches, with `policy` downgraded to `warn` for an unverified row."""
    found = []
    for event in events["tokens"]:
        if event["instrument"].strip().upper() != instrument.strip().upper():
            continue
        start, end = token_band(event, source)
        if window_start < end and window_end > start:
            band = _number(event, "band_hours", DEFAULT_BAND_HOURS, source)
            found.append({"layer": "token", "name": f"{event['instrument']} {event.get('kind', 'event')}",
                          "when": f"{event['date']} (+/-{band:g} h)", "policy": event.get("policy", "skip"),
                          "verified": True, "detail": event.get("source", ""),
                          "until": f"{end:%Y-%m-%dT%H:%MZ}"})
    for event in events.get("maintenance", []):
        begin, end = _instant(event["begin"], source), _instant(event["end"], source)
        if window_start < end and window_end > begin:
            found.append({"layer": "maintenance", "name": event["title"],
                          "when": f"{begin:%Y-%m-%dT%H:%MZ}..{end:%H:%MZ}", "policy": event.get("policy", "skip"),
                          "verified": True, "detail": event.get("source", ""),
                          "until": f"{end:%Y-%m-%dT%H:%MZ}"})
    for event in events["macro"]:
        at = macro_instant(event, source)
        lead = timedelta(minutes=_number(event, "lead_minutes", DEFAULT_LEAD_MINUTES, source))
        if window_start - lead <= at < window_end:
            verified = _truthy(event, "verified")
            found.append({"layer": "macro", "name": event["name"], "when": f"{at:%Y-%m-%dT%H:%MZ}",
                          "policy": event.get("policy", "skip") if verified else "warn", "verified": verified,
                          "detail": event.get("source", ""), "until": f"{at:%Y-%m-%dT%H:%MZ}"})
    return found


def describe(window_start, window_end):
    return f"{window_start:%Y-%m-%dT%H:%MZ}..{window_end:%H:%MZ}"


def check(events, instrument, window_start, window_end, source="<calendar>"):
    """(exit status, the lines to print). `skip` closes the window; `warn` and unverified rows do not."""
    found = hits(events, instrument, window_start, window_end, source)
    lines = []
    closing = [event for event in found if event["policy"] == "skip"]
    for event in found:
        verdict = "closes" if event["policy"] == "skip" else "warns"
        if not event["verified"]:
            verdict = "warns (UNVERIFIED date -- confirm it and set verified: true)"
        lines.append(f"calendar: {verdict} {window_start:%Y-%m-%d} for {instrument}: {event['name']} at "
                     f"{event['when']}" + (f" -- {event['detail']}" if event["detail"] else ""))
    if closing:
        return 3, lines
    if not lines:
        lines.append(f"calendar: open {instrument} {describe(window_start, window_end)} -- no event in the band")
    return 0, lines


def status_verdict(events, instrument, window_start, window_end, source="<calendar>"):
    """One machine-readable line for a maintenance/restart precheck: open, or closed with the hour it reopens.

    `--status` exists so `deploy/start_seat.sh` and `--ops restart` can refuse a restart inside a venue maintenance
    window *before* touching a unit -- the unit's own `ExecStartPre=calendar_gate.py` would otherwise fail the start,
    hit the start limit and leave the seat down (measured 2026-12-29 07:09Z: copy-trading maintenance 08:00-08:20Z,
    120-min lead from 06:00Z; UP restart failed and stayed down until 12:31Z). The closing event's end (maintenance),
    the macro instant or the token band's end is the `until`; a restart at or after it is a fresh gate evaluation.
    """
    found = hits(events, instrument, window_start, window_end, source)
    closing = [event for event in found if event["policy"] == "skip"]
    if closing:
        until = max(event["until"] for event in closing if event.get("until")) if any(
            event.get("until") for event in closing) else ""
        reason = "; ".join(event["name"] for event in closing)
        return 3, f"calendar: status=closed instrument={instrument} until={until} reason={reason}"
    return 0, f"calendar: status=open instrument={instrument} window={describe(window_start, window_end)}"


def horizon(events, start, days, source="<calendar>"):
    """The events in the next `days`, in time order, for a preflight or an operator's look."""
    end = start + timedelta(days=days)
    rows = []
    for event in events["tokens"]:
        band_start, band_end = token_band(event, source)
        if band_start < end and band_end > start:
            rows.append((max(band_start, start),
                         f"token {event['instrument']} {event.get('kind', 'event')} {event['date']} "
                         f"(closed {band_start:%Y-%m-%dT%H:%MZ} .. {band_end:%Y-%m-%dT%H:%MZ})"))
    for event in events.get("maintenance", []):
        begin, end = _instant(event["begin"], source), _instant(event["end"], source)
        if begin < end_horizon and end > start:
            rows.append((max(begin, start), f"maintenance {event['title']} {begin:%Y-%m-%dT%H:%MZ}..{end:%H:%MZ}"))
    for event in events["macro"]:
        at = macro_instant(event, source)
        if start <= at < end:
            mark = "" if _truthy(event, "verified") else "  [UNVERIFIED]"
            rows.append((at, f"{event['name']} {at:%Y-%m-%dT%H:%MZ} ({event.get('policy', 'skip')}){mark}"))
    return [line for _, line in sorted(rows)]


def load(path):
    """The calendar at `path`, or `Refused` naming it -- a missing file is never an empty calendar."""
    try:
        text = Path(path).read_text(encoding="utf-8")
    except OSError as error:
        raise Refused(f"{path} is not readable ({error}); the deploy seeds it from deploy/calendar.yaml")
    return parse_calendar(text, str(path))


def merged(paths, auto_from=None, warnings=None):
    """Every file's layers as one set, and the per-file pairs `--audit` reads the `meta` rows from.

    The operator's calendar and the auto layers are separate files on purpose: a fetch must never edit the dates a person
    wrote down. Merging here -- rather than in each writer -- is what keeps one definition of the set a window is judged
    against.

    `auto_from` is the index of the first *auto* layer, and a file from there on **warns** instead of refusing. The `meta`
    table above already says that no meta row can close or open a window, and a status-only file -- the daily
    cross-check's -- is the file where a meta row is all there is. Measured 2026-11-30: a cross-check with nothing
    unmatched wrote `note: ""`, the empty value refused that file, and the live unit's `ExecStartPre` reads this calendar,
    so the 13:30 session would not have started. The operator's own files keep the strictness: a typo in what a person
    wrote down still refuses, because that file's silence is a claim.
    """
    combined = {name: [] for name in SECTIONS}
    per_file = []
    for index, path in enumerate(paths):
        try:
            events = load(path)
        except Refused as error:
            if auto_from is None or index < auto_from:
                raise
            if warnings is not None:
                warnings.append(f"calendar: WARN {error}; the operator's dates still stand")
            continue
        for name in SECTIONS:
            combined[name].extend(events[name])
        per_file.append((path, events))
    return combined, per_file


def audit(events, per_file, now, horizon_days=90):
    """The lines `preflight` prints: how far the calendar reaches, what is unverified, and how old the auto layers are."""
    lines = [f"calendar: {len(per_file)} file(s), {len(events['tokens'])} token row(s), "
             f"{len(events['macro'])} macro row(s), {len(events['maintenance'])} maintenance window(s)"]
    instants = []
    for event in events["macro"]:
        instants.append(_instant(event["date"] + "T00:00:00Z", "macro"))
    for event in events["tokens"]:
        instants.append(_instant(event["date"] + "T00:00:00Z", "token"))
    for event in events["maintenance"]:
        instants.append(_instant(event["end"], "maintenance"))
    if instants:
        last = max(instants)
        days = (last - now).days
        lines.append(f"calendar: last event {last:%Y-%m-%d} ({days} day(s) away)")
        if days < horizon_days:
            lines.append(f"calendar: WARN the calendar reaches {days} day(s) ahead; extend it (under {horizon_days} days)")
    else:
        lines.append("calendar: WARN no dated event at all -- the file is present and says nothing")
    unverified = sum(1 for event in events["macro"] if not _truthy(event, "verified"))
    if unverified:
        lines.append(f"calendar: WARN {unverified} macro row(s) are unverified -- they warn instead of closing a window")
    for path, events in per_file:
        for row in events["meta"]:
            age = None
            try:
                age = (now - _instant(row["fetched_at"], "meta")).total_seconds() / 86400
            except Refused:
                lines.append(f"calendar: WARN {path}: fetched_at '{row.get('fetched_at')}' is not an instant")
            result = row.get("result", "")
            shown = f"{path}: fetched {age:.1f} day(s) ago, result {result}" if age is not None else f"{path}: result {result}"
            lines.append(f"calendar: {shown}")
            if age is not None and age > 10:
                lines.append(f"calendar: WARN {path} was last fetched {age:.0f} day(s) ago -- the daily timer may be stuck")
            # A status file's `result` is a sentence ("3 matched, 0 unmatched"), so the failure test is the word, not a
            # prefix: an aggregator's count is not an error.
            if "error" in str(result).lower():
                lines.append(f"calendar: WARN {path} reports a failed fetch; the operator dates still stand")
    return lines


def calendar_path():
    for candidate in PRECEDENCE:
        if Path(candidate).is_file():
            return candidate
    return str(REPO_CALENDAR)


def instrument_of(config):
    """`engine.symbol` out of a seat's live file, read by the same parser the unit's check uses."""
    sys.path.insert(0, str(Path(__file__).resolve().parent))
    import live_config  # noqa: E402  (the reader is the authority on the file's keys)

    try:
        values = live_config.validate(live_config.parse(Path(config).read_text(encoding="utf-8"), str(config)),
                                      str(config))
    except (OSError, ValueError) as error:
        raise Refused(f"{config}: {error}")
    return values[("engine", "symbol")]


def self_test():
    """The two layers, both DST directions, the band's edges, and every typo this reader must refuse."""
    sample = """
# two layers, one file
tokens:
  - instrument: NES-USDT-SWAP
    kind: cliff
    date: 2026-12-24
    band_hours: 48
    policy: skip
    source: "the registered L5 row"
macro:
  - name: CPI
    date: 2026-12-10
    time: "08:30"
    zone: us-eastern
    policy: skip
    verified: true
  - name: NFP
    date: 2027-04-02
    time: "08:30"
    policy: skip
    verified: false
"""
    events = parse_calendar(sample, "sample")
    assert len(events["tokens"]) == 1 and len(events["macro"]) == 2, events
    # The US switch days, both directions, and the two release instants a year apart: 08:30 is 13:30 UTC in winter and
    # 12:30 UTC in summer. This is the arithmetic a fixed-offset calendar gets wrong for half the year.
    assert eastern_offset_hours(date(2026, 11, 10)) == 5, "November is EST"
    assert eastern_offset_hours(date(2027, 3, 10)) == 5, "before the second Sunday"
    assert eastern_offset_hours(date(2027, 3, 15)) == 4, "after the second Sunday"
    assert eastern_offset_hours(date(2027, 11, 4)) == 4, "before the first Sunday"
    assert eastern_offset_hours(date(2027, 11, 10)) == 5, "after the first Sunday"
    assert macro_instant(events["macro"][0], "sample") == datetime(2026, 12, 10, 13, 30, tzinfo=timezone.utc)
    assert macro_instant(events["macro"][1], "sample") == datetime(2027, 4, 2, 12, 30, tzinfo=timezone.utc)
    # The cliff band, its two edges, and the day before it opens.
    band_start, band_end = token_band(events["tokens"][0], "sample")
    assert (band_start, band_end) == (datetime(2026, 12, 22, tzinfo=timezone.utc),
                                      datetime(2026, 12, 27, tzinfo=timezone.utc)), (band_start, band_end)
    for day in (22, 23, 24, 25, 26):
        start = datetime(2026, 12, day, 13, 30, tzinfo=timezone.utc)
        assert check(events, "NES-USDT-SWAP", start, start + timedelta(hours=2), "sample")[0] == 3, day
    for day in (datetime(2026, 12, 21, 13, 30, tzinfo=timezone.utc),
                datetime(2026, 12, 27, 13, 30, tzinfo=timezone.utc)):
        assert check(events, "NES-USDT-SWAP", day, day + timedelta(hours=2), "sample")[0] == 0, day
    # The token layer is per contract; the macro layer is not.
    assert check(events, "UP-USDT-SWAP", datetime(2026, 12, 24, 13, 30, tzinfo=timezone.utc),
                 datetime(2026, 12, 24, 15, 30, tzinfo=timezone.utc), "sample")[0] == 0
    # The CPI instant is inside both candidate windows (13:30-15:30 and 12:30-14:30), and not inside the day before.
    for start_hour in (12, 13):
        start = datetime(2026, 12, 10, start_hour, 30, tzinfo=timezone.utc)
        assert check(events, "UP-USDT-SWAP", start, start + timedelta(hours=2), "sample")[0] == 3, start_hour
    start = datetime(2026, 12, 9, 13, 30, tzinfo=timezone.utc)
    assert check(events, "UP-USDT-SWAP", start, start + timedelta(hours=2), "sample")[0] == 0
    # An unverified row warns instead of closing -- the guess is made visible in the line, not acted on silently.
    # April is EDT, so 08:30 is 12:30 UTC and the 12:30-14:30 window is the one that contains it.
    start = datetime(2027, 4, 2, 12, 30, tzinfo=timezone.utc)
    status, lines = check(events, "UP-USDT-SWAP", start, start + timedelta(hours=2), "sample")
    assert status == 0 and any("UNVERIFIED" in line for line in lines), (status, lines)
    # A warning row inside the window allows it and still says so: the journal carries the context of a bad day.
    warn_only = parse_calendar(sample.replace("policy: skip", "policy: warn", 1), "sample")
    assert check(warn_only, "NES-USDT-SWAP", datetime(2026, 12, 24, 13, 30, tzinfo=timezone.utc),
                 datetime(2026, 12, 24, 15, 30, tzinfo=timezone.utc), "sample")[0] == 0
    # A lead wider than zero catches the window that opens just after the print.
    lead = parse_calendar(sample.replace("    verified: true", "    verified: true\n    lead_minutes: 60"), "sample")
    start = datetime(2026, 12, 10, 14, 30, tzinfo=timezone.utc)
    assert check(lead, "UP-USDT-SWAP", start, start + timedelta(hours=2), "sample")[0] == 3, "the lead is honoured"
    # The horizon names what is coming, in order, with an unverified row marked.
    listed = horizon(events, datetime(2026, 12, 1, tzinfo=timezone.utc), 30, "sample")
    assert any("NES-USDT-SWAP" in line for line in listed) and any("CPI" in line for line in listed), listed
    assert any("UNVERIFIED" in line
               for line in horizon(events, datetime(2027, 4, 1, tzinfo=timezone.utc), 2, "sample"))
    # The typos: an unknown key, an unknown section, a missing required key, an unknown policy, a bad date, a bad zone.
    for broken, needle in (
        (sample.replace("verified: true", "verifed: true"), "not a key"),
        (sample.replace("tokens:", "token:"), "not a section"),
        (sample.replace("    date: 2026-12-10\n", ""), "missing date"),
        (sample.replace("policy: skip", "policy: close", 1), "policy"),
        (sample.replace("2026-12-24", "24-12-2026"), "YYYY-MM-DD"),
        (sample.replace("zone: us-eastern", "zone: eastern"), "zone"),
        (sample.replace("instrument: NES-USDT-SWAP", "instrument: NES-USDT-SWAP\n    instrument: UP"), "twice"),
    ):
        try:
            parse_calendar(broken, "broken")
        except Refused as refused:
            assert needle in str(refused), (needle, refused)
        else:
            raise AssertionError(f"the calendar accepted {needle}")
    try:
        load("/tmp/there-is-no-calendar-here.yaml")
    except Refused as refused:
        assert "deploy/calendar.yaml" in str(refused), refused
    else:
        raise AssertionError("a missing calendar was accepted as an empty one")
    # The auto layer: a maintenance interval closes a window it overlaps even when neither end is inside it, a
    # status-only file (no events) changes nothing, and the audit names a stale fetch.
    import tempfile
    with tempfile.TemporaryDirectory() as scratch:
        auto = Path(scratch) / "venue.yaml"
        auto.write_text(
            "meta:\n"
            '  - fetched_at: "2026-11-10T01:00:00Z"\n'
            '    source: "okx-system-status"\n'
            '    result: "ok"\n'
            '    rows: "1"\n'
            "maintenance:\n"
            '  - title: "Upgrade"\n'
            "    begin: 2026-12-01T14:00:00Z\n"
            "    end: 2026-12-01T16:00:00Z\n"
            "    policy: skip\n", encoding="utf-8")
        status_only = Path(scratch) / "macro-crosscheck.yaml"
        status_only.write_text('meta:\n  - fetched_at: "2026-11-29T01:00:00Z"\n    source: "faireconomy-week"\n'
                               '    result: "3 matched, 0 unmatched"\n', encoding="utf-8")
        auto_events, per_file = merged([auto, status_only], auto_from=0)
        assert len(auto_events["maintenance"]) == 1 and not auto_events["macro"], auto_events
        overlapping = datetime(2026, 12, 1, 13, 30, tzinfo=timezone.utc)
        status, lines = check(auto_events, "UP-USDT-SWAP", overlapping, overlapping + timedelta(hours=2), "auto")
        assert status == 3 and any("Upgrade" in line for line in lines), (status, lines)
        earlier = datetime(2026, 12, 1, 10, 0, tzinfo=timezone.utc)
        assert check(auto_events, "UP-USDT-SWAP", earlier, earlier + timedelta(hours=2), "auto")[0] == 0
        # --status: the restart precheck's one line. Closed names the hour it reopens (the maintenance end) and the
        # reason; open says so with the window it measured. 2026-12-29 07:09Z: 08:00-08:20Z maintenance, 120-min lead.
        st, line = status_verdict(auto_events, "UP-USDT-SWAP", overlapping, overlapping + timedelta(hours=2), "auto")
        assert st == 3 and "status=closed" in line and "until=2026-12-01T16:00Z" in line and "Upgrade" in line, (st, line)
        st, line = status_verdict(auto_events, "UP-USDT-SWAP", earlier, earlier + timedelta(hours=2), "auto")
        assert st == 0 and "status=open" in line, (st, line)
        # An auto layer that cannot be parsed warns and is skipped: the `meta` table says no meta row can close or open a
        # window, so an empty value in the daily cross-check's status file must not become one (measured 2026-11-30:
        # `note: ""` in macro-crosscheck.yaml refused the file, and the live unit's `ExecStartPre` reads this calendar,
        # which would have stopped the 13:30 session).
        broken = Path(scratch) / "macro-crosscheck.yaml"
        broken.write_text('meta:\n  - fetched_at: "2026-11-30T01:00:00Z"\n    source: "faireconomy-week"\n'
                          '    result: "3 matched, 0 unmatched"\n    note:\n', encoding="utf-8")
        warnings = []
        tolerant, kept = merged([auto, broken], auto_from=1, warnings=warnings)
        assert len(tolerant["maintenance"]) == 1 and len(kept) == 1, (tolerant, kept)
        assert warnings and "macro-crosscheck.yaml" in warnings[0] and "empty value" in warnings[0], warnings
        # The operator's own file keeps the strictness: the same line in the file a person wrote still refuses.
        strict = Path(scratch) / "operator.yaml"
        strict.write_text(broken.read_text(), encoding="utf-8")
        try:
            merged([strict], auto_from=1)
        except Refused as error:
            assert "an empty value" in str(error), str(error)
        else:
            raise AssertionError("a typo in the operator's calendar was tolerated")
        audited = audit(auto_events, per_file, datetime(2026, 11, 29, 12, 0, tzinfo=timezone.utc))
        assert any("1 maintenance window(s)" in line for line in audited), audited
        assert any("WARN" in line and "venue.yaml" in line for line in audited), audited
    print("calendar_gate self-test OK")
    return 0


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--calendar", action="append", default=None, metavar="PATH",
                        help=f"a calendar file (repeatable; default: {PRECEDENCE[0]}, then deploy/calendar.yaml)")
    parser.add_argument("--calendar-dir", default="/etc/toyquant/calendar.d",
                        help="auto layers merged beside the operator's calendar (default: /etc/toyquant/calendar.d)")
    parser.add_argument("--config", default="", help="a seat's live yaml; its engine.symbol is the instrument")
    parser.add_argument("--instrument", default="", help="the instrument, when no config is named")
    parser.add_argument("--at", default="", help="the window's start, ISO UTC (default: now)")
    parser.add_argument("--window-minutes", type=int, default=120, help="the window's length (default: 120)")
    parser.add_argument("--window-start", default="", metavar="HH:MM", help="a named window's open, UTC")
    parser.add_argument("--window-end", default="", metavar="HH:MM", help="a named window's close, UTC")
    parser.add_argument("--date", default="", metavar="YYYY-MM-DD", help="the day a --window-start names")
    parser.add_argument("--status", action="store_true",
                        help="one machine-readable line for a restart precheck: status=open, or status=closed with "
                             "until=<UTC> and the reason; exit 3 when closed (the same status the gate returns)")
    parser.add_argument("--list", action="store_true", help="print the next --days of events and exit 0")
    parser.add_argument("--days", type=int, default=60, help="the horizon for --list (default: 60)")
    parser.add_argument("--audit", action="store_true",
                        help="how far the calendar reaches, what is unverified, and how old the auto layers are")
    parser.add_argument("--self-test", action="store_true")
    args = parser.parse_args()
    if getattr(args, "self_test"):
        return self_test()
    paths = list(args.calendar or [calendar_path()])
    auto_dir = Path(args.calendar_dir)
    # Everything appended here is an auto layer, and `merged` lets it warn rather than refuse: the daily cross-check's
    # status file is written by a fetch, and the table above says no meta row can close a window.
    operator_count = len(paths)
    if auto_dir.is_dir():
        paths += [str(path) for path in sorted(auto_dir.glob("*.yaml"))]
    warnings = []
    try:
        events, per_file = merged(paths, auto_from=operator_count, warnings=warnings)
    except Refused as error:
        print(f"calendar_gate: {error}", file=sys.stderr)
        return 1
    for line in warnings:
        print(line, file=sys.stderr)
    if args.audit:
        for line in audit(events, per_file, datetime.now(timezone.utc)):
            print(line)
        return 0
    try:
        instrument = args.instrument or (instrument_of(args.config) if args.config else "")
        now = datetime.fromisoformat(args.at).replace(tzinfo=timezone.utc) if args.at else datetime.now(timezone.utc)
        if args.list:
            for line in horizon(events, now, args.days, ", ".join(paths)):
                print(f"calendar: {line}")
            return 0
        if not instrument:
            raise Refused("name the seat with --config or its instrument with --instrument")
        if args.window_start and args.window_end:
            day = _day(args.date, "--date") if args.date else now.date()
            start = datetime.combine(day, datetime.strptime(args.window_start, "%H:%M").time(),
                                     tzinfo=timezone.utc)
            end = datetime.combine(day, datetime.strptime(args.window_end, "%H:%M").time(),
                                   tzinfo=timezone.utc)
        elif args.window_start or args.window_end or args.date:
            raise Refused("--window-start and --window-end go together (add --date for a day other than today)")
        else:
            start = now
            end = now + timedelta(minutes=args.window_minutes)
    except (Refused, ValueError) as error:
        print(f"calendar_gate: {error}", file=sys.stderr)
        return 2
    if args.status:
        status, line = status_verdict(events, instrument, start, end, ", ".join(paths))
        print(line)
        return status
    status, lines = check(events, instrument, start, end, ", ".join(paths))
    for line in lines:
        print(line)
    return status


if __name__ == "__main__":
    sys.exit(main())
