#!/usr/bin/env python3
"""Fetch the venue's own maintenance windows into the calendar's auto layer.

The static calendar (`deploy/calendar.yaml`) carries the dates that are published months ahead -- BLS releases, FOMC, a
token's cliff. A **scheduled maintenance** is the one event the venue announces and changes at short notice, so it is the
one layer that has to be fetched. This writes `/etc/toyquant/calendar.d/venue.yaml`, which `tools/live/calendar_gate.py`
merges with the operator's file; the gate refuses a window that overlaps a maintenance interval, so the engine never
starts into a venue that is down for an upgrade.

Source: `GET https://www.okx.com/api/v5/system/status` -- keyless, and the venue's own statement rather than an
aggregator's opinion. Its rows carry `title`, `state`, `begin`, `end` and a `pre` pair for the planned window; both
epoch forms are accepted (milliseconds or seconds, by magnitude) and a row without a usable interval is counted and
skipped rather than guessed at.

**A failed fetch keeps what it knew.** The previous file's maintenance rows are carried forward under a `meta` block whose
`result` names the failure, so a rate-limited morning (`code 50011`, measured 2026-11-29) does not erase a maintenance
window that was already known. The write is atomic -- a temporary file in the same directory, then `os.replace` -- so a
killed run never leaves a half-written calendar.

    sudo python3 /opt/toyquant/tools/live/sync_venue_calendar.py --out-dir /etc/toyquant/calendar.d
    python3 tools/live/sync_venue_calendar.py --out-dir /tmp/x --cross-check
    python3 tools/live/sync_venue_calendar.py --self-test

`--cross-check` fetches FairEconomy's weekly feed and **compares** its USD high-impact events with the macro rows this
tree already carries. It writes `macro-crosscheck.yaml`, which holds a `meta` block and **no events at all**: an
aggregator may warn, and may never close a window.
"""
import argparse
import json
import os
import shutil
import sys
import tempfile
import urllib.error
import urllib.request
from datetime import datetime, timezone
from pathlib import Path

OKX_STATUS = "https://www.okx.com/api/v5/system/status"
FAIRECONOMY_WEEK = "https://nfs.faireconomy.media/ff_calendar_thisweek.json"
UA = ("Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36 (KHTML, like Gecko) "
      "Chrome/120.0.0.0 Safari/537.36")
GROUP = os.environ.get("TOYQUANT_GROUP", "toyquant")
CORE_CALENDAR = Path(os.environ.get("TOYQUANT_CALENDAR", "/etc/toyquant/calendar.yaml"))


def fetch_json(url, timeout=25):
    """One read as decoded JSON, or `OSError` naming the URL and the venue's own code."""
    request = urllib.request.Request(url, headers={"User-Agent": UA})
    try:
        with urllib.request.urlopen(request, timeout=timeout) as answer:
            payload = json.loads(answer.read().decode("utf-8"))
    except (urllib.error.URLError, TimeoutError, json.JSONDecodeError) as error:
        raise OSError(f"{url}: {error}")
    if isinstance(payload, dict) and "code" in payload and str(payload.get("code")) != "0":
        raise OSError(f"{url}: the venue answered code {payload.get('code')} ({payload.get('msg', '')})")
    return payload


def epoch_to_iso(text):
    """An epoch in milliseconds or seconds as a UTC ISO instant, or `None` when it is not one."""
    try:
        value = float(text)
    except (TypeError, ValueError):
        return None
    if value <= 0:
        return None
    if value > 1e14:
        value /= 1e6
    elif value > 1e11:
        value /= 1e3
    try:
        return datetime.fromtimestamp(value, tz=timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")
    except (OverflowError, OSError, ValueError):
        return None


def maintenance_rows(payload):
    """The venue's rows as `{title, begin, end, system}`, skipping a row whose interval cannot be read."""
    rows, skipped = [], 0
    for item in payload.get("data") or []:
        if not isinstance(item, dict):
            skipped += 1
            continue
        planned = item.get("pre") or {}
        begin = epoch_to_iso(item.get("begin")) or epoch_to_iso(planned.get("begin"))
        end = epoch_to_iso(item.get("end")) or epoch_to_iso(planned.get("end"))
        title = str(item.get("title") or "").strip()
        if not begin or not end or not title:
            skipped += 1
            continue
        rows.append({"title": title, "begin": begin, "end": end,
                     "system": str(item.get("system") or item.get("serviceType") or "")})
    return rows, skipped


def read_rows(path):
    """The `- key: value` rows a previous auto file carries, so a failed fetch does not erase them."""
    rows, current = [], {}
    if not path.is_file():
        return rows
    for raw in path.read_text(encoding="utf-8", errors="replace").splitlines():
        line = raw.split("#", 1)[0].strip()
        if line.startswith("- "):
            current = {}
            rows.append(current)
            line = line[2:]
        key, _, value = line.partition(":")
        if current is not None and key and value:
            current[key.strip()] = value.strip().strip('"').strip("'")
    return rows


def render(entries, result, extra_meta=None):
    """The auto file's text: a `meta` block first, then the entries the gate reads (none, for a status-only file)."""
    lines = ["# Written by tools/live/sync_venue_calendar.py -- do not edit; the operator's dates live in",
             "# /etc/toyquant/calendar.yaml, which this file never touches, and the gate merges the two.",
             "meta:"]
    meta = {"fetched_at": datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
            "source": "okx-system-status", "result": result, "rows": str(len(entries))}
    meta.update(extra_meta or {})
    # A key with nothing to say is **absent**, not `""`: the gate refuses an empty value on purpose ("a key with nothing
    # after it is a typo, not a default"), and the clean case of a cross-check -- nothing unmatched to note -- is exactly
    # the one that produces an empty one. Measured 2026-11-30: `note: ""` in macro-crosscheck.yaml refused the file, and
    # the live unit's `ExecStartPre` reads the calendar, so the 13:30 session would not have started.
    written = 0
    for key, value in meta.items():
        if value is None or str(value) == "":
            continue
        lines.append(f'{"  - " if written == 0 else "    "}{key}: "{value}"')
        written += 1
    if entries:
        lines.append("maintenance:")
    for row in entries:
        lines.append(f"  - title: \"{row['title']}\"")
        lines.append(f"    begin: {row['begin']}")
        lines.append(f"    end: {row['end']}")
        lines.append("    policy: skip")
        if row.get("source"):
            lines.append(f"    source: \"{row['source']}\"")
    return "\n".join(lines) + "\n"


def write_atomic(path, text):
    """A temporary file beside the target, then a rename: a killed run leaves the old calendar, not half a new one."""
    path.parent.mkdir(parents=True, exist_ok=True)
    handle = tempfile.NamedTemporaryFile("w", encoding="utf-8", dir=str(path.parent), delete=False)
    staged = handle.name
    try:
        handle.write(text)
        handle.close()
        os.chmod(staged, 0o640)
        if os.geteuid() == 0:
            try:
                shutil.chown(staged, group=GROUP)
            except (LookupError, PermissionError, OSError) as error:
                raise SystemExit(f"sync_venue_calendar: cannot give {staged} to group {GROUP} ({error}): the gate runs "
                                 f"as that group and would not read it")
        os.replace(staged, path)
    finally:
        if os.path.exists(staged):
            os.unlink(staged)


def core_macro(path):
    """The operator calendar's macro rows as `(date, time, name)` -- read for a comparison, never rewritten."""
    rows = [row for row in read_rows(path) if row.get("name") and row.get("date") and row.get("time")]
    return rows


def cross_check(core_events, feed, tolerance_minutes=2):
    """`(matched, unmatched)` instants: FairEconomy's USD high-impact events against the core macro rows.

    The comparison is by instant, not by title: an aggregator and the BLS word the same release differently, and it is
    the *time* that decides whether a window is exposed. The core row's own zone is resolved by the **gate's** convertor
    (`08:30 us-eastern` is 13:30Z in winter, not 08:30Z), so this comparison cannot disagree with the reading a window
    gets. A feed row whose timestamp cannot be read is counted as unmatched and named, which is what a changed payload
    looks like.
    """
    import sys

    sys.path.insert(0, str(Path(__file__).resolve().parent))
    import calendar_gate  # noqa: E402  (one definition of "when does this release happen", and it is the gate's)

    matched, unmatched = [], []
    for event in feed:
        if str(event.get("country", "")).upper() != "USD" or str(event.get("impact", "")).lower() != "high":
            continue
        try:
            when = datetime.fromisoformat(event["date"]).astimezone(timezone.utc)
        except (KeyError, TypeError, ValueError):
            unmatched.append(f"{event.get('title', '?')} (unreadable date)")
            continue
        found = None
        for row in core_events:
            try:
                ours = calendar_gate.macro_instant(row, "<core calendar>")
            except calendar_gate.Refused:
                continue
            if abs((ours - when).total_seconds()) <= tolerance_minutes * 60:
                found = row["name"]
                break
        if found:
            matched.append(f"{when:%Y-%m-%dT%H:%MZ} {found}")
        else:
            unmatched.append(f"{when:%Y-%m-%dT%H:%MZ} {event.get('title', '?')}")
    return matched, unmatched


def self_test():
    """The payload shapes, the carry-forward on failure, the atomic write, and the cross-check's two directions."""
    ms_payload = {"code": "0", "data": [
        {"title": "Upgrade", "state": "scheduled", "begin": "1796000000000", "end": "1796003600000",
         "system": "classic"},
        {"title": "Planned", "state": "scheduled", "pre": {"begin": "1796100000", "end": "1796103600"},
         "serviceType": "0"},
        {"title": "Broken", "state": "scheduled"},
    ]}
    rows, skipped = maintenance_rows(ms_payload)
    assert len(rows) == 2 and skipped == 1, (rows, skipped)
    assert rows[0]["begin"].endswith("Z") and rows[1]["begin"].endswith("Z"), rows
    assert epoch_to_iso("1796100000") == epoch_to_iso("1796100000000"), "seconds and milliseconds disagree"
    with tempfile.TemporaryDirectory() as scratch:
        out_dir = Path(scratch)
        target = out_dir / "venue.yaml"
        write_atomic(target, render(rows, "ok"))
        assert sorted(p.name for p in out_dir.iterdir()) == ["venue.yaml"], "a temporary file was left behind"
        parsed = read_rows(target)
        assert len(parsed) == 3 and parsed[0]["fetched_at"], parsed
        maintenance = [row for row in parsed if row.get("begin")]
        assert len(maintenance) == 2 and maintenance[0]["title"] == "Upgrade", maintenance
        # A failed fetch re-renders the rows it already knew, with the failure in `meta`.
        write_atomic(target, render(maintenance, "error: 50011 Too Many Requests"))
        again = [row for row in read_rows(target) if row.get("begin")]
        assert len(again) == 2 and "error: 50011" in target.read_text(), again
        # The cross-check: a USD high-impact event at the core row's own instant matches, another does not, and a
        # non-USD or low-impact row is not compared at all.
        core = [{"name": "NFP", "date": "2026-12-04", "time": "08:30", "zone": "us-eastern"}]
        feed = [
            {"country": "USD", "impact": "High", "date": "2026-12-04T08:30:00-05:00", "title": "Non-Farm"},
            {"country": "USD", "impact": "High", "date": "2026-12-10T13:30:00-05:00", "title": "Unknown"},
            {"country": "EUR", "impact": "High", "date": "2026-12-04T08:30:00-05:00", "title": "ECB"},
            {"country": "USD", "impact": "Low", "date": "2026-12-04T08:30:00-05:00", "title": "Minor"},
        ]
        matched, unmatched = cross_check(core, feed)
        assert matched == ["2026-12-04T13:30Z NFP"], matched
        assert unmatched == ["2026-12-10T18:30Z Unknown"], unmatched
        # A clean cross-check has nothing to note, and a key with no value must be *absent* rather than `""`: the gate
        # refuses an empty value, and this file is one the live unit's `ExecStartPre` reads (measured 2026-11-30).
        status = out_dir / "macro-crosscheck.yaml"
        write_atomic(status, render([], "1 matched, 0 unmatched", {"source": "faireconomy-week", "note": ""}))
        text = status.read_text()
        assert "note" not in text, text
        assert '  - fetched_at: "' in text and '    source: "faireconomy-week"' in text, text
    print("sync_venue_calendar self-test OK")
    return 0


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--out-dir", default="/etc/toyquant/calendar.d", help="where the auto layers are written")
    parser.add_argument("--core", default=str(CORE_CALENDAR), help="the operator's calendar, read for the cross-check")
    parser.add_argument("--cross-check", action="store_true",
                        help="compare FairEconomy's USD high-impact week with the core rows (warn only)")
    parser.add_argument("--self-test", action="store_true")
    args = parser.parse_args()
    if args.self_test:
        return self_test()

    out_dir = Path(args.out_dir)
    venue = out_dir / "venue.yaml"
    previous = [row for row in read_rows(venue) if row.get("begin") and row.get("end") and row.get("title")]
    try:
        rows, skipped = maintenance_rows(fetch_json(OKX_STATUS))
        result = "ok" + (f" ({skipped} row(s) had no usable interval)" if skipped else "")
    except OSError as error:
        rows, result = previous, f"error: {error}"
    for row in rows:
        row.setdefault("source", "")
    write_atomic(venue, render(rows, result))
    print(f"sync_venue_calendar: {len(rows)} maintenance window(s), result={result} -> {venue}")

    if args.cross_check:
        compare = out_dir / "macro-crosscheck.yaml"
        try:
            matched, unmatched = cross_check(core_macro(Path(args.core)), fetch_json(FAIRECONOMY_WEEK))
            write_atomic(compare, render([], f"{len(matched)} matched, {len(unmatched)} unmatched",
                                         {"source": "faireconomy-week", "note": "; ".join(unmatched[:3])}))
            print(f"sync_venue_calendar: cross-check {len(matched)} matched, {len(unmatched)} unmatched "
                  f"-> {compare}")
        except OSError as error:
            write_atomic(compare, render([], f"error: {error}", {"source": "faireconomy-week"}))
            print(f"sync_venue_calendar: cross-check failed: {error}")
    return 0


if __name__ == "__main__":
    sys.exit(main())

