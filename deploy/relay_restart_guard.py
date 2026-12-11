#!/usr/bin/env python3
"""The guarded Relay restart: restart the relay only when it is safe and only when there is new code to pick up.

The deploy ships files and restarts nothing that trades; a Relay code change still wants the relay restarted before the
next session, and doing it by hand is the step that gets forgotten. This is the automation of it, with the guards that
make an automatic restart safe, and it is a **separate action**, never a consequence of a merge (deploy.yml restarts
nothing that trades):

  1. a non-trading window -- now is outside every seat's window, read from the seat manifests (`config/seats/*.yaml`),
     so a new seat's hours close the window without touching this guard;
  2. no live session -- no engine unit is active;
  3. a deploy landed after the relay last restarted -- the deploy's `RELEASE` mtime against the relay's start time.

When all three pass it restarts the relay and waits for its ports; the preflight is the caller's, not this script's.

**The config-activation amendment (owner 2026-12-09, the painless-update scheme).** A profile/manifest change needs no
deploy: the seats' yaml is rendered by `--ops seat`, and the engine reads the keys that are not the schedule only at a
start (the SIGHUP reload swaps the schedule, not the jump/sizing keys). So a rendered yaml that is newer than its
running unit is a *config waiting for the next start*: the controlled path accepts it in place of guard 3, still
requiring DNA's sleep and the flat venue -- a windowed seat (DNA) takes the config at its next window start without a
restart, and an all-day seat (UP/NES) takes it in this controlled window.

    deploy/relay_restart_guard.py --check     # the config row shows the pending seats
    deploy/relay_restart_guard.py             # the controlled restart when the window is on and the venue is flat

**The all-day amendment (owner 2026-12-09).** UP and NES trade the all-day schedule and DNA is the only seat with a
sleep window (06:00-12:00 and 15:00-18:00 UTC), so guard 1 can never pass again and the action would block forever.
The controlled path replaces guard 1 + guard 2 with a maintenance window:

  * **dna_sleep** -- now is outside DNA's own windows; and
  * **venue_flat** -- every active seat's instrument has a zero venue position and zero pending orders (read from the
    venue's REST surface through the shipped `okx_probe`), or the restart is explicitly forced;

with guard 3 (a deploy landed after the relay's start) still required for the automatic path. A restart during the
controlled window is a maintenance event by definition: the running engines lose the relay, so the account must be
flat and the desk must know. `--force-maintenance` is the explicit operator marker for a restart with resting
quotes or no new deploy; it never bypasses `dna_sleep` -- a forced restart outside DNA's sleep is still refused.

    deploy/relay_restart_guard.py --check     # print the guards' verdicts, restart nothing
    deploy/relay_restart_guard.py --check --now 03:30
    deploy/relay_restart_guard.py --force-maintenance --check
    deploy/relay_restart_guard.py --self-test
"""
import argparse
import os
import subprocess
import sys
from datetime import datetime, timezone
from pathlib import Path

import yaml

# The seats' trading windows are read from their manifests rather than hardcoded: a guard that knows only UP's and NES's
# hours would call 16:10Z "safe" on the day AT or SLX (15:30-23:30Z) goes live and restart the relay mid-session. The
# default is the fallback when no manifest is readable, not the definition.
DEFAULT_WINDOWS = [("01:30", "04:30"), ("12:30", "15:30")]
DNA = "dna"
ETC = Path("/etc/toyquant")
MANIFESTS = Path("/opt/toyquant/config/seats")


def load_seat_windows(manifests_dir):
    """Every seat's window pairs from `config/seats/*.yaml`, as {seat: [(start, stop), ...]}."""
    out = {}
    try:
        for path in sorted(Path(manifests_dir).glob("*.yaml")):
            data = yaml.safe_load(path.read_text(encoding="utf-8", errors="replace")) or {}
            window = data.get("window", {}) or {}
            starts = [p.strip() for p in str(window.get("start") or "").split(",") if p.strip()]
            stops = [p.strip() for p in str(window.get("stop") or "").split(",") if p.strip()]
            if len(starts) == len(stops) and starts:
                out[path.stem] = list(zip(starts, stops))
    except OSError:
        return {}
    return out


def load_windows(manifests_dir):
    """The trading windows from `config/seats/*.yaml`, or the default when the directory is unreadable or empty."""
    windows = [pair for pairs in load_seat_windows(manifests_dir).values() for pair in pairs]
    return windows or list(DEFAULT_WINDOWS)


def in_trading_window(now_hhmm, windows):
    """Whether `now_hhmm` (HH:MM, UTC) falls inside one of `windows`. The window is closed at its end minute."""
    for start, end in windows:
        if end == "24:00":
            end = "00:00"
        if end <= start:  # a window that crosses midnight
            if now_hhmm >= start or now_hhmm < end:
                return True
        elif start <= now_hhmm < end:
            return True
    return False


def dna_sleep(now_hhmm, seat_windows):
    """Whether now is outside DNA's own windows -- the account's quiet window when every other seat trades all day."""
    windows = seat_windows.get(DNA) or []
    return bool(windows) and not in_trading_window(now_hhmm, windows)


def session_active(engine_state):
    """Whether an engine unit is in a session: anything but the stopped states is a live process."""
    return engine_state.strip() not in ("", "inactive", "failed", "dead")


def code_changed(deployed_mtime, relay_start):
    """Whether a deploy landed after the relay last restarted. The relay does not record its own commit, so the signal
    is the deploy's `RELEASE` mtime against its `ExecMainStartTimestamp` -- a deploy after the start means new code to
    pick up. An unreadable deploy time refuses rather than restarting on a comparison it could not make."""
    if deployed_mtime is None:
        return False
    return deployed_mtime > relay_start


def venue_flat(venue):
    """Every probed instrument flat at the venue and with no resting order. `None` is unknown and refuses."""
    if not venue:
        return False
    for instrument, state in venue.items():
        try:
            if abs(float(state.get("pos") or 0.0)) > 0.0:
                return False
        except (TypeError, ValueError):
            return False
        if int(state.get("pending") or 0) > 0:
            return False
    return True


def config_changed(seats):
    """The seats whose rendered yaml is newer than their running unit -- a config waiting for the next start."""
    pending = []
    for seat in seats:
        yaml_path = ETC / f"live-{seat}.yaml"
        if not yaml_path.exists():
            continue
        unit = f"toyquant-live@{seat}"
        started = subprocess.run(["systemctl", "show", "-p", "ActiveEnterTimestamp", "--value", unit],
                                 capture_output=True, text=True).stdout.strip()
        if not started:
            continue
        epoch = subprocess.run(["date", "-d", started, "+%s"], capture_output=True, text=True).stdout.strip()
        if epoch and yaml_path.stat().st_mtime > int(epoch) + 1:
            pending.append(seat)
    return pending


def decide(now_hhmm, engine_states, seat_windows, deployed_mtime, relay_start, venue, force=False,
           config_pending=False):
    """The guard rows and whether the restart may proceed; `venue` is the per-instrument probe (None = unknown)."""
    windows = [pair for pairs in seat_windows.values() for pair in pairs] or list(DEFAULT_WINDOWS)
    normal_window = not in_trading_window(now_hhmm, windows)
    active = [state for state in engine_states if session_active(state)]
    code_ok = code_changed(deployed_mtime, relay_start)
    quiet = dna_sleep(now_hhmm, seat_windows)
    flat = venue_flat(venue)
    rows = [
        ("window", normal_window, f"now={now_hhmm}"),
        ("session", not active, f"units={','.join(engine_states) or 'none'}"),
        ("code", code_ok, f"deploy_mtime={deployed_mtime if deployed_mtime is not None else '?'} "
                          f"relay_start={relay_start or '?'}"),
    ]
    normal = normal_window and not active and code_ok
    controlled = quiet and (flat or force) and (code_ok or config_pending or force)
    rows += [
        ("dna_sleep", quiet, f"now={now_hhmm} dna_windows={seat_windows.get(DNA)}"),
        ("venue_flat", flat, f"venue={venue}"),
        ("config", bool(config_pending), "a seat's yaml is newer than its running unit" if config_pending
         else "no rendered config waiting"),
        ("maintenance", force, "forced by --force-maintenance" if force else "not forced"),
    ]
    return rows, normal or controlled, normal, controlled


def probe_engines():
    """Each engine unit's state: the plain unit and one per seat named in `/etc/toyquant/seats`."""
    units = ["toyquant-live"]
    try:
        for line in (ETC / "seats").read_text(encoding="utf-8", errors="replace").splitlines():
            name = line.split("#", 1)[0].strip()
            if name:
                units.append(f"toyquant-live@{name}")
    except OSError:
        pass
    states = []
    for unit in units:
        probe = subprocess.run(["systemctl", "is-active", unit], capture_output=True, text=True)
        states.append(probe.stdout.strip())
    return units, states


def seat_instruments():
    """The venue instruments the account can hold: seat 1's and every listed seat's, from the env files."""
    out = {}
    try:
        for line in (ETC / "live.env").read_text(encoding="utf-8", errors="replace").splitlines():
            if line.startswith("RELAY_INSTRUMENT="):
                out["seat1"] = line.split("=", 1)[1].strip()
    except OSError:
        pass
    try:
        names = [line.split("#", 1)[0].strip() for line in
                 (ETC / "seats").read_text(encoding="utf-8", errors="replace").splitlines()]
    except OSError:
        names = []
    for name in names:
        if not name:
            continue
        try:
            text = (ETC / f"live-{name}.env").read_text(encoding="utf-8", errors="replace")
            for line in text.splitlines():
                if line.startswith("RELAY_INSTRUMENT="):
                    out[name] = line.split("=", 1)[1].strip()
                    break
        except OSError:
            continue
    return out


def probe_venue(instruments):
    """The venue's position and pending-order count per instrument, through the shipped `okx_probe`; None unknown."""
    try:
        sys.path.insert(0, "/opt/toyquant/tools/live")
        import okx_probe  # noqa: E402
        if not okx_probe.live_account():
            return None  # a demo account is not the exchange the restart is about
        out = {}
        for instrument in instruments.values():
            okx_probe.INST = instrument
            position = sum(float(row.get("pos") or 0) for row in okx_probe.positions() if row.get("instId") == instrument)
            pending = len(okx_probe.pending())
            out[instrument] = {"pos": position, "pending": pending}
        return out
    except Exception:  # noqa: BLE001 -- an unreachable venue is a refusal, not a crash
        return None


def self_test():
    """The window edges, the session states, the code guard, and the all-day controlled path on a synthetic venue."""
    windows = list(DEFAULT_WINDOWS)
    assert not in_trading_window("12:29", windows) and in_trading_window("12:30", windows), "window edges"
    assert not in_trading_window("15:30", windows), "the window is closed at its end minute"
    assert in_trading_window("02:00", windows) and not in_trading_window("04:30", windows), "the 01:30-04:30 window"
    assert not session_active("inactive") and not session_active("") and session_active("active"), "session states"
    assert code_changed(200, 100) and not code_changed(100, 200), "a deploy after the start vs before it"
    assert not code_changed(None, 100), "an unreadable deploy time refuses, not restarts"
    # A manifest adds its window to the set -- the AT/SLX hazard, where 16:10Z must read as in-window, not safe.
    import tempfile
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        (root / "at.yaml").write_text("window:\n  start: \"15:30\"\n  stop: \"23:30\"\n", encoding="utf-8")
        loaded = load_windows(root)
        assert ("15:30", "23:30") in loaded, loaded
        assert in_trading_window("16:10", loaded), "16:10Z must be in-window once AT's 15:30-23:30 manifest is present"
        # The all-day fold: UP and NES all day, DNA's two sessions -- the window guard now reads as in-window at any
        # hour, and only DNA's sleep window plus a flat venue opens the controlled path.
        (root / "up.yaml").write_text("window:\n  start: \"00:01\"\n  stop: \"24:00\"\n", encoding="utf-8")
        (root / "dna.yaml").write_text("window:\n  start: \"06:00,15:00\"\n  stop: \"12:00,18:00\"\n", encoding="utf-8")
        seat_windows = load_seat_windows(root)
        assert in_trading_window("20:00", [p for ps in seat_windows.values() for p in ps]), \
            "the all-day UP/NES windows keep the normal window guard closed at 20:00 -- the reason for the amendment"
        assert dna_sleep("03:30", seat_windows) and dna_sleep("18:30", seat_windows), "DNA sleeps 18-06"
        assert not dna_sleep("07:00", seat_windows) and not dna_sleep("15:30", seat_windows), "DNA trades 06-12 / 15-18"
    # The venue probe: zero position and no pending is flat; either one is not; unknown refuses.
    assert venue_flat({"AAA": {"pos": 0, "pending": 0}, "BBB": {"pos": 0.0, "pending": 0}}), "flat is flat"
    assert not venue_flat({"AAA": {"pos": -23, "pending": 0}}), "a carried position is exposure"
    assert not venue_flat({"AAA": {"pos": 0, "pending": 2}}), "resting orders are exposure"
    assert not venue_flat(None), "an unknown venue refuses"
    all_day = {"up": [("00:01", "24:00")], "nes": [("00:01", "24:00")],
               "dna": [("06:00", "12:00"), ("15:00", "18:00")]}
    flat = {"UP-USDT-SWAP": {"pos": 0, "pending": 0}, "DNA-USDT-SWAP": {"pos": 0, "pending": 0}}
    # 03:30 is DNA's sleep: the controlled path opens with new code and a flat venue, and refuses a resting order.
    rows, ok, normal, controlled = decide("03:30", ["active", "active"], all_day, 200, 100, flat)
    assert ok and controlled and not normal, rows
    rows, ok, _, _ = decide("03:30", ["active"], all_day, 200, 100, {"UP-USDT-SWAP": {"pos": 0, "pending": 3}})
    assert not ok, rows
    # A rendered config newer than the running unit opens the controlled path in place of new code (the painless-update
    # scheme): DNA's sleep + a flat venue + config_pending, with no deploy.
    rows, ok, normal, controlled = decide("03:30", ["active", "active"], all_day, 200, 100, flat, False, True)
    assert ok and controlled and not normal, rows
    # No new code and no pending config: the automatic controlled path refuses.

    # The refused case with no new code: the automatic controlled path refuses; the explicit force passes inside DNA's sleep only.
    rows, ok, _, _ = decide("03:30", ["active"], all_day, 100, 200, flat)
    assert not ok, rows
    rows, ok, _, _ = decide("03:30", ["active"], all_day, 100, 200, flat, force=True)
    assert ok, rows
    rows, ok, _, _ = decide("07:00", ["active"], all_day, 200, 100, flat, force=True)
    assert not ok, "forcing outside DNA's sleep is still refused"
    # The original path still passes outside every window with no session, regardless of the controlled path.
    rows, ok, normal, _ = decide("10:00", ["inactive"], {"dna": [("12:30", "15:30")]}, 200, 100, None)
    assert ok and normal, rows
    print("relay_restart_guard self-test OK (window edges, session states, the newer-deploy guard, the manifest windows, "
          "and the all-day controlled path: DNA sleep + a flat venue + new code or a pending config, or --force-maintenance, with the force still "
          "gated by DNA's sleep)")
    return 0


def main(argv):
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--check", action="store_true", help="print the guards' verdicts, restart nothing")
    parser.add_argument("--now", default="", help="override the clock (HH:MM UTC), for the self-test's check path")
    parser.add_argument("--force-maintenance", action="store_true",
                        help="explicit maintenance: bypass the venue-flat and new-code checks, never DNA's sleep")
    parser.add_argument("--self-test", action="store_true")
    args = parser.parse_args(argv)
    if args.self_test:
        return self_test()

    now = args.now or datetime.now(timezone.utc).strftime("%H:%M")
    units, states = probe_engines()
    deployed_mtime = None
    try:
        deployed_mtime = int(os.stat("/opt/toyquant/RELEASE").st_mtime)
    except OSError:
        deployed_mtime = None
    started = subprocess.run(["systemctl", "show", "-p", "ExecMainStartTimestamp", "--value", "toyquant-relay"],
                             capture_output=True, text=True).stdout.strip()
    relay_start = 0
    if started:
        relay_start = int(subprocess.run(["date", "-d", started, "+%s"], capture_output=True, text=True).stdout.strip() or 0)

    seat_windows = load_seat_windows(MANIFESTS)
    venue = probe_venue(seat_instruments())
    try:
        seat_names = [line.split("#", 1)[0].strip() for line in (ETC / "seats").read_text(encoding="utf-8",
                                                                                             errors="replace").splitlines()]
        seat_names = [name for name in seat_names if name]
    except OSError:
        seat_names = []
    pending = config_changed(seat_names)
    if pending:
        print(f"guard config: rendered config waiting for {', '.join(pending)}", flush=True)
    rows, allowed, normal, controlled = decide(now, states, seat_windows, deployed_mtime, relay_start, venue,
                                               args.force_maintenance, bool(pending))
    for name, ok, detail in rows:
        print(f"guard {name}: {'pass' if ok else 'refuse'} ({detail})", flush=True)
    print(f"guard path: {'normal' if normal else ('controlled-maintenance' if controlled else 'refused')}", flush=True)
    if not allowed:
        raise SystemExit("relay_restart_guard: a guard refused; the relay is not restarted")

    if args.check:
        print("relay_restart_guard: the guards pass (--check, nothing restarted)")
        return 0
    # The relays that are actually running are the seats' own instances (`toyquant-relay@<seat>`); the retired plain
    # relay's fragment may still exist, and 8765/8766 belong to @up, so restarting the plain unit and waiting on those
    # ports "succeeded" while every seat relay kept the old code (2026-12-11 audit). Seat 1's plain pair stays the
    # fallback for a host with no seats file.
    if seat_names:
        for name in seat_names:
            subprocess.run(["systemctl", "restart", f"toyquant-relay@{name}"], check=True)
            env = {}
            try:
                for line in (ETC / f"live-{name}.env").read_text(encoding="utf-8", errors="replace").splitlines():
                    line = line.strip()
                    if line and not line.startswith("#") and "=" in line:
                        key, value = line.split("=", 1)
                        env[key.strip()] = value.strip().strip('"').strip("'")
            except OSError:
                pass
            market = env.get("RELAY_MARKET_LISTEN", "127.0.0.1:8765")
            order = env.get("RELAY_ORDER_LISTEN", "127.0.0.1:8766")
            subprocess.run(["bash", "/opt/toyquant/deploy/wait_for_ports.sh", market, order], check=True)
        print(f"relay_restart_guard: the seat relays restarted ({', '.join(seat_names)}) and their ports answered")
    else:
        subprocess.run(["systemctl", "restart", "toyquant-relay"], check=True)
        subprocess.run(["bash", "/opt/toyquant/deploy/wait_for_ports.sh", "127.0.0.1:8765", "127.0.0.1:8766"], check=True)
        print("relay_restart_guard: the relay restarted and its ports answered")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
