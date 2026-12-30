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


def row_dict(row) -> dict:
    start, stop, mode, clip, cap, spread, skew = row
    return {"mode": mode, "order_size": int(clip), "inventory_limit": int(cap),
            "spread_ticks": float(spread), "skew_bps": float(skew),
            "window": f"{start // 60:02d}:{start % 60:02d}-{stop // 60:02d}:{stop % 60:02d}"}


def compare_keys(mode: str) -> tuple[str, ...]:
    """The row parameters the runtime state is compared on, per row mode.

    `order_size`, `inventory_limit` and `spread_ticks` are the row's own values in every mode. `skew_bps` is different:
    the runtime state reports `strategy_.as_skew_bps()` (the strategy's effective A-S skew, which with `as_skew_steady`
    is the profile's steady `as_skew_bps`), while a standby row in every profile carries the standby zeros (`...,3,0`).
    In standby the seat is not quoting, so the row's skew is moot and comparing the strategy's steady skew with the
    standby row's 0 is a false mismatch. Measured 2026-12-29 06:00-06:51Z: the venue calendar closed copy-trading
    maintenance (08:00-08:20Z, 120-min lead) and gate_patrol degraded UP and AEON to standby rows (skew 0); the engine
    kept its steady A-S skew 10, the guard read `health_schedule: MISMATCH ... skew_bps 10 != 0.0` on every tick and
    mailed six false GUARD alarms. An active row still compares all four parameters, so a real skew drift is caught.
    """
    if mode == "standby":
        return ("order_size", "inventory_limit", "spread_ticks")
    return ("order_size", "inventory_limit", "spread_ticks", "skew_bps")


def row_matches(state, row) -> bool:
    """Whether the runtime state carries this schedule row's mode and its compared parameters."""
    want = row if isinstance(row, dict) else row_dict(row)
    if str(state.get("regime")) != want["mode"]:
        return False
    for key in compare_keys(want["mode"]):
        if key in state:
            try:
                if abs(float(state[key]) - float(want[key])) > 1e-9:
                    return False
            except (TypeError, ValueError):
                return False
    return True


def boundary_grace(rows, now_s: int, grace_s: float, state):
    """An adjacent schedule row the runtime matches within `grace_s` seconds of a row boundary, or None.

    The engine applies a schedule row at a market view after the boundary, so a guard read in the last seconds before a
    boundary can still see the previous row (or the first seconds after it can still see the row being replaced): on
    2026-12-27 00:00:50Z the guard read UP's runtime in the active row 10 s before the 00:01 standby->active boundary,
    while the engine's active->standby transition landed at 00:00:59.708Z; the guard's 45 s retry re-read at 00:00:50 and
    failed, mailing one alert. A runtime matching the row on the other side of a boundary within `grace_s` is that
    transition race, not a stalled seat. Outside the grace -- or with any parameter different from the adjacent row --
    the mismatch stands (fail closed). `rows` is the table the engine took (config or matching sidecar).
    """
    if grace_s <= 0 or not rows:
        return None
    ordered = sorted(rows, key=lambda r: r[0])
    for i, row in enumerate(ordered):
        boundary_s = row[0] * 60
        prev_row = ordered[i - 1] if i > 0 else ordered[-1]
        # At/after the boundary the engine may still be finishing the previous row (no longer than grace_s).
        if 0 <= now_s - boundary_s <= grace_s and row_matches(state, prev_row):
            return {"row": row_dict(prev_row), "relation": "previous",
                    "boundary": f"{boundary_s // 3600:02d}:{boundary_s % 3600 // 60:02d}",
                    "distance_s": now_s - boundary_s, "grace_s": grace_s}
        # Before the boundary the engine may already have applied the next row (no earlier than grace_s).
        if 0 < boundary_s - now_s <= grace_s and row_matches(state, row):
            return {"row": row_dict(row), "relation": "next",
                    "boundary": f"{boundary_s // 3600:02d}:{boundary_s % 3600 // 60:02d}",
                    "distance_s": boundary_s - now_s, "grace_s": grace_s}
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


# Phase 2 (lane B, V2 §2.2): the runtime JSON's hot-config fields are cross-checked against the v2 sidecar (when the
# engine took it) or the tracked config yaml. A reload that changed memory but not the runtime JSON, or vice versa,
# names the differing field here.
HOT_COMPARE_KEYS = ("target_notional_usd", "usd_cap_k", "kill_switch_loss_usd", "max_exposure_usd",
                    "refresh_price_bps", "refresh_price_ticks", "as_skew_bps", "skew_limit", "linear_skew_off",
                    "as_skew_steady", "as_skew_vol_scale_ref_bps", "as_skew_inward_round")
HOT_INT_KEYS = frozenset(("refresh_price_ticks", "skew_limit"))
HOT_BOOL_KEYS = frozenset(("linear_skew_off", "as_skew_steady", "as_skew_inward_round"))


def _hot_value(key, value):
    if key in HOT_BOOL_KEYS:
        if isinstance(value, bool):
            return value
        return str(value).strip().lower() in ("true", "1", "yes", "on")
    if key in HOT_INT_KEYS:
        return int(float(str(value).strip()))
    return float(str(value).strip())


def hot_problems(state, expected_fields, source_label: str) -> list[str]:
    """Field mismatches between the runtime JSON and the expected hot config (a sidecar's or the yaml's)."""
    problems = []
    for key in HOT_COMPARE_KEYS:
        if key not in state or key not in expected_fields:
            continue
        try:
            got = _hot_value(key, state[key])
            want = _hot_value(key, expected_fields[key])
        except (TypeError, ValueError):
            problems.append(f"{key} {state.get(key)!r} is not comparable with {expected_fields.get(key)!r}")
            continue
        if key in HOT_BOOL_KEYS:
            if got != want:
                problems.append(f"{key} {got} != {want} ({source_label})")
        elif abs(float(got) - float(want)) > 1e-6:
            problems.append(f"{key} {got} != {want} ({source_label})")
    return problems


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--state", required=True, help="the runtime state JSON the engine wrote")
    ap.add_argument("--config", required=True, help="the seat's live yaml")
    ap.add_argument("--now", default="", help="the UTC clock to compare at, HH:MM or HH:MM:SS (default: the state's last event)")
    ap.add_argument("--boundary-grace-s", type=float, default=15.0,
                    help="seconds either side of a schedule boundary in which a runtime matching the adjacent row is a "
                         "transition race, not a mismatch (default 15, 0 = no grace; the guard passes its own value)")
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
        parts = args.now.split(":")
        if len(parts) not in (2, 3):
            raise SystemExit("health_schedule: --now must be HH:MM or HH:MM:SS")
        try:
            hour, minute = int(parts[0]), int(parts[1])
            second = int(parts[2]) if len(parts) == 3 else 0
        except ValueError:
            raise SystemExit("health_schedule: --now must be HH:MM or HH:MM:SS")
        if not ((0 <= hour < 24) and (0 <= minute < 60) and (0 <= second < 60)):
            raise SystemExit("health_schedule: --now must be HH:MM or HH:MM:SS in 00:00-23:59:59")
        now_s = hour * 3600 + minute * 60 + second
        minute_of_day = now_s // 60
        clock = f"{hour:02d}:{minute:02d}"
    else:
        last_ms = int(state.get("last_event_utc_ms", 0))
        now_s = (last_ms // 1000) % 86_400
        minute_of_day = now_s // 60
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
    sidecar_version = 0
    sidecar_config_hash = ""
    sidecar_fields = {}
    if sidecar_path and sidecar_path.exists():
        text = sidecar_path.read_text()
        sidecar_rows_text = ""
        sidecar_lines = {}
        for line in text.splitlines():
            if not line or line.startswith("#") or "=" not in line:
                continue
            key, _, value = line.partition("=")
            sidecar_lines[key] = value
        sidecar_version = int(sidecar_lines.get("version", "1") or "1") if sidecar_lines.get("version", "1").isdigit() else 0
        if sidecar_version == 2:
            # v2 complete hot snapshot: the schedule hash and config hash both identify what the engine should have.
            sidecar_hash = sidecar_lines.get("schedule_hash", "").strip()
            sidecar_config_hash = sidecar_lines.get("config_hash", "").strip()
            sidecar_rows_text = sidecar_lines.get("schedule", "").strip()
            sidecar_fields = sidecar_lines
        else:
            sidecar_hash = sidecar_lines.get("hash", "").strip()
            sidecar_rows_text = sidecar_lines.get("schedule", "").strip()
        if sidecar_hash and state.get("schedule_hash") == sidecar_hash:
            try:
                taken_rows = parse_schedule_rows(sidecar_rows_text, rows)
            except Exception as error:  # noqa: BLE001 -- a sidecar the reader cannot parse is a mismatch
                sidecar_problems.append(f"the sidecar {sidecar_path} does not parse: {error}")
    expected = expected_at(taken_rows, minute_of_day)
    # Phase 3 (stateless Exchange-SSOT start): an adopted over-bound position held under `adopt_over_cap: drain` runs
    # closing-side-only (ReduceOnly) across every schedule row, with the row's own clip/cap/spread still in force; the
    # row's mode is therefore not the expected regime and the hold is. A fixed hold has no boundary transition race.
    adopted_drain = bool(state.get("adopted_drain", False))
    if adopted_drain and expected is not None:
        expected = dict(expected, mode="reduce_only", adopted_drain=True)
    # A boundary transition race (2026-12-27): a runtime that matches the adjacent row within the grace is not a
    # stalled seat; the old HALTED lock path and a mismatched parameter still fail closed.
    grace = None
    if not lock_present and not adopted_drain and expected is not None and not row_matches(state, expected):
        grace = boundary_grace(taken_rows, now_s, args.boundary_grace_s, state)
    # The adapter's local session order cap latch is a runtime fact beside the schedule, not a second schedule: it is
    # reported here and checked for internal consistency, while the guard's runtime-cap check is what alarms on it
    # (2026-12-18). A consistent latch therefore leaves the schedule verdict OK and makes `adapter_cap=True` visible.
    adapter_cap = bool(state.get("adapter_cap", False))
    orders_sent = int(state.get("orders_sent", 0) or 0)
    max_orders = int(state.get("max_orders", 0) or 0)
    refused_by_adapter = state.get("refused_by_adapter")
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
    elif grace is not None:
        pass  # the runtime matches the adjacent row within the boundary grace: a transition race, not a mismatch
    else:
        if state.get("regime") != expected["mode"]:
            problems.append(f"regime {state.get('regime')} != {expected['mode']} ({expected['window']})")
        # The adopted drain is a hold, not a quoting mode: the row's clip/cap/spread still bind, while skew is compared
        # as in standby (the strategy's steady A-S skew is not the row's value and the seat is not adding).
        compared = ("order_size", "inventory_limit", "spread_ticks") if expected.get("adopted_drain") \
            else compare_keys(expected["mode"])
        for key in compared:
            if key in state and abs(float(state[key]) - float(expected[key])) > 1e-9:
                problems.append(f"{key} {state[key]} != {expected[key]}")
    if state.get("schedule_hash") and state["schedule_hash"] not in (config_hash(rows), sidecar_hash):
        problems.append("schedule_hash does not match the config (a reload the engine has not taken)")
    if int(state.get("schedule_rows", 0)) != len(taken_rows):
        problems.append(f"schedule_rows {state.get('schedule_rows')} != {len(taken_rows)}")
    # Phase 2 (V2 §2.2): the runtime JSON's hot fields against the v2 sidecar that was taken, or the tracked config
    # when no v2 sidecar was taken. A reload that changed memory but not the runtime JSON names the differing field.
    expected_hot = None
    expected_hot_hash = ""
    try:
        config_values = live_config.parse(Path(args.config).read_text(), args.config)
        if any(section == "window_overrides" for section, _ in config_values):
            # The engine resolves window overrides at its own start clock, so the file as written is not the config
            # the process holds; its config_hash cannot be compared against this yaml (a v2 sidecar still can).
            expected_hot = None
        else:
            expected_hot = live_config.hot_snapshot(config_values)
            expected_hot_hash = live_config.hot_config_hash(expected_hot)
    except (OSError, ValueError):
        expected_hot = None
    state_config_hash = str(state.get("config_hash", "") or "")
    state_mode = str(state.get("mode", "") or "")
    sidecar_taken = bool(sidecar_hash and state.get("schedule_hash") == sidecar_hash)
    if state_config_hash and sidecar_version == 2 and sidecar_taken and sidecar_fields:
        if sidecar_config_hash and state_config_hash == sidecar_config_hash:
            problems.extend(hot_problems(state, sidecar_fields, f"the v2 sidecar {sidecar_path}"))
            want_mode = sidecar_fields.get("mode", "schedule")
            if state_mode and state_mode != want_mode:
                problems.append(f"mode {state_mode} != {want_mode} (the v2 sidecar)")
        elif sidecar_config_hash and state_config_hash != sidecar_config_hash:
            problems.append("config_hash does not match the sidecar (a reload the engine has not taken)")
    elif state_config_hash and expected_hot is not None:
        if sidecar_version == 1 and sidecar_taken:
            # A v1 patrol/degrade sidecar changes only the schedule table; the hot scalars stay the config's.
            problems.extend(hot_problems(state, expected_hot, "the config"))
        elif state_config_hash != expected_hot_hash:
            problems.append("config_hash does not match the config (a reload the engine has not taken)")
        else:
            problems.extend(hot_problems(state, expected_hot, "the config"))
    # The drain invariant's own consistency: an explicit drain never clears itself, and a derived drain names its cause.
    drain = state.get("drain")
    drain_reason = state.get("drain_reason")
    if drain is not None:
        if bool(drain) and str(drain_reason or "none") == "none":
            problems.append("drain is set but drain_reason is none")
        if not bool(drain) and str(drain_reason or "none") != "none":
            problems.append(f"drain is false but drain_reason is {drain_reason}")
        if state_mode == "drain" and not bool(drain):
            problems.append("mode is drain but drain is false (an explicit drain never clears itself)")
        if str(drain_reason or "") == "mode" and state_mode != "drain":
            problems.append(f"drain_reason mode but mode is {state_mode!r} (explicit drain needs mode=drain)")
    # Phase 3 adoption markers: a carried window must not read as a flat start. `starting_position_mode` defaults to
    # flat for every older runtime file; an adopted one must carry the basis the report/verify read (mark, opening
    # equity, moment) and a confirmed `pending_at_start == 0`. `adopted_drain` is a venue-adopted hold only.
    starting_position_mode = str(state.get("starting_position_mode", "flat") or "flat")
    adopted_position_units = state.get("adopted_position_units")
    adoption_mark = state.get("adoption_mark")
    opening_equity_usd = state.get("opening_equity_usd")
    adopted_at_utc = str(state.get("adopted_at_utc", "") or "")
    pending_at_start = state.get("pending_at_start")
    if starting_position_mode not in ("flat", "venue-adopted"):
        problems.append(f"starting_position_mode {starting_position_mode!r} is not flat|venue-adopted")
    if adopted_drain and starting_position_mode != "venue-adopted":
        problems.append("adopted_drain is set while starting_position_mode is not venue-adopted")
    if starting_position_mode == "venue-adopted":
        missing = [name for name, value in (("adoption_mark", adoption_mark),
                                            ("opening_equity_usd", opening_equity_usd),
                                            ("adopted_at_utc", adopted_at_utc)) if not value]
        if missing:
            problems.append("starting_position_mode=venue-adopted but adoption markers are missing: " + ", ".join(missing))
        if not isinstance(pending_at_start, int) or pending_at_start != 0:
            problems.append(f"pending_at_start {pending_at_start!r} != 0: an adopted start confirms instrument pending 0")
    verdict = {"clock": clock, "ok": not problems, "problems": problems, "halted_lock": lock_path or None,
               "expected": expected, "regime": state.get("regime"),
               "position_units": state.get("position_units"), "halted": bool(state.get("halted")),
               "adapter_cap": adapter_cap, "orders_sent": orders_sent, "max_orders": max_orders,
               "refused_by_adapter": refused_by_adapter, "boundary_grace": grace,
               "config_hash": state_config_hash or None, "mode": state_mode or None,
               "drain": bool(drain) if drain is not None else None,
               "drain_reason": drain_reason, "reload_refusals": state.get("reload_refusals"),
               "sidecar_version": sidecar_version or None,
               "starting_position_mode": starting_position_mode,
               "adopted_position_units": adopted_position_units, "adoption_mark": adoption_mark,
               "opening_equity_usd": opening_equity_usd, "adopted_at_utc": adopted_at_utc,
               "pending_at_start": pending_at_start, "adopted_drain": adopted_drain}
    if args.json:
        print(json.dumps(verdict))
    elif problems:
        print("health_schedule: MISMATCH at " + clock + ": " + "; ".join(problems))
    else:
        grace_text = ""
        if grace is not None:
            when = "after" if grace["relation"] == "previous" else "before"
            grace_text = (f" boundary_grace={grace['relation']} row {grace['row']['window']}, "
                          f"{grace['distance_s']:g}s {when} boundary {grace['boundary']}, grace {grace['grace_s']:g}s")
        # The adoption markers print only for an adopted window, so every flat run's line stays byte-identical.
        adopted_text = ""
        if starting_position_mode == "venue-adopted":
            adopted_text = (f" starting_position=venue-adopted adopted_position_units={adopted_position_units} "
                            f"opening_equity_usd={opening_equity_usd} adoption_mark={adoption_mark} "
                            f"adopted_at_utc={adopted_at_utc} pending_at_start={pending_at_start}"
                            + (" mode=adopt-drain" if adopted_drain else ""))
        detail = ""
        if state_config_hash:
            detail += f" config_hash={state_config_hash[:12]}"
        if state_mode:
            detail += f" mode={state_mode} drain={'1' if drain else '0'}"
            if drain_reason:
                detail += f" drain_reason={drain_reason}"
        if "reload_refusals" in state:
            detail += f" reload_refusals={state['reload_refusals']}"
        print(f"health_schedule: OK at {clock} regime={state.get('regime')} position={state.get('position_units')} "
              f"halted={bool(state.get('halted'))} adapter_cap={adapter_cap} orders_sent={orders_sent} "
              f"max_orders={max_orders}{grace_text}{detail}{adopted_text}")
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
        # 2026-12-29 06:00-06:51Z: UP's profile carries `as_skew_steady` + `as_skew_bps: 10` and a day row skew 10; the
        # calendar maintenance degraded it to standby rows (skew 0) while the engine's runtime state still reported
        # `skew_bps: 10` (the strategy's steady A-S skew). That must be OK in standby; an active row still has to match
        # all four parameters (a real skew drift is caught).
        up_cfg = Path(tmp) / "live-up.yaml"
        up_cfg.write_text("link:\n  market_endpoint: 127.0.0.1:8765\nengine:\n  symbol: UP-USDT-SWAP\n"
                          "  strategy: active_l2\n"
                          "schedule:\n  boundary: \"00:00-00:01 standby 0 0 3 0\"\n"
                          "  day: \"00:01-24:00 active 100000000 500000000 3 10\"\n")
        up_rows = schedule_rows(up_cfg)
        up_degraded = "00:00-00:01,standby,0,0,3,0;00:01-24:00,standby,0,0,3,0"
        up_digest = hashlib.sha256(up_degraded.encode()).hexdigest()
        (Path(tmp) / "schedule-up.txt").write_text(
            f"hash={up_digest}\nrows=2\napply=now\nschedule={up_degraded}\n")
        up_state = Path(tmp) / "runtime-up.json"
        up_state.write_text(json.dumps({
            "regime": "standby", "order_size": 0, "inventory_limit": 0, "spread_ticks": 3.0, "skew_bps": 10.0,
            "schedule_hash": up_digest, "schedule_rows": 2, "position_units": 0, "halted": False,
            "last_event_utc_ms": 1798505040000}))
        up_run = lambda: subprocess.run([sys.executable, str(Path(__file__).resolve()), "--state", str(up_state),
                                         "--config", str(up_cfg), "--now", "07:05", "--lock-dir", tmp],
                                        capture_output=True, text=True)
        result = up_run()
        assert result.returncode == 0 and "regime=standby" in result.stdout, result.stdout + result.stderr
        # The standby row's own parameters still bind: wrong order_size is a mismatch even though skew is ignored.
        bad_size = json.loads(up_state.read_text())
        bad_size["order_size"] = 100000000
        up_state.write_text(json.dumps(bad_size))
        result = up_run()
        assert result.returncode == 1 and "order_size" in result.stdout, result.stdout
        # An active row compares skew: state active with skew 0 against the day row's 10 is a mismatch by name.
        (Path(tmp) / "schedule-up.txt").write_text(
            f"hash={config_hash(up_rows)}\nrows=2\nschedule=00:00-00:01,standby,0,0,3,0;00:01-24:00,active,100000000,500000000,3,10\n")
        active_bad = {"regime": "active", "order_size": 100000000, "inventory_limit": 500000000,
                      "spread_ticks": 3.0, "skew_bps": 0.0, "schedule_hash": config_hash(up_rows),
                      "schedule_rows": 2, "position_units": 0, "halted": False,
                      "last_event_utc_ms": 1798505040000}
        up_state.write_text(json.dumps(active_bad))
        result = up_run()
        assert result.returncode == 1 and "skew_bps 0.0 != 10.0" in result.stdout, result.stdout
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
        # --- boundary grace (2026-12-27): the 00:00:50Z guard read 10 s before the 00:01 boundary while the engine's
        # active->standby landed at 00:00:59.708Z. An adjacent-row match inside ±15 s of a boundary is a transition
        # race (OK, named); outside the grace, or with a parameter different from the adjacent row, the mismatch stands.
        allday = Path(tmp) / "live-allday.yaml"
        allday.write_text("link:\n  market_endpoint: 127.0.0.1:8765\nengine:\n  symbol: UP-USDT-SWAP\n"
                          "  strategy: active_l2\nschedule:\n  a1: \"00:00-00:01 standby 0 0 3 0\"\n"
                          "  a2: \"00:01-24:00 active 100000000 500000000 3 10\"\n")
        ad_rows = schedule_rows(allday)
        ad_active = {"regime": "active", "order_size": 100000000, "inventory_limit": 500000000,
                     "spread_ticks": 3.0, "skew_bps": 10.0, "halted": False, "position_units": 0,
                     "schedule_hash": config_hash(ad_rows), "schedule_rows": 2,
                     "last_event_utc_ms": 1798329650000}
        ad_standby = {"regime": "standby", "order_size": 0, "inventory_limit": 0, "spread_ticks": 3.0,
                      "skew_bps": 0.0, "halted": False, "position_units": 0,
                      "schedule_hash": config_hash(ad_rows), "schedule_rows": 2,
                      "last_event_utc_ms": 1798329660000}
        def at(clock, state_obj, config, *extra):
            path = Path(tmp) / "runtime-b.json"
            path.write_text(json.dumps(state_obj))
            return subprocess.run([sys.executable, str(Path(__file__).resolve()), "--state", str(path),
                                   "--config", str(config), "--now", clock, "--lock-dir", tmp, *extra],
                                  capture_output=True, text=True)
        # 00:00:50: active runtime 10 s before the 00:01 standby->active boundary -> next row (active) matches.
        r = at("00:00:50", ad_active, allday)
        assert r.returncode == 0 and "boundary_grace=next row 00:01-24:00, 10s before boundary 00:01, grace 15s" in r.stdout, r.stdout
        # 00:00:05: active runtime 5 s after the 00:00 boundary -> previous row (active 00:01-24:00) matches.
        r = at("00:00:05", ad_active, allday)
        assert r.returncode == 0 and "boundary_grace=previous row 00:01-24:00, 5s after boundary 00:00, grace 15s" in r.stdout, r.stdout
        # 00:00:20 is 20 s after 00:00 and 40 s before 00:01: outside the 15 s grace, fail closed.
        r = at("00:00:20", ad_active, allday)
        assert r.returncode == 1 and "MISMATCH at 00:00: regime active != standby" in r.stdout, r.stdout
        # Grace 0 disables the allowance (the pre-fix behaviour at 00:00:50).
        r = at("00:00:50", ad_active, allday, "--boundary-grace-s", "0")
        assert r.returncode == 1 and "MISMATCH at 00:00" in r.stdout, r.stdout
        # A parameter different from the adjacent row is not a transition race: fail closed inside the grace. (The
        # parameter is one the standby row compares; skew is compared on active rows only -- see the 2026-12-29 case
        # below, where the engine's steady A-S skew 10 is correct in standby.)
        bad = dict(ad_active, spread_ticks=9.0)
        r = at("00:00:50", bad, allday)
        assert r.returncode == 1 and "spread_ticks 9.0 != 3.0" in r.stdout, r.stdout
        # A wrong schedule hash is still a mismatch while the regime match is in grace (hash is checked independently).
        r = at("00:00:50", dict(ad_active, schedule_hash="not-the-hash"), allday)
        assert r.returncode == 1 and "schedule_hash does not match" in r.stdout, r.stdout
        # 00:01:10: a standby runtime 10 s after the 00:01 boundary -> previous row (standby 00:00-00:01) matches.
        r = at("00:01:10", ad_standby, allday)
        assert r.returncode == 0 and "boundary_grace=previous row 00:00-00:01, 10s after boundary 00:01, grace 15s" in r.stdout, r.stdout
        # 00:01:20: 20 s after the boundary, outside grace -> fail closed.
        r = at("00:01:20", ad_standby, allday)
        assert r.returncode == 1 and "MISMATCH at 00:01: regime standby != active" in r.stdout, r.stdout
        # Timer seat (NES): at 09:00 the 06:00-09:00 active row becomes standby. A standby runtime at 08:59:50 (10 s
        # before 09:00) matches the next row; at 08:59:20 (40 s before) it fails closed; a stale active runtime at
        # 09:00:10 (10 s after) matches the previous row, at 09:00:20 it fails closed; mid-row stays fail closed.
        timer_active = {"regime": "active", "order_size": 10000000, "inventory_limit": 190000000,
                        "spread_ticks": 3.0, "skew_bps": 0.0, "halted": False, "position_units": 0,
                        "schedule_hash": config_hash(rows), "schedule_rows": 5}
        timer_standby = {"regime": "standby", "order_size": 0, "inventory_limit": 0, "spread_ticks": 3.0,
                         "skew_bps": 0.0, "halted": False, "position_units": 0,
                         "schedule_hash": config_hash(rows), "schedule_rows": 5}
        r = at("08:59:50", timer_standby, cfg)
        assert r.returncode == 0 and "boundary_grace=next row 09:00-18:00, 10s before boundary 09:00, grace 15s" in r.stdout, r.stdout
        r = at("08:59:20", timer_standby, cfg)
        assert r.returncode == 1 and "MISMATCH at 08:59" in r.stdout, r.stdout
        r = at("09:00:10", timer_active, cfg)
        assert r.returncode == 0 and "boundary_grace=previous row 06:00-09:00, 10s after boundary 09:00, grace 15s" in r.stdout, r.stdout
        r = at("09:00:20", timer_active, cfg)
        assert r.returncode == 1 and "MISMATCH at 09:00" in r.stdout, r.stdout
        r = at("12:00", timer_active, cfg)
        assert r.returncode == 1 and "MISMATCH at 12:00: regime active != standby" in r.stdout, r.stdout
        # --- Phase 2 (lane B, V2 §2.2): a v2 sidecar + matching runtime hash/fields is accepted; a field that differs
        # from the sidecar, a mismatched config_hash, and an inconsistent drain/mode are named. ---
        v2_values = live_config.parse(allday.read_text(), str(allday))
        v2_snap = live_config.hot_snapshot(v2_values)
        v2_cfg_hash = live_config.hot_config_hash(v2_snap)
        v2_sched_hash = hashlib.sha256(v2_snap["schedule"].encode()).hexdigest()
        (Path(tmp) / "schedule-b.txt").write_text("\n".join([
            "version=2", "at=2026-12-31T01:05:00Z", "source=operator", "intent=resize", "owner_go=", "apply=now",
            f"config_hash={v2_cfg_hash}", f"schedule_hash={v2_sched_hash}",
            live_config.hot_canonical_payload(v2_snap).rstrip("\n")]) + "\n")
        v2_state = {
            "regime": "active", "order_size": 100000000, "inventory_limit": 500000000, "spread_ticks": 3.0,
            "skew_bps": 10.0, "halted": False, "position_units": 0,
            "schedule_hash": v2_sched_hash, "schedule_rows": 2, "last_event_utc_ms": 1798329650000,
            "config_hash": v2_cfg_hash, "config_version": 2, "last_reload_utc": "2026-12-31T01:05:00Z",
            "reload_refusals": 0, "mode": "schedule", "drain": False, "drain_reason": "none",
            "target_notional_usd": 0.0, "usd_cap_k": 0.0, "kill_switch_loss_usd": 0.0, "max_exposure_usd": 0.0,
            "refresh_price_bps": 0.0, "refresh_price_ticks": 2, "as_skew_bps": 0.0, "skew_limit": 0,
            "linear_skew_off": False, "as_skew_steady": False, "as_skew_vol_scale_ref_bps": 0.0,
            "as_skew_inward_round": False,
        }
        r = at("12:00", v2_state, allday)
        assert r.returncode == 0 and f"config_hash={v2_cfg_hash[:12]}" in r.stdout and \
            "mode=schedule drain=0 drain_reason=none reload_refusals=0" in r.stdout, r.stdout + r.stderr
        # The runtime's hot field disagrees with the v2 sidecar it says it took: the field is named.
        r = at("12:00", dict(v2_state, target_notional_usd=10.75), allday)
        assert r.returncode == 1 and "target_notional_usd 10.75 != 0.0" in r.stdout, r.stdout
        # The runtime names a config the sidecar does not: a reload the engine has not taken.
        r = at("12:00", dict(v2_state, config_hash="0" * 64), allday)
        assert r.returncode == 1 and "config_hash does not match the sidecar" in r.stdout, r.stdout
        # Drain consistency: an explicit mode=drain carries drain=true/drain_reason=mode (its own v2 snapshot, since
        # mode is part of the config hash); the reverse is a mismatch.
        drain_snap = dict(v2_snap)
        drain_snap["mode"] = "drain"
        drain_hash = live_config.hot_config_hash(drain_snap)
        drain_sidecar_text = (Path(tmp) / "schedule-b.txt").read_text().replace(
            f"config_hash={v2_cfg_hash}", f"config_hash={drain_hash}").replace("mode=schedule", "mode=drain")
        (Path(tmp) / "schedule-b-drain.txt").write_text(drain_sidecar_text)
        drain_state = dict(v2_state, config_hash=drain_hash, mode="drain", drain=True, drain_reason="mode")
        (Path(tmp) / "runtime-b.json").write_text(json.dumps(drain_state))
        r = subprocess.run([sys.executable, str(Path(__file__).resolve()), "--state",
                            str(Path(tmp) / "runtime-b.json"), "--config", str(allday), "--now", "12:00",
                            "--lock-dir", tmp, "--sidecar", str(Path(tmp) / "schedule-b-drain.txt")],
                           capture_output=True, text=True)
        assert r.returncode == 0 and "mode=drain drain=1 drain_reason=mode" in r.stdout, r.stdout
        # Restore the schedule-mode sidecar for the remaining cases.
        (Path(tmp) / "schedule-b.txt").write_text(drain_sidecar_text.replace(
            f"config_hash={drain_hash}", f"config_hash={v2_cfg_hash}").replace("mode=drain", "mode=schedule"))
        r = at("12:00", dict(v2_state, drain=True, drain_reason="none"), allday)
        assert r.returncode == 1 and "drain is set but drain_reason is none" in r.stdout, r.stdout
        r = at("12:00", dict(v2_state, mode="drain", drain=False, drain_reason="none"), allday)
        assert r.returncode == 1 and "mode is drain but drain is false" in r.stdout, r.stdout
        r = at("12:00", dict(v2_state, drain=True, drain_reason="mode"), allday)
        assert r.returncode == 1 and "drain_reason mode but mode is 'schedule'" in r.stdout, r.stdout
        # A derived over-cap drain is consistent under mode=schedule.
        r = at("12:00", dict(v2_state, drain=True, drain_reason="over_l_max"), allday)
        assert r.returncode == 0 and "drain=1 drain_reason=over_l_max" in r.stdout, r.stdout
        # --- Phase 3 adoption markers and adopted drain: an adopted window names its basis on the OK line; an
        # adopted over-bound hold (`adopted_drain`) expects `reduce_only` with the row's clip/cap/spread still binding;
        # a missing marker, a bad pending count or a hold on a non-adopted start is a mismatch, never a silent OK.
        adopted_base = {"regime": "active", "order_size": 10000000, "inventory_limit": 190000000,
                        "spread_ticks": 3.0, "skew_bps": 0.0, "halted": False, "position_units": 1000,
                        "schedule_hash": config_hash(rows), "schedule_rows": 5,
                        "starting_position_mode": "venue-adopted", "adopted_position_units": 1000,
                        "adoption_mark": 100.5, "opening_equity_usd": 1000.0,
                        "adopted_at_utc": "2026-12-31T00:00:05Z", "pending_at_start": 0, "adopted_drain": False}
        r = at("07:05", adopted_base, cfg)
        assert r.returncode == 0 and "starting_position=venue-adopted adopted_position_units=1000" in r.stdout, r.stdout
        assert "mode=adopt-drain" not in r.stdout, r.stdout
        # The adopted drain hold: ReduceOnly across an active row, the row's clip/cap/spread still compared.
        drain_state = dict(adopted_base, regime="reduce_only", adopted_drain=True)
        r = at("07:05", drain_state, cfg)
        assert r.returncode == 0 and "mode=adopt-drain" in r.stdout and "regime=reduce_only" in r.stdout, r.stdout
        r = at("07:05", dict(drain_state, order_size=1), cfg)
        assert r.returncode == 1 and "order_size 1 != 10000000" in r.stdout, r.stdout
        # A pending_at_start that is not 0, a missing adoption basis, and a drain on a flat start each fail closed.
        r = at("07:05", dict(adopted_base, pending_at_start=1), cfg)
        assert r.returncode == 1 and "pending_at_start" in r.stdout, r.stdout
        r = at("07:05", dict(adopted_base, opening_equity_usd=0.0), cfg)
        assert r.returncode == 1 and "adoption markers are missing" in r.stdout and "opening_equity_usd" in r.stdout, r.stdout
        r = at("07:05", dict(adopted_base, starting_position_mode="flat", adopted_drain=True), cfg)
        assert r.returncode == 1 and "adopted_drain is set while starting_position_mode is not venue-adopted" in r.stdout, r.stdout
        # A flat runtime (older file, no adoption keys at all) keeps the old OK line: no adoption suffix.
        flat_state = {k: v for k, v in adopted_base.items()
                      if k not in ("starting_position_mode", "adopted_position_units", "adoption_mark",
                                   "opening_equity_usd", "adopted_at_utc", "pending_at_start", "adopted_drain")}
        r = at("07:05", flat_state, cfg)
        assert r.returncode == 0 and "starting_position=" not in r.stdout, r.stdout
    print("health_schedule self-test OK (the tiling, the expected row, the hash, the mismatch, the adapter-cap latch, "
          "the boundary grace, the v2 hot-config cross-check, the adoption markers and the adopted drain hold)")
    return 0


if __name__ == "__main__":
    sys.exit(self_test() if "--self-test" in sys.argv else main())
