#!/usr/bin/env python3
"""D7 offline position-carrying stop drill: the real binary, a loopback market fixture and a fake order venue.

Phase 1 split `close_out` into `close_out_on_stop` (default false: a clean SIGTERM cancels and leaves the position)
and `close_out_on_boundary` (default true). This drill proves the stop half on the new binary with a *carried position
and resting orders* -- the shape the 2026-12-30 live stop flattened (65 residual contracts):

  keep           close_out_on_stop unset (default false): SIGTERM cancels the resting order, sends no CLOSE, keeps
                 the position; the at=end recon compares venue and ledger (both non-zero, break 0); pending is 0.
  close-control  close_out_on_stop: true (the old behaviour): SIGTERM cancels, then CLOSEs and the venue fills it;
                 [WIND-DOWN] appears, the venue and ledger are flat (break 0).
  dirty-lock     keep + the venue answers POSITION unavailable: the end recon is unknown, so the dirty lock is kept
                 (the fail-closed half of the same path).
  standby-reload keep + a v2 `apply=now` reload to all-standby rows while the position is open: the reload never
                 closes (no [WIND-DOWN], no CLOSE) even with a position carried; SIGTERM then still keeps it.

Exit 0 only when every case's claims hold; the verdict line is last. No key, no network, no host.
"""
from __future__ import annotations

import argparse
import shutil
import sys
import tempfile
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
sys.path.insert(0, str(HERE))
import offline_harness  # noqa: E402
from reload_drill import (MID, Session, cancels, config_text, order_rows, reports)  # noqa: E402


def trade_reports(prefix):
    return [row for row in order_rows(prefix) if row.get("kind") == "report" and row.get("exec_type") == "trade"]


def cancelled_reports(prefix):
    return [row for row in order_rows(prefix) if row.get("kind") == "report" and row.get("exec_type") == "cancelled"]


def find_line(lines, needle):
    for line in reversed(lines):
        if needle in line:
            return line
    return ""


class Case:
    def __init__(self, binary: Path, work: Path, name: str):
        self.binary = binary
        self.work = work / name
        self.work.mkdir(parents=True, exist_ok=True)
        self.name = name
        self.problems = []
        self.notes = []
        self.prefix = self.work / "orders"
        self.cfg = self.work / "live.yaml"
        self.session = None

    def check(self, condition, message):
        if not condition:
            self.problems.append(message)
        return bool(condition)

    def note(self, message):
        self.notes.append(message)
        print(f"  [{self.name}] {message}", flush=True)

    def close(self):
        if self.session is not None:
            try:
                self.session.stop()
            except Exception as error:  # noqa: BLE001
                self.problems.append(f"stop raised {type(error).__name__}: {error}")


def open_position(case: Case, text: str, *, fill_price, position_answer="venue", interval=0.12):
    """Start the engine, fill the first order so a position is carried, and leave a resting order beside it."""
    session = Session(case.binary, case.work, case.cfg, fill_first_order=True, fill_price=fill_price,
                      fill_closes=True, position_answer=position_answer, interval=interval)
    case.session = session
    session.set_config(config_text(session.market.port, session.venue.port, case.prefix,
                                   close_out_on_stop="close_out_on_stop: true" in text))
    session.start()
    case.check(session.wait_log("[RECON] at=start position", 12.0) is not None, "no at=start [RECON] position line")
    deadline = time.monotonic() + 12.0
    while time.monotonic() < deadline:
        state = session.venue.snapshot()
        if state["position_units"] != 0 and len(state["working"]) >= 1 and trade_reports(case.prefix):
            break
        time.sleep(0.02)
    state = session.venue.snapshot()
    case.check(state["position_units"] != 0, "the venue never held a position before the stop")
    case.check(len(state["working"]) >= 1, "no resting order was left beside the carried position")
    case.check(bool(trade_reports(case.prefix)), "the fill was not recorded in the order record")
    case.note(f"pre-stop venue carrying {state['position_units']} units, resting={state['working']}, "
              f"fill rows={len(trade_reports(case.prefix))}")
    return session


def stop_and_check(case: Case, *, expect_close: bool, expect_dirty_lock: bool, expect_cancel: bool = True):
    s = case.session
    state_before = s.venue.snapshot()
    s.proc.send_signal(__import__("signal").SIGTERM)
    try:
        exit_code = s.proc.wait(timeout=25)
    except Exception:  # noqa: BLE001
        s.proc.kill()
        exit_code = s.proc.wait()
    time.sleep(0.2)
    lines = s.log_lines()
    state = s.venue.snapshot()
    case.check(exit_code == 0, f"SIGTERM exit was {exit_code}, not 0")
    case.check(find_line(lines, "[SHUTDOWN] step=record") != "", "no [SHUTDOWN] step=record")
    case.check(find_line(lines, "[SHUTDOWN] step=done") != "", "no [SHUTDOWN] step=done")
    done = find_line(lines, "[SHUTDOWN] step=done")
    cancel_count = 0
    for token in done.split():
        if token.startswith("cancels="):
            cancel_count = int(token.split("=", 1)[1])
    case.note(f"shutdown: {done}")
    case.check(state["working"] == [], f"orders still working at the venue after the stop: {state['working']}")
    if expect_cancel:
        case.check(cancel_count >= 1, f"the stop sent no cancel (cancels={cancel_count})")
    else:
        case.check(cancel_count == 0, f"a stop after the standby reload still had a cancel to send (cancels={cancel_count})")
    case.check(len(cancelled_reports(case.prefix)) >= 1, "the order record has no cancelled report for the resting order")
    wind_down = find_line(lines, "[WIND-DOWN]")
    recon = find_line(lines, "[RECON] at=end position")
    case.check(recon != "", "no at=end [RECON] position line")
    case.note(f"recon: {recon}")
    lock = s.state / "locks" / f"{s.seat}.dirty"
    if expect_close:
        case.check(wind_down != "", "the close_out_on_stop=true control printed no [WIND-DOWN] line")
        case.check(len(state["closes_seen"]) >= 1, "the close_out_on_stop=true control sent no CLOSE")
        case.check(state["position_units"] == 0, f"the control left a venue position of {state['position_units']}")
        case.check("venue_units=0 ledger_units=0" in recon, f"the control's end recon is not flat: {recon}")
        case.check("position_break=0" in recon, f"the control's end recon has a position break: {recon}")
    else:
        case.check(wind_down == "", f"a close_out_on_stop=false stop ran the close-out: {wind_down}")
        case.check(len(state["closes_seen"]) == 0, "a close_out_on_stop=false stop sent a CLOSE")
        case.check(state["position_units"] == state_before["position_units"] and state["position_units"] != 0,
                   f"the carried position moved: before={state_before['position_units']} after={state['position_units']}")
        # The lock's rule (owner 2026-12-11 P1): only a clean end recon with a **flat** position removes it. A carried
        # position keeps the lock even when the venue and the ledger agree (the 2026-12-30 cancel-only stop makes that
        # the normal carried-stop shape); the operator verifies and runs --ops unlock before the next start.
        case.check(find_line(lines, "[GATE] dirty lock kept") != "", "the carried stop did not keep the dirty lock")
        case.check(lock.exists(), "the dirty lock file is absent after a carried stop")
        if expect_dirty_lock:
            case.check("status=unknown" in recon, f"the unknown end recon is not unknown: {recon}")
            case.note("dirty lock kept (end position unknown)")
        else:
            case.check("position_break=0" in recon, f"the keep-position end recon has a position break: {recon}")
            case.check("venue_units=440000000 ledger_units=440000000" in recon, f"the carried end recon is not matched: {recon}")
            case.note("dirty lock kept (position carried; matching recon is not a flat end)")
    case.check(find_line(lines, "[PNL]") != "", "no [PNL] line")
    # The runtime JSON is written on the heartbeat (not every fill), so the end position is read from the [EXPOSURE]/
    # [PNL] lines and the recon above; the stop must not have rewritten the runtime to a fabricated flat.
    return exit_code, lines, state, recon


def run_keep(binary, work, name="keep", *, position_answer="venue", expect_dirty_lock=False):
    case = Case(binary, work, name)
    try:
        open_position(case, "", fill_price=None, position_answer=position_answer)
        stop_and_check(case, expect_close=False, expect_dirty_lock=expect_dirty_lock)
    except Exception as error:  # noqa: BLE001
        case.problems.append(f"{type(error).__name__}: {error}")
    finally:
        case.close()
    return case


def run_close_control(binary, work):
    case = Case(binary, work, "close-control")
    try:
        open_position(case, "close_out_on_stop: true", fill_price=None)
        stop_and_check(case, expect_close=True, expect_dirty_lock=False)
    except Exception as error:  # noqa: BLE001
        case.problems.append(f"{type(error).__name__}: {error}")
    finally:
        case.close()
    return case


def run_dirty_lock(binary, work):
    return run_keep(binary, work, name="dirty-lock", position_answer="unavailable", expect_dirty_lock=True)


def run_standby_reload(binary, work):
    case = Case(binary, work, "standby-reload")
    try:
        s = open_position(case, "", fill_price=None)
        standby_rows = ['day: "00:00-24:00 standby 0 0 3 0"']
        s.set_config(config_text(s.market.port, s.venue.port, case.prefix, close_out_on_stop=False, rows=standby_rows))
        s.reload(s.cfg_path, intent="mode", mode="schedule")
        applied = s.wait_log("status=applied", 10.0)
        case.check(applied is not None, "the apply=now standby reload was not applied with a position carried")
        case.check(s.wait_log("to=standby", 10.0) is not None, "the standby row was not applied at the reload")
        time.sleep(0.4)
        state = s.venue.snapshot()
        lines = s.log_lines()
        case.check(len(state["closes_seen"]) == 0, "the apply=now standby reload sent a CLOSE with a carried position")
        case.check(not any("[WIND-DOWN]" in line for line in lines), "the apply=now standby reload ran [WIND-DOWN]")
        case.check(state["position_units"] != 0, "the apply=now standby reload flattened the position")
        case.note(f"standby reload with position: closes={len(state['closes_seen'])} position={state['position_units']}")
        # SIGTERM after the reload: still cancel-only and the position kept.
        case.check(len(cancels(case.prefix)) >= 1, "the standby reload did not cancel the resting quote")
        stop_and_check(case, expect_close=False, expect_dirty_lock=False, expect_cancel=False)
    except Exception as error:  # noqa: BLE001
        case.problems.append(f"{type(error).__name__}: {error}")
    finally:
        case.close()
    return case


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--binary", default=str(ROOT / "out/build/linux-debug/toy_quant"))
    parser.add_argument("--keep", action="store_true", help="keep the temporary work directory")
    parser.add_argument("--log", default="", help="write the note/problem/verdict lines to this file")
    parser.add_argument("--case", action="append", default=[], help="limit to one or more cases")
    args = parser.parse_args()
    binary = Path(args.binary)
    if not binary.is_file():
        print(f"[STOP-POSITION-DRILL] verdict=fail reason=binary-missing path={binary}", flush=True)
        return 2
    work = Path(tempfile.mkdtemp(prefix="tq-stop-position-"))
    print(f"[STOP-POSITION-DRILL] binary={binary} work={work}", flush=True)
    runners = [("keep", lambda: run_keep(binary, work)),
               ("close-control", lambda: run_close_control(binary, work)),
               ("dirty-lock", lambda: run_dirty_lock(binary, work)),
               ("standby-reload", lambda: run_standby_reload(binary, work))]
    if args.case:
        runners = [(name, fn) for name, fn in runners if name in args.case]
    results = []
    try:
        for name, fn in runners:
            print(f"[STOP-POSITION-DRILL] case={name}", flush=True)
            result = fn()
            results.append(result)
            for problem in result.problems:
                print(f"  [{name}] PROBLEM: {problem}", flush=True)
    finally:
        if not args.keep:
            shutil.rmtree(work, ignore_errors=True)
    failures = [f"{case.name}: {problem}" for case in results for problem in case.problems]
    verdict = "pass" if not failures else "fail"
    line = (f"[STOP-POSITION-DRILL] verdict={verdict} cases={len(results)} problems={len(failures)} "
            + " ".join(f"{case.name}={'ok' if not case.problems else 'fail'}" for case in results))
    print(line, flush=True)
    if args.log:
        Path(args.log).write_text("\n".join(
            [f"[{case.name}] {note}" for case in results for note in case.notes]
            + [f"[{case.name}] PROBLEM: {problem}" for case in results for problem in case.problems]
            + [line]) + "\n")
    return 0 if not failures else 1


if __name__ == "__main__":
    sys.exit(main())
