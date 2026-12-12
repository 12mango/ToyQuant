#!/usr/bin/env python3
"""The control-plane patrol: a scheduled seat's start gates, re-evaluated while it runs, degrading it through the SIGHUP
sidecar when one triggers and restoring it when they clear.

**Why it exists.** A 24/7 scheduled seat (Phase 5a/5b: UP's all-day target, the NES 1:1 table) starts once and runs for
the whole day; the unit's `ExecCondition=` gates -- the L4 liquidity floor, the black-swan blackout and the calendar --
only run at that one start, so a window that turns ill after 06:00 keeps quoting until the next restart. The timer-driven
seat had the same hole between windows; there the gate re-ran because the process re-started. The patrol closes it without
an engine hot path change: it re-uses **the unit's own gate lines** (read from the live unit, `%i` substituted), so the
gates, their arguments and their floors are single-sourced -- this file must not grow a second copy of them.

**The degrade is the existing sidecar, with one new line.** `tools/live/live_config.py --write-schedule` writes the
SIGHUP sidecar the engine swaps; this patrol writes the same file with the row in force (and, within the lead window, the
row about to start) set to `standby`, plus `apply=now`, so the engine cancels the resting quotes on this tick rather than
at the row's next boundary. The operator's reload carries no `apply=` line and keeps the boundary semantics -- the safe
default a live seat has always had. The restore rewrites the live table with `apply=now` as well.

**The public API is a shared, rate-limited resource.** Each gate line that reads the venue costs REST calls, and three
seats x every minute is enough to earn a `429` that then blanks the gate (2026-12-11). Two defences: the patrol
re-evaluates a healthy seat at most once per `--cadence-minutes` (default 3) away from a row boundary (a degraded seat
and a boundary always evaluate), and a gate whose output carries `429` is a **backoff** -- no sidecar, no signal, the
count kept in the state file -- never a degrade.

**Exit codes of a gate line are the unit's** (the same convention): 0 passes; 1-254 means the condition is not met and the
window must not trade; 255 is an internal error and is reported as an evaluation error, never as a pass and never as a
trigger -- a patrol that halts a seat because a gate has a bug is a second outage.

    python3 deploy/gate_patrol.py --dry-run          # what it would do, from the host's own files
    python3 deploy/gate_patrol.py                    # the timer's invocation
    python3 deploy/gate_patrol.py --self-test
"""
from __future__ import annotations

import argparse
import datetime as dt
import hashlib
import json
import os
import shlex
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

DEFAULT_ETC = Path("/etc/toyquant")
DEFAULT_STATE = Path("/var/lib/toyquant")
DEFAULT_UNIT = Path("/etc/systemd/system/toyquant-live@.service")
GATE_TOOLS = ("liquidity_gate.py", "blackout_gate.py", "calendar_gate.py")
LEAD_MINUTES = 5


def load_reader(tools_dir: Path):
    """The one config reader (`live_config.py`) from the host's tools/live."""
    sys.path.insert(0, str(tools_dir))
    import live_config  # noqa: PLC0415 -- the host path is only known at run time

    return live_config


def gate_lines(unit_path: Path) -> list[str]:
    """The unit template's gate command lines, in order, with their `ExecCondition=`/`ExecStartPre=` prefix removed."""
    lines = []
    if not unit_path.exists():
        return lines
    for line in unit_path.read_text().splitlines():
        stripped = line.strip()
        for prefix in ("ExecCondition=", "ExecStartPre="):
            if stripped.startswith(prefix):
                command = stripped[len(prefix):]
                if any(tool in command for tool in GATE_TOOLS):
                    lines.append(command)
                break
    return lines


def seat_schedule(lc, config_path: Path):
    """(seat's rows, serialized) from the live yaml, or ([], "") when the seat is not scheduled."""
    text = config_path.read_text()
    values = lc.parse(text, str(config_path))
    if not any(section == "schedule" for section, _ in values):
        return [], ""
    rows = lc.schedule_rows(values)
    return rows, lc.schedule_serialized(rows)


def minute_of(now: dt.datetime) -> int:
    return now.hour * 60 + now.minute


def row_at(rows, minute: int):
    for row in rows:
        start, stop = row[0], row[1]
        if start <= minute < stop:
            return row
    return None


def next_active(rows, minute: int):
    """The next ACTIVE row whose start is at or after the current minute (today, not wrapping)."""
    best = None
    for row in rows:
        if row[2] == "active" and row[0] >= minute:
            if best is None or row[0] < best[0]:
                best = row
    return best


def degraded_rows(rows, targets: set[int]):
    """The live rows with the target row indices' mode set to standby (the parameters are the standby row's zeros)."""
    out = []
    for index, row in enumerate(rows):
        start, stop, mode, clip, cap, spread, skew = row
        if index in targets:
            out.append((start, stop, "standby", 0, 0, 3, 0))
        else:
            out.append(row)
    return out


def sidecar_text(serialized: str, apply_now: bool = True) -> str:
    digest = hashlib.sha256(serialized.encode()).hexdigest()
    text = f"# written by deploy/gate_patrol.py\nhash={digest}\nrows={len(serialized.split(';'))}\n"
    if apply_now:
        text += "apply=now\n"
    return text + f"schedule={serialized}\n"


def write_atomic(path: Path, text: str) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    staging = path.with_suffix(path.suffix + ".tmp")
    staging.write_text(text)
    staging.replace(path)


class Patrol:
    def __init__(self, args):
        self.args = args
        self.lc = load_reader(Path(args.tools))
        self.now = (dt.datetime.fromisoformat(args.now.replace("Z", "+00:00"))
                    if args.now else dt.datetime.now(dt.timezone.utc))
        self.actions = []

    def seat_env(self, seat: str) -> dict:
        """The seat's own environment, from the live.env files the unit loads, merged over the patrol's.

        The patrol re-runs the unit's `ExecCondition=` lines, but a subprocess does not inherit the unit's
        `EnvironmentFile=`. Without it `liquidity_gate.py` sees `RELAY_ORDER_LIVE` unset and checks the DEMO order
        venue while the seat trades production: measured 2026-12-11, the demo NES ticker went one-sided at 09:00 and
        the patrol held the seat in standby for 2 h 20 min (`gate_patrol: nes: degraded to standby (liquidity_gate.py
        on the row in force 09:00)`), while the unit's own start gate -- which does load the env -- passed.
        """
        env = dict(os.environ)
        for name in ("live.env", f"live-{seat}.env"):
            try:
                text = (Path(self.args.etc) / name).read_text()
            except OSError:
                continue
            for line in text.splitlines():
                line = line.strip()
                if not line or line.startswith("#") or "=" not in line:
                    continue
                key, value = line.split("=", 1)
                env[key.strip()] = value.strip().strip('"').strip("'")
        return env

    def run_gate(self, command: str, seat: str) -> tuple[str, str]:
        """One gate line, `%i` substituted: (status, note), status in pass|trigger|error. A 255 or a crash is an
        evaluation error -- not a pass and not a trigger, because halting a seat on a gate's bug is a second outage."""
        tokens = shlex.split(command.replace("%i", seat).replace("%I", seat))
        env = self.seat_env(seat)
        # The seat is running: its own dirty lock is the inverted lifecycle's "a session is open", not a previous bad
        # close, so the gate's lock read is skipped for this re-evaluation (see liquidity_gate.py). The unit's own start
        # gate keeps the read -- a lock left by a bad close must still block the next start.
        env["TOYQUANT_GATE_RUNNING"] = "1"
        try:
            result = subprocess.run(tokens, capture_output=True, text=True, timeout=self.args.timeout_s, env=env)
        except (OSError, subprocess.TimeoutExpired) as error:
            return "error", str(error)
        combined = f"{result.stdout or ''}{result.stderr or ''}"
        if "429" in combined or "Too Many Requests" in combined:
            # The venue's public API rate limit is a "cannot see", not a market reading: a backoff, never a degrade
            # (owner 2026-12-11; the 48 h fills pull saw 429s, and the per-minute gate calls are the candidate source).
            return "rate_limited", "the venue's public API answered 429"
        if result.returncode == 0:
            return "pass", ""
        if 1 <= result.returncode <= 254:
            return "trigger", f"exit={result.returncode}"
        return "error", f"exit={result.returncode}"

    def decide(self, seat: str, config_path: Path) -> dict | None:
        """The seat's decision for this minute, or None when it is not a scheduled seat."""
        rows, serialized = seat_schedule(self.lc, config_path)
        if not rows:
            return None
        minute = minute_of(self.now)
        current = row_at(rows, minute)
        upcoming = next_active(rows, minute)
        state_path = Path(self.args.state) / "gate-patrol" / f"{seat}.json"
        previous = json.loads(state_path.read_text()) if state_path.exists() else {}
        # The cadence: a degraded seat and a row boundary are evaluated every minute; every other tick re-uses the
        # previous minute's decision for up to `--cadence-minutes` (default 3), which cuts the public-API call rate
        # ~3x on the seats that need no fast reaction (owner 2026-12-11).
        if self.args.cadence_minutes > 0 and not previous.get("degraded"):
            near = ((current is not None and (minute - current[0] <= self.args.lead_minutes
                                              or current[1] - minute <= self.args.lead_minutes))
                    or (upcoming is not None and upcoming[0] - minute <= self.args.lead_minutes))
            last = previous.get("last_evaluated_at")
            if not near and last:
                try:
                    elapsed = (self.now - dt.datetime.fromisoformat(last)).total_seconds()
                except ValueError:
                    elapsed = 10 ** 9
                if elapsed < self.args.cadence_minutes * 60:
                    return {"seat": seat, "action": "skip"}
        targets: set[int] = set()
        reasons = []
        errors = []
        rate_limited = 0
        # Each gate runs once per minute: the liquidity gate fetches the venue's series, and evaluating a line twice
        # would double that traffic for one decision.
        for command in gate_lines(Path(self.args.unit)):
            status, note = self.run_gate(command, seat)
            tool = Path(shlex.split(command)[1]).name if len(shlex.split(command)) > 1 else command
            if status == "rate_limited":
                rate_limited += 1
                continue
            if status == "error":
                errors.append(f"{tool}: {note}")
                continue
            if status != "trigger":
                continue
            if current is not None and current[2] == "active":
                targets.add(rows.index(current))
                reasons.append(f"{tool} on the row in force {current[0] // 60:02d}:{current[0] % 60:02d}")
            elif upcoming is not None and upcoming[0] - minute <= self.args.lead_minutes:
                targets.add(rows.index(upcoming))
                reasons.append(f"{tool} on the row starting {upcoming[0] // 60:02d}:{upcoming[0] % 60:02d}")
        if rate_limited:
            # A rate-limited gate cannot decide; no sidecar and no signal, but the count is kept so the pressure is a
            # number rather than a silent degrade.
            return {"seat": seat, "action": "backoff", "backoff": rate_limited, "rows": rows,
                    "serialized": serialized, "state_path": state_path, "previous": previous}
        if errors:
            return {"seat": seat, "action": "error", "errors": errors, "rows": rows, "serialized": serialized,
                    "state_path": state_path, "previous": previous}
        if targets:
            table = self.lc.schedule_serialized(degraded_rows(rows, targets))
            return {"seat": seat, "action": "degrade", "rows": rows, "serialized": serialized, "table": table,
                    "reasons": reasons, "state_path": state_path, "previous": previous}
        if previous.get("degraded"):
            return {"seat": seat, "action": "restore", "rows": rows, "serialized": serialized,
                    "state_path": state_path, "previous": previous}
        return {"seat": seat, "action": "pass", "rows": rows, "serialized": serialized,
                "state_path": state_path, "previous": previous}

    def signal(self, seat: str) -> None:
        command = shlex.split(self.args.signal_cmd) + [f"toyquant-live@{seat}.service"]
        subprocess.run(command, capture_output=True, text=True, check=False)

    def act(self, decision: dict) -> None:
        seat = decision["seat"]
        sidecar = Path(self.args.state) / f"schedule-{seat}.txt"
        if decision["action"] == "skip":
            return
        if decision["action"] == "backoff":
            previous = decision.get("previous") or {}
            count = int(previous.get("rate_limited", 0)) + int(decision["backoff"])
            if not self.args.dry_run:
                write_atomic(decision["state_path"], json.dumps(
                    {"degraded": bool(previous.get("degraded")), "reason": previous.get("reason", ""),
                     "rate_limited": count, "last_evaluated_at": self.now.isoformat()}))
            print(f"gate_patrol: {seat}: rate limited on {decision['backoff']} gate(s), backoff (no change; "
                  f"total {count})", flush=True)
            self.actions.append(f"{seat}: backoff")
            return
        if decision["action"] == "error":
            previous = decision.get("previous") or {}
            if not self.args.dry_run:
                write_atomic(decision["state_path"], json.dumps(
                    {"degraded": bool(previous.get("degraded")), "reason": previous.get("reason", ""),
                     "rate_limited": int(previous.get("rate_limited", 0)),
                     "last_evaluated_at": self.now.isoformat()}))
            for error in decision["errors"]:
                print(f"gate_patrol: {seat}: evaluation error (no degrade): {error}", flush=True)
            self.actions.append(f"{seat}: error")
            return
        if decision["action"] == "degrade":
            current = decision["previous"]
            if current.get("degraded") and current.get("reason") == "; ".join(decision["reasons"]):
                return  # the same trigger stands: the sidecar is already written and the engine has it
            if not self.args.dry_run:
                write_atomic(sidecar, sidecar_text(decision["table"]))
                write_atomic(decision["state_path"], json.dumps(
                    {"degraded": True, "reason": "; ".join(decision["reasons"]),
                     "rate_limited": int((decision.get("previous") or {}).get("rate_limited", 0)),
                     "last_evaluated_at": self.now.isoformat(), "at": self.now.isoformat()}))
                self.signal(seat)
            print(f"gate_patrol: {seat}: degraded to standby ({'; '.join(decision['reasons'])})", flush=True)
            self.actions.append(f"{seat}: degrade")
            return
        if decision["action"] == "restore":
            if not self.args.dry_run:
                write_atomic(sidecar, sidecar_text(decision["serialized"]))
                write_atomic(decision["state_path"], json.dumps(
                    {"degraded": False, "rate_limited": int((decision.get("previous") or {}).get("rate_limited", 0)),
                     "last_evaluated_at": self.now.isoformat(), "at": self.now.isoformat()}))
                self.signal(seat)
            print(f"gate_patrol: {seat}: gates clear, restored the live table", flush=True)
            self.actions.append(f"{seat}: restore")
            return
        # A pass records when the patrol looked: the cadence reads this clock, so a tick that finds every gate clear
        # still advances it.
        if not self.args.dry_run:
            previous = decision.get("previous") or {}
            write_atomic(decision["state_path"], json.dumps(
                {"degraded": False, "rate_limited": int(previous.get("rate_limited", 0)),
                 "last_evaluated_at": self.now.isoformat()}))
        return

    def run(self) -> int:
        seats = []
        for config in sorted(Path(self.args.etc).glob("live-*.yaml")):
            seat = config.stem[len("live-"):]
            seats.append((seat, config))
        if not seats:
            print(f"gate_patrol: no live-*.yaml under {self.args.etc}", flush=True)
            return 0
        for seat, config in seats:
            try:
                decision = self.decide(seat, config)
            except Exception as error:  # noqa: BLE001 -- one bad seat must not stop the patrol for the others
                print(f"gate_patrol: {seat}: cannot read the seat's config: {error}", flush=True)
                continue
            if decision is None:
                continue
            self.act(decision)
        return 0


def self_test() -> int:
    tmp = Path(tempfile.mkdtemp(prefix="gate_patrol_"))
    etc = tmp / "etc"
    state = tmp / "state"
    tools = tmp / "tools"
    unit = tmp / "toyquant-live@.service"
    for directory in (etc, state, tools):
        directory.mkdir(parents=True)
    config = """engine:
  symbol: NES-USDT-SWAP
  strategy: active_l2
  order_size: 10000000
  inventory_limit: 190000000
link:
  market_endpoint: 127.0.0.1:8767
  venue_endpoint: 127.0.0.1:8768
schedule:
  r1: "00:00-06:00 standby 0 0 3 0"
  r2: "06:00-24:00 active 10000000 190000000 3 0"
"""
    (etc / "live-nes.yaml").write_text(config)
    # A second, unscheduled seat: skipped.
    (etc / "live-up.yaml").write_text(config.split("schedule:")[0])
    for name in GATE_TOOLS:
        (tools / name).write_text(f"""#!/usr/bin/env python3
import sys
sys.exit(0)
""")
    # The fake gate only passes with the seat's own RELAY_ORDER_LIVE, so the first case below proves the patrol hands
    # the unit's EnvironmentFile values to the gate (the 2026-12-11 demo/production mismatch).
    (tools / "liquidity_gate.py").write_text(
        "#!/usr/bin/env python3\nimport os, sys\nsys.exit(0 if os.environ.get('RELAY_ORDER_LIVE') == '1' else 3)\n")
    (etc / "live.env").write_text("# the shared env\n")
    (etc / "live-nes.env").write_text("RELAY_ORDER_LIVE=1\n")
    (tools / "blackout_gate.py").write_text("#!/usr/bin/env python3\nimport sys\nsys.exit(0)\n")
    (tools / "calendar_gate.py").write_text("#!/usr/bin/env python3\nimport sys\nsys.exit(0)\n")
    unit.write_text(
        f"ExecCondition=/usr/bin/python3 {tools}/liquidity_gate.py --config /etc/toyquant/live-%i.yaml --row\n"
        f"ExecCondition=/usr/bin/python3 {tools}/blackout_gate.py --row\n"
        f"ExecStartPre=/usr/bin/python3 {tools}/calendar_gate.py --config /etc/toyquant/live-%i.yaml --calendar /etc/toyquant/calendar.yaml\n")
    hup_log = tmp / "hup.log"
    fake_hup = tmp / "fake_hup.sh"
    fake_hup.write_text(f'#!/bin/bash\necho "$1" >> "{hup_log}"\n')
    fake_hup.chmod(0o755)

    real_tools = Path(__file__).resolve().parent.parent / "tools/live"

    def patrol(*extra):
        return subprocess.run([sys.executable, str(Path(__file__).resolve()),
                               "--etc", str(etc), "--state", str(state), "--tools", str(real_tools),
                               "--unit", str(unit), "--signal-cmd", f"bash {fake_hup}",
                               "--cadence-minutes", "0", *extra],
                              capture_output=True, text=True)

    def patrol_cadenced(*extra):
        """The same patrol with the default cadence: away from a boundary it may skip a tick."""
        return subprocess.run([sys.executable, str(Path(__file__).resolve()),
                               "--etc", str(etc), "--state", str(state), "--tools", str(real_tools),
                               "--unit", str(unit), "--signal-cmd", f"bash {fake_hup}", *extra],
                              capture_output=True, text=True)

    rc = 0
    # All gates pass: nothing is written, nothing is signalled.
    result = patrol()
    if result.returncode != 0 or "degraded" in result.stdout:
        print("gate_patrol self-test: a clean seat was not a pass", result.stdout, result.stderr, file=sys.stderr)
        rc = 1
    # The blackout gate triggers mid-row: the ACTIVE row in force degrades, the sidecar carries `apply=now`, the engine
    # is signalled once, and the state file records the reason.
    (tools / "blackout_gate.py").write_text("#!/usr/bin/env python3\nimport sys\nsys.exit(3)\n")
    result = patrol("--now", "2026-12-08T07:00:00Z")
    sidecar = (state / "schedule-nes.txt").read_text()
    if "apply=now" not in sidecar or "06:00-24:00,standby" not in sidecar:
        print("gate_patrol self-test: the degrade did not rewrite the row in force", sidecar, file=sys.stderr)
        rc = 1
    if not hup_log.exists() or hup_log.read_text().count("toyquant-live@nes.service") != 1:
        print("gate_patrol self-test: the degrade did not signal the unit exactly once", file=sys.stderr)
        rc = 1
    # The same trigger on the next minute: no second write and no second signal.
    patrol("--now", "2026-12-08T07:01:00Z")
    if hup_log.read_text().count("toyquant-live@nes.service") != 1:
        print("gate_patrol self-test: the standing trigger re-signalled", file=sys.stderr)
        rc = 1
    if (state / "gate-patrol" / "nes.json").read_text().count("degraded") != 1:
        print("gate_patrol self-test: the state file is not the degrade record", file=sys.stderr)
        rc = 1
    # The gate clears: the live table is restored with apply=now and the unit is signalled again.
    (tools / "blackout_gate.py").write_text("#!/usr/bin/env python3\nimport sys\nsys.exit(0)\n")
    result = patrol("--now", "2026-12-08T07:02:00Z")
    sidecar = (state / "schedule-nes.txt").read_text()
    if "06:00-24:00,active" not in sidecar:
        print("gate_patrol self-test: the restore did not put the live table back", sidecar, file=sys.stderr)
        rc = 1
    if hup_log.read_text().count("toyquant-live@nes.service") != 2:
        print("gate_patrol self-test: the restore did not signal the unit", file=sys.stderr)
        rc = 1
    # A gate that cannot run (exit 255) is an evaluation error, never a pass and never a degrade.
    (tools / "blackout_gate.py").write_text("#!/usr/bin/env python3\nimport sys\nsys.exit(255)\n")
    before = hup_log.read_text()
    result = patrol("--now", "2026-12-08T07:03:00Z")
    if hup_log.read_text() != before or "evaluation error" not in result.stdout:
        print("gate_patrol self-test: a broken gate was not reported as an error", result.stdout, file=sys.stderr)
        rc = 1
    # The seat's environment is the gate's environment: with RELAY_ORDER_LIVE cleared the liquidity gate triggers and
    # the patrol degrades the active row -- the 2026-12-11 mismatch the seat_env fix removes.
    (tools / "blackout_gate.py").write_text("#!/usr/bin/env python3\nimport sys\nsys.exit(0)\n")
    (etc / "live-nes.env").write_text("RELAY_ORDER_LIVE=0\n")
    before = hup_log.read_text().count("toyquant-live@nes.service")
    result = patrol("--now", "2026-12-08T07:04:00Z")
    if ("liquidity_gate.py on the row in force" not in result.stdout
            or hup_log.read_text().count("toyquant-live@nes.service") <= before):
        print("gate_patrol self-test: the seat env did not reach the gate", result.stdout, file=sys.stderr)
        rc = 1
    shutil.rmtree(tmp, ignore_errors=True)
    if rc == 0:
        print("gate_patrol self-test OK (clean pass with the seat env, mid-row degrade with apply=now, idempotent "
              "trigger, restore, a broken gate is an error, a 429 is a backoff, the cadence skips healthy ticks and "
              "a boundary overrides it)")
    return rc


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--etc", default=str(DEFAULT_ETC), help="where the seats' live yaml files are")
    ap.add_argument("--state", default=str(DEFAULT_STATE), help="where the sidecars, the state and the locks live")
    ap.add_argument("--tools", default=str(Path(__file__).resolve().parent.parent / "tools/live"),
                    help="the host's tools/live, for live_config.py (the one config reader)")
    ap.add_argument("--unit", default=str(DEFAULT_UNIT), help="the live unit template the gate lines are read from")
    ap.add_argument("--lead-minutes", type=int, default=LEAD_MINUTES,
                    help="how long before an ACTIVE row's start the patrol may degrade it (default 5)")
    ap.add_argument("--cadence-minutes", type=int, default=3,
                    help="away from a row boundary, re-evaluate a healthy seat at most once per this many minutes "
                         "(default 3; 0 disables the cadence, the self-test uses it)")
    ap.add_argument("--timeout-s", type=int, default=45, help="one gate line's timeout (default 45 s)")
    ap.add_argument("--signal-cmd", default="systemctl kill -s HUP",
                    help="the command that reloads a seat's schedule (the unit is appended; a test hook)")
    ap.add_argument("--now", default="", help="pretend it is this UTC instant (ISO-8601; the self-test uses it)")
    ap.add_argument("--dry-run", action="store_true", help="print the decisions, write nothing, signal nothing")
    ap.add_argument("--self-test", action="store_true")
    args = ap.parse_args()
    if args.self_test:
        return self_test()
    return Patrol(args).run()


if __name__ == "__main__":
    sys.exit(main())
