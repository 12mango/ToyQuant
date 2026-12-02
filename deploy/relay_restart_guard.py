#!/usr/bin/env python3
"""The guarded Relay restart: restart the relay only when it is safe and only when there is new code to pick up.

The deploy ships files and restarts nothing that trades; a Relay code change still wants the relay restarted before the
next session, and doing that by hand is the step that gets forgotten. This is the automation of it, with the guards that
make an automatic restart safe, and it is a **separate action**, never a consequence of a merge (deploy.yml restarts
nothing that trades):

  1. a non-trading window -- now is outside every seat's window (12:30-15:30Z and 01:30-04:30Z);
  2. no live session -- no engine unit is active;
  3. the relay's code changed since it last restarted -- the running commit differs from the deployed RELEASE.

When all three pass it restarts the relay and waits for its ports; the preflight is the caller's, not this script's.

    deploy/relay_restart_guard.py --check     # print the guards' verdicts, restart nothing
    deploy/relay_restart_guard.py --self-test
"""
import argparse
import subprocess
import sys
from datetime import datetime, timezone

WINDOWS = [("01:30", "04:30"), ("12:30", "15:30")]  # UTC, the seats' windows


def in_trading_window(now_hhmm):
    """Whether `now_hhmm` (HH:MM, UTC) falls inside a seat's window. The window is closed at its end minute."""
    for start, end in WINDOWS:
        if start <= now_hhmm < end:
            return True
    return False


def session_active(engine_state):
    """Whether an engine unit is in a session: anything but the stopped states is a live process."""
    return engine_state.strip() not in ("", "inactive", "failed", "dead")


def code_changed(running_commit, deployed_commit):
    """Whether the relay's running code differs from the deployed RELEASE. An unknown deployed commit is a refusal,
    not a restart: the guard must not restart on a comparison it could not make."""
    return (running_commit != deployed_commit
            and deployed_commit not in ("", "unknown") and running_commit not in ("", "unknown"))


def verdicts(now_hhmm, engine_states, running_commit, deployed_commit):
    """The three guards, one line each, `pass`/`refuse` with the reason beside it."""
    out = []
    out.append(("window", not in_trading_window(now_hhmm), f"now={now_hhmm}"))
    active = [s for s in engine_states if session_active(s)]
    out.append(("session", not active, f"units={','.join(engine_states) or 'none'}"))
    out.append(("code", code_changed(running_commit, deployed_commit),
                f"running={running_commit or '?'} deployed={deployed_commit or '?'}"))
    return out


def self_test():
    """The window is closed at its end minute; the stopped states are not a session; an unreadable commit refuses."""
    assert not in_trading_window("12:29") and in_trading_window("12:30") and not in_trading_window("15:30"), "window edges"
    assert in_trading_window("02:00") and not in_trading_window("04:30"), "the 01:30-04:30 window"
    assert not session_active("inactive") and not session_active("") and session_active("active"), "session states"
    assert code_changed("abc1234", "abc1235") and not code_changed("abc1234", "abc1234"), "changed vs same"
    assert not code_changed("abc1234", "unknown"), "an unreadable deployed commit refuses, not restarts"
    # The verdicts: all three pass outside a window with no session and a changed commit; the window alone refuses.
    ok = verdicts("10:00", ["inactive"], "a", "b")
    assert [v for _, v, _ in ok] == [True, True, True], ok
    refused = verdicts("12:40", ["inactive"], "a", "b")
    assert refused[0][1] is False, refused
    print("relay_restart_guard self-test OK (window edges, session states, and the changed/unknown commit)")
    return 0


def main(argv):
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--check", action="store_true", help="print the guards' verdicts, restart nothing")
    parser.add_argument("--now", default="", help="override the clock (HH:MM UTC), for the self-test's check path")
    parser.add_argument("--running-commit", default="unknown", help="the commit the running relay started with")
    parser.add_argument("--self-test", action="store_true")
    args = parser.parse_args(argv)
    if args.self_test:
        return self_test()

    now = args.now or datetime.now(timezone.utc).strftime("%H:%M")
    states = []
    for unit in ("toyquant-live", "toyquant-live@nes"):
        probe = subprocess.run(["systemctl", "is-active", unit], capture_output=True, text=True)
        states.append(probe.stdout.strip())
    deployed = "unknown"
    try:
        deployed = open("/opt/toyquant/RELEASE", encoding="utf-8").read().strip()
    except OSError:
        deployed = "unknown"

    rows = verdicts(now, states, args.running_commit, deployed)
    for name, ok, detail in rows:
        print(f"guard {name}: {'pass' if ok else 'refuse'} ({detail})", flush=True)
    if not all(ok for _, ok, _ in rows):
        raise SystemExit("relay_restart_guard: a guard refused; the relay is not restarted")

    if args.check:
        print("relay_restart_guard: all guards pass (--check, nothing restarted)")
        return 0
    subprocess.run(["systemctl", "restart", "toyquant-relay"], check=True)
    subprocess.run(["bash", "/opt/toyquant/deploy/wait_for_ports.sh", "127.0.0.1:8765", "127.0.0.1:8766"], check=True)
    print("relay_restart_guard: the relay restarted and its ports answered")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
