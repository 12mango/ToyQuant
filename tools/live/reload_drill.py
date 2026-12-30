#!/usr/bin/env python3
"""Phase 2 (lane B) offline hot-reload drill: the real binary, a loopback market fixture and a fake order venue.

No key, no network, no host. Each scenario starts a fresh `toy_quant ws` with flags rendered by the same
`live_config --flags` the unit's ExecStart uses, a seat identity (TOYQUANT_SEAT/TOYQUANT_STATE_DIR) so the SIGHUP
sidecar and runtime JSON live in the temp state directory, and drives reloads through the real
`live_config.py --write-reload` + `kill -HUP`.

Scenarios:
  main      nochange (startup flags hash == v2 sidecar hash, cross-language proof) -> upsize with owner-go -> stale
            refusal -> upsize-without-owner-go refusal -> rollback -> apply=now standby row never closes out.
  adapter   reload while the adapter's session order cap is latched: the config applies, the latch is not cleared.
  halted    reload while the day's HALTED lock stands: the config applies, the seat stays halted.
  kill      reload after the loss kill switch tripped: the config applies, the kill latch is not untripped.
Exit 0 only when every scenario's claims hold; the verdict line is last.
"""
from __future__ import annotations

import argparse
import csv
import json
import os
import shutil
import signal
import subprocess
import sys
import tempfile
import time
from datetime import datetime, timedelta, timezone
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
sys.path.insert(0, str(HERE))
import live_config  # noqa: E402
import offline_harness  # noqa: E402

SYMBOL = "UP-USDT-SWAP"
CONTRACT_SIZE = 10.0
QUANTITY_SCALE = 1_000_000
TICK = 0.00001
MID = 0.02468
PER_CONTRACT = int(CONTRACT_SIZE * QUANTITY_SCALE)


def order_rows(prefix: Path):
    """The order record's data rows (header skipped)."""
    path = Path(str(prefix) + "_orders.csv")
    try:
        with open(path, encoding="utf-8") as handle:
            rows = list(csv.DictReader(handle))
    except OSError:
        return []
    return rows


def submissions(prefix: Path):
    return [row for row in order_rows(prefix) if row.get("kind") == "order"]


def cancels(prefix: Path):
    return [row for row in order_rows(prefix) if row.get("kind") == "cancel"]


def reports(prefix: Path, exec_type: str):
    return [row for row in order_rows(prefix) if row.get("kind") == "report" and row.get("exec_type") == exec_type]


def config_text(market_port: int, order_port: int, prefix: Path, *, n0=10.75, stop_mult=0.1827907,
                exposure_mult=1.5, kill=None, exposure=None, venue_max_orders=200000, extra_layers=0,
                rows=None, close_out_on_stop=None) -> str:
    l_max = 12.0 * n0
    kill_value = stop_mult * l_max if kill is None else kill
    exposure_value = exposure_mult * l_max if exposure is None else exposure
    schedule = "\n".join(f"  {line}" for line in (rows or [
        'boundary: "00:00-00:01 standby 0 0 3 0"',
        'day: "00:01-24:00 active 100000000 500000000 3 10"']))
    close_stop = "  close_out_on_stop: true\n" if close_out_on_stop else ""
    return f"""link:
  market_endpoint: 127.0.0.1:{market_port}
  venue_endpoint: 127.0.0.1:{order_port}
  venue_max_orders: {venue_max_orders}
  venue_orders_per_second: 20
  venue_max_notional: 50
engine:
  symbol: {SYMBOL}
  strategy: active_l2
  live_orders: true
  signal_mode: depth_noguard
  quote_distance_bps: 20
  refresh_price_bps: 7
  order_size: 100000000
  inventory_limit: 500000000
  extra_layers: {extra_layers}
  layer_step_bps: 7
  post_only: true
  target_notional_usd: {n0:.10g}
  usd_cap_k: 12
  usd_cap_stop_mult: {stop_mult:.10g}
  usd_cap_exposure_mult: {exposure_mult:.10g}
  kill_switch_loss_usd: {kill_value:.10g}
  max_exposure_usd: {exposure_value:.10g}
  linear_skew_off: true
  as_skew_steady: true
  as_skew_vol_scale_ref_bps: 32
  close_out: true
  close_out_cross_bps: 20
{close_stop}  record_orders: {prefix}
schedule:
{schedule}
"""


class Session:
    """One engine run: market fixture, fake order venue, flags from the yaml, the seat env and its log."""

    def __init__(self, binary: Path, work: Path, cfg_path: Path, *, seat="up", fill_first_order=False,
                 fill_price=None, fill_closes=True, position_answer="venue", interval=0.12):
        self.binary = binary
        self.work = work
        self.seat = seat
        self.cfg_path = cfg_path
        self.state = work / "state"
        self.state.mkdir(parents=True, exist_ok=True)
        self.runtime = self.state / f"runtime-{seat}.json"
        self.sidecar = self.state / f"schedule-{seat}.txt"
        self.log_path = work / "engine.log"
        self.market = offline_harness.MarketFixture(symbol=SYMBOL, mid=MID, tick=TICK, interval=interval)
        self.venue = offline_harness.FakeOrderVenue(instrument=SYMBOL, coin="UP", contract_size=CONTRACT_SIZE,
                                                    quantity_scale=QUANTITY_SCALE, tick_size=TICK)
        self.venue.fill_first_order = fill_first_order
        self.venue.fill_price = fill_price
        self.venue.fill_closes = fill_closes
        self.venue.position_answer = position_answer
        self.proc = None
        self._log = None
        self._stamp_counter = 5
        self._log_start = 0

    def set_config(self, text: str) -> Path:
        self.cfg_path.write_text(text)
        return self.cfg_path

    def start(self, timeout=15.0):
        values = live_config.parse(self.cfg_path.read_text(), str(self.cfg_path))
        flags = live_config.flags(values)
        env = dict(os.environ, TOYQUANT_SEAT=self.seat, TOYQUANT_STATE_DIR=str(self.state))
        self.venue.set_mark(MID)
        self.market.start()
        self.venue.start()
        self._log = open(self.log_path, "w", encoding="utf-8")
        command = [str(self.binary), "ws"] + flags + [f"--runtime-json={self.runtime}"]
        self.proc = subprocess.Popen(command, stdout=self._log, stderr=subprocess.STDOUT, text=True, env=env)
        if not self.market.connected.wait(timeout):
            raise RuntimeError("the engine never connected to the market leg")
        if not self.venue.connected.wait(timeout):
            raise RuntimeError("the engine never connected to the order venue")

    def log_lines(self):
        try:
            return self.log_path.read_text(encoding="utf-8", errors="replace").splitlines()
        except OSError:
            return []

    def wait_log(self, needle, timeout=10.0, start=0):
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            lines = self.log_lines()
            for line in lines[start:]:
                if needle in line:
                    return line
            if self.proc.poll() is not None and not any(needle in line for line in lines[start:]):
                return None
            time.sleep(0.02)
        return None

    def wait_runtime(self, predicate, timeout=10.0):
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            state = offline_harness.read_json(self.runtime)
            if state is not None and predicate(state):
                return state
            time.sleep(0.02)
        return offline_harness.read_json(self.runtime)

    def stamp(self) -> str:
        moment = datetime.now(timezone.utc) + timedelta(seconds=self._stamp_counter)
        self._stamp_counter += 5
        return moment.strftime("%Y-%m-%dT%H:%M:%SZ")

    def reload(self, cfg_path: Path, *, at=None, owner_go="", intent=None, mode=None, apply="now"):
        """Run the reader's --write-reload against cfg_path and SIGHUP the engine; returns (summary, at, hash)."""
        at = at or self.stamp()
        summary = live_config.write_reload(str(cfg_path), str(self.sidecar), at=at, owner_go=owner_go,
                                           intent=intent, mode=mode, apply=apply, runtime_json=str(self.runtime))
        os.kill(self.proc.pid, signal.SIGHUP)
        return summary, at

    def reload_text(self, text: str, **kwargs):
        self.set_config(text)
        return self.reload(self.cfg_path, **kwargs)

    def stop(self, timeout=20.0):
        if self.proc is not None and self.proc.poll() is None:
            self.proc.send_signal(signal.SIGTERM)
            try:
                self.proc.wait(timeout=timeout)
            except subprocess.TimeoutExpired:
                self.proc.kill()
                self.proc.wait()
        self.market.stop()
        if self._log is not None:
            self._log.close()
            self._log = None
        if self.venue.connected.is_set() and not self.venue.closed.is_set():
            time.sleep(0.1)
        return self.proc.returncode if self.proc is not None else None


class Scenario:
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
            except Exception as error:  # noqa: BLE001 -- a harness must report, not traceback over the verdict
                self.problems.append(f"stop raised {type(error).__name__}: {error}")

    def engine_session(self, text, **kwargs):
        self.cfg.write_text(text)
        self.session = Session(self.binary, self.work, self.cfg, **kwargs)
        self.session.start()


def wait_order_count(session: Session, count: int, timeout=6.0) -> int:
    """Wait until the venue has seen at least `count` ORDER frames; returns the count seen.

    The adapter-cap scenario used to read the count once right after the runtime showed `adapter_cap`, which can win the
    race against the venue thread recording the second order (one flake in two full runs). Poll the count instead.
    """
    deadline = time.monotonic() + timeout
    seen = len(session.venue.snapshot()["orders_seen"])
    while time.monotonic() < deadline and seen < count:
        time.sleep(0.05)
        seen = len(session.venue.snapshot()["orders_seen"])
    return seen


def wait_orders(session: Session, predicate, timeout=12.0):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if predicate(session.venue.snapshot()):
            return True
        time.sleep(0.02)
    return predicate(session.venue.snapshot())


# ----------------------------------------------------------------------------------------------------------------
# Scenarios
# ----------------------------------------------------------------------------------------------------------------
def scenario_main(binary: Path, work: Path):
    sc = Scenario(binary, work, "main")
    try:
        # The fixture ports are known once the session exists (its fixtures bind port 0); build the config from them.
        sc.session = Session(binary, sc.work, sc.cfg)
        s = sc.session
        s.set_config(config_text(s.market.port, s.venue.port, sc.prefix))
        s.start()

        # 1. The startup flags and the reader's v2 snapshot of the same yaml are one hash (cross-language identity).
        startup = s.wait_log("[RECON] at=start position", 12.0)
        sc.check(startup is not None, "no at=start [RECON] position line")
        sc.check(wait_orders(s, lambda state: len(state["orders_seen"]) >= 2), "the engine never rested its first quotes")
        initial = s.wait_runtime(lambda state: bool(state.get("config_hash")) and state.get("schedule_rows") == 2, 12.0)
        sc.check(initial is not None and bool(initial.get("config_hash")), "the runtime JSON never carried a config_hash")
        initial_hash = (initial or {}).get("config_hash", "")
        initial_orders = s.venue.snapshot()["orders_seen"]
        sc.note(f"startup config_hash={initial_hash[:12]} resting_orders={[(o['contracts'], o['side']) for o in initial_orders]}")
        sc.check(all(o["contracts"] == 44 for o in initial_orders), f"startup clips were not 44 contracts: {initial_orders}")

        # 2. No-change reload: the sidecar's hash equals the engine's startup hash; status=nochange; runtime unchanged.
        summary, at1 = s.reload(s.cfg_path, owner_go="", intent="none")
        sc.check("config_hash=" + initial_hash in summary, f"the reader's snapshot hash does not equal the engine's: {summary}")
        line = s.wait_log("status=nochange", 8.0)
        sc.check(line is not None, "no [CONFIG_RELOAD] status=nochange line for an unchanged config")
        sc.check(line is not None and initial_hash[:12] in line, f"nochange line does not name the shared hash: {line}")
        after_nochange = offline_harness.read_json(s.runtime) or {}
        sc.check(after_nochange.get("config_hash") == initial_hash, "nochange rewrote the config hash")
        sc.check(after_nochange.get("reload_refusals") == 0, "nochange counted a refusal")
        sc.note(f"nochange: {line}")

        # 3. A valid upsize with the owner's token: applied, runtime synced, new orders under the new clip (53 ct).
        text_b = config_text(s.market.port, s.venue.port, sc.prefix, n0=13.0)
        summary, at2 = s.reload_text(text_b, owner_go="OWNER-DRILL-1", intent="resize", mode="schedule")
        applied = s.wait_log("status=applied", 10.0)
        sc.check(applied is not None, "the upsize reload did not log status=applied")
        if applied:
            for needle in ("target_notional_usd:10.75->13", "owner_go=OWNER-DRILL-1", "drain=0", "intent=resize",
                           "version=2", "l_max_ct="):
                sc.check(needle in applied, f"applied line lacks {needle!r}: {applied}")
            sc.note(f"applied: {applied}")
        synced = s.wait_runtime(lambda state: abs(state.get("target_notional_usd", 0.0) - 13.0) < 1e-9
                                and state.get("config_hash") not in ("", initial_hash), 10.0)
        sc.check(synced is not None and abs(synced.get("target_notional_usd", 0.0) - 13.0) < 1e-9,
                 "the runtime JSON did not take target_notional_usd=13")
        if synced:
            sc.check(synced.get("last_reload_utc") == at2, f"runtime last_reload_utc {synced.get('last_reload_utc')} != {at2}")
            sc.check(synced.get("config_version") == 2, f"runtime config_version {synced.get('config_version')} != 2")
            sc.check(abs(synced.get("kill_switch_loss_usd", 0.0) - 28.5153492) < 1e-6,
                     f"runtime kill_switch_loss_usd {synced.get('kill_switch_loss_usd')} != 28.5153492")
            sc.check(abs(synced.get("max_exposure_usd", 0.0) - 234.0) < 1e-6,
                     f"runtime max_exposure_usd {synced.get('max_exposure_usd')} != 234.0")
            sc.check(synced.get("drain") is False and synced.get("drain_reason") == "none",
                     f"upsize should not arm drain: {synced.get('drain')} {synced.get('drain_reason')}")
            sc.check(synced.get("schedule_hash") == initial.get("schedule_hash"), "the unchanged schedule hash moved")
            new_hash = synced.get("config_hash")
        else:
            new_hash = ""
        sc.check(wait_orders(s, lambda state: sum(1 for o in state["orders_seen"] if o["contracts"] == 53) >= 2, 12.0),
                 "no new orders at the 53-contract clip after the reload")
        sc.check(wait_orders(s, lambda state: len(state["working"]) == 2
                             and all(state["orders"][oid]["contracts"] == 53 for oid in state["working"]), 12.0),
                 "the resting quotes were not replaced under the new 53-contract clip")
        sc.check(wait_orders(s, lambda state: len(state["fills"]) == 0), "the fake venue filled an order in the reload drill")
        sc.check(len(cancels(sc.prefix)) >= 2, "no cancels for the old clip's resting quotes")
        sc.note(f"resize: reconciles to 53-contract quotes; cancels={len(cancels(sc.prefix))}; "
                f"submissions={len(submissions(sc.prefix))}")

        # 4. Stale sidecar (re-HUP the applied file): refused, old config/runtime kept, refusal counted.
        os.kill(s.proc.pid, signal.SIGHUP)
        stale = s.wait_log("status=refused reason=stale-sidecar", 8.0)
        sc.check(stale is not None, "a re-HUP of the applied sidecar was not refused as stale-sidecar")
        refused = s.wait_runtime(lambda state: state.get("reload_refusals", 0) >= 1, 8.0)
        sc.check(refused is not None and refused.get("config_hash") == new_hash and
                 abs(refused.get("target_notional_usd", 0.0) - 13.0) < 1e-9,
                 "a refused reload changed the runtime's effective config")
        sc.note(f"stale: {stale}")

        # 5. Upsize without owner-go: the reader refuses; a hand-stripped sidecar (valid hash, empty token) is refused
        #    by the engine itself and leaves the old config and runtime intact.
        text_c = config_text(s.market.port, s.venue.port, sc.prefix, n0=20.0)
        sc.cfg.write_text(text_c)
        try:
            live_config.write_reload(str(sc.cfg), str(s.sidecar), at=s.stamp(), intent="resize", mode="schedule",
                                     runtime_json=str(s.runtime))
        except ValueError as error:
            sc.check("upsize-needs-owner-go" in str(error), f"reader refusal did not name the upsize gate: {error}")
        else:
            sc.check(False, "the reader accepted an upsize without --owner-go")
        # Write the token-bearing sidecar, then strip the token BEFORE the SIGHUP: owner_go is envelope, not payload,
        # so the config hash stays valid and the engine's own upsize gate is what refuses it.
        live_config.write_reload(str(sc.cfg), str(s.sidecar), at=s.stamp(), owner_go="OWNER-DRILL-2", intent="resize",
                                 mode="schedule", runtime_json=str(s.runtime))
        stripped = s.sidecar.read_text().replace("owner_go=OWNER-DRILL-2", "owner_go=")
        s.sidecar.write_text(stripped)
        sc.check("owner_go=\n" in stripped, "the drill could not strip owner_go from the sidecar")
        os.kill(s.proc.pid, signal.SIGHUP)
        no_go = s.wait_log("status=refused reason=upsize-needs-owner-go:", 8.0)
        sc.check(no_go is not None, "the engine did not refuse a 20.0 upsize with an empty owner_go")
        sc.check(no_go is not None and "target_notional_usd,kill_switch_loss_usd,max_exposure_usd" in no_go,
                 f"the engine refusal did not name the upsized fields: {no_go}")
        after_no_go = s.wait_runtime(lambda state: state.get("reload_refusals", 0) >= 2, 8.0)
        sc.check(after_no_go is not None and after_no_go.get("config_hash") == new_hash and
                 abs(after_no_go.get("target_notional_usd", 0.0) - 13.0) < 1e-9,
                 "the engine-side upsize refusal changed the runtime config")
        sc.note(f"upsize-no-GO engine refusal: {no_go}")

        # 6. Rollback to the previous snapshot: downsize needs no token; intent rollback records the hash it reverted.
        text_a2 = config_text(s.market.port, s.venue.port, sc.prefix)  # the N1075 config again
        summary, at4 = s.reload_text(text_a2, intent="rollback", mode="schedule")
        rollback = s.wait_log("intent=rollback", 10.0)
        sc.check(rollback is not None and "status=applied" in rollback, f"the rollback was not applied: {rollback}")
        if rollback:
            sc.check(f"rollback_of={new_hash[:12]}" in rollback, f"rollback line lacks the reverted hash: {rollback}")
            sc.check("target_notional_usd:13->10.75" in rollback, f"rollback changed-fields wrong: {rollback}")
            sc.note(f"rollback: {rollback}")
        rolled = s.wait_runtime(lambda state: abs(state.get("target_notional_usd", 0.0) - 10.75) < 1e-9
                                and state.get("config_hash") == initial_hash, 10.0)
        sc.check(rolled is not None and rolled.get("config_hash") == initial_hash,
                 "the rollback did not restore the startup config hash")
        sc.check(wait_orders(s, lambda state: sum(1 for o in state["orders_seen"] if o["contracts"] == 44) >= 4, 12.0),
                 "the rollback did not restore the 44-contract clip")

        # 6b. apply=boundary with a changed in-force row: refused (the table cannot swap under health's current-row
        #     comparison); the old config and runtime stay.
        boundary_rows = ['boundary: "00:00-00:01 standby 0 0 3 0"',
                         'day: "00:01-24:00 active 100000000 500000000 3 12"']
        text_bd = config_text(s.market.port, s.venue.port, sc.prefix, rows=boundary_rows)
        log_start = len(s.log_lines())
        summary, at_bd = s.reload_text(text_bd, intent="mode", mode="schedule", apply="boundary")
        boundary_refusal = s.wait_log("status=refused reason=boundary-would-change-in-force-row", 10.0, start=log_start)
        sc.check(boundary_refusal is not None, "an apply=boundary row change was not refused as changing the in-force row")
        after_boundary_refusal = s.wait_runtime(
            lambda state: state.get("reload_refusals", 0) >= 3 and state.get("config_hash") == initial_hash, 8.0)
        sc.check(after_boundary_refusal is not None, "a refused boundary row change moved the runtime config")
        if boundary_refusal:
            sc.note(f"boundary row change refused: {boundary_refusal}")

        # 6c. apply=boundary with only a scalar (and the same table): applied now, schedule hash unchanged, current row
        #     unchanged (so health's current-row comparison still matches); the row waits for the next boundary.
        text_bs = config_text(s.market.port, s.venue.port, sc.prefix, n0=14.0)
        log_start = len(s.log_lines())
        summary, at_bs = s.reload_text(text_bs, owner_go="OWNER-DRILL-B", intent="resize", mode="schedule",
                                       apply="boundary")
        boundary_applied = s.wait_log("status=applied", 10.0, start=log_start)
        sc.check(boundary_applied is not None and "apply=boundary" in boundary_applied and
                 "target_notional_usd:10.75->14" in boundary_applied,
                 f"a scalar-only apply=boundary reload was not applied: {boundary_applied}")
        after_boundary = s.wait_runtime(lambda state: abs(state.get("target_notional_usd", 0.0) - 14.0) < 1e-9, 8.0)
        sc.check(after_boundary is not None and after_boundary.get("schedule_hash") == initial.get("schedule_hash"),
                 "the scalar-only boundary reload moved the schedule hash or did not sync N0=14")
        if boundary_applied:
            sc.note(f"boundary scalar applied: {boundary_applied}")

        # 7. apply=now to a standby row never closes out (no position here; the D7 drill also proves it with one).
        standby_rows = ['day: "00:00-24:00 standby 0 0 3 0"']
        text_s = config_text(s.market.port, s.venue.port, sc.prefix, rows=standby_rows)
        summary, at5 = s.reload_text(text_s, intent="mode", mode="schedule")
        standby = s.wait_log("to=standby", 10.0)
        sc.check(standby is not None, "the standby row was not applied at the reload")
        sc.check(s.wait_log("status=applied", 10.0) is not None, "the standby reload did not log status=applied")
        sc.check(not any("[WIND-DOWN]" in line for line in s.log_lines()), "an apply=now standby reload ran [WIND-DOWN]")
        sc.check(len(s.venue.snapshot()["closes_seen"]) == 0, "an apply=now standby reload sent a CLOSE")
        sc.check(wait_orders(s, lambda state: len(state["working"]) == 0, 10.0),
                 "the standby reload did not pull the resting quotes")
        standby_state = s.wait_runtime(lambda state: state.get("regime") == "standby", 10.0)
        sc.check(standby_state is not None and standby_state.get("regime") == "standby",
                 "the runtime did not report regime=standby after the standby reload")
        sc.note(f"standby apply=now: regime={standby_state.get('regime') if standby_state else None} no close")

        sc.check(s.stop() == 0, "the engine did not exit 0 on SIGTERM")
        sc.check(s.wait_log("[SHUTDOWN] step=done", 2.0) is not None, "no clean [SHUTDOWN] step=done")
    except Exception as error:  # noqa: BLE001
        sc.problems.append(f"{type(error).__name__}: {error}")
    finally:
        sc.close()
    return sc


def scenario_adapter(binary: Path, work: Path):
    sc = Scenario(binary, work, "adapter")
    try:
        sc.session = Session(binary, sc.work, sc.cfg)
        s = sc.session
        s.set_config(config_text(s.market.port, s.venue.port, sc.prefix, venue_max_orders=2))
        s.start()
        sc.check(s.wait_log("[ADAPTER_CAP]", 12.0) is not None, "the adapter's session order cap never latched")
        capped = s.wait_runtime(lambda state: state.get("adapter_cap") is True, 12.0)
        sc.check(capped is not None and capped.get("adapter_cap") is True, "runtime adapter_cap is not true")
        seen_at_cap = wait_order_count(s, 2)
        time.sleep(0.2)
        sc.check(seen_at_cap == 2 and len(s.venue.snapshot()["orders_seen"]) == 2,
                 f"the cap of 2 did not stop the order stream (seen={seen_at_cap})")
        before = offline_harness.read_json(s.runtime) or {}
        text_b = config_text(s.market.port, s.venue.port, sc.prefix, n0=13.0, venue_max_orders=2)
        s.reload_text(text_b, owner_go="OWNER-DRILL-ADAPTER", intent="resize", mode="schedule")
        applied = s.wait_log("status=applied", 10.0)
        sc.check(applied is not None, "the reload was not applied while the adapter cap was latched")
        after = s.wait_runtime(lambda state: abs(state.get("target_notional_usd", 0.0) - 13.0) < 1e-9, 10.0)
        sc.check(after is not None and abs(after.get("target_notional_usd", 0.0) - 13.0) < 1e-9,
                 "the config did not apply while adapter-capped")
        sc.check(after is not None and after.get("adapter_cap") is True,
                 "the reload cleared the adapter cap latch")
        sc.check(after is not None and after.get("orders_sent") == before.get("orders_sent"),
                 "the reload sent new orders while the adapter cap was latched")
        sc.check(len(s.venue.snapshot()["orders_seen"]) == 2, "the order stream grew after the capped reload")
        sc.note(f"adapter cap preserved: orders_sent={after.get('orders_sent')} config_hash={str(after.get('config_hash'))[:12]}")
        sc.check(s.stop() == 0, "the engine did not exit 0")
    except Exception as error:  # noqa: BLE001
        sc.problems.append(f"{type(error).__name__}: {error}")
    finally:
        sc.close()
    return sc


def scenario_halted(binary: Path, work: Path):
    sc = Scenario(binary, work, "halted")
    try:
        sc.session = Session(binary, sc.work, sc.cfg)
        s = sc.session
        day = datetime.now(timezone.utc).strftime("%Y%m%d")
        lock = s.state / f"halted-{s.seat}-{day}.lock"
        lock.write_text("kill switch: drill lock\n")
        s.set_config(config_text(s.market.port, s.venue.port, sc.prefix))
        s.start()
        sc.check(s.wait_log("[HALTED] seat=up", 12.0) is not None, "the engine did not read the day's HALTED lock")
        halted = s.wait_runtime(lambda state: state.get("halted") is True, 12.0)
        sc.check(halted is not None and halted.get("halted") is True, "runtime halted is not true")
        sc.check(len(s.venue.snapshot()["orders_seen"]) == 0, "a halted seat placed an order")
        text_b = config_text(s.market.port, s.venue.port, sc.prefix, n0=13.0)
        s.reload_text(text_b, owner_go="OWNER-DRILL-HALT", intent="resize", mode="schedule")
        applied = s.wait_log("status=applied", 10.0)
        sc.check(applied is not None, "the reload was not applied while halted")
        after = s.wait_runtime(lambda state: abs(state.get("target_notional_usd", 0.0) - 13.0) < 1e-9, 10.0)
        sc.check(after is not None and abs(after.get("target_notional_usd", 0.0) - 13.0) < 1e-9,
                 "the config did not apply while halted")
        sc.check(after is not None and after.get("halted") is True and after.get("regime") == "halted",
                 "the reload cleared or changed the HALTED state")
        sc.check(lock.exists(), "the reload removed the day's HALTED lock")
        sc.check(len(s.venue.snapshot()["orders_seen"]) == 0, "the halted seat quoted after the reload")
        sc.note(f"halted preserved: config applied; halted={after.get('halted')} orders=0")
        sc.check(s.stop() == 0, "the engine did not exit 0")
    except Exception as error:  # noqa: BLE001
        sc.problems.append(f"{type(error).__name__}: {error}")
    finally:
        sc.close()
    return sc


def scenario_kill(binary: Path, work: Path):
    sc = Scenario(binary, work, "kill")
    try:
        # A tiny linked stop: a first order filled 5% above the mid marks the carried position at a loss above it, so
        # the loss latch trips on the next view and the kill-exit flattens through the venue's CLOSE path.
        sc.session = Session(binary, sc.work, sc.cfg, fill_first_order=True, fill_price=MID * 1.05)
        s = sc.session
        s.set_config(config_text(s.market.port, s.venue.port, sc.prefix, stop_mult=1.0e-5))
        s.start()
        tripped = s.wait_log("[HALTED] seat=up", 15.0)
        sc.check(tripped is not None, "the loss kill switch never tripped the HALTED latch")
        killed = s.wait_runtime(lambda state: state.get("kill_switch") is True and state.get("halted") is True, 12.0)
        sc.check(killed is not None and killed.get("kill_switch") is True,
                 "runtime kill_switch is not true after the loss fill")
        before = offline_harness.read_json(s.runtime) or {}
        sc.check(len(s.venue.snapshot()["closes_seen"]) >= 1, "the kill switch did not send its CLOSE exit")
        orders_before = len(s.venue.snapshot()["orders_seen"])
        text_b = config_text(s.market.port, s.venue.port, sc.prefix, n0=13.0, stop_mult=1.0e-5)
        s.reload_text(text_b, owner_go="OWNER-DRILL-KILL", intent="resize", mode="schedule")
        applied = s.wait_log("status=applied", 10.0)
        sc.check(applied is not None, "the reload was not applied after the kill switch tripped")
        after = s.wait_runtime(lambda state: abs(state.get("target_notional_usd", 0.0) - 13.0) < 1e-9, 10.0)
        sc.check(after is not None and abs(after.get("target_notional_usd", 0.0) - 13.0) < 1e-9,
                 "the config did not apply after the kill trip")
        sc.check(after is not None and after.get("kill_switch") is True, "the reload untripped the kill switch")
        sc.check(after is not None and after.get("halted") is True, "the reload cleared the kill HALTED latch")
        sc.check(after is not None and after.get("config_hash") != before.get("config_hash"),
                 "the reload did not change the config hash")
        time.sleep(0.6)  # give a view or two a chance to quote against the new clip if the latch were bypassed
        sc.check(len(s.venue.snapshot()["orders_seen"]) == orders_before,
                 "a new clip was quoted after the kill latch (opening orders must stay silent)")
        sc.note(f"kill preserved: kill_switch={after.get('kill_switch')} halted={after.get('halted')} "
                f"closes={len(s.venue.snapshot()['closes_seen'])}")
        sc.check(s.stop() == 0, "the engine did not exit 0")
    except Exception as error:  # noqa: BLE001
        sc.problems.append(f"{type(error).__name__}: {error}")
    finally:
        sc.close()
    return sc


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--binary", default=str(ROOT / "out/build/linux-debug/toy_quant"))
    parser.add_argument("--keep", action="store_true", help="keep the temporary work directory")
    parser.add_argument("--log", default="", help="write the drill's output to this file as well")
    parser.add_argument("--scenario", action="append", default=[], help="limit to one or more scenarios")
    args = parser.parse_args()
    binary = Path(args.binary)
    if not binary.is_file():
        print(f"[RELOAD-DRILL] verdict=fail reason=binary-missing path={binary}", flush=True)
        return 2
    work = Path(tempfile.mkdtemp(prefix="tq-reload-drill-"))
    print(f"[RELOAD-DRILL] binary={binary} work={work}", flush=True)
    scenarios = [("main", scenario_main), ("adapter", scenario_adapter), ("halted", scenario_halted),
                 ("kill", scenario_kill)]
    if args.scenario:
        scenarios = [(name, fn) for name, fn in scenarios if name in args.scenario]
    results = []
    try:
        for name, fn in scenarios:
            print(f"[RELOAD-DRILL] scenario={name}", flush=True)
            result = fn(binary, work)
            results.append(result)
            for problem in result.problems:
                print(f"  [{name}] PROBLEM: {problem}", flush=True)
    finally:
        if not args.keep:
            shutil.rmtree(work, ignore_errors=True)
    failures = [f"{sc.name}: {problem}" for sc in results for problem in sc.problems]
    verdict = "pass" if not failures else "fail"
    line = (f"[RELOAD-DRILL] verdict={verdict} scenarios={len(results)} "
            f"problems={len(failures)} " + " ".join(f"{sc.name}={'ok' if not sc.problems else 'fail'}" for sc in results))
    print(line, flush=True)
    if args.log:
        Path(args.log).write_text("\n".join([f"[{sc.name}] {n}" for sc in results for n in sc.notes]
                                            + [f"[{sc.name}] PROBLEM: {p}" for sc in results for p in sc.problems]
                                            + [line]) + "\n")
    return 0 if not failures else 1


if __name__ == "__main__":
    sys.exit(main())
