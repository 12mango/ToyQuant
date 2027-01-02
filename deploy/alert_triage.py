#!/usr/bin/env python3
"""One-command, read-only alert triage: the answer first, then the evidence, over the durable alert archive.

The first read when a mail, a failed unit or an unexplained restart arrives. `deploy/notify.py` appends every attempted
alert mail to `/var/lib/toyquant/notify/alerts.jsonl`, and this script joins that archive with the host's own record:

* the alert archive (sent, cooldown-suppressed and unconfigured attempts) and the `.last` mail times as its fallback;
* failed `toyquant-*` units now, and the state of the control plane plus every seat's relay and live unit;
* package-driven restarts from `/var/log/unattended-upgrades/unattended-upgrades-dpkg.log`, paired with the upgrade run
  in `/var/log/unattended-upgrades/unattended-upgrades.log` that named the packages (e.g. `sudo` at 06:24:33Z on
  2026-12-15, `libstdc++6` at 06:24:20Z on 2026-12-13);
* whether the needrestart exemption was installed when each restart happened, and whether `needrestart -r l` now defers
  the toyquant units. **Never `needrestart -b`**: batch mode prints `NEEDRESTART-SVC` before `override_rc` is consulted,
  so it lists exempt units too (measured 2026-12-15). `-r l` applies the override and restarts nothing;
* the recent stop/start/failed/OnFailure/notify lines in the window, and the journal tails of the units that alerted.

It writes no host state and changes nothing: only reads files and runs `systemctl show`, `systemctl --failed`,
`journalctl` and `needrestart -r l`. The report starts with `=== ALERT TRIAGE BEGIN ===` and ends with
`=== ALERT TRIAGE END ===` so the ops wrapper can save exactly that block.

    sudo python3 /tmp/toyquant-alert-triage.py                       # now - 24h .. now, 25-line tails
    sudo python3 /tmp/toyquant-alert-triage.py --since 2026-12-15T06:20:00Z --until 2026-12-15T06:30:00Z
    python3 deploy/alert_triage.py --self-test                       # temp fixtures + a stub runner, no host, no network

A missing input is named in its section (never shown as a table of zeros). Exit 0 prints the report whatever it found;
exit 2 is reserved for bad arguments.
"""
from __future__ import annotations

import argparse
import json
import os
import re
import shutil
import socket
import subprocess
import sys
import tempfile
from dataclasses import dataclass, field
from datetime import datetime, timedelta, timezone
from pathlib import Path
from typing import Callable, Sequence

BEGIN = "=== ALERT TRIAGE BEGIN ==="
END = "=== ALERT TRIAGE END ==="

# Host defaults; every one has a `--flag` override so a fixture or another host can be read without touching the host.
ALERT_LOG = Path("/var/lib/toyquant/notify/alerts.jsonl")
NOTIFY_DIR = Path("/var/lib/toyquant/notify")
SEATS_FILE = Path("/etc/toyquant/seats")
UPGRADE_LOG = Path("/var/log/unattended-upgrades/unattended-upgrades.log")
# The dpkg/unattended log carries the needrestart restart block (`Restarting services...`), the main upgrade log carries
# the `Starting unattended upgrades script` / `Packages that will be upgraded:` run.
UNATTENDED_LOG = Path("/var/log/unattended-upgrades/unattended-upgrades-dpkg.log")
NEEDRESTART_CONF = Path("/etc/needrestart/conf.d/toyquant.conf")
APT_HOOK = Path("/etc/apt/apt.conf.d/99needrestart")

CONTROL_UNITS = (
    "toyquant-guard.service",
    "toyquant-gate-patrol.service",
    "toyquant-report.service",
    "toyquant-calendar.service",
)
# `systemctl show` properties: the ending, plus LoadState so a unit that is not installed is `not-found` instead of a row
# of zeros, and both timestamps (ActiveEnter for the row, ExecMainStart for a unit that has not entered active).
SHOW_PROPERTIES = (
    "Id", "LoadState", "ActiveState", "SubState", "Result", "NRestarts", "ExecMainStatus",
    "ActiveEnterTimestamp", "ExecMainStartTimestamp",
)
EXPECTED_OVERRIDE = "$nrconf{override_rc}->{qr(^toyquant-)} = 0;"
OVERRIDE_KEY_RE = re.compile(r"\$nrconf\{override_rc\}\s*->\s*\{\s*qr\(\^toyquant-\)\s*\}\s*=\s*0\s*;")
APT_HOOK_RE = re.compile(r"apt-pinvoke\b.*\s-m\s+u\b")

# Journal lines shown in `-- recent unit stop/start/failed lines in window`; the `-g` PCRE2 pattern asks journald to
# filter server-side so a busy engine's heartbeat/quote lines never enter the answer.
JOURNAL_GREP = "Stopping|Stopped|Started|Starting|Failed|Triggering OnFailure|notify:"
RECENT_KEYWORDS = re.compile(JOURNAL_GREP)
# sshd and rsyslogd are the noise named in the brief; the unit-restricted query should not carry them, and the filter
# drops them anyway so a widened query cannot hide the toyquant rows under auth/session chatter.
RECENT_NOISE = re.compile(r"\b(?:sshd|rsyslogd)\b")
GATE_PATROL = "toyquant-gate-patrol"
GATE_PATROL_ROUTINE = re.compile(r"\b(?:Starting|Started|Stopping|Stopped|Deactivated)\b")
GATE_PATROL_FAILURE = re.compile(r"\b(?:Failed|Failure|error|Error)\b")
# The periodic oneshot units' own starts/deactivations are noise in a lifecycle list; their failures are not. The guard
# ticks every ten minutes and the patrol every minute, so a quiet 24 h window would otherwise show only their starts.
ROUTINE_CONTROL = ("toyquant-gate-patrol", "toyquant-guard", "toyquant-report", "toyquant-calendar")
CONTROL_ROUTINE = GATE_PATROL_ROUTINE
CONTROL_FAILURE = GATE_PATROL_FAILURE
UNIT_TOKEN = re.compile(r"[A-Za-z0-9_.@:\-]+\.(?:service|socket|timer|target|path|mount|automount|scope|slice|device|swap)")
# A long-running trading unit: the only kind whose clean stop is worth asking "who requested it" about.
SESSION_UNIT = re.compile(r"^toyquant-(?:live|relay)(?:@[a-z0-9]+)?\.service$")
# `journalctl -o short-iso` starts each line with this local-offset instant; the host runs UTC.
LINE_TIME_RE = re.compile(r"^(\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}(?:[+-]\d{2}:\d{2}|Z))")
UNIT_SUFFIX = re.compile(r"\.(?:service|socket|timer|target|path|mount|automount|scope|slice|device|swap)$")
LOG_START_RE = re.compile(r"^\s*Log started:\s*(\d{4}-\d{2}-\d{2})\s+(\d{2}:\d{2}:\d{2})")
LOG_END_RE = re.compile(r"^\s*Log ended:\s*(\d{4}-\d{2}-\d{2})\s+(\d{2}:\d{2}:\d{2})")
JOB_FAIL_RE = re.compile(r"Job for\s+(\S+?)\s+failed")
UPGRADE_LINE_RE = re.compile(r"^(\d{4}-\d{2}-\d{2})\s+(\d{2}:\d{2}:\d{2})(?:,(\d{3}))?\s+(\w+)\s+(.*)$")
SYSTEMD_TIME_RE = re.compile(r"(?:[A-Z][a-z]{2}\s+)?(\d{4})-(\d{2})-(\d{2})\s+(\d{2}):(\d{2}):(\d{2})")

# Output bounds: the default report targets <= ~180 lines. `--lines` stays the per-unit journal-tail cap, the recent
# list is capped separately, and the tails share a total budget so `--lines 100` from a menu dispatch cannot explode it.
ALERT_DETAIL_CAP = 8
ALERT_ROW_CAP = 40
MAIL_STATE_CAP = 12
RECENT_CAP_MAX = 25
# When the filtered recent list exceeds its cap, toyquant lines are shown first and only this many newest package/apt
# context lines fill what is left: on a quiet 24 h window the unattended-upgrades helper's own start/stop chatter must
# not bury the one toyquant stop that mattered.
RECENT_CONTEXT_CAP = 10
TAIL_BUDGET = 120
NEEDRESTART_TIMEOUT = 60

ALL_TZ = timezone.utc


# ----------------------------------------------------------------------------------------------------------------------
# Time, units and text helpers
# ----------------------------------------------------------------------------------------------------------------------

def parse_iso_instant(value: str, name: str = "time") -> datetime:
    """`2026-12-15T06:20:00Z` (or an explicit offset) -> aware UTC. A bare local time is refused, so a clock cannot
    silently select a different window."""
    text = (value or "").strip()
    if not text:
        raise ValueError(f"{name} is empty; expected ISO-8601 UTC with Z, e.g. 2026-12-15T06:20:00Z")
    if text.endswith(("Z", "z")):
        text = text[:-1] + "+00:00"
    try:
        parsed = datetime.fromisoformat(text)
    except ValueError:
        raise ValueError(f"{name} is not ISO-8601: {value!r} (expected e.g. 2026-12-15T06:20:00Z)") from None
    if parsed.tzinfo is None:
        raise ValueError(f"{name} has no zone: {value!r} (expected ISO-8601 UTC with Z, e.g. 2026-12-15T06:20:00Z)")
    return parsed.astimezone(ALL_TZ)


def resolve_window(since_arg: str, until_arg: str, now: datetime | None = None) -> tuple[datetime, datetime]:
    """The window: explicit bounds (ISO-8601 UTC with Z), default now - 24 h .. now."""
    now = datetime.now(ALL_TZ) if now is None else now.astimezone(ALL_TZ)
    until = parse_iso_instant(until_arg, "--until") if (until_arg or "").strip() else now
    since = parse_iso_instant(since_arg, "--since") if (since_arg or "").strip() else until - timedelta(hours=24)
    if since > until:
        raise ValueError(f"--since {format_utc(since)} is after --until {format_utc(until)}")
    return since, until


def format_utc(moment: datetime) -> str:
    """A time named in UTC with Z, the archive's own spelling."""
    return moment.astimezone(ALL_TZ).strftime("%Y-%m-%dT%H:%M:%SZ")


def in_window(moment: datetime, since: datetime | None, until: datetime | None) -> bool:
    return (since is None or moment >= since) and (until is None or moment <= until)


def canonical_unit(unit: str) -> str:
    """The unit's canonical systemd name. A start alert records `toyquant-live@up` (the template instance the
    `ExecStartPost=` hook was given) while a failure records `toyquant-live@up.service`; both name one unit, and
    `journalctl -u` / `systemctl show` want the `.service` suffix. A known suffix is left alone."""
    name = (unit or "").strip()
    if not name:
        return name
    if UNIT_SUFFIX.search(name):
        return name
    return name + ".service"


def seat_units(seats: Sequence[str]) -> list[str]:
    """Every seat's relay/live pair, in seat order."""
    units: list[str] = []
    for seat in seats:
        units.extend((f"toyquant-relay@{seat}.service", f"toyquant-live@{seat}.service"))
    return units


def clean_text(value: object) -> str:
    """One line: newlines collapsed so an alert row stays a row; emoji and CJK pass through untouched."""
    return " ".join(str(value if value is not None else "").split())


def shorten(text: str, width: int = 120) -> str:
    text = clean_text(text)
    return text if len(text) <= width else text[: width - 3] + "..."


def first_error_line(stderr: str, width: int = 160) -> str:
    for raw in (stderr or "").splitlines():
        line = raw.strip()
        if line:
            return shorten(line, width)
    return ""


def parse_systemd_timestamp(value: str) -> str:
    """`Tue 2026-12-15 06:25:25 UTC` -> `2026-12-15T06:25:25Z`; empty or `n/a` -> `-`; an unknown shape is kept raw."""
    text = (value or "").strip()
    if not text or text.lower() in ("n/a", "none", "(null)"):
        return "-"
    match = SYSTEMD_TIME_RE.search(text)
    if not match:
        if text.endswith("Z") and "T" in text:
            return text
        return text
    try:
        moment = datetime(int(match.group(1)), int(match.group(2)), int(match.group(3)),
                          int(match.group(4)), int(match.group(5)), int(match.group(6)), tzinfo=ALL_TZ)
    except ValueError:
        return text
    return format_utc(moment)


def read_text_input(path: Path) -> tuple[str | None, str]:
    """Read a log/config file. Returns (text, error): error is `missing`, or the OSError's sentence. Never raises."""
    try:
        return path.read_text(encoding="utf-8", errors="replace"), ""
    except FileNotFoundError:
        return None, "missing"
    except OSError as error:
        return None, str(error)


# ----------------------------------------------------------------------------------------------------------------------
# Alert archive and .last mail state
# ----------------------------------------------------------------------------------------------------------------------

@dataclass
class AlertRecord:
    ts: datetime
    event: str                 # "started" | "failure"
    unit: str                  # canonical unit name
    unit_raw: str              # as archived (`toyquant-live@up` for a start, `toyquant-live@dna.service` for a failure)
    subject: str
    sent: bool
    result: str
    host: str = ""
    body: str = ""
    epoch: int | None = None
    line_no: int = 0
    source: str = ""


@dataclass
class AlertResult:
    records: list[AlertRecord] = field(default_factory=list)
    total_lines: int = 0
    malformed: list[tuple[str, int, str]] = field(default_factory=list)
    missing: bool = False
    primary_missing: bool = False
    error: str = ""
    sources: list[str] = field(default_factory=list)


def parse_alert_record(line: str, source: str = "", line_no: int = 0) -> AlertRecord:
    """One JSONL object of the archive contract (schema 1). Raises ValueError with a short reason when malformed."""
    try:
        payload = json.loads(line)
    except json.JSONDecodeError as error:
        raise ValueError(f"not JSON ({error.msg})") from None
    if not isinstance(payload, dict):
        raise ValueError("not a JSON object")
    schema = payload.get("schema")
    if schema != 1:
        raise ValueError(f"schema {schema!r} != 1")
    event = payload.get("event")
    if event not in ("started", "failure"):
        raise ValueError(f"event {event!r} is not started/failure")
    unit_raw = payload.get("unit")
    if not isinstance(unit_raw, str) or not unit_raw.strip():
        raise ValueError("missing unit")
    ts_value = payload.get("ts")
    epoch_value = payload.get("epoch")
    ts: datetime | None = None
    if isinstance(ts_value, str) and ts_value.strip():
        try:
            ts = parse_iso_instant(ts_value, "ts")
        except ValueError as error:
            raise ValueError(f"bad ts ({error})") from None
    elif isinstance(epoch_value, (int, float)) and not isinstance(epoch_value, bool):
        ts = datetime.fromtimestamp(float(epoch_value), tz=ALL_TZ)
    else:
        raise ValueError("missing ts/epoch")
    subject = payload.get("subject", "")
    result = payload.get("result", "")
    body = payload.get("body", "")
    host = payload.get("host", "")
    sent_value = payload.get("sent")
    if isinstance(sent_value, bool):
        sent = sent_value
    else:
        sent = str(result or "").strip().startswith("mailed")
    return AlertRecord(
        ts=ts, event=event, unit=canonical_unit(unit_raw), unit_raw=unit_raw.strip(),
        subject=str(subject if subject is not None else ""),
        sent=sent, result=str(result if result is not None else ""),
        host=str(host if host is not None else ""), body=str(body if body is not None else ""),
        epoch=epoch_value if isinstance(epoch_value, int) and not isinstance(epoch_value, bool) else None,
        line_no=line_no, source=source,
    )


def parse_alerts(path: Path, since: datetime | None, until: datetime | None) -> AlertResult:
    """Read the archive in the window. The current file is read after its `alerts.jsonl.1` rotation (older first), so a
    window that spans a rotation keeps its rows. Malformed or unsupported lines are counted and skipped -- a corrupt
    line never makes the tool pretend the window was quiet. A missing archive is reported as missing, not empty."""
    result = AlertResult()
    sources = [path, Path(str(path) + ".1")]
    errors: list[str] = []
    found: list[Path] = []
    # Older rotation first, then the live file; stable ts sort below keeps archive order on equal timestamps.
    for source in (sources[1], sources[0]):
        try:
            raw_bytes = source.read_bytes()
        except FileNotFoundError:
            continue
        except OSError as error:
            errors.append(f"{source}: {error}")
            continue
        found.append(source)
        result.sources.append(str(source))
        for line_no, raw in enumerate(raw_bytes.splitlines(), 1):
            if not raw.strip():
                continue
            result.total_lines += 1
            try:
                line = raw.decode("utf-8")
            except UnicodeDecodeError as error:
                result.malformed.append((source.name, line_no, f"invalid UTF-8 ({error.reason})"))
                continue
            try:
                record = parse_alert_record(line, source.name, line_no)
            except ValueError as error:
                result.malformed.append((source.name, line_no, shorten(str(error), 90)))
                continue
            if in_window(record.ts, since, until):
                result.records.append(record)
    result.records.sort(key=lambda record: record.ts)
    result.missing = not found and not errors
    result.primary_missing = not found or sources[0] not in found
    result.error = "; ".join(errors)
    return result


@dataclass
class LastEntry:
    name: str
    unit: str        # canonical unit name
    kind: str        # "start" | "failure" | "report", from the .last filename split the contract defines
    epoch: float
    ts: datetime
    path: Path


@dataclass
class LastState:
    entries: list[LastEntry] = field(default_factory=list)
    dir_missing: bool = False
    error: str = ""
    malformed: list[str] = field(default_factory=list)


def last_state_unit(raw_name: str) -> tuple[str, str]:
    """`.last` filename -> (unit, kind): `<unit>.report` is a routine report mail, `<unit>.service` a failure
    mail, `<unit>` a start mail (the contract's `.last` split; 2027-01-02 adds the report kind)."""
    name = raw_name.strip()
    if name.endswith(".report"):
        return canonical_unit(name[: -len(".report")]), "report"
    if UNIT_SUFFIX.search(name):
        return canonical_unit(name), "failure"
    return canonical_unit(name), "start"


def scan_last_state(notify_dir: Path) -> LastState:
    """The `*.last` epoch files, newest first, with the unit and mail kind each filename implies."""
    state = LastState()
    try:
        if not notify_dir.exists():
            state.dir_missing = True
            return state
        if not notify_dir.is_dir():
            state.error = "not a directory"
            return state
        files = sorted(notify_dir.glob("*.last"))
    except OSError as error:
        state.error = str(error)
        return state
    for path in files:
        try:
            text = path.read_text(encoding="utf-8", errors="replace").strip()
        except OSError as error:
            state.malformed.append(f"{path.name} ({error})")
            continue
        token = text.split()[0] if text.split() else ""
        try:
            epoch = float(token)
        except ValueError:
            state.malformed.append(f"{path.name} (not an epoch: {shorten(text, 40)!r})")
            continue
        try:
            moment = datetime.fromtimestamp(epoch, tz=ALL_TZ)
        except (OverflowError, OSError, ValueError):
            state.malformed.append(f"{path.name} (epoch out of range: {token})")
            continue
        raw_name = path.name[: -len(".last")]
        unit, kind = last_state_unit(raw_name)
        state.entries.append(LastEntry(name=path.name, unit=unit, kind=kind, epoch=epoch, ts=moment, path=path))
    state.entries.sort(key=lambda entry: (-entry.epoch, entry.unit, entry.kind))
    return state


def last_entries_text(last: LastState, cap: int = 5, since: datetime | None = None,
                      until: datetime | None = None) -> str:
    """The `.last` fallback sentence used by the diagnosis when the archive is absent or unread."""
    if last.dir_missing:
        return "no .last directory (no mail state written)"
    if last.error:
        return f"notify directory unreadable ({last.error})"
    if not last.entries:
        return "no .last mail state files"
    shown = last.entries[:cap]
    parts = [f"{entry.unit} ({entry.kind}) {format_utc(entry.ts)}" for entry in shown]
    text = ", ".join(parts)
    if len(last.entries) > len(shown):
        text += f", ... (+{len(last.entries) - len(shown)} older)"
    if since is not None and until is not None:
        in_window_entries = [entry for entry in last.entries if in_window(entry.ts, since, until)]
        if not in_window_entries:
            text += " (none in the window)"
    return text


# ----------------------------------------------------------------------------------------------------------------------
# Package upgrade runs (unattended-upgrades.log) and package-driven restarts (unattended-upgrades-dpkg.log)
# ----------------------------------------------------------------------------------------------------------------------

@dataclass
class UpgradeRun:
    start: datetime
    end: datetime | None = None
    packages: list[str] = field(default_factory=list)
    outcome: str = "incomplete"      # "installed" | "no-packages" | "incomplete"
    error_note: str = ""


@dataclass
class PackageRestart:
    block_start: datetime
    block_end: datetime | None = None
    units: list[str] = field(default_factory=list)          # toyquant-* units restarted, in command order
    other_units: list[str] = field(default_factory=list)    # non-toyquant units in the same command (not shown in the row)
    deferred: list[str] = field(default_factory=list)       # units under `Service restarts being deferred`
    job_failures: list[str] = field(default_factory=list)   # units named by `Job for <unit> failed`
    paired_run: UpgradeRun | None = None


def parse_upgrade_runs(text: str, since: datetime | None = None, until: datetime | None = None) -> list[UpgradeRun]:
    """Parse `unattended-upgrades.log` into runs. A run is opened by `Starting unattended upgrades script`; its packages
    come from `Packages that will be upgraded: ...`; it closes on `All upgrades installed` or `No packages found ...`.
    A `Starting` with no completion line (the brief's note; real runs have this) stays `incomplete` and is named as such
    rather than read as installed."""
    runs: list[UpgradeRun] = []
    current: UpgradeRun | None = None
    last_field = ""
    for raw in text.splitlines():
        line = raw.rstrip("\n")
        match = UPGRADE_LINE_RE.match(line)
        if not match:
            # A long Packages line wrapped onto continuation lines: keep those tokens with the run's package list.
            if current is not None and last_field == "packages" and line.strip():
                current.packages.extend(line.split())
            continue
        try:
            stamp = datetime(int(match.group(1)[0:4]), int(match.group(1)[5:7]), int(match.group(1)[8:10]),
                             int(match.group(2)[0:2]), int(match.group(2)[3:5]), int(match.group(2)[6:8]), tzinfo=ALL_TZ)
        except ValueError:
            continue
        level = match.group(4).upper()
        message = match.group(5).strip()
        last_field = ""
        if message.startswith("Starting unattended upgrades script"):
            current = UpgradeRun(start=stamp)
            runs.append(current)
            continue
        if current is None:
            continue
        if message.startswith("Packages that will be upgraded:"):
            current.packages = [token for token in message.split(":", 1)[1].split() if token]
            last_field = "packages"
        elif message.startswith("All upgrades installed"):
            current.outcome = "installed"
            current.end = stamp
        elif "No packages found that can be upgraded unattended" in message:
            current.outcome = "no-packages"
            current.end = stamp
        elif level in ("ERROR", "CRITICAL"):
            current.error_note = message
    if since is not None or until is not None:
        runs = [run for run in runs if in_window(run.start, since, until)]
    return runs


def parse_package_restarts(text: str, since: datetime | None = None,
                           until: datetime | None = None) -> list[PackageRestart]:
    """Parse the dpkg log's `Log started` .. `Log ended` blocks. A `Restarting services...` command is attributed to
    the block's `Log started` timestamp, and only toyquant-* units are collected for the restart section; non-toyquant
    units in the same command are kept apart in `other_units` so they are never mistaken for trading units."""
    blocks: list[PackageRestart] = []
    current: PackageRestart | None = None
    section = ""
    for raw in text.splitlines():
        line = raw.rstrip("\n")
        start_match = LOG_START_RE.match(line)
        if start_match:
            try:
                stamp = datetime(int(start_match.group(1)[0:4]), int(start_match.group(1)[5:7]),
                                 int(start_match.group(1)[8:10]), int(start_match.group(2)[0:2]),
                                 int(start_match.group(2)[3:5]), int(start_match.group(2)[6:8]), tzinfo=ALL_TZ)
            except ValueError:
                current = None
                section = ""
                continue
            current = PackageRestart(block_start=stamp)
            blocks.append(current)
            section = "block"
            continue
        end_match = LOG_END_RE.match(line)
        if end_match:
            if current is not None:
                try:
                    current.block_end = datetime(
                        int(end_match.group(1)[0:4]), int(end_match.group(1)[5:7]), int(end_match.group(1)[8:10]),
                        int(end_match.group(2)[0:2]), int(end_match.group(2)[3:5]), int(end_match.group(2)[6:8]),
                        tzinfo=ALL_TZ)
                except ValueError:
                    current.block_end = None
            current = None
            section = ""
            continue
        if current is None:
            continue
        stripped = line.strip()
        if stripped.startswith("Restarting services"):
            section = "restarting"
            continue
        if stripped.startswith("Service restarts being deferred"):
            section = "deferred"
            continue
        job_match = JOB_FAIL_RE.search(line)
        if job_match:
            unit = canonical_unit(job_match.group(1))
            if unit not in current.job_failures:
                current.job_failures.append(unit)
        if section == "restarting":
            # A `Job for ... failed` line names a unit the restart command already carried; it is evidence, not a unit
            # list, so it is captured above and never parsed into restarted or deferred units.
            if "Job for " in line:
                continue
            for token in UNIT_TOKEN.findall(line):
                unit = canonical_unit(token)
                if unit.startswith("toyquant-"):
                    if unit not in current.units:
                        current.units.append(unit)
                elif unit not in current.other_units:
                    current.other_units.append(unit)
        elif section == "deferred":
            if "Job for " in line:
                continue
            for token in UNIT_TOKEN.findall(line):
                unit = canonical_unit(token)
                if unit not in current.deferred:
                    current.deferred.append(unit)
    if since is not None or until is not None:
        blocks = [block for block in blocks if in_window(block.block_start, since, until)]
    return blocks


def pair_upgrade_run(restart: PackageRestart, runs: Sequence[UpgradeRun]) -> UpgradeRun | None:
    """The unattended run that produced a dpkg restart block: a run whose own window contains the block's `Log started`
    first; else the run whose start is closest (a run up to 30 min before, or up to 2 min after -- an after-start is
    penalised so a nearby preceding run wins when there is one)."""
    containing = [run for run in runs
                  if run.start <= restart.block_start and run.end is not None and restart.block_start <= run.end]
    if containing:
        return max(containing, key=lambda run: run.start)
    candidates: list[tuple[float, int, UpgradeRun]] = []
    for run in runs:
        delta = (restart.block_start - run.start).total_seconds()
        if 0 <= delta <= 1800:
            candidates.append((delta, 0, run))
        elif -120 <= delta < 0:
            candidates.append((-delta + 300, 1, run))
    if not candidates:
        return None
    candidates.sort(key=lambda item: (item[0], item[1]))
    return candidates[0][2]


def outcome_text(run: UpgradeRun) -> str:
    if run.outcome == "installed":
        return "installed"
    if run.outcome == "no-packages":
        return "no packages"
    if run.error_note:
        return f"no completion line (error: {shorten(run.error_note, 70)})"
    return "no completion line (packages listed)" if run.packages else "no completion line (starting only)"


def packages_text(packages: Sequence[str], empty: str = "(none listed)") -> str:
    return ", ".join(packages) if packages else empty


def upgraded_text(restart: PackageRestart) -> str:
    """The upgraded packages for a restart row, from the paired unattended run (or an honest unknown)."""
    run = restart.paired_run
    if run is None:
        return "(not parsed from unattended log)"
    if run.packages:
        return ", ".join(run.packages)
    if run.outcome == "no-packages":
        return "none (no-packages run)"
    return "(no Packages line parsed)"


# ----------------------------------------------------------------------------------------------------------------------
# needrestart exemption and its `-r l` list
# ----------------------------------------------------------------------------------------------------------------------

@dataclass
class NeedrestartList:
    restarted: list[str] = field(default_factory=list)
    deferred: list[str] = field(default_factory=list)

    @property
    def restarted_toyquant(self) -> list[str]:
        return [unit for unit in self.restarted if unit.startswith("toyquant-")]

    @property
    def deferred_toyquant(self) -> list[str]:
        return [unit for unit in self.deferred if unit.startswith("toyquant-")]


@dataclass
class NeedrestartState:
    state: str = "ok"          # "ok" | "absent" | "skipped" | "error"
    detail: str = ""
    restarted: list[str] = field(default_factory=list)
    deferred: list[str] = field(default_factory=list)
    sections_seen: bool = True
    command: list[str] = field(default_factory=list)

    @property
    def restarted_toyquant(self) -> list[str]:
        return [unit for unit in self.restarted if unit.startswith("toyquant-")]

    @property
    def deferred_toyquant(self) -> list[str]:
        return [unit for unit in self.deferred if unit.startswith("toyquant-")]


@dataclass
class DropInState:
    path: Path
    status: str = "absent"     # "present" | "absent" | "unreadable"
    size: int | None = None
    mtime: datetime | None = None
    key_line: str = ""
    key_ok: bool = False
    error: str = ""


@dataclass
class AptHookState:
    path: Path
    status: str = "absent"     # "present" | "absent" | "unreadable"
    line: str = ""
    hook_ok: bool = False
    error: str = ""


def parse_needrestart_list(text: str) -> NeedrestartList:
    """`needrestart -r l`'s two sections. `Services to be restarted:` is what the override did NOT stop; `Service
    restarts being deferred:` is where an exempt unit must land. Only the units the tool actually lists are returned."""
    parsed = NeedrestartList()
    section = ""
    for raw in text.splitlines():
        line = raw.strip()
        if not line:
            continue
        if re.match(r"^services? to be restarted:?$", line, re.IGNORECASE) or line.lower().startswith("restarting services"):
            section = "restarted"
            continue
        if re.match(r"^service restarts being deferred:?$", line, re.IGNORECASE):
            section = "deferred"
            continue
        if line.endswith(":") and not UNIT_TOKEN.search(line):
            section = ""      # an unknown section (e.g. a kernel list) ends the one before it
            continue
        if not section:
            continue
        tokens = UNIT_TOKEN.findall(line)
        if not tokens:
            continue
        target = parsed.restarted if section == "restarted" else parsed.deferred
        for token in tokens:
            unit = canonical_unit(token)
            if unit not in target:
                target.append(unit)
    return parsed


def needrestart_sections_seen(text: str) -> bool:
    return bool(re.search(r"^(?:Services? to be restarted:|Service restarts being deferred:|Restarting services\.\.\.)",
                          text or "", re.MULTILINE | re.IGNORECASE))


def find_needrestart() -> str | None:
    found = shutil.which("needrestart")
    if found:
        return found
    for candidate in ("/usr/sbin/needrestart", "/usr/bin/needrestart", "/sbin/needrestart"):
        if os.path.isfile(candidate) and os.access(candidate, os.X_OK):
            return candidate
    return None


def inspect_drop_in(path: Path) -> DropInState:
    """The needrestart drop-in: presence, size, mtime (the exemption timing evidence) and its uncommented override key."""
    try:
        stat = path.stat()
    except FileNotFoundError:
        return DropInState(path=path, status="absent")
    except OSError as error:
        return DropInState(path=path, status="unreadable", error=str(error))
    moment: datetime | None
    try:
        moment = datetime.fromtimestamp(stat.st_mtime, tz=ALL_TZ)
    except (OverflowError, OSError, ValueError):
        moment = None
    text, error = read_text_input(path)
    if text is None:
        return DropInState(path=path, status="unreadable", size=stat.st_size, mtime=moment,
                           error=error if error != "missing" else "disappeared while reading")
    key_line = ""
    key_ok = False
    for raw in text.splitlines():
        line = raw.strip()
        if not line or line.startswith("#"):
            continue
        if OVERRIDE_KEY_RE.search(line) or (
                "override_rc" in line and "toyquant" in line and re.search(r"=\s*0\s*;", line)):
            key_line = line
            key_ok = True
            break
    return DropInState(path=path, status="present", size=stat.st_size, mtime=moment, key_line=key_line,
                       key_ok=key_ok)


def inspect_apt_hook(path: Path) -> AptHookState:
    """`/etc/apt/apt.conf.d/99needrestart`: the `apt-pinvoke -m u` hook that runs needrestart after an APT upgrade."""
    text, error = read_text_input(path)
    if text is None:
        if error == "missing":
            return AptHookState(path=path, status="absent")
        return AptHookState(path=path, status="unreadable", error=error)
    line = ""
    hook_ok = False
    for raw in text.splitlines():
        candidate = raw.strip()
        if not candidate or candidate.startswith("#"):
            continue
        if "apt-pinvoke" in candidate:
            line = candidate
            if APT_HOOK_RE.search(candidate):
                hook_ok = True
            break
    return AptHookState(path=path, status="present", line=line, hook_ok=hook_ok)


# ----------------------------------------------------------------------------------------------------------------------
# Host reads: seats, systemctl, journalctl, needrestart
# ----------------------------------------------------------------------------------------------------------------------

def read_seats(path: Path) -> tuple[list[str], str]:
    """`/etc/toyquant/seats`: newline (or whitespace) list, `#` comments and blank lines ignored. Error names the file."""
    try:
        text = path.read_text(encoding="utf-8", errors="replace")
    except FileNotFoundError:
        return [], f"input missing: {path}"
    except OSError as error:
        return [], f"unreadable: {path} ({error})"
    seats: list[str] = []
    for raw in text.splitlines():
        line = raw.split("#", 1)[0].strip()
        if not line:
            continue
        for token in line.split():
            if token not in seats:
                seats.append(token)
    return seats, ""


def run_command(argv: Sequence[str], timeout: float = 30) -> tuple[int, str, str]:
    """One read-only subprocess. Returns (returncode, stdout, stderr); a missing binary or timeout is a value, not a
    traceback. Output is decoded as UTF-8 with replacement so a journal line cannot crash the reader."""
    try:
        proc = subprocess.run(list(argv), capture_output=True, text=True, encoding="utf-8", errors="replace",
                              timeout=timeout)
        return proc.returncode, proc.stdout, proc.stderr
    except FileNotFoundError:
        return 127, "", f"{argv[0]}: not found"
    except subprocess.TimeoutExpired:
        return 124, "", f"{argv[0]}: timed out after {timeout:.0f}s"
    except OSError as error:
        return 126, "", f"{argv[0]}: {error}"


@dataclass
class FailedResult:
    lines: list[str] = field(default_factory=list)
    units: list[str] = field(default_factory=list)
    error: str = ""


def collect_failed_units(runner: Callable[..., tuple[int, str, str]]) -> FailedResult:
    """Failed `toyquant-*` units now. `systemctl list-units --failed ... 'toyquant-*'` is the form the host's journal
    action already runs; a build that refuses the pattern falls back to `systemctl --failed` filtered by prefix."""
    attempts = (
        ["systemctl", "list-units", "--failed", "--plain", "--no-legend", "toyquant-*"],
        ["systemctl", "--failed", "--plain", "--no-legend"],
    )
    errors: list[str] = []
    for argv in attempts:
        code, out, err = runner(argv, timeout=15)
        if code != 0:
            errors.append(first_error_line(err) or f"{' '.join(argv)} exited {code}")
            continue
        lines: list[str] = []
        units: list[str] = []
        for raw in out.splitlines():
            line = raw.strip().lstrip("●").strip()
            if not line:
                continue
            unit = line.split()[0]
            if not unit.startswith("toyquant-"):
                continue
            lines.append(line)
            if unit not in units:
                units.append(unit)
        return FailedResult(lines=lines, units=units)
    return FailedResult(error="; ".join(errors) or "systemctl --failed returned no answer")


@dataclass
class UnitState:
    unit: str
    props: dict[str, str] = field(default_factory=dict)
    error: str = ""


def parse_systemctl_show(text: str) -> list[dict[str, str]]:
    blocks: list[dict[str, str]] = []
    current: dict[str, str] = {}
    for raw in text.splitlines():
        line = raw.strip()
        if not line:
            if current:
                blocks.append(current)
                current = {}
            continue
        if "=" in line:
            key, _, value = line.partition("=")
            current[key.strip()] = value.strip()
    if current:
        blocks.append(current)
    return blocks


def collect_unit_states(units: Sequence[str], runner: Callable[..., tuple[int, str, str]]) -> tuple[list[UnitState], str]:
    """One `systemctl show` call for every expected unit. LoadState separates a unit that is not installed from one that
    is inactive; a failed systemctl leaves an error that the section names instead of a row of zeros."""
    if not units:
        return [], ""
    argv = ["systemctl", "show", "-p", ",".join(SHOW_PROPERTIES), *units]
    code, out, err = runner(argv, timeout=20)
    blocks = parse_systemctl_show(out)
    by_id = {block.get("Id", ""): block for block in blocks if block.get("Id")}
    states: list[UnitState] = []
    for index, unit in enumerate(units):
        props = by_id.get(unit)
        if props is None and len(blocks) == len(units):
            props = blocks[index]
        if props is None:
            states.append(UnitState(unit=unit, error="not returned by systemctl show"))
        else:
            states.append(UnitState(unit=unit, props=props))
    error = ""
    if code != 0 and not blocks:
        error = first_error_line(err) or f"systemctl show exited {code}"
    elif code != 0:
        error = f"systemctl show exited {code}: {first_error_line(err)}"
    elif not blocks:
        error = "systemctl show returned no unit blocks"
    return states, error


def collect_needrestart(binary: str, runner: Callable[..., tuple[int, str, str]]) -> NeedrestartState:
    """Run `needrestart -r l` (list-only: applies override_rc, restarts nothing, never `-b`) and parse its two lists."""
    argv = [binary, "-r", "l"]
    code, out, err = runner(argv, timeout=NEEDRESTART_TIMEOUT)
    combined = out + ("\n" + err if err else "")
    parsed = parse_needrestart_list(combined)
    sections = needrestart_sections_seen(combined)
    if code != 0 and not sections and not parsed.restarted and not parsed.deferred:
        return NeedrestartState(state="error", detail=first_error_line(err) or f"needrestart -r l exited {code}",
                                restarted=parsed.restarted, deferred=parsed.deferred, sections_seen=sections,
                                command=argv)
    detail = "" if code == 0 else f"needrestart -r l exited {code}: {first_error_line(err)}"
    return NeedrestartState(state="ok", detail=detail, restarted=parsed.restarted, deferred=parsed.deferred,
                            sections_seen=sections, command=argv)


@dataclass
class RecentResult:
    lines: list[str] = field(default_factory=list)
    total: int = 0
    stops: list[str] = field(default_factory=list)
    error: str = ""
    note: str = ""


def _recent_explicit_args(units: Sequence[str], since: str, until: str, grep: bool) -> list[str]:
    argv = ["journalctl"]
    for unit in units:
        argv.extend(("-u", unit))
    if grep:
        argv.extend(("-g", JOURNAL_GREP))
    else:
        argv.extend(("-n", "5000"))
    argv.extend(("--since", since, "--until", until, "--no-pager", "-q", "--utc", "-o", "short-iso"))
    return argv


def filter_recent_lines(raw_lines: Sequence[str]) -> list[str]:
    """Keep the stop/start/failed/OnFailure/notify lines (the brief's filter), drop routine oneshot start/deactivate
    chatter from the control plane and sshd/rsyslog noise; the guard's ten-minute tick and the patrol's minute tick must
    not bury the one stop that mattered. A failed control-plane start is not routine and stays."""
    kept: list[str] = []
    for raw in raw_lines:
        line = raw.rstrip()
        if not line.strip():
            continue
        if not RECENT_KEYWORDS.search(line):
            continue
        if RECENT_NOISE.search(line):
            continue
        if any(unit in line for unit in ROUTINE_CONTROL) and CONTROL_ROUTINE.search(line) \
                and not CONTROL_FAILURE.search(line):
            continue
        kept.append(line)
    return kept


def line_time(line: str) -> datetime | None:
    """The `short-iso` journal timestamp at the start of a filtered line, or None when it is absent."""
    match = LINE_TIME_RE.match(line)
    if not match:
        return None
    try:
        return datetime.fromisoformat(match.group(1).replace("Z", "+00:00")).astimezone(ALL_TZ)
    except ValueError:
        return None


def stops_from_lines(lines: Sequence[str]) -> list[str]:
    """The long-running session units with a `Stopping`/`Stopped` line in the filtered window (the clean-stop question).

    A timer (`*.timer`) being re-synced by a deploy is not a session stop, and a windowed seat's live unit is stopped by
    its own `toyquant-window-stop@<seat>.service` at the registered close: both are normal, not an "unexplained clean
    stop". A stop within three minutes of a `toyquant-window-stop@` Starting/Started line is treated as that scheduled
    close; a live/relay stop with no such line stays on the list for the sudo/sshd check."""
    window_stops: list[datetime] = []
    for line in lines:
        if "toyquant-window-stop@" in line and re.search(r"\b(?:Starting|Started)\b", line):
            moment = line_time(line)
            if moment is not None:
                window_stops.append(moment)
    units: list[str] = []
    for line in lines:
        if not re.search(r"\b(?:Stopping|Stopped)\b", line):
            continue
        for token in UNIT_TOKEN.findall(line):
            unit = canonical_unit(token)
            if not SESSION_UNIT.match(unit):
                continue
            moment = line_time(line)
            if moment is not None and any(abs((moment - close).total_seconds()) <= 180 for close in window_stops):
                break
            if unit not in units:
                units.append(unit)
            break
    return units


def collect_recent(explicit_units: Sequence[str], since: datetime, until: datetime,
                   runner: Callable[..., tuple[int, str, str]]) -> RecentResult:
    """Read the window's lifecycle lines server-side (`-g`), with explicit-unit and ungrepped fallbacks for a journalctl
    that refuses the wildcard unit pattern."""
    since_iso, until_iso = format_utc(since), format_utc(until)
    apt_units = ("apt-daily-upgrade.service", "apt-daily.service", "unattended-upgrades.service", "packagekit.service")
    primary = ["journalctl", "-u", "toyquant-*"]
    for unit in apt_units:
        primary.extend(("-u", unit))
    primary.extend(("-g", JOURNAL_GREP, "--since", since_iso, "--until", until_iso,
                    "--no-pager", "-q", "--utc", "-o", "short-iso"))
    code, out, err = runner(primary, timeout=45)
    note = ""
    if code != 0 and not out.strip():
        explicit = list(explicit_units) + list(apt_units)
        args = _recent_explicit_args(explicit, since_iso, until_iso, grep=True)
        code, out, err = runner(args, timeout=45)
        note = "wildcard journal unit filter failed; read explicit units"
        if code != 0 and not out.strip():
            args = _recent_explicit_args(explicit, since_iso, until_iso, grep=False)
            code, out, err = runner(args, timeout=45)
            note = "journalctl -g unavailable; read ungrepped fallback (last 5000 lines)"
            if code != 0 and not out.strip():
                return RecentResult(error=first_error_line(err) or f"journalctl exited {code}")
    elif code != 0:
        note = f"journalctl exited {code}: {first_error_line(err)}"
    raw_lines = [line for line in out.splitlines() if line.strip()]
    filtered = filter_recent_lines(raw_lines)
    return RecentResult(lines=filtered, total=len(filtered), stops=stops_from_lines(filtered), note=note)


@dataclass
class TailResult:
    unit: str
    lines: list[str] = field(default_factory=list)
    error: str = ""


def select_tail_units(records: Sequence[AlertRecord], failed_units: Sequence[str], cap: int = 3) -> list[str]:
    """Up to three unique units: failure-alert units and failed units first, then start-notice units."""
    ordered: list[str] = []

    def add(unit: str) -> None:
        name = canonical_unit(unit)
        if name and name not in ordered:
            ordered.append(name)

    for record in records:
        if record.event == "failure":
            add(record.unit)
    for unit in failed_units:
        add(unit)
    for record in records:
        if record.event != "failure":
            add(record.unit)
    return ordered[:cap]


def tail_budget(lines: int, count: int) -> tuple[int, int]:
    """`--lines` is the per-unit tail cap; a total budget keeps three large tails from running past the report target.
    Returns (per_unit_lines, reduced_from) where reduced_from is the requested --lines when it was reduced, else 0."""
    if count <= 0:
        return lines, 0
    per_unit = max(1, lines)
    if count * per_unit > TAIL_BUDGET:
        per_unit = max(5, TAIL_BUDGET // count)
        if per_unit > lines:
            per_unit = lines
        return per_unit, lines
    return per_unit, 0


def collect_tails(units: Sequence[str], per_unit: int, since: datetime, until: datetime,
                  runner: Callable[..., tuple[int, str, str]]) -> list[TailResult]:
    """One `journalctl -u <unit>` per selected unit, `-n <per_unit>` lines inside the window."""
    since_iso, until_iso = format_utc(since), format_utc(until)
    tails: list[TailResult] = []
    for unit in units:
        argv = ["journalctl", "-u", unit, "--since", since_iso, "--until", until_iso, "-n", str(per_unit),
                "--no-pager", "-q", "--utc", "-o", "short-iso"]
        code, out, err = runner(argv, timeout=25)
        lines = [line.rstrip() for line in out.splitlines() if line.strip()]
        error = ""
        if code != 0 and not lines:
            error = first_error_line(err) or f"journalctl exited {code}"
        tails.append(TailResult(unit=unit, lines=lines, error=error))
    return tails


# ----------------------------------------------------------------------------------------------------------------------
# Triage data and gathering
# ----------------------------------------------------------------------------------------------------------------------

@dataclass
class Inputs:
    alert_log: Path = ALERT_LOG
    notify_dir: Path = NOTIFY_DIR
    seats_file: Path = SEATS_FILE
    upgrade_log: Path = UPGRADE_LOG
    unattended_log: Path = UNATTENDED_LOG
    needrestart_conf: Path = NEEDRESTART_CONF
    apt_hook: Path = APT_HOOK
    no_needrestart: bool = False


@dataclass
class TriageData:
    now: datetime
    since: datetime
    until: datetime
    lines: int
    host: str
    inputs: Inputs
    seats: list[str]
    seats_error: str
    alerts: AlertResult
    last: LastState
    failed: FailedResult
    unit_states: list[UnitState]
    unit_error: str
    restarts: list[PackageRestart]
    upgrade_runs: list[UpgradeRun]
    dpkg_error: str
    upgrade_error: str
    drop_in: DropInState
    apt_hook: AptHookState
    needrestart: NeedrestartState
    recent: RecentResult
    recent_cap: int
    tails: list[TailResult]
    tail_per_unit: int
    tail_reduced_from: int


def gather(inputs: Inputs, since: datetime, until: datetime, lines: int,
           runner: Callable[..., tuple[int, str, str]] = run_command,
           now: datetime | None = None, host: str | None = None,
           needrestart_available: bool | None = None) -> TriageData:
    """Read every input once and return the facts the diagnosis and sections are rendered from. Every expected failure
    (missing file, failed command, absent binary) is carried as a value; no host state is written."""
    now = datetime.now(ALL_TZ) if now is None else now.astimezone(ALL_TZ)
    host = socket.gethostname() if host is None else host

    seats, seats_error = read_seats(inputs.seats_file)
    expected_units = list(CONTROL_UNITS) + seat_units(seats)

    alerts = parse_alerts(inputs.alert_log, since, until)
    last = scan_last_state(inputs.notify_dir)
    failed = collect_failed_units(runner)
    unit_states, unit_error = collect_unit_states(expected_units, runner)

    dpkg_text, dpkg_read_error = read_text_input(inputs.unattended_log)
    all_restarts = parse_package_restarts(dpkg_text) if dpkg_text is not None else []
    restarts = [block for block in all_restarts if in_window(block.block_start, since, until)]

    upgrade_text, upgrade_read_error = read_text_input(inputs.upgrade_log)
    all_runs = parse_upgrade_runs(upgrade_text) if upgrade_text is not None else []
    upgrade_runs = [run for run in all_runs if in_window(run.start, since, until)]
    for restart in restarts:
        restart.paired_run = pair_upgrade_run(restart, all_runs)

    drop_in = inspect_drop_in(inputs.needrestart_conf)
    apt_hook = inspect_apt_hook(inputs.apt_hook)

    if inputs.no_needrestart:
        needrestart = NeedrestartState(state="skipped", detail="--no-needrestart")
    elif needrestart_available is False:
        needrestart = NeedrestartState(state="absent", detail="needrestart binary not found")
    else:
        binary = "needrestart" if needrestart_available else find_needrestart()
        if not binary:
            needrestart = NeedrestartState(state="absent", detail="needrestart binary not found")
        else:
            needrestart = collect_needrestart(binary, runner)

    recent_cap = min(max(lines, 1), RECENT_CAP_MAX)
    recent = collect_recent(expected_units, since, until, runner)

    tail_units = select_tail_units(alerts.records, failed.units)
    per_unit, reduced_from = tail_budget(lines, len(tail_units))
    tails = collect_tails(tail_units, per_unit, since, until, runner)

    return TriageData(
        now=now, since=since, until=until, lines=lines, host=host, inputs=inputs,
        seats=seats, seats_error=seats_error,
        alerts=alerts, last=last, failed=failed,
        unit_states=unit_states, unit_error=unit_error,
        restarts=restarts, upgrade_runs=upgrade_runs,
        dpkg_error=dpkg_read_error, upgrade_error=upgrade_read_error,
        drop_in=drop_in, apt_hook=apt_hook, needrestart=needrestart,
        recent=recent, recent_cap=recent_cap,
        tails=tails, tail_per_unit=per_unit, tail_reduced_from=reduced_from,
    )


# ----------------------------------------------------------------------------------------------------------------------
# Diagnosis: deterministic bullets, answer first
# ----------------------------------------------------------------------------------------------------------------------

def alert_detail(record: AlertRecord) -> str:
    """One alert record, labelled so a start notice is never read as an alarm and an unmailed attempt is never read as
    a mail the operator saw."""
    if record.event == "failure":
        label = "failure alarm (mailed)" if record.sent else "failure event (NOT mailed)"
    else:
        label = "start notice (mailed, not an alarm)" if record.sent else "start event (NOT mailed, not an alarm)"
    text = f"{label}: {record.unit} at {format_utc(record.ts)} UTC (sent={'yes' if record.sent else 'no'})"
    subject = clean_text(record.subject)
    if record.sent and subject:
        text += f" -- {subject}"
    elif not record.sent:
        result = clean_text(record.result) or "no result recorded"
        text += f" -- result: {result}"
        if subject:
            text += f" -- {subject}"
    elif subject:
        text += f" -- {subject}"
    return text


def alert_summary(records: Sequence[AlertRecord], cap: int = 3) -> str:
    """The short form for the ANSWER line: unit at time, capped."""
    if len(records) <= cap:
        return ", ".join(f"{record.unit} at {format_utc(record.ts)}" for record in records)
    head = ", ".join(f"{record.unit} at {format_utc(record.ts)}" for record in records[:2])
    tail = f"{records[-1].unit} at {format_utc(records[-1].ts)}"
    return f"{len(records)} records: {head}, ... (last {tail})"


def coincident_starts(starts: Sequence[AlertRecord], restarts: Sequence[PackageRestart]
                      ) -> tuple[dict[int, list[AlertRecord]], list[AlertRecord]]:
    """Start notices explained by a package-driven restart: inside the block's own window, allowing one minute before
    its `Log started` and five minutes after its `Log ended` (the engine stops/restarts while the block is still open)."""
    by_restart: dict[int, list[AlertRecord]] = {}
    matched: set[int] = set()
    for index, restart in enumerate(restarts):
        end = restart.block_end or (restart.block_start + timedelta(minutes=10))
        for record in starts:
            if restart.block_start - timedelta(seconds=60) <= record.ts <= end + timedelta(seconds=300):
                by_restart.setdefault(index, []).append(record)
                matched.add(id(record))
    uncoincident = [record for record in starts if id(record) not in matched]
    return by_restart, uncoincident


def _restarted_restart_list(restarts: Sequence[PackageRestart]) -> str:
    return "; ".join(
        f"{format_utc(restart.block_start)} of {', '.join(restart.units)} (upgraded: {upgraded_text(restart)})"
        for restart in restarts)


def needrestart_detail(needrestart: NeedrestartState) -> str:
    if needrestart.state == "absent":
        return "needrestart binary not found; -r l not run"
    if needrestart.state == "skipped":
        return "needrestart -r l skipped (--no-needrestart)"
    if needrestart.state == "error":
        return f"needrestart -r l error: {needrestart.detail}"
    return needrestart.detail or "needrestart -r l exited 0 with no sections"


def exemption_for_restart(restart: PackageRestart, drop_in: DropInState,
                          needrestart: NeedrestartState) -> str:
    """Whether the exemption was installed at the restart's timestamp, and whether `-r l` defers the toyquant units now.

    The drop-in's mtime is the timing evidence: a restart before it happened without the exemption, and claiming it
    "held" would be false. `needrestart -r l` applies override_rc and restarts nothing; only a toyquant unit under
    `Services to be restarted` is evidence the exemption is not effective."""
    path = drop_in.path
    if drop_in.status == "absent":
        return (f"needrestart exemption: drop-in ABSENT ({path}) -- install deploy/needrestart/toyquant.conf as {path}; "
                f"this restart had no exemption to block it.")
    if drop_in.status == "unreadable":
        return (f"needrestart exemption: drop-in {path} is unreadable ({drop_in.error}) -- install "
                f"deploy/needrestart/toyquant.conf as {path}.")
    if not drop_in.key_ok:
        return (f"WARNING: needrestart drop-in {path} is present but the override key is missing or commented -- "
                f"install deploy/needrestart/toyquant.conf (expected '{EXPECTED_OVERRIDE}') so this restart cannot recur.")
    restarted = needrestart.restarted_toyquant
    deferred = needrestart.deferred_toyquant
    installed = format_utc(drop_in.mtime) if drop_in.mtime is not None else "an unreadable mtime"
    if drop_in.mtime is not None and restart.block_start < drop_in.mtime:
        head = f"at that time the exemption was not installed (it was installed {installed})"
        if needrestart.state == "ok":
            if restarted:
                return (f"{head}; WARNING: needrestart -r l now lists {', '.join(restarted)} under "
                        f"'Services to be restarted' -- the exemption is not effective now.")
            if deferred:
                return f"{head}; it is active now: units deferred."
            return f"{head}; needrestart -r l now lists no toyquant unit needing a restart (not exercised)."
        return f"{head}; exemption state now unverified ({needrestart_detail(needrestart)})."
    # The restart is at or after the drop-in's mtime (or the mtime is unreadable): the drop-in was present in time.
    when = f" since {format_utc(drop_in.mtime)}" if drop_in.mtime is not None else " (mtime unreadable)"
    if needrestart.state == "ok":
        if restarted:
            return (f"WARNING: needrestart exemption NOT effective: drop-in present{when} but needrestart -r l lists "
                    f"{', '.join(restarted)} under 'Services to be restarted'.")
        if deferred:
            if drop_in.mtime is None:
                return (f"needrestart exemption active now: drop-in present{when} and needrestart -r l puts all listed "
                        f"toyquant units under 'Service restarts being deferred'.")
            return (f"needrestart exemption held: drop-in present{when} and needrestart -r l puts all listed toyquant "
                    f"units under 'Service restarts being deferred' (exemption active).")
        return (f"needrestart exemption: drop-in present{when}; needrestart -r l lists no toyquant unit needing a restart "
                f"now (not exercised).")
    return f"needrestart exemption: drop-in present{when}; effect unverified now ({needrestart_detail(needrestart)})."


def exemption_standing(drop_in: DropInState, needrestart: NeedrestartState) -> str:
    """The exemption warning when no package restart is in the window: absent/missing-key drop-in, or a toyquant unit
    `-r l` would still restart."""
    path = drop_in.path
    if drop_in.status == "absent":
        return f"needrestart exemption: drop-in ABSENT ({path}) -- install deploy/needrestart/toyquant.conf as {path}."
    if drop_in.status == "unreadable":
        return (f"needrestart exemption: drop-in {path} is unreadable ({drop_in.error}) -- install "
                f"deploy/needrestart/toyquant.conf as {path}.")
    if not drop_in.key_ok:
        return (f"WARNING: needrestart drop-in {path} is present but the override key is missing or commented -- "
                f"install deploy/needrestart/toyquant.conf (expected '{EXPECTED_OVERRIDE}').")
    restarted = needrestart.restarted_toyquant
    if needrestart.state == "ok" and restarted:
        return (f"WARNING: needrestart exemption NOT effective: drop-in present but needrestart -r l lists "
                f"{', '.join(restarted)} under 'Services to be restarted'.")
    return ""


def compose_diagnosis(data: TriageData) -> list[str]:
    """The deterministic diagnosis bullets, answer first. No wall-clock read, no host call: the same facts always give
    the same bullets."""
    bullets: list[str] = []
    alerts = data.alerts.records
    failures = [record for record in alerts if record.event == "failure"]
    starts = [record for record in alerts if record.event == "started"]
    mailed_failures = [record for record in failures if record.sent]
    unmailed_failures = [record for record in failures if not record.sent]
    failed_now = list(data.failed.units)
    restarts = data.restarts
    stops = data.recent.stops
    # A clean stop is explained only when its unit is among the units a package restart named; a stop of any other
    # unit (or any stop with no package restart at all) still asks who requested it.
    restart_units = {unit for restart in restarts for unit in restart.units}
    unexplained_stops = [unit for unit in stops if unit not in restart_units]
    archive_missing = data.alerts.missing
    archive_partial_error = bool(data.alerts.error) and bool(data.alerts.sources)
    archive_unread = archive_missing or (bool(data.alerts.error) and not data.alerts.sources)
    malformed_count = len(data.alerts.malformed)
    last_in_window = [entry for entry in data.last.entries if in_window(entry.ts, data.since, data.until)]
    # A routine report mail (`...report.last`, 2027-01-02) is mail state, not an alert: it is shown under
    # `-- mail state (.last)` but is neither an archive gap nor part of the alert cross-check.
    alert_last_in_window = [entry for entry in last_in_window if entry.kind != "report"]
    quiet = (not alerts and not failed_now and not restarts and not archive_unread and not data.alerts.error
             and not data.alerts.primary_missing and malformed_count == 0 and not alert_last_in_window
             and not data.failed.error and not data.dpkg_error)

    # 1. The answer first: alarm vs start notices vs quiet vs unread archive.
    if failures or failed_now:
        alarm = bool(mailed_failures or failed_now)
        head = "ANSWER: ALARM -- " if alarm else "ANSWER: "
        parts: list[str] = []
        if mailed_failures:
            parts.append("failure alarm(s) mailed: " + alert_summary(mailed_failures))
        if unmailed_failures:
            parts.append("failure event(s) recorded but NOT mailed: " + alert_summary(unmailed_failures))
        if not failures:
            parts.append("no failure alert record in the window")
        parts.append("failed now: " + (", ".join(failed_now) if failed_now else "none"))
        bullets.append(head + "; ".join(parts) + ".")
    elif restarts:
        by_restart, uncoincident = coincident_starts(starts, restarts)
        coincident_records = [record for items in by_restart.values() for record in items]
        mailed_coincident = sum(1 for record in coincident_records if record.sent)
        if coincident_records:
            if mailed_coincident == len(coincident_records):
                what = f"{len(coincident_records)} start notice(s)"
            else:
                what = f"{len(coincident_records)} start event(s) ({mailed_coincident} mailed)"
            bullets.append(f"ANSWER: no failure alarm; {what} are explained by a package-driven restart "
                           f"({_restarted_restart_list(restarts)}).")
        else:
            bullets.append(f"ANSWER: no failure alarm; package-driven restart in the window "
                           f"({_restarted_restart_list(restarts)}).")
    elif starts:
        mailed_starts = sum(1 for record in starts if record.sent)
        unmailed_starts = len(starts) - mailed_starts
        if mailed_starts and unmailed_starts:
            what = f"{mailed_starts} start notice(s) mailed and {unmailed_starts} start event(s) recorded but NOT mailed"
        elif unmailed_starts:
            what = f"{unmailed_starts} start event(s) recorded but NOT mailed"
        else:
            what = f"{mailed_starts} start notice(s) mailed"
        if data.dpkg_error:
            tail = "and the dpkg log is unread, so a package-driven restart cannot be ruled out."
        else:
            tail = "and no package-driven restart was found to explain them."
        bullets.append(f"ANSWER: no failure alarm; {what} in the window, {tail}")
    elif quiet:
        if unexplained_stops:
            bullets.append(f"ANSWER: nothing fired in the window, but a clean stop appeared with no package-driven "
                           f"restart ({', '.join(unexplained_stops)}) -- see the raw slice command below.")
        else:
            bullets.append("ANSWER: nothing fired in the window -- no alert records, no failed toyquant unit, no "
                           "package-driven restart.")
    elif archive_missing:
        bullets.append(f"ANSWER: alert archive is ABSENT ({data.inputs.alert_log}) -- alert history is unread, not "
                       f"\"no alerts\"; .last fallback below.")
    elif archive_unread:
        bullets.append(f"ANSWER: alert archive is UNREADABLE ({data.inputs.alert_log}: {data.alerts.error}) -- alert "
                       f"history is unread, not \"no alerts\"; .last fallback below.")
    elif data.alerts.error:
        bullets.append(f"ANSWER: alert archive is partly unreadable ({data.alerts.error}) -- alert history may be "
                       f"incomplete; no failure alarm, failed unit or package restart in the readable part.")
    elif data.alerts.primary_missing:
        bullets.append(f"ANSWER: primary alert archive {data.inputs.alert_log} is absent (read the rotation) -- new "
                       f"alert records may be missing; no failure alarm, failed unit or package restart in the "
                       f"readable part.")
    elif malformed_count:
        bullets.append(f"ANSWER: no failure alarm or failed unit in the window, but the alert archive has "
                       f"{malformed_count} malformed line(s) -- alert history is incomplete.")
    elif alert_last_in_window:
        bullets.append("ANSWER: no alert record in the window, but .last records mail in the window -- possible archive "
                       "gap; see -- mail state (.last).")
    elif data.failed.error or data.dpkg_error:
        gaps = []
        if data.failed.error:
            gaps.append(f"failed-unit state unavailable ({data.failed.error})")
        if data.dpkg_error:
            detail = "missing" if data.dpkg_error == "missing" else data.dpkg_error
            gaps.append(f"package-driven restarts unread ({data.inputs.unattended_log}: {detail})")
        bullets.append("ANSWER: no alert record in the window, but " + "; ".join(gaps)
                       + " -- cannot call the window quiet.")
    else:
        bullets.append("ANSWER: nothing fired in the window (no alert records, failed units or package-driven restarts).")

    # 2. Archive status and the `.last` fallback (never silently "no alerts" when the archive is absent).
    if archive_missing:
        bullets.append(f"alert archive {data.inputs.alert_log}: ABSENT (looked for {data.inputs.alert_log} and "
                       f"{data.inputs.alert_log}.1) -- .last fallback: "
                       f"{last_entries_text(data.last, 5, data.since, data.until)}.")
    elif archive_unread:
        bullets.append(f"alert archive {data.inputs.alert_log}: UNREADABLE ({data.alerts.error}) -- .last fallback: "
                       f"{last_entries_text(data.last, 5, data.since, data.until)}.")
    else:
        description = f"{len(alerts)} alert record(s) in window ({len(failures)} failure, {len(starts)} started)"
        if data.alerts.primary_missing:
            description += f"; primary {data.inputs.alert_log} absent, read {data.inputs.alert_log}.1"
        elif len(data.alerts.sources) > 1:
            description += f"; read {len(data.alerts.sources)} files including the rotation"
        if malformed_count:
            description += f"; {malformed_count} malformed line(s) skipped"
        bullets.append(f"alert archive {data.inputs.alert_log}: {description}.")
        if archive_partial_error:
            bullets.append(f"WARNING: part of the alert archive could not be read ({data.alerts.error}).")

    # 3. Failure alarms vs start notices, each named with its UTC time and whether it was mailed.
    for record in failures[:ALERT_DETAIL_CAP]:
        bullets.append(alert_detail(record))
    if len(failures) > ALERT_DETAIL_CAP:
        bullets.append(f"+{len(failures) - ALERT_DETAIL_CAP} more failure record(s) in -- alerts.")
    for record in starts[:ALERT_DETAIL_CAP]:
        bullets.append(alert_detail(record))
    if len(starts) > ALERT_DETAIL_CAP:
        bullets.append(f"+{len(starts) - ALERT_DETAIL_CAP} more start record(s) in -- alerts.")

    # 4. Records that were NOT mailed: a sender/cooldown/no-SMTP failure is not "no alert".
    unmailed = [record for record in alerts if not record.sent]
    if unmailed:
        shown = unmailed[:ALERT_DETAIL_CAP]
        items = []
        for record in shown:
            result = clean_text(record.result) or "no result recorded"
            items.append(f"{record.unit} {record.event} (result: {result})")
        text = f"{len(unmailed)} alert record(s) were NOT mailed: " + "; ".join(items)
        if len(unmailed) > len(shown):
            text += f"; (+{len(unmailed) - len(shown)} more in -- alerts)"
        bullets.append(text + ".")

    # 5. Package-driven restarts, coincident start notices and whether the exemption was installed at the time.
    if restarts:
        by_restart, uncoincident = coincident_starts(starts, restarts)
        verdicts: list[str] = []
        for index, restart in enumerate(restarts):
            units = ", ".join(restart.units) if restart.units else "(no toyquant unit parsed)"
            bullets.append(f"package-driven restart at {format_utc(restart.block_start)} UTC: {units}; "
                           f"upgraded: {upgraded_text(restart)}.")
            if restart.job_failures:
                bullets.append(f"dpkg log records 'Job for {', '.join(restart.job_failures)} failed' in the same restart "
                               f"block -- the package restart failed that start.")
            coincident = by_restart.get(index, [])
            if coincident:
                times = ", ".join(format_utc(record.ts) for record in coincident)
                names = ", ".join(record.unit for record in coincident)
                label = "start notice(s)" if all(record.sent for record in coincident) else "start event(s)"
                kind = "start notices" if all(record.sent for record in coincident) else "start events"
                bullets.append(f"{label} at {times} ({names}) coincide with this package-driven restart -- the "
                               f"package upgrade explains them ({kind}, not alarms).")
            verdict = exemption_for_restart(restart, data.drop_in, data.needrestart)
            if verdict and verdict not in verdicts:
                verdicts.append(verdict)
        for verdict in verdicts:
            bullets.append(verdict)
        if uncoincident:
            details = ", ".join(f"{record.unit} at {format_utc(record.ts)}" for record in uncoincident[:ALERT_DETAIL_CAP])
            extra = len(uncoincident) - min(len(uncoincident), ALERT_DETAIL_CAP)
            label = "start notice(s)" if all(record.sent for record in uncoincident) else "start event(s)"
            bullets.append(f"{label} not coincident with a package-driven restart: {details}"
                           + (f" (+{extra} more)" if extra else "") + " (routine or other start).")
    else:
        if data.upgrade_runs:
            shown = data.upgrade_runs[:4]
            details = []
            for run in shown:
                if run.packages:
                    details.append(f"{format_utc(run.start)} ({packages_text(run.packages)}, {outcome_text(run)})")
                else:
                    details.append(f"{format_utc(run.start)} ({outcome_text(run)})")
            extra = len(data.upgrade_runs) - len(shown)
            bullets.append(f"package upgrade run(s) in window without a toyquant restart: {'; '.join(details)}"
                           + (f"; (+{extra} more)" if extra else "") + ".")
        standing = exemption_standing(data.drop_in, data.needrestart)
        if standing:
            bullets.append(standing)

    # 6. A clean stop with no package agent: the raw slice names the requester, not the unit journal.
    if unexplained_stops:
        bullets.append(f"clean stop(s) in the window not explained by a package-driven restart "
                       f"({', '.join(unexplained_stops)}): confirm whether it was a scheduled window close, or ask who "
                       f"requested it, with `bash tools/ops/dispatch_deploy.sh run --ops journal --since "
                       f"{format_utc(data.since)} --until {format_utc(data.until)}` (window-stop/sudo/sshd rows).")

    # 7. Failed units now.
    if data.failed.error:
        bullets.append(f"failed units now: unavailable (systemctl --failed: {data.failed.error}).")
    elif failed_now:
        bullets.append("failed units now: " + ", ".join(failed_now) + ".")
    else:
        bullets.append("failed units now: none.")

    # 8. Evidence gaps: journal unread, units not installed, unread logs, archive/.last disagreement.
    if data.recent.error:
        bullets.append(f"journal read unavailable ({data.recent.error}); recent stop/start lines and the clean-stop "
                       f"requester check are unread -- run the raw slice when journald answers.")
    if data.dpkg_error:
        detail = "missing" if data.dpkg_error == "missing" else data.dpkg_error
        bullets.append(f"package-driven restarts unread: {data.inputs.unattended_log} ({detail}) -- see -- "
                       f"package-driven restarts.")
    if data.upgrade_error:
        detail = "missing" if data.upgrade_error == "missing" else data.upgrade_error
        bullets.append(f"package upgrade runs unread: {data.inputs.upgrade_log} ({detail}) -- see -- package upgrade runs.")
    if data.seats_error:
        bullets.append(f"seats list: {data.seats_error} -- per-seat unit state was not enumerated.")
    not_found = [item.unit for item in data.unit_states if item.props.get("LoadState") == "not-found"]
    if not_found:
        bullets.append(f"unit state: {len(not_found)} of {len(data.unit_states)} expected unit(s) not found on this "
                       f"host ({', '.join(not_found)}) -- see -- unit state.")
    if data.unit_error and not data.unit_states:
        bullets.append(f"unit state unavailable: {data.unit_error}.")
    elif data.unit_error:
        bullets.append(f"unit state: systemctl show reported ({data.unit_error}).")
    if archive_partial_error or (not archive_unread and alert_last_in_window):
        unexplained = []
        for entry in alert_last_in_window:
            event = "failure" if entry.kind == "failure" else "started"
            match = [record for record in alerts
                     if record.unit == entry.unit and record.event == event and record.sent
                     and abs((record.ts - entry.ts).total_seconds()) <= 300]
            if not match:
                unexplained.append(entry)
        if unexplained:
            details = ", ".join(f"{entry.unit} ({entry.kind}) at {format_utc(entry.ts)}" for entry in unexplained[:5])
            bullets.append(f"mail state cross-check: .last records {details} with no matching mailed alert record in "
                           f"the archive window -- the archive may start after that mail, or the mail was not archived.")

    # 9. The raw slice, with the same window.
    bullets.append(f"raw slice: `bash tools/ops/dispatch_deploy.sh run --ops journal --since "
                   f"{format_utc(data.since)} --until {format_utc(data.until)}`")
    return bullets


# ----------------------------------------------------------------------------------------------------------------------
# Sections
# ----------------------------------------------------------------------------------------------------------------------

def render_alerts(data: TriageData) -> list[str]:
    lines = ["-- alerts"]
    alerts = data.alerts
    if alerts.missing:
        lines.append(f"  archive: ABSENT ({data.inputs.alert_log}; no alerts.jsonl.1) -- .last fallback is under "
                     f"\"-- mail state (.last)\"")
        return lines
    if alerts.error and not alerts.sources:
        lines.append(f"  archive: UNREADABLE ({data.inputs.alert_log}: {alerts.error})")
        return lines
    failures = [record for record in alerts.records if record.event == "failure"]
    starts = [record for record in alerts.records if record.event == "started"]
    lines.append(f"  archive: {data.inputs.alert_log}")
    if len(alerts.sources) > 1:
        lines.append(f"  sources: {', '.join(alerts.sources)}")
    lines.append(f"  window: {len(alerts.records)} record(s) in window ({len(failures)} failure, {len(starts)} started); "
                 f"{alerts.total_lines} line(s) read; {len(alerts.malformed)} malformed skipped")
    if alerts.error:
        lines.append(f"  warning: {alerts.error}")
    if alerts.malformed:
        samples = ", ".join(f"{source}:{line_no} ({reason})" for source, line_no, reason in alerts.malformed[:5])
        extra = f" (+{len(alerts.malformed) - 5} more)" if len(alerts.malformed) > 5 else ""
        lines.append(f"  malformed lines skipped: {len(alerts.malformed)} -- {samples}{extra}")
    records = alerts.records
    if len(records) > ALERT_ROW_CAP:
        shown = records[-ALERT_ROW_CAP:]
        lines.append(f"  (showing newest {ALERT_ROW_CAP} of {len(records)} rows; narrow --since/--until for the rest)")
    else:
        shown = records
    for record in shown:
        subject = clean_text(record.subject) or "(no subject)"
        lines.append(f"  {format_utc(record.ts)} | {record.event} | {record.unit} | "
                     f"sent {'yes' if record.sent else 'no'} | {subject}")
    if not records:
        lines.append("  (no alert records in the window)")
    return lines


def render_failed(data: TriageData) -> list[str]:
    lines = ["-- failed units (now)"]
    if data.failed.error:
        lines.append(f"  (systemctl --failed failed: {data.failed.error}) -- failed-unit state unavailable")
    elif not data.failed.lines:
        lines.append("  (no failed toyquant-* units now)")
    else:
        lines.extend(f"  {line}" for line in data.failed.lines)
    return lines


def render_package(data: TriageData) -> list[str]:
    lines = ["-- package-driven restarts (unattended-upgrades / needrestart)"]
    lines.append(f"  dpkg log: {data.inputs.unattended_log}")
    if data.dpkg_error == "missing":
        lines.append(f"  input missing: {data.inputs.unattended_log} -- package-driven restarts could not be read")
    elif data.dpkg_error:
        lines.append(f"  unreadable: {data.inputs.unattended_log} ({data.dpkg_error})")
    elif not data.restarts:
        lines.append("  (no toyquant-* unit restarted by needrestart in the window)")
    else:
        for restart in data.restarts:
            parts = [f"{format_utc(restart.block_start)} UTC",
                     f"restarted: {', '.join(restart.units) if restart.units else '(none)'}"]
            if restart.block_end is not None:
                parts.append(f"block ended {format_utc(restart.block_end)}")
            parts.append(f"upgraded: {upgraded_text(restart)}")
            deferred_toyquant = [unit for unit in restart.deferred if unit.startswith("toyquant-")]
            if deferred_toyquant:
                parts.append(f"deferred: {', '.join(deferred_toyquant)}")
            if restart.job_failures:
                parts.append(f"job failed: {', '.join(restart.job_failures)}")
            lines.append("  " + " | ".join(parts))
    lines.append("-- package upgrade runs")
    lines.append(f"  unattended log: {data.inputs.upgrade_log}")
    if data.upgrade_error == "missing":
        lines.append(f"  input missing: {data.inputs.upgrade_log} -- upgrade runs could not be read")
    elif data.upgrade_error:
        lines.append(f"  unreadable: {data.inputs.upgrade_log} ({data.upgrade_error})")
    elif not data.upgrade_runs:
        lines.append("  (no unattended-upgrade run started in the window)")
    else:
        for run in data.upgrade_runs:
            lines.append(f"  {format_utc(run.start)} UTC | packages: {packages_text(run.packages)} | "
                         f"outcome: {outcome_text(run)}")
    return lines


def unit_state_row(state: UnitState) -> str:
    props = state.props
    if not props:
        return f"{state.unit} | unavailable ({state.error or 'not returned by systemctl show'})"
    load = props.get("LoadState", "")
    if load == "not-found":
        return f"{state.unit} | not-found"
    active = props.get("ActiveState", "") or "?"
    substate = props.get("SubState", "") or "?"
    result = props.get("Result", "") or "?"
    restarts = props.get("NRestarts", "") or "?"
    main = props.get("ExecMainStatus", "")
    main = main if main != "" else "?"
    entered = parse_systemd_timestamp(props.get("ActiveEnterTimestamp", ""))
    return f"{state.unit} | {active}/{substate} | {result} | {restarts} | {main} | {entered}"


def render_unit_state(data: TriageData) -> list[str]:
    lines = ["-- unit state"]
    if data.seats_error:
        lines.append(f"  seats: {data.seats_error} -- per-seat units not enumerated")
    elif not data.seats:
        lines.append(f"  seats: {data.inputs.seats_file} lists no seats -- per-seat units not enumerated")
    if data.unit_error:
        lines.append(f"  systemctl show: {data.unit_error}")
    lines.append("  unit | active/sub | result | restarts | main | active-enter UTC")
    if not data.unit_states:
        lines.append("  (no units to show)")
    else:
        lines.extend("  " + unit_state_row(state) for state in data.unit_states)
    return lines


def recent_slice(lines: Sequence[str], cap: int) -> tuple[list[str], int, int]:
    """At most `cap` lines for display: the newest toyquant lines first, then at most RECENT_CONTEXT_CAP newest
    package/apt context lines, merged back into journal order. Returns (shown, omitted_toyquant, omitted_context)."""
    if len(lines) <= cap:
        return list(lines), 0, 0
    toy = [index for index, line in enumerate(lines) if "toyquant-" in line]
    context = [index for index, line in enumerate(lines) if "toyquant-" not in line]
    toy_take = toy[-cap:]
    remaining = cap - len(toy_take)
    context_take = context[-min(len(context), RECENT_CONTEXT_CAP, remaining):] if remaining > 0 else []
    indexes = sorted(toy_take + context_take)
    return [lines[index] for index in indexes], len(toy) - len(toy_take), len(context) - len(context_take)


def render_recent(data: TriageData) -> list[str]:
    lines = ["-- recent unit stop/start/failed lines in window"]
    lines.append("  filter: Stopping|Stopped|Started|Starting|Failed|Triggering OnFailure|notify:; routine oneshot "
                 "starts/deactivations (gate-patrol/guard/report/calendar) and sshd/rsyslog noise excluded")
    if data.recent.note:
        lines.append(f"  note: {data.recent.note}")
    if data.recent.error:
        lines.append(f"  journalctl: {data.recent.error}")
        return lines
    shown, omitted_toyquant, omitted_context = recent_slice(data.recent.lines, data.recent_cap)
    if not shown:
        lines.append("  (no matching stop/start/failed lines in the window)")
        return lines
    omitted = omitted_toyquant + omitted_context
    if omitted:
        lines.append(f"  (showing {len(shown)} of {len(data.recent.lines)} filtered lines; {omitted} earlier omitted; "
                     f"toyquant lines prioritised, package/apt context capped at {RECENT_CONTEXT_CAP})")
    lines.extend(f"  {line}" for line in shown)
    return lines


def render_tails(data: TriageData) -> list[str]:
    lines = ["-- journal tails for alert units"]
    if not data.tails:
        lines.append("  (no alert or failed units in the window -- no journal tails to read)")
        return lines
    units = ", ".join(tail.unit for tail in data.tails)
    if data.tail_reduced_from:
        lines.append(f"  units: {units} (up to 3 unique alert/failed units; last {data.tail_per_unit} line(s) each; "
                     f"--lines {data.tail_reduced_from} reduced to keep the report bounded)")
    else:
        lines.append(f"  units: {units} (up to 3 unique alert/failed units; last {data.tail_per_unit} line(s) each)")
    for tail in data.tails:
        lines.append(f"  -- {tail.unit} (last {data.tail_per_unit} line(s), window "
                     f"{format_utc(data.since)}..{format_utc(data.until)})")
        if tail.error:
            lines.append(f"    (journalctl: {tail.error})")
        elif not tail.lines:
            lines.append("    (no journal lines in the window)")
        else:
            lines.extend(f"    {line}" for line in tail.lines)
    return lines


def render_needrestart(data: TriageData) -> list[str]:
    lines = ["-- needrestart exemption"]
    drop_in = data.drop_in
    if drop_in.status == "absent":
        lines.append(f"  drop-in: {drop_in.path} | ABSENT -- install deploy/needrestart/toyquant.conf as {drop_in.path}")
    elif drop_in.status == "unreadable":
        lines.append(f"  drop-in: {drop_in.path} | UNREADABLE ({drop_in.error})")
    else:
        parts = ["present"]
        if drop_in.size is not None:
            parts.append(f"{drop_in.size} byte(s)")
        if drop_in.mtime is not None:
            parts.append(f"mtime {format_utc(drop_in.mtime)}")
        lines.append(f"  drop-in: {drop_in.path} | " + " | ".join(parts))
        if drop_in.key_ok:
            lines.append(f"    key: {drop_in.key_line}")
        else:
            lines.append(f"    key: MISSING -- expected '{EXPECTED_OVERRIDE}'")
    hook = data.apt_hook
    if hook.status == "absent":
        lines.append(f"  apt hook: {hook.path} | ABSENT -- apt does not invoke needrestart")
    elif hook.status == "unreadable":
        lines.append(f"  apt hook: {hook.path} | UNREADABLE ({hook.error})")
    elif hook.hook_ok:
        lines.append(f"  apt hook: {hook.path} | present | {hook.line}")
    else:
        lines.append(f"  apt hook: {hook.path} | present but no 'apt-pinvoke -m u' line -- needrestart may not run via APT")
    needrestart = data.needrestart
    if needrestart.state == "skipped":
        lines.append("  needrestart -r l: SKIPPED (--no-needrestart)")
    elif needrestart.state == "absent":
        lines.append("  needrestart -r l: NOT RUN (needrestart binary not found)")
    elif needrestart.state == "error":
        lines.append(f"  needrestart -r l: ERROR ({needrestart.detail}) -- -r l restarts nothing; -b is never the test")
    else:
        restarted = needrestart.restarted_toyquant
        deferred = needrestart.deferred_toyquant
        lines.append(f"  needrestart -r l: restarted toyquant units: {', '.join(restarted) if restarted else '(none)'}")
        lines.append(f"  needrestart -r l: deferred toyquant units: {', '.join(deferred) if deferred else '(none)'}")
        other_restarted = len(needrestart.restarted) - len(restarted)
        other_deferred = len(needrestart.deferred) - len(deferred)
        if other_restarted or other_deferred:
            lines.append(f"  needrestart -r l: other units listed: {other_restarted} restarted, {other_deferred} deferred")
        if not needrestart.sections_seen:
            lines.append("  note: needrestart output carried neither 'Services to be restarted' nor "
                         "'Service restarts being deferred'")
        elif needrestart.detail:
            lines.append(f"  note: {needrestart.detail}")
    return lines


def render_mail_state(data: TriageData) -> list[str]:
    lines = ["-- mail state (.last)"]
    lines.append(f"  dir: {data.inputs.notify_dir}")
    last = data.last
    if last.dir_missing:
        lines.append(f"  input missing: {data.inputs.notify_dir} -- no .last mail state written")
        return lines
    if last.error:
        lines.append(f"  unreadable: {data.inputs.notify_dir} ({last.error})")
        return lines
    if not last.entries:
        lines.append("  (no *.last mail state files)")
    else:
        for entry in last.entries[:MAIL_STATE_CAP]:
            marker = " [in window]" if in_window(entry.ts, data.since, data.until) else ""
            lines.append(f"  {entry.unit} | {entry.kind} | {format_utc(entry.ts)}{marker}")
        if len(last.entries) > MAIL_STATE_CAP:
            lines.append(f"  (showing newest {MAIL_STATE_CAP} of {len(last.entries)} .last file(s))")
    if last.malformed:
        lines.append(f"  skipped {len(last.malformed)} unreadable .last file(s): " + ", ".join(last.malformed[:5]))
    return lines


def render(data: TriageData) -> str:
    """The whole report: BEGIN marker, one header line, the nine sections in order, END marker. stdout-only output."""
    lines: list[str] = [BEGIN]
    lines.append(f"alert triage: host={data.host} now={format_utc(data.now)} "
                 f"window={format_utc(data.since)}..{format_utc(data.until)} lines={data.lines}")
    lines.append("-- diagnosis")
    lines.extend(f"  - {bullet}" for bullet in compose_diagnosis(data))
    lines.extend(render_alerts(data))
    lines.extend(render_failed(data))
    lines.extend(render_package(data))
    lines.extend(render_unit_state(data))
    lines.extend(render_recent(data))
    lines.extend(render_tails(data))
    lines.extend(render_needrestart(data))
    lines.extend(render_mail_state(data))
    lines.append(END)
    return "\n".join(lines) + "\n"


# ----------------------------------------------------------------------------------------------------------------------
# Command line and self-test
# ----------------------------------------------------------------------------------------------------------------------

def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--since", default="", help="window start, ISO-8601 UTC with Z (default: now - 24h)")
    parser.add_argument("--until", default="", help="window end, ISO-8601 UTC with Z (default: now)")
    parser.add_argument("--lines", type=int, default=25, help="per-unit journal tail lines (default 25)")
    parser.add_argument("--self-test", action="store_true", help="run temp-fixture tests with a stub runner; no host")
    parser.add_argument("--alert-log", default=str(ALERT_LOG), help="alert archive (default /var/lib/toyquant/notify/alerts.jsonl)")
    parser.add_argument("--notify-dir", default=str(NOTIFY_DIR), help="notify state directory holding *.last")
    parser.add_argument("--seats-file", default=str(SEATS_FILE), help="seat list (default /etc/toyquant/seats)")
    parser.add_argument("--unattended-log", default=str(UNATTENDED_LOG),
                        help="unattended-upgrades-dpkg.log (dpkg blocks and needrestart restarts)")
    parser.add_argument("--upgrade-log", default=str(UPGRADE_LOG),
                        help="unattended-upgrades.log (upgrade runs, packages and outcomes)")
    parser.add_argument("--needrestart-conf", default=str(NEEDRESTART_CONF), help="needrestart drop-in path")
    parser.add_argument("--apt-hook", default=str(APT_HOOK), help="apt 99needrestart hook path")
    parser.add_argument("--no-needrestart", action="store_true", help="do not run needrestart -r l")
    return parser


def main(argv: Sequence[str] | None = None) -> int:
    for stream in (sys.stdout, sys.stderr):
        try:
            stream.reconfigure(encoding="utf-8", errors="replace")
        except (AttributeError, ValueError):
            pass
    parser = build_parser()
    args = parser.parse_args(argv)
    if args.self_test:
        return self_test()
    try:
        since, until = resolve_window(args.since, args.until)
    except ValueError as error:
        print(f"alert_triage: {error}", file=sys.stderr)
        return 2
    if args.lines < 1:
        print("alert_triage: --lines must be at least 1 (it is the per-unit journal tail)", file=sys.stderr)
        return 2
    inputs = Inputs(
        alert_log=Path(args.alert_log), notify_dir=Path(args.notify_dir), seats_file=Path(args.seats_file),
        upgrade_log=Path(args.upgrade_log), unattended_log=Path(args.unattended_log),
        needrestart_conf=Path(args.needrestart_conf), apt_hook=Path(args.apt_hook),
        no_needrestart=args.no_needrestart,
    )
    data = gather(inputs, since, until, args.lines)
    sys.stdout.write(render(data))
    return 0


# ----------------------------------------------------------------------------------------------------------------------
# Self-test: temp fixtures and a stub runner; never touches the host or the network
# ----------------------------------------------------------------------------------------------------------------------

def _dt(year: int, month: int, day: int, hour: int, minute: int, second: int) -> datetime:
    return datetime(year, month, day, hour, minute, second, tzinfo=ALL_TZ)


def _show_text(units: Sequence[str]) -> str:
    blocks = []
    for unit in units:
        blocks.append("\n".join((
            f"Id={unit}", "LoadState=loaded", "ActiveState=active", "SubState=running", "Result=success",
            "NRestarts=0", "ExecMainStatus=0", "ActiveEnterTimestamp=Tue 2026-12-15 06:00:18 UTC",
            "ExecMainStartTimestamp=Tue 2026-12-15 06:00:18 UTC")))
    return "\n\n".join(blocks) + "\n"


def _fixture_data(**overrides) -> TriageData:
    """A TriageData with clean defaults for the diagnosis scenarios; scenarios override only the facts they test."""
    since, until = _dt(2026, 12, 15, 6, 20, 0), _dt(2026, 12, 15, 6, 30, 0)
    units = list(CONTROL_UNITS) + seat_units(("up", "dna", "nes"))
    defaults = dict(
        now=_dt(2026, 12, 15, 6, 35, 0), since=since, until=until, lines=25, host="fixture-host",
        inputs=Inputs(alert_log=Path("/tmp/fixture/alerts.jsonl"), notify_dir=Path("/tmp/fixture/notify"),
                      seats_file=Path("/tmp/fixture/seats"), upgrade_log=Path("/tmp/fixture/upgrade.log"),
                      unattended_log=Path("/tmp/fixture/dpkg.log"),
                      needrestart_conf=Path("/tmp/fixture/toyquant.conf"),
                      apt_hook=Path("/tmp/fixture/99needrestart")),
        seats=["up", "dna", "nes"], seats_error="",
        alerts=AlertResult(),
        last=LastState(),
        failed=FailedResult(),
        unit_states=[UnitState(unit=unit, props={
            "Id": unit, "LoadState": "loaded", "ActiveState": "active", "SubState": "running",
            "Result": "success", "NRestarts": "0", "ExecMainStatus": "0",
            "ActiveEnterTimestamp": "Tue 2026-12-15 06:00:18 UTC",
            "ExecMainStartTimestamp": "Tue 2026-12-15 06:00:18 UTC"}) for unit in units],
        unit_error="",
        restarts=[], upgrade_runs=[], dpkg_error="", upgrade_error="",
        drop_in=DropInState(path=Path("/tmp/fixture/toyquant.conf"), status="present", size=1329,
                            mtime=_dt(2026, 12, 15, 6, 0, 0), key_line=EXPECTED_OVERRIDE, key_ok=True),
        apt_hook=AptHookState(path=Path("/tmp/fixture/99needrestart"), status="present",
                              line='DPkg::Post-Invoke { "/usr/lib/needrestart/apt-pinvoke -m u"; };', hook_ok=True),
        needrestart=NeedrestartState(state="ok", restarted=[], deferred=list(seat_units(("up", "dna", "nes"))),
                                     sections_seen=True),
        recent=RecentResult(), recent_cap=25, tails=[], tail_per_unit=25, tail_reduced_from=0,
    )
    defaults.update(overrides)
    return TriageData(**defaults)


def _sample_start(seat: str, moment: datetime, sent: bool = True) -> AlertRecord:
    return AlertRecord(
        ts=moment, event="started", unit=f"toyquant-live@{seat}.service", unit_raw=f"toyquant-live@{seat}",
        subject=f"[ToyQuant ✅] {seat.upper()} 启动 | 12/35 | 冷却盾: OFF",
        sent=sent, result="mailed ops@example.com via smtp.example.com:587" if sent
        else "suppressed: mailed within the 900s cooldown",
        host="fixture-host")


def _sample_failure(seat: str, moment: datetime, sent: bool = True) -> AlertRecord:
    return AlertRecord(
        ts=moment, event="failure", unit=f"toyquant-live@{seat}.service",
        unit_raw=f"toyquant-live@{seat}.service",
        subject=f"[ToyQuant 🚨] {seat.upper()} 异常退出 | 持仓: 0 | code=1",
        sent=sent, result="mailed ops@example.com via smtp.example.com:587" if sent
        else "the mail could not be sent (timed out)",
        host="fixture-host")


def self_test() -> int:
    import io
    import contextlib

    with tempfile.TemporaryDirectory() as scratch_name:
        scratch = Path(scratch_name)
        since, until = _dt(2026, 12, 15, 6, 20, 0), _dt(2026, 12, 15, 6, 30, 0)

        # ---- 1. Unit canonicalisation, the archive's start-vs-failure unit split and the `.last` split.
        assert canonical_unit("toyquant-live@up") == "toyquant-live@up.service"
        assert canonical_unit("toyquant-live@up.service") == "toyquant-live@up.service"
        assert canonical_unit("toyquant-guard.service") == "toyquant-guard.service"
        assert canonical_unit("toyquant-window-start@up.timer") == "toyquant-window-start@up.timer"
        assert last_state_unit("toyquant-live@up") == ("toyquant-live@up.service", "start")
        assert last_state_unit("toyquant-live@up.service") == ("toyquant-live@up.service", "failure")
        assert last_state_unit("toyquant-report.service.report") == ("toyquant-report.service", "report")
        assert last_state_unit("toyquant-report.report") == ("toyquant-report.service", "report")

        # ---- 2. parse_alerts: valid records, malformed skipped, window filter, events/units, emoji+CJK subject.
        alert_path = scratch / "alerts.jsonl"
        alert_lines = [
            json.dumps({"schema": 1, "ts": "2026-12-15T06:25:37Z", "epoch": 1797315937, "event": "started",
                        "unit": "toyquant-live@up", "subject": "[ToyQuant ✅] UP 启动 | 12/35 | 冷却盾: OFF",
                        "body": "启动摘要", "result": "mailed ops@example.com via smtp.example.com:587",
                        "sent": True, "host": "fixture-host"}, ensure_ascii=False),
            json.dumps({"schema": 1, "ts": "2026-12-15T06:25:39Z", "epoch": 1797315939, "event": "failure",
                        "unit": "toyquant-live@dna.service", "subject": "[ToyQuant 🚨] DNA 异常退出 | 持仓: 0",
                        "body": "异常摘要", "result": "the mail could not be sent (timed out)",
                        "sent": False, "host": "fixture-host"}, ensure_ascii=False),
            "{this is not json",
            json.dumps({"schema": 1, "ts": "2026-12-14T06:25:37Z", "epoch": 1797229537, "event": "started",
                        "unit": "toyquant-live@nes", "subject": "old window start", "body": "",
                        "result": "mailed", "sent": True, "host": "fixture-host"}, ensure_ascii=False),
        ]
        alert_path.write_text("\n".join(alert_lines) + "\n", encoding="utf-8")
        parsed = parse_alerts(alert_path, since, until)
        assert [record.event for record in parsed.records] == ["started", "failure"], parsed.records
        assert [record.unit for record in parsed.records] == ["toyquant-live@up.service", "toyquant-live@dna.service"]
        assert parsed.records[0].unit_raw == "toyquant-live@up"
        assert parsed.records[0].subject == "[ToyQuant ✅] UP 启动 | 12/35 | 冷却盾: OFF"
        assert "🚨" in parsed.records[1].subject and "异常退出" in parsed.records[1].subject
        assert parsed.records[0].sent is True and parsed.records[1].sent is False
        assert parsed.records[1].result == "the mail could not be sent (timed out)"
        assert len(parsed.malformed) == 1 and parsed.malformed[0][1] == 3, parsed.malformed
        assert parsed.total_lines == 4 and not parsed.missing and not parsed.error, (parsed.total_lines, parsed.error)
        assert parse_alerts(scratch / "absent.jsonl", since, until).missing is True

        # ---- 3. parse_package_restarts: both measured block shapes, unit extraction, window filter, job failure.
        dpkg_text = "\n".join((
            "Log started: 2026-12-13  06:24:20",
            "Setting up libstdc++6:amd64 (16-20260322-1ubuntu1.1) ...",
            "Restarting services...",
            " systemctl restart multipathd.service toyquant-live@dna.service toyquant-live@nes.service "
            "toyquant-live@up.service toyquant-relay@nes.service toyquant-relay@up.service",
            "Job for toyquant-live@dna.service failed because the control process exited with error code.",
            "Service restarts being deferred:",
            " /etc/needrestart/restart.d/dbus.service",
            "Log ended: 2026-12-13  06:25:30",
            "",
            "Log started: 2026-12-15  06:24:52",
            "Setting up sudo:amd64 (1.9.15p5-3ubuntu5.24.04.2) ...",
            "Restarting services...",
            " systemctl restart toyquant-live@nes.service toyquant-live@up.service toyquant-relay@nes.service "
            "toyquant-relay@up.service",
            "Service restarts being deferred:",
            " /etc/needrestart/restart.d/dbus.service",
            "Log ended: 2026-12-15  06:25:52",
            "",
            "Log started: 2026-12-14  06:00:00",
            "Restarting services...",
            " systemctl restart toyquant-live@up.service",
            "Log ended: 2026-12-14  06:00:10",
        ))
        blocks = parse_package_restarts(dpkg_text)
        assert len(blocks) == 3, blocks
        b13, b15, b14 = blocks
        assert b13.block_start == _dt(2026, 12, 13, 6, 24, 20) and b13.block_end == _dt(2026, 12, 13, 6, 25, 30)
        assert set(b13.units) == {"toyquant-live@dna.service", "toyquant-live@nes.service",
                                  "toyquant-live@up.service", "toyquant-relay@nes.service",
                                  "toyquant-relay@up.service"}, b13.units
        assert b13.other_units == ["multipathd.service"], b13.other_units
        assert b13.job_failures == ["toyquant-live@dna.service"], b13.job_failures
        assert "dbus.service" in b13.deferred, b13.deferred
        assert b15.block_start == _dt(2026, 12, 15, 6, 24, 52) and b15.block_end == _dt(2026, 12, 15, 6, 25, 52)
        assert set(b15.units) == {"toyquant-live@nes.service", "toyquant-live@up.service",
                                  "toyquant-relay@nes.service", "toyquant-relay@up.service"}, b15.units
        assert not b15.job_failures and b15.other_units == []
        assert b14.units == ["toyquant-live@up.service"]
        in_12_15 = parse_package_restarts(dpkg_text, since, until)
        assert len(in_12_15) == 1 and in_12_15[0].block_start == b15.block_start, in_12_15
        in_12_13 = parse_package_restarts(dpkg_text, _dt(2026, 12, 13, 6, 20, 0), _dt(2026, 12, 13, 6, 30, 0))
        assert len(in_12_13) == 1 and in_12_13[0].block_start == b13.block_start, in_12_13

        # ---- 4. Upgrade-run parsing: Packages lines (sudo; gcc/libstdc++), no-packages, starting-only, window filter.
        upgrade_text = "\n".join((
            "2026-12-13 06:24:20,123 INFO Starting unattended upgrades script",
            "2026-12-13 06:24:20,200 INFO Packages that will be upgraded: libstdc++6 gcc-14-base libgcc-s1",
            "2026-12-13 06:24:58,000 INFO All upgrades installed",
            "2026-12-15 06:24:33,307 INFO Starting unattended upgrades script",
            "2026-12-15 06:24:50,000 INFO Packages that will be upgraded: sudo",
            "2026-12-15 06:26:02,000 INFO All upgrades installed",
            "2026-12-14 16:31:27,466 INFO Starting unattended upgrades script",
            "2026-12-14 16:31:31,118 INFO No packages found that can be upgraded unattended and no pending auto-removals",
            "2026-12-15 07:03:34,196 INFO Starting unattended upgrades script",
        ))
        runs = parse_upgrade_runs(upgrade_text)
        assert len(runs) == 4, runs
        gcc_run, sudo_run, no_pkg_run, starting_only = runs
        assert gcc_run.start == _dt(2026, 12, 13, 6, 24, 20) and gcc_run.outcome == "installed"
        assert {"libstdc++6", "gcc-14-base", "libgcc-s1"} <= set(gcc_run.packages), gcc_run.packages
        assert sudo_run.packages == ["sudo"] and sudo_run.outcome == "installed", sudo_run
        assert sudo_run.end == _dt(2026, 12, 15, 6, 26, 2)
        assert no_pkg_run.outcome == "no-packages" and no_pkg_run.packages == [], no_pkg_run
        assert starting_only.outcome == "incomplete" and starting_only.packages == [], starting_only
        window_runs = parse_upgrade_runs(upgrade_text, since, until)
        assert len(window_runs) == 1 and window_runs[0].start == sudo_run.start, window_runs
        assert pair_upgrade_run(b15, runs) is sudo_run
        assert pair_upgrade_run(b13, runs) is gcc_run

        # ---- 5. needrestart parsing: deferred vs restarted, and the diagnosis each produces.
        deferred_text = "\n".join((
            "Services to be restarted:",
            "",
            "Service restarts being deferred:",
            " systemctl restart toyquant-live@nes.service toyquant-live@up.service toyquant-relay@nes.service "
            "toyquant-relay@up.service toyquant-live@dna.service toyquant-relay@dna.service",
        ))
        parsed_deferred = parse_needrestart_list(deferred_text)
        assert parsed_deferred.restarted == [] and parsed_deferred.restarted_toyquant == [], parsed_deferred
        assert set(parsed_deferred.deferred_toyquant) == {
            "toyquant-live@up.service", "toyquant-relay@up.service", "toyquant-live@dna.service",
            "toyquant-relay@dna.service", "toyquant-live@nes.service", "toyquant-relay@nes.service",
        }, parsed_deferred.deferred_toyquant
        restarted_text = "\n".join((
            "Services to be restarted:",
            " systemctl restart dbus.service toyquant-live@up.service",
            "Service restarts being deferred:",
            " systemctl restart toyquant-live@nes.service",
        ))
        parsed_restarted = parse_needrestart_list(restarted_text)
        assert parsed_restarted.restarted == ["dbus.service", "toyquant-live@up.service"], parsed_restarted.restarted
        assert parsed_restarted.restarted_toyquant == ["toyquant-live@up.service"]
        assert parsed_restarted.deferred_toyquant == ["toyquant-live@nes.service"]
        assert needrestart_sections_seen(restarted_text) and not needrestart_sections_seen("No services need restarting")

        # ---- 6. Diagnosis scenarios (a)-(e) plus the exemption-timing case.
        # (a) two starts at 06:25:37/39 + package restart of up/nes + exemption installed before the restart -> explains.
        restart_15 = PackageRestart(
            block_start=_dt(2026, 12, 15, 6, 24, 52), block_end=_dt(2026, 12, 15, 6, 25, 52),
            units=["toyquant-live@nes.service", "toyquant-live@up.service",
                   "toyquant-relay@nes.service", "toyquant-relay@up.service"],
            paired_run=sudo_run)
        starts_15 = [_sample_start("up", _dt(2026, 12, 15, 6, 25, 37)),
                     _sample_start("nes", _dt(2026, 12, 15, 6, 25, 39))]
        data_a = _fixture_data(alerts=AlertResult(records=starts_15, total_lines=2), restarts=[restart_15],
                               upgrade_runs=[sudo_run])
        bullets_a = compose_diagnosis(data_a)
        text_a = "\n".join(bullets_a)
        assert any("ANSWER:" in b and "no failure alarm" in b and "explained by a package-driven restart" in b
                   and "upgraded: sudo" in b for b in bullets_a), bullets_a
        assert any("coincide with this package-driven restart" in b and "package upgrade explains them" in b
                   for b in bullets_a), bullets_a
        assert any("needrestart exemption held" in b and "exemption active" in b for b in bullets_a), bullets_a
        assert "at that time the exemption was not installed" not in text_a
        assert any("start notice (mailed, not an alarm): toyquant-live@up.service at 2026-12-15T06:25:37Z" in b
                   for b in bullets_a), bullets_a

        # (b) failure alert + failed unit -> names it.
        failure_13 = _sample_failure("dna", _dt(2026, 12, 13, 6, 25, 29))
        data_b = _fixture_data(
            alerts=AlertResult(records=[failure_13], total_lines=1),
            failed=FailedResult(lines=["toyquant-live@dna.service loaded failed failed ToyQuant live session, seat dna"],
                                units=["toyquant-live@dna.service"]))
        bullets_b = compose_diagnosis(data_b)
        assert any("ANSWER: ALARM" in b and "toyquant-live@dna.service" in b for b in bullets_b), bullets_b
        assert any(b.startswith("failure alarm (mailed): toyquant-live@dna.service") for b in bullets_b), bullets_b
        assert any("failed units now: toyquant-live@dna.service" in b for b in bullets_b), bullets_b

        # A failure record that was NOT mailed is not an alarm the operator received; it is named explicitly.
        unmailed_failure = _sample_failure("dna", _dt(2026, 12, 13, 6, 25, 29), sent=False)
        data_unmailed = _fixture_data(alerts=AlertResult(records=[unmailed_failure], total_lines=1))
        bullets_unmailed = compose_diagnosis(data_unmailed)
        text_unmailed = "\n".join(bullets_unmailed)
        assert any("1 alert record(s) were NOT mailed" in b and "toyquant-live@dna.service failure" in b
                   and "the mail could not be sent (timed out)" in b for b in bullets_unmailed), bullets_unmailed
        assert any("failure event (NOT mailed): toyquant-live@dna.service" in b for b in bullets_unmailed)
        assert "failure alarm (mailed)" not in text_unmailed
        assert "ANSWER: ALARM" not in text_unmailed

        # (c) archive absent + .last recent -> says archive absent and shows the fallback; never "nothing fired".
        notify_dir = scratch / "notify"
        notify_dir.mkdir()
        epoch_up = int(_dt(2026, 12, 15, 6, 25, 37).timestamp())
        epoch_nes = int(_dt(2026, 12, 15, 6, 25, 39).timestamp())
        epoch_old = int(_dt(2026, 12, 14, 17, 0, 0).timestamp())
        (notify_dir / "toyquant-live@up.last").write_text(f"{epoch_up}\n", encoding="utf-8")
        (notify_dir / "toyquant-live@nes.last").write_text(f"{epoch_nes}\n", encoding="utf-8")
        (notify_dir / "toyquant-guard.service.last").write_text(f"{epoch_old}\n", encoding="utf-8")
        (notify_dir / "broken.last").write_text("not-an-epoch\n", encoding="utf-8")
        last_state = scan_last_state(notify_dir)
        assert len(last_state.entries) == 3 and len(last_state.malformed) == 1, (last_state.entries, last_state.malformed)
        assert last_state.entries[0].unit == "toyquant-live@nes.service" and last_state.entries[0].kind == "start"
        assert last_state.entries[1].unit == "toyquant-live@up.service"
        assert last_state.entries[2].unit == "toyquant-guard.service" and last_state.entries[2].kind == "failure"
        data_c = _fixture_data(alerts=AlertResult(missing=True), last=last_state)
        bullets_c = compose_diagnosis(data_c)
        text_c = "\n".join(bullets_c)
        assert any("alert archive is ABSENT" in b and "not \"no alerts\"" in b for b in bullets_c), bullets_c
        assert any("ABSENT" in b and "toyquant-live@up.service (start) 2026-12-15T06:25:37Z" in b
                   and "toyquant-live@nes.service (start) 2026-12-15T06:25:39Z" in b for b in bullets_c), bullets_c
        assert "nothing fired" not in text_c

        # (d) no alerts, no failed units, no package restart, archive readable and empty -> quiet.
        empty_archive = scratch / "empty-alerts.jsonl"
        empty_archive.write_text("", encoding="utf-8")
        parse_empty = parse_alerts(empty_archive, since, until)
        assert parse_empty.records == [] and not parse_empty.missing and not parse_empty.error
        data_d = _fixture_data(alerts=parse_empty, needrestart=NeedrestartState(state="ok", restarted=[], deferred=[],
                                                                                sections_seen=True))
        bullets_d = compose_diagnosis(data_d)
        text_d = "\n".join(bullets_d)
        assert any("nothing fired in the window" in b for b in bullets_d), bullets_d
        assert "ALARM" not in text_d and "NOT mailed" not in text_d
        assert "exemption" not in text_d

        # A readable archive with .last mail in the window is a gap, not a quiet window (section 9's cross-check).
        data_gap = _fixture_data(alerts=parse_empty, last=last_state)
        bullets_gap = compose_diagnosis(data_gap)
        assert any("possible archive gap" in b for b in bullets_gap), bullets_gap
        assert any("mail state cross-check" in b and "toyquant-live@up.service (start)" in b
                   and "no matching mailed alert record" in b for b in bullets_gap), bullets_gap
        assert not any("nothing fired" in b for b in bullets_gap)
        # A routine report mail in `.last` is mail state, not an alert: shown in the mail-state section, never an
        # archive gap or an unmatched alert record (2027-01-02: the report's own mail moves `.last`).
        report_dir = scratch / "notify-report"
        report_dir.mkdir()
        (report_dir / "toyquant-report.service.report.last").write_text(f"{epoch_nes}\n", encoding="utf-8")
        report_state = scan_last_state(report_dir)
        assert len(report_state.entries) == 1 and report_state.entries[0].kind == "report", report_state.entries
        assert report_state.entries[0].unit == "toyquant-report.service", report_state.entries
        data_report_only = _fixture_data(alerts=parse_empty, last=report_state)
        bullets_report_only = compose_diagnosis(data_report_only)
        assert any("nothing fired in the window" in b for b in bullets_report_only), bullets_report_only
        assert not any("possible archive gap" in b for b in bullets_report_only), bullets_report_only
        assert not any("mail state cross-check" in b for b in bullets_report_only), bullets_report_only
        rendered_report = "\n".join(render_mail_state(data_report_only))
        assert "toyquant-report.service | report | 2026-12-15T06:25:39Z" in rendered_report, rendered_report
        # A partly unreadable archive is not "nothing fired" either.
        data_partial = _fixture_data(alerts=AlertResult(sources=["alerts.jsonl.1"],
                                                        error="alerts.jsonl: Permission denied"))
        bullets_partial = compose_diagnosis(data_partial)
        assert any("partly unreadable" in b and "may be incomplete" in b for b in bullets_partial), bullets_partial
        assert not any("nothing fired" in b for b in bullets_partial)
        # A missing primary with only the rotation readable is also not a quiet window.
        data_rotation = _fixture_data(alerts=AlertResult(sources=["alerts.jsonl.1"], primary_missing=True))
        bullets_rotation = compose_diagnosis(data_rotation)
        assert any("primary alert archive" in b and "is absent" in b for b in bullets_rotation), bullets_rotation
        assert not any("nothing fired" in b for b in bullets_rotation)
        # An unread dpkg log prevents the quiet claim; a missing seats file is named in the evidence gaps.
        data_dpkg_missing = _fixture_data(alerts=parse_empty, dpkg_error="missing")
        bullets_dpkg = compose_diagnosis(data_dpkg_missing)
        assert any("package-driven restarts unread" in b and "cannot call the window quiet" in b
                   for b in bullets_dpkg), bullets_dpkg
        assert not any("nothing fired in the window" in b for b in bullets_dpkg)
        data_seats_missing = _fixture_data(alerts=parse_empty, seats_error="input missing: /fixture/seats")
        assert any("seats list: input missing: /fixture/seats" in b for b in compose_diagnosis(data_seats_missing))
        # A cooldown-suppressed start is a recorded start event, not a notice the operator saw.
        suppressed_start = _sample_start("up", _dt(2026, 12, 15, 6, 25, 37), sent=False)
        data_suppressed = _fixture_data(alerts=AlertResult(records=[suppressed_start], total_lines=1))
        bullets_suppressed = compose_diagnosis(data_suppressed)
        text_suppressed = "\n".join(bullets_suppressed)
        assert any("start event(s) recorded but NOT mailed" in b for b in bullets_suppressed), bullets_suppressed
        assert any("start event (NOT mailed, not an alarm): toyquant-live@up.service" in b
                   for b in bullets_suppressed), bullets_suppressed
        assert any("1 alert record(s) were NOT mailed" in b and "suppressed: mailed within the 900s cooldown" in b
                   for b in bullets_suppressed), bullets_suppressed
        assert "start notice (mailed" not in text_suppressed

        # A clean stop with no package agent: the headline says so and the pointer names the raw slice for sudo/sshd.
        stop_line = "2026-12-15T06:25:25+00:00 fixture-host systemd[1]: Stopped toyquant-live@up.service..."
        assert stops_from_lines([stop_line]) == ["toyquant-live@up.service"], stops_from_lines([stop_line])
        assert stops_from_lines(["2026-12-15T06:24:26+00:00 h systemd[1]: Deactivated "
                                 "toyquant-gate-patrol.service."]) == []
        # A timer re-sync is not a session stop, and a windowed seat's live stop near its window-stop service is its
        # registered close, not an "unexplained clean stop".
        assert stops_from_lines([
            "2026-12-14T18:00:00+00:00 h systemd[1]: Stopping toyquant-window-stop@dna.timer - window close...",
            "2026-12-14T18:00:00+00:00 h systemd[1]: Stopping toyquant-live@dna.service - live seat dna...",
            "2026-12-14T18:00:00+00:00 h systemd[1]: Starting toyquant-window-stop@dna.service - window close...",
        ]) == [], stops_from_lines([
            "2026-12-14T18:00:00+00:00 h systemd[1]: Stopping toyquant-live@dna.service - live seat dna...",
            "2026-12-14T18:00:00+00:00 h systemd[1]: Starting toyquant-window-stop@dna.service - window close...",
        ])
        assert stops_from_lines([
            "2026-12-14T18:00:00+00:00 h systemd[1]: Stopping toyquant-live@dna.service - live seat dna...",
        ]) == ["toyquant-live@dna.service"], "a live stop with no window-stop line stays unexplained"
        # Routine oneshot chatter (guard's 10-minute tick, report/calendar) is noise; a failed tick stays.
        routine_control = [
            "2026-12-15T06:30:00+00:00 h systemd[1]: Starting toyquant-guard.service - guard",
            "2026-12-15T06:30:05+00:00 h systemd[1]: Started toyquant-guard.service - guard",
            "2026-12-15T06:30:05+00:00 h systemd[1]: toyquant-guard.service: Deactivated successfully.",
            "2026-12-15T06:30:05+00:00 h systemd[1]: toyquant-guard.service: Failed with result 'exit-code'.",
            "2026-12-15T06:10:00+00:00 h systemd[1]: Starting toyquant-report.service - report",
        ]
        kept_control = filter_recent_lines(routine_control)
        assert len(kept_control) == 1 and "Failed with result" in kept_control[0], kept_control
        data_stop = _fixture_data(recent=RecentResult(lines=[stop_line], total=1,
                                                      stops=["toyquant-live@up.service"]))
        bullets_stop = compose_diagnosis(data_stop)
        text_stop = "\n".join(bullets_stop)
        assert any("clean stop appeared" in b for b in bullets_stop), bullets_stop
        assert any("`bash tools/ops/dispatch_deploy.sh run --ops journal --since 2026-12-15T06:20:00Z "
                   "--until 2026-12-15T06:30:00Z`" in b and "sudo/sshd rows" in b for b in bullets_stop), bullets_stop
        assert "nothing fired in the window" in text_stop
        data_stop_pkg = _fixture_data(alerts=AlertResult(records=starts_15, total_lines=2), restarts=[restart_15],
                                      upgrade_runs=[sudo_run],
                                      recent=RecentResult(lines=[stop_line], total=1,
                                                          stops=["toyquant-live@up.service"]))
        assert not any("clean stop" in b for b in compose_diagnosis(data_stop_pkg))
        # A stop of a unit the package restart did NOT name is still unexplained and still points at the raw slice.
        data_stop_other = _fixture_data(restarts=[restart_15], upgrade_runs=[sudo_run],
                                        recent=RecentResult(lines=[stop_line], total=1,
                                                            stops=["toyquant-live@dna.service"]))
        bullets_stop_other = compose_diagnosis(data_stop_other)
        assert any("not explained by a package-driven restart (toyquant-live@dna.service)" in b
                   and "sudo/sshd rows" in b for b in bullets_stop_other), bullets_stop_other

        # (e) exemption present but `needrestart -r l` lists a toyquant unit under "Services to be restarted" -> warning.
        data_e = _fixture_data(
            alerts=AlertResult(records=starts_15, total_lines=2), restarts=[restart_15], upgrade_runs=[sudo_run],
            needrestart=NeedrestartState(state="ok", restarted=["dbus.service", "toyquant-live@up.service"],
                                         deferred=[], sections_seen=True))
        bullets_e = compose_diagnosis(data_e)
        assert any("WARNING: needrestart exemption NOT effective" in b and "Services to be restarted" in b
                   and "toyquant-live@up.service" in b for b in bullets_e), bullets_e
        assert not any("exemption held" in b for b in bullets_e), bullets_e
        # drop-in absent -> install it.
        data_absent = _fixture_data(
            restarts=[restart_15], upgrade_runs=[sudo_run],
            drop_in=DropInState(path=Path("/etc/needrestart/conf.d/toyquant.conf"), status="absent"))
        bullets_absent = compose_diagnosis(data_absent)
        assert any("drop-in ABSENT" in b and "install deploy/needrestart/toyquant.conf" in b
                   for b in bullets_absent), bullets_absent

        # Exemption timing: drop-in mtime 08:36Z, restart at 06:25Z -> not installed at the time, active now; never held.
        data_historical = _fixture_data(
            alerts=AlertResult(records=starts_15, total_lines=2), restarts=[restart_15], upgrade_runs=[sudo_run],
            drop_in=DropInState(path=Path("/etc/needrestart/conf.d/toyquant.conf"), status="present", size=1329,
                                mtime=_dt(2026, 12, 15, 8, 36, 0), key_line=EXPECTED_OVERRIDE, key_ok=True))
        bullets_historical = compose_diagnosis(data_historical)
        text_historical = "\n".join(bullets_historical)
        assert any("at that time the exemption was not installed (it was installed 2026-12-15T08:36:00Z); "
                   "it is active now: units deferred." in b for b in bullets_historical), bullets_historical
        assert "exemption held" not in text_historical and "was in place" not in text_historical
        assert any("start notice(s) at 2026-12-15T06:25:37Z, 2026-12-15T06:25:39Z" in b for b in bullets_historical)
        # A historical restart that `-r l` would still restart now is the warning, not "active now".
        data_historical_bad = _fixture_data(
            restarts=[restart_15], upgrade_runs=[sudo_run],
            drop_in=DropInState(path=Path("/etc/needrestart/conf.d/toyquant.conf"), status="present", size=1329,
                                mtime=_dt(2026, 12, 15, 8, 36, 0), key_line=EXPECTED_OVERRIDE, key_ok=True),
            needrestart=NeedrestartState(state="ok", restarted=["toyquant-live@up.service"], deferred=[],
                                         sections_seen=True))
        bullets_historical_bad = compose_diagnosis(data_historical_bad)
        assert any("at that time the exemption was not installed" in b and "WARNING" in b
                   and "not effective now" in b for b in bullets_historical_bad), bullets_historical_bad
        assert not any("it is active now" in b for b in bullets_historical_bad)

        # ---- 7. Recent-line slicing keeps a toyquant stop ahead of package/apt chatter when the list is capped.
        chatter = [f"2026-12-15T06:{index:02d}:00+00:00 h systemd[1]: Started unattended-upgrades.service - helper"
                   for index in range(0, 40)]
        stop_mid = "2026-12-15T06:25:25+00:00 h systemd[1]: Stopping toyquant-live@up.service - live seat up..."
        shown_mixed, omitted_toy, omitted_ctx = recent_slice(chatter[:20] + [stop_mid] + chatter[20:], 25)
        assert stop_mid in shown_mixed and len(shown_mixed) <= 25 and omitted_toy == 0, (len(shown_mixed), omitted_toy)
        assert omitted_ctx == 41 - len(shown_mixed) and len(shown_mixed) == 11, (omitted_ctx, len(shown_mixed))
        many_toy = [f"2026-12-15T06:25:{index:02d}+00:00 h systemd[1]: Started toyquant-live@up.service - {index}"
                    for index in range(30)]
        shown_toy, omitted_toy, omitted_ctx = recent_slice(many_toy, 25)
        assert len(shown_toy) == 25 and omitted_toy == 5 and omitted_ctx == 0 and shown_toy[-1] == many_toy[-1]

        # ---- 8. Full fixture path: gather() + render() with a stub runner, markers, section order and line bound.
        fixture = scratch / "fixture"
        fixture.mkdir()
        seats_file = fixture / "seats"
        seats_file.write_text("# seats\nup\ndna\nnes\n", encoding="utf-8")
        fixture_alerts = fixture / "alerts.jsonl"
        fixture_alert_lines = [
            json.dumps({"schema": 1, "ts": "2026-12-15T06:25:37Z", "epoch": epoch_up, "event": "started",
                        "unit": "toyquant-live@up",
                        "subject": "[ToyQuant ✅] UP 启动 | 12/35 | 冷却盾: OFF", "body": "启动摘要",
                        "result": "mailed ops@example.com via smtp.example.com:587", "sent": True,
                        "host": "fixture-host"}, ensure_ascii=False),
            json.dumps({"schema": 1, "ts": "2026-12-15T06:25:39Z", "epoch": epoch_nes, "event": "started",
                        "unit": "toyquant-live@nes",
                        "subject": "[ToyQuant ✅] NES 启动 | 10/20 | 冷却盾: OFF", "body": "启动摘要",
                        "result": "mailed ops@example.com via smtp.example.com:587", "sent": True,
                        "host": "fixture-host"}, ensure_ascii=False),
            "{malformed archive line",
            json.dumps({"schema": 1, "ts": "2026-12-14T06:00:00Z", "epoch": 1797228000, "event": "started",
                        "unit": "toyquant-live@dna", "subject": "old window start", "body": "",
                        "result": "mailed", "sent": True, "host": "fixture-host"}, ensure_ascii=False),
        ]
        fixture_alerts.write_text("\n".join(fixture_alert_lines) + "\n", encoding="utf-8")
        fixture_notify = fixture / "notify"
        fixture_notify.mkdir()
        (fixture_notify / "toyquant-live@up.last").write_text(f"{epoch_up}\n", encoding="utf-8")
        (fixture_notify / "toyquant-live@nes.last").write_text(f"{epoch_nes}\n", encoding="utf-8")
        (fixture_notify / "toyquant-guard.service.last").write_text(f"{epoch_old}\n", encoding="utf-8")
        fixture_dpkg = fixture / "unattended-upgrades-dpkg.log"
        fixture_dpkg.write_text(dpkg_text + "\n", encoding="utf-8")
        fixture_upgrade = fixture / "unattended-upgrades.log"
        fixture_upgrade.write_text(upgrade_text + "\n", encoding="utf-8")
        fixture_dropin = fixture / "conf.d-toyquant.conf"
        fixture_dropin.write_text("# exemption\n" + EXPECTED_OVERRIDE + "\n", encoding="utf-8")
        os.utime(fixture_dropin, (_dt(2026, 12, 15, 6, 0, 0).timestamp(), _dt(2026, 12, 15, 6, 0, 0).timestamp()))
        fixture_hook = fixture / "99needrestart"
        fixture_hook.write_text('DPkg::Post-Invoke { "/usr/lib/needrestart/apt-pinvoke -m u"; };\n', encoding="utf-8")

        expected_units = list(CONTROL_UNITS) + seat_units(("up", "dna", "nes"))
        calls: list[list[str]] = []
        recent_text = "\n".join((
            "2026-12-15T06:24:25+00:00 fixture-host systemd[1]: Starting apt-daily-upgrade.service - Daily apt upgrade",
            "2026-12-15T06:24:25+00:00 fixture-host systemd[1]: Starting toyquant-gate-patrol.service - patrol",
            "2026-12-15T06:24:25+00:00 fixture-host systemd[1]: Started toyquant-gate-patrol.service - patrol",
            "2026-12-15T06:24:26+00:00 fixture-host systemd[1]: Deactivated toyquant-gate-patrol.service.",
            "2026-12-15T06:25:18+00:00 fixture-host sshd[123]: Accepted publickey for ops from 10.0.0.1 port 22",
            "2026-12-15T06:25:25+00:00 fixture-host systemd[1]: Stopping toyquant-live@up.service - live seat up...",
            "2026-12-15T06:25:25+00:00 fixture-host systemd[1]: Stopped toyquant-live@up.service - live seat up.",
            "2026-12-15T06:25:25+00:00 fixture-host systemd[1]: Stopping toyquant-live@nes.service - live seat nes...",
            "2026-12-15T06:25:30+00:00 fixture-host systemd[1]: Started toyquant-live@up.service - live seat up.",
            "2026-12-15T06:25:37+00:00 fixture-host systemd[1]: Started toyquant-live@nes.service - live seat nes.",
            "2026-12-15T06:25:37+00:00 fixture-host toyquant-notify@toyquant-live@up.service.service[4242]: "
            "notify: mailed ops@example.com via smtp.example.com:587",
            "2026-12-15T06:25:37+00:00 fixture-host systemd[1]: Triggering OnFailure=toyquant-notify@"
            "toyquant-live@up.service.service.",
        )) + "\n"
        tail_canned = {
            unit: [f"2026-12-15T06:25:{index:02d}+00:00 fixture-host {unit}[10{index}]: tail line {index} of {unit}"
                   for index in range(1, 41)]
            for unit in ("toyquant-live@up.service", "toyquant-live@nes.service")
        }
        needrestart_text = "\n".join((
            "Services to be restarted:",
            "",
            "Service restarts being deferred:",
            " systemctl restart toyquant-live@nes.service toyquant-live@up.service toyquant-relay@nes.service "
            "toyquant-relay@up.service",
        )) + "\n"

        def fake_runner(argv, timeout=30):
            calls.append(list(argv))
            name = os.path.basename(argv[0])
            if name == "systemctl":
                if "--failed" in argv or "list-units" in argv:
                    return 0, "", ""
                if "show" in argv:
                    return 0, _show_text(expected_units), ""
                return 127, "", "unexpected systemctl call"
            if name == "journalctl":
                if "-g" in argv:
                    return 0, recent_text, ""
                unit = ""
                count = 0
                for index, token in enumerate(argv):
                    if token == "-u" and index + 1 < len(argv):
                        unit = argv[index + 1]
                    if token == "-n" and index + 1 < len(argv):
                        count = int(argv[index + 1])
                canned = tail_canned.get(unit, [])
                selected = canned[-count:] if count else canned
                return 0, ("\n".join(selected) + "\n" if selected else ""), ""
            if name == "needrestart":
                return 0, needrestart_text, ""
            return 127, "", f"unexpected command {argv[0]}"

        inputs = Inputs(alert_log=fixture_alerts, notify_dir=fixture_notify, seats_file=seats_file,
                        upgrade_log=fixture_upgrade, unattended_log=fixture_dpkg,
                        needrestart_conf=fixture_dropin, apt_hook=fixture_hook)
        data = gather(inputs, since, until, 25, runner=fake_runner, now=_dt(2026, 12, 15, 6, 35, 0),
                      host="fixture-host", needrestart_available=True)
        report = render(data)
        report_lines = report.splitlines()
        assert report_lines[0] == BEGIN, report_lines[0]
        assert report_lines[-1] == END, report_lines[-1]
        assert len(report_lines) <= 180, len(report_lines)
        section_order = [
            "-- diagnosis", "-- alerts", "-- failed units (now)",
            "-- package-driven restarts (unattended-upgrades / needrestart)", "-- package upgrade runs",
            "-- unit state", "-- recent unit stop/start/failed lines in window", "-- journal tails for alert units",
            "-- needrestart exemption", "-- mail state (.last)",
        ]
        positions = [report_lines.index(header) for header in section_order]
        assert positions == sorted(positions), positions
        assert "=== ALERT TRIAGE BEGIN ===" in report and "=== ALERT TRIAGE END ===" in report
        assert "ANSWER: no failure alarm" in report and "package upgrade explains them" in report
        assert "needrestart exemption held" in report and "2026-12-15T06:00:00Z" in report, report
        assert "[ToyQuant ✅] UP 启动 | 12/35 | 冷却盾: OFF" in report
        assert "1 malformed skipped" in report and "malformed lines skipped: 1" in report
        assert "old window start" not in report
        assert "notify: mailed ops@example.com" in report
        assert "Accepted publickey" not in report
        assert "Starting toyquant-gate-patrol" not in report
        assert data.recent.error == "" and data.recent.note == ""
        assert data.restarts[0].paired_run is not None and data.restarts[0].paired_run.packages == ["sudo"]
        assert "upgraded: sudo" in report
        assert "2026-12-15T06:24:52Z UTC" in report
        assert "restarted: toyquant-live@nes.service, toyquant-live@up.service, toyquant-relay@nes.service, " \
               "toyquant-relay@up.service" in report
        assert "needrestart -r l: restarted toyquant units: (none)" in report
        assert "needrestart -r l: deferred toyquant units: toyquant-live@nes.service, toyquant-live@up.service, " \
               "toyquant-relay@nes.service, toyquant-relay@up.service" in report
        assert "mtime 2026-12-15T06:00:00Z" in report
        assert f"  apt hook: {fixture_hook} | present | DPkg::Post-Invoke" in report, report
        assert "apt-pinvoke -m u" in report
        assert "toyquant-live@up.service | start | 2026-12-15T06:25:37Z [in window]" in report
        assert "toyquant-guard.service | failure | 2026-12-14T17:00:00Z" in report
        for unit in expected_units:
            assert f"  {unit} | active/running | success | 0 | 0 | 2026-12-15T06:00:18Z" in report, unit
        assert "toyquant-live@up.service (last 25 line(s)" in report and "toyquant-live@nes.service (last 25 line(s)" in report
        assert "tail line 40 of toyquant-live@up.service" in report
        assert "tail line 16 of toyquant-live@up.service" in report       # last 25 of 40: lines 16..40
        assert "tail line 15 of toyquant-live@up.service" not in report   # earlier lines are dropped
        needrestart_calls = [call for call in calls if os.path.basename(call[0]) == "needrestart"]
        assert len(needrestart_calls) == 1 and needrestart_calls[0][1:] == ["-r", "l"], needrestart_calls
        assert not any("-b" in call for call in calls), calls
        assert any("list-units" in call and "--failed" in call for call in calls if os.path.basename(call[0]) == "systemctl")
        assert any("show" in call for call in calls if os.path.basename(call[0]) == "systemctl")

        # ---- 9. Bounded line count with a larger `--lines` arrival and a cap on the recent list.
        data_big_lines = gather(inputs, since, until, 100, runner=fake_runner, now=_dt(2026, 12, 15, 6, 35, 0),
                                host="fixture-host", needrestart_available=True)
        report_big = render(data_big_lines)
        assert data_big_lines.tail_per_unit <= 60 and data_big_lines.tail_reduced_from == 100, (
            data_big_lines.tail_per_unit, data_big_lines.tail_reduced_from)
        assert data_big_lines.recent_cap == RECENT_CAP_MAX
        assert len(report_big.splitlines()) <= 240, len(report_big.splitlines())

        # ---- 10. Missing inputs are named, never a table of zeros, and a printed report still exits 0.
        missing_inputs = Inputs(alert_log=scratch / "no-alerts.jsonl", notify_dir=scratch / "no-notify",
                                seats_file=scratch / "no-seats", upgrade_log=scratch / "no-upgrade.log",
                                unattended_log=scratch / "no-dpkg.log", needrestart_conf=scratch / "no-toyquant.conf",
                                apt_hook=scratch / "no-99needrestart", no_needrestart=True)
        empty_calls: list[list[str]] = []

        def missing_runner(argv, timeout=30):
            empty_calls.append(list(argv))
            name = os.path.basename(argv[0])
            if name == "systemctl":
                if "--failed" in argv or "list-units" in argv:
                    return 0, "", ""
                return 0, "", ""
            if name == "journalctl":
                return 0, "", ""
            return 127, "", "unexpected"

        data_missing = gather(missing_inputs, since, until, 25, runner=missing_runner, now=_dt(2026, 12, 15, 6, 35, 0),
                              host="fixture-host", needrestart_available=False)
        report_missing = render(data_missing)
        assert "input missing: " in report_missing and "ABSENT" in report_missing
        assert "nothing fired" not in report_missing
        assert "needrestart -r l: SKIPPED (--no-needrestart)" in report_missing
        assert "input missing: " + str(scratch / "no-dpkg.log") in report_missing
        assert "input missing: " + str(scratch / "no-upgrade.log") in report_missing
        assert report_missing.splitlines()[0] == BEGIN and report_missing.splitlines()[-1] == END

        # ---- 11. Bad arguments exit 2 (the only non-zero exit the main path promises).
        try:
            resolve_window("not-a-time", "", now=_dt(2026, 12, 15, 6, 35, 0))
            raise AssertionError("resolve_window accepted a non-ISO --since")
        except ValueError:
            pass
        try:
            resolve_window("2026-12-15T06:30:00Z", "2026-12-15T06:20:00Z", now=_dt(2026, 12, 15, 6, 35, 0))
            raise AssertionError("resolve_window accepted --since after --until")
        except ValueError:
            pass
        assert resolve_window("", "", now=_dt(2026, 12, 15, 6, 35, 0)) == (
            _dt(2026, 12, 14, 6, 35, 0), _dt(2026, 12, 15, 6, 35, 0))
        buffer = io.StringIO()
        with contextlib.redirect_stderr(buffer):
            code = main(["--since", "bogus"])
        assert code == 2, code
        assert "alert_triage:" in buffer.getvalue(), buffer.getvalue()
        buffer = io.StringIO()
        with contextlib.redirect_stderr(buffer):
            code = main(["--lines", "0"])
        assert code == 2, code

    print("alert_triage self-test OK (alerts parse/window/emoji, dpkg 12-13 + 12-15 restarts, upgrade runs, "
          "needrestart deferred vs restarted, diagnosis a-e + exemption timing, full render markers/order/bound, "
          "missing inputs named, bad args exit 2)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
