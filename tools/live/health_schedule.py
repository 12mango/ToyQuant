#!/usr/bin/env python3
"""The health comparison: a seat's runtime state JSON against the schedule it should be running at an instant.

Phase 5a's S5 consumer. The engine writes `--runtime-json` at the heartbeat and every transition; this tool reads one
file, resolves the expected regime from the seat's live yaml at a clock, and prints one verdict line -- the schedule's
identity (hash and rows), the regime and parameters, the position and the halted latch. A mismatch names the field.

  python3 tools/live/health_schedule.py --state /run/toyquant/runtime-nes.json --config /etc/toyquant/live-nes.yaml
  python3 tools/live/health_schedule.py ... --now 09:05 --json
"""
from __future__ import annotations

import argparse
import datetime as dt
import hashlib
import json
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import live_config  # noqa: E402


def schedule_rows(config: Path) -> list[tuple[int, int, str, str, str, str, str]]:
    values = live_config.parse(config.read_text(), str(config))
    if not any(section == "schedule" for section, _ in values):
        # A windowed seat (`ws_seconds` plus the window timers) carries no schedule table: that is a state the caller
        # reports, not an error. Measured 2026-12-09 15:01Z, `--ops status --seat dna` printed an uncaught
        # `ValueError: schedule: the block is empty` because this called `live_config.schedule_rows` unconditionally,
        # which made the tool's own `if not rows` branch unreachable for the DNA/OL shape.
        return []
    return live_config.schedule_rows(values)


def expected_at(rows, minute: int):
    for start, stop, mode, clip, cap, spread, skew in rows:
        if start <= minute < stop:
            return {"mode": mode, "order_size": int(clip), "inventory_limit": int(cap),
                    "spread_ticks": float(spread), "skew_bps": float(skew), "window": f"{start // 60:02d}:{start % 60:02d}-{stop // 60:02d}:{stop % 60:02d}"}
    return None


def parse_schedule_rows(serialized: str, fallback: list) -> list:
    """The sidecar's `schedule=` text as the reader's row list, or `fallback` when it does not parse."""
    rows = []
    for part in serialized.split(";"):
        fields = part.strip().split(",")
        if len(fields) != 6:
            raise ValueError(f"row {part!r} is not start-stop,mode,clip,cap,spread,skew")
        start, stop = fields[0].split("-")
        sh, sm = start.split(":")
        eh, em = stop.split(":")
        rows.append((int(sh) * 60 + int(sm), int(eh) * 60 + int(em), fields[1], int(fields[2]), int(fields[3]),
                     float(fields[4]), float(fields[5])))
    return rows or fallback


def config_hash(rows) -> str:
    text = ";".join(f"{s // 60:02d}:{s % 60:02d}-{e // 60:02d}:{e % 60:02d},{m},{c},{k},{sp},{sk}"
                    for s, e, m, c, k, sp, sk in rows)
    return hashlib.sha256(text.encode()).hexdigest()


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--state", required=True, help="the runtime state JSON the engine wrote")
    ap.add_argument("--config", required=True, help="the seat's live yaml")
    ap.add_argument("--now", default="", help="the UTC clock to compare at, HH:MM (default: the state's last event)")
    ap.add_argument("--json", action="store_true", help="print the verdict as JSON")
    ap.add_argument("--lock-dir", default="/var/lib/toyquant",
                    help="where the HALTED lock of the day lives (default /var/lib/toyquant)")
    ap.add_argument("--seat", default="",
                    help="the seat (default: the state file name runtime-<seat>.json)")
    ap.add_argument("--sidecar", default="",
                    help="the SIGHUP sidecar the engine last took (default: <lock-dir>/schedule-<seat>.txt); the patrol's "
                         "degraded table must be accepted there rather than read as a stale reload")
    args = ap.parse_args()
    state = json.loads(Path(args.state).read_text())
    rows = schedule_rows(Path(args.config))
    if not rows:
        print("health_schedule: the config carries no schedule to compare with")
        return 2
    if args.now:
        hour, _, minute = args.now.partition(":")
        minute_of_day = int(hour) * 60 + int(minute or 0)
        clock = f"{minute_of_day // 60:02d}:{minute_of_day % 60:02d}"
    else:
        last_ms = int(state.get("last_event_utc_ms", 0))
        minute_of_day = (last_ms // 60_000) % 1_440
        clock = dt.datetime.fromtimestamp(last_ms / 1000, dt.timezone.utc).strftime("%H:%M")
    # The HALTED lock (S3): the day's lock and the in-memory latch must agree. A lock the engine has not taken is a
    # restart that will halt on its next start; a latch without a lock is a trip whose write failed. While the lock
    # stands the expected regime is `halted`, whatever the row says, and the row's parameters are moot.
    seat = args.seat or (Path(args.state).stem[len("runtime-"):] if Path(args.state).stem.startswith("runtime-") else "")
    lock_present = False
    lock_path = ""
    if seat:
        last_ms = int(state.get("last_event_utc_ms", 0))
        day = dt.datetime.fromtimestamp(last_ms / 1000, dt.timezone.utc).strftime("%Y%m%d") if last_ms > 0 else ""
        lock_path = str(Path(args.lock_dir) / f"halted-{seat}-{day}.lock")
        lock_present = bool(day) and Path(lock_path).exists()
    # The engine runs the operator's table (the config) or, during a control-plane degrade, the patrol's sidecar table.
    # Whichever hash the state reports, that is the table the engine took: a sidecar whose hash matches the state is
    # accepted and its rows are what the regime is checked against; otherwise the config's rows are the expectation.
    sidecar_path = Path(args.sidecar) if args.sidecar else (Path(args.lock_dir) / f"schedule-{seat}.txt" if seat else Path())
    taken_rows = rows
    sidecar_hash = ""
    sidecar_problems = []
    if sidecar_path and sidecar_path.exists():
        text = sidecar_path.read_text()
        sidecar_rows_text = ""
        for line in text.splitlines():
            if line.startswith("hash="):
                sidecar_hash = line[5:].strip()
            elif line.startswith("schedule="):
                sidecar_rows_text = line[9:].strip()
        if sidecar_hash and state.get("schedule_hash") == sidecar_hash:
            try:
                taken_rows = parse_schedule_rows(sidecar_rows_text, rows)
            except Exception as error:  # noqa: BLE001 -- a sidecar the reader cannot parse is a mismatch
                sidecar_problems.append(f"the sidecar {sidecar_path} does not parse: {error}")
    expected = expected_at(taken_rows, minute_of_day)
    # The adapter's local session order cap latch is a runtime fact beside the schedule, not a second schedule: it is
    # reported here and checked for internal consistency, while the guard's runtime-cap check is what alarms on it
    # (2026-12-18). A consistent latch therefore leaves the schedule verdict OK and makes `adapter_cap=True` visible.
    adapter_cap = bool(state.get("adapter_cap", False))
    orders_sent = int(state.get("orders_sent", 0) or 0)
    max_orders = int(state.get("max_orders", 0) or 0)
    refused_by_adapter = state.get("refused_by_adapter")
    # The active_l2 warmup's progress (2026-12-26): a warming seat is not a schedule mismatch, but it must not read as
    # a quoting seat either. An older runtime file has no such keys: absent reads as not warming and 0/0.
    strategy_warming = bool(state.get("strategy_warming", False))
    warmup_trades_seen = state.get("warmup_trades_seen", 0)
    warmup_trades_needed = state.get("warmup_trades_needed", 0)
    warmup_views_seen = state.get("warmup_views_seen", 0)
    warmup_views_needed = state.get("warmup_views_needed", 0)
    problems = list(sidecar_problems)
    if adapter_cap and not (max_orders > 0 and orders_sent >= max_orders):
        problems.append(f"adapter_cap is set while orders_sent={orders_sent} max_orders={max_orders} does not show "
                        "a spent session cap")
    if bool(state.get("halted")) != lock_present:
        problems.append(f"halted {bool(state.get('halted'))} != the day's lock {lock_path or '(no seat)'}"
                        " (a restart has not taken the lock, or the trip's lock write failed)")
    if lock_present:
        if state.get("regime") != "halted":
            problems.append(f"regime {state.get('regime')} != halted while {lock_path} stands")
    elif expected is None:
        problems.append(f"no schedule row covers {clock}")
    else:
        if state.get("regime") != expected["mode"]:
            problems.append(f"regime {state.get('regime')} != {expected['mode']} ({expected['window']})")
        for key in ("order_size", "inventory_limit", "spread_ticks", "skew_bps"):
            if key in state and abs(float(state[key]) - float(expected[key])) > 1e-9:
                problems.append(f"{key} {state[key]} != {expected[key]}")
    if state.get("schedule_hash") and state["schedule_hash"] not in (config_hash(rows), sidecar_hash):
        problems.append("schedule_hash does not match the config (a reload the engine has not taken)")
    if int(state.get("schedule_rows", 0)) != len(taken_rows):
        problems.append(f"schedule_rows {state.get('schedule_rows')} != {len(taken_rows)}")
    verdict = {"clock": clock, "ok": not problems, "problems": problems, "halted_lock": lock_path or None,
               "expected": expected, "regime": state.get("regime"),
               "position_units": state.get("position_units"), "halted": bool(state.get("halted")),
               "adapter_cap": adapter_cap, "orders_sent": orders_sent, "max_orders": max_orders,
               "refused_by_adapter": refused_by_adapter,
               "strategy_warming": strategy_warming,
               "warmup_trades_seen": warmup_trades_seen, "warmup_trades_needed": warmup_trades_needed,
               "warmup_views_seen": warmup_views_seen, "warmup_views_needed": warmup_views_needed}
    if args.json:
        print(json.dumps(verdict))
    elif problems:
        print("health_schedule: MISMATCH at " + clock + ": " + "; ".join(problems))
    else:
        print(f"health_schedule: OK at {clock} regime={state.get('regime')} position={state.get('position_units')} "
              f"halted={bool(state.get('halted'))} adapter_cap={adapter_cap} orders_sent={orders_sent} "
              f"max_orders={max_orders} strategy_warming={1 if strategy_warming else 0} "
              f"warmup_trades={warmup_trades_seen}/{warmup_trades_needed} "
              f"warmup_views={warmup_views_seen}/{warmup_views_needed}")
    return 0 if not problems else 1


def self_test() -> int:
    import tempfile
    config = """link:
  market_endpoint: 127.0.0.1:8767
engine:
  symbol: NES-USDT-SWAP
  strategy: active_l2
schedule:
  r1: "00:00-06:00 standby 0 0 3 0"
  r2: "06:00-09:00 active 10000000 190000000 3 0"
  r3: "09:00-18:00 standby 0 0 3 0"
  r4: "18:00-21:00 active 10000000 190000000 3 0"
  r5: "21:00-24:00 standby 0 0 3 0"
"""
    with tempfile.TemporaryDirectory() as tmp:
        cfg = Path(tmp) / "live.yaml"
        cfg.write_text(config)
        rows = schedule_rows(cfg)
        assert len(rows) == 5
        # A windowed seat (ws_seconds + the window timer) has no schedule block: the tool reports that as a state, not
        # as the `schedule: the block is empty` exception the 2026-12-09 15:01Z DNA status read raised.
        windowed = Path(tmp) / "windowed.yaml"
        windowed.write_text("link:\n  market_endpoint: 127.0.0.1:8775\nengine:\n  symbol: DNA-USDT-SWAP\n"
                            "  strategy: active_l2\n  ws_seconds: 21600\n")
        assert schedule_rows(windowed) == []
        state = {"regime": "active", "order_size": 10000000, "inventory_limit": 190000000,
                 "spread_ticks": 3.0, "skew_bps": 0.0, "last_event_utc_ms": 1793610038691,
                 "schedule_hash": config_hash(rows), "schedule_rows": 5, "position_units": 0,
                 "halted": False}
        st = Path(tmp) / "runtime-nes.json"
        st.write_text(json.dumps(state))
        # 1793610038691 is 2026-11-02T09:00:38Z: the 09:00 row is standby, so the state's "active" must be a mismatch.
        assert expected_at(rows, (1793610038691 // 60000) % 1440)["mode"] == "standby"
        state["regime"] = "standby"
        st.write_text(json.dumps(state))
        assert expected_at(rows, 60)["mode"] == "standby"
        # The HALTED lock: a lock for the day with a non-halted state is a mismatch; with the latch set it agrees.
        local_day = dt.datetime.fromtimestamp(1793610038691 / 1000, dt.timezone.utc).strftime("%Y%m%d")
        lock = Path(tmp) / f"halted-nes-{local_day}.lock"
        lock.write_text("kill switch\n")
        assert lock.exists()
        import subprocess
        run = lambda: subprocess.run([sys.executable, str(Path(__file__).resolve()), "--state", str(st),
                                      "--config", str(cfg), "--now", "09:05", "--lock-dir", tmp],
                                     capture_output=True, text=True)
        # The state says not halted while the day's lock stands: a mismatch through main().
        state["halted"] = False
        st.write_text(json.dumps(state))
        result = run()
        assert result.returncode == 1 and "halted" in result.stdout, result.stdout
        # The latch agrees with the lock: the verdict is clean (the engine renames the regime to `halted`).
        state["halted"] = True
        state["regime"] = "halted"
        st.write_text(json.dumps(state))
        assert run().returncode == 0, run().stdout
        # The patrol's degraded table: a sidecar whose hash matches the state is the table the engine took, and the regime
        # is checked against it. At 07:05 the config says active and the degraded sidecar says standby. The day's lock is
        # removed first: the previous case left the killed seat's lock on disk.
        lock.unlink()
        state["halted"] = False
        state["regime"] = "standby"
        degraded = ("00:00-06:00,standby,0,0,3,0;06:00-09:00,standby,0,0,3,0;09:00-18:00,standby,0,0,3,0;"
                    "18:00-21:00,active,10000000,190000000,3,0;21:00-24:00,standby,0,0,3,0")
        import hashlib
        sidecar = Path(tmp) / "schedule-nes.txt"
        digest = hashlib.sha256(degraded.encode()).hexdigest()
        sidecar.write_text(f"hash={digest}\nrows=5\napply=now\nschedule={degraded}\n")
        # The engine applied the degraded row: the state carries that row's mode and parameters, not the active ones.
        state.update({"schedule_hash": digest, "regime": "standby", "order_size": 0, "inventory_limit": 0,
                      "spread_ticks": 3.0, "skew_bps": 0.0})
        st.write_text(json.dumps(state))
        at_0705 = lambda: subprocess.run([sys.executable, str(Path(__file__).resolve()), "--state", str(st),
                                          "--config", str(cfg), "--now", "07:05", "--lock-dir", tmp],
                                         capture_output=True, text=True)
        assert at_0705().returncode == 0, at_0705().stdout + at_0705().stderr
        # A sidecar the state does not name is not a take: the config's active row is the expectation, so the state's
        # standby at 07:05 is a mismatch (and the hash names neither table).
        sidecar.write_text(f"hash=not-the-states\nrows=5\napply=now\nschedule={degraded}\n")
        result = at_0705()
        assert result.returncode == 1 and "schedule_hash" in result.stdout, result.stdout
        # The adapter cap latch is reported as a runtime fact beside the schedule, not a schedule mismatch: a consistent
        # latch (orders_sent >= max_orders) leaves the verdict OK and prints adapter_cap=True; an inconsistent latch
        # (orders_sent below its own budget) is a problem. 2026-12-18: the guard reads the latch from the runtime JSON.
        carry = dict(state)
        carry.update({"halted": False, "regime": "active", "order_size": 10000000, "inventory_limit": 190000000,
                      "spread_ticks": 3.0, "skew_bps": 0.0, "schedule_hash": config_hash(rows), "schedule_rows": 5,
                      "adapter_cap": True, "orders_sent": 20000, "max_orders": 20000, "refused_by_adapter": 0})
        carry_state = Path(tmp) / "runtime-nes2.json"
        carry_state.write_text(json.dumps(carry))
        at_cap = lambda: subprocess.run([sys.executable, str(Path(__file__).resolve()), "--state", str(carry_state),
                                         "--config", str(cfg), "--now", "07:05", "--lock-dir", tmp],
                                        capture_output=True, text=True)
        result = at_cap()
        assert result.returncode == 0 and "adapter_cap=True orders_sent=20000 max_orders=20000" in result.stdout, \
            result.stdout
        carry["orders_sent"] = 1
        carry_state.write_text(json.dumps(carry))
        result = at_cap()
        assert result.returncode == 1 and "adapter_cap is set" in result.stdout, result.stdout
        # The active_l2 warmup (2026-12-26): a warming seat is consistent with its schedule row (OK), and the read
        # names it rather than letting it look like a quoting seat with orders_sent=0. An older runtime file without
        # the keys prints 0 and 0/0, not an error.
        warm = dict(carry)
        warm.update({"orders_sent": 0, "max_orders": 20000, "adapter_cap": False, "refused_by_adapter": 0,
                     "strategy_warming": True, "warmup_trades_seen": 3, "warmup_trades_needed": 16,
                     "warmup_views_seen": 2, "warmup_views_needed": 2})
        warm_state = Path(tmp) / "runtime-nes3.json"
        warm_state.write_text(json.dumps(warm))
        at_warm = lambda: subprocess.run([sys.executable, str(Path(__file__).resolve()), "--state", str(warm_state),
                                          "--config", str(cfg), "--now", "07:05", "--lock-dir", tmp],
                                         capture_output=True, text=True)
        result = at_warm()
        assert result.returncode == 0, result.stdout
        assert "strategy_warming=1 warmup_trades=3/16 warmup_views=2/2" in result.stdout, result.stdout
        legacy = {key: value for key, value in carry.items() if not key.startswith(("strategy_warming", "warmup_"))}
        legacy.update({"orders_sent": 0, "max_orders": 20000, "adapter_cap": False, "refused_by_adapter": 0})
        legacy_state = Path(tmp) / "runtime-nes4.json"
        legacy_state.write_text(json.dumps(legacy))
        at_legacy = lambda: subprocess.run([sys.executable, str(Path(__file__).resolve()), "--state", str(legacy_state),
                                            "--config", str(cfg), "--now", "07:05", "--lock-dir", tmp],
                                           capture_output=True, text=True)
        result = at_legacy()
        assert result.returncode == 0 and "strategy_warming=0 warmup_trades=0/0 warmup_views=0/0" in result.stdout, \
            result.stdout
    print("health_schedule self-test OK (the tiling, the expected row, the hash, the mismatch, the adapter-cap latch, "
          "the warmup read)")
    return 0


if __name__ == "__main__":
    sys.exit(self_test() if "--self-test" in sys.argv else main())
