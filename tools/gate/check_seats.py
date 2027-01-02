#!/usr/bin/env python3
"""Reconcile the seat manifests and the account policy against the profiles and the floors -- the Phase-1 mirror.

Phase 1 Stage 1 declares, as a mirror, what a seat *is* (one file per seat, `config/seats/<seat>.yaml`) and the account's
risk policy (`config/account_policy.yaml`), and this check proves the mirror reproduces the running seats' facts *before*
the writer (Stage 2) starts rendering host files from it. No behaviour change: nothing here writes a host file.

The provable, byte-level facts, each a rule:

  1. a manifest names the required keys (instrument, profile, ceiling, floor, ports, contract_size, tick_size, lot_size,
     window, venue, bar);
  2. the named profile exists, and its `engine.symbol` / `engine.max_exposure_usd` / `link` endpoints agree with the
     manifest's instrument / ceiling / ports -- the ceiling is declared once and the two copies must be the same number;
  3. the L4 floor agrees with `config/liquidity_floors.json`;
  4. no two seats share a market or order port;
  5. the sum of all ceilings is inside `max_total_ceiling_usd` (write-time, absolute, all active seats counted);
  6. the bar is present -- a seat trades only with its admission citation on record;
  7. a **scheduled** seat has two clocks and they must agree: the manifest's `window:` is the report/ledger clock (it
     renders the env the report reads) while the profile's `schedule:` ACTIVE rows are the trading clock, so the
     manifest window must cover exactly the schedule's ACTIVE coverage. The 2026-12-09 finding: the UP and NES
     manifests named the old two-session reporting windows while the profiles traded all day (`windows-audit.md`), and
     a report built from the manifest labelled a cumulative session figure as a slice. A scheduled seat with no
     window, or a window diverging from the schedule, is refused. An unscheduled seat has one clock (the env window is
     its trading clock), so rule 7 does not apply to it.

`max_ceiling_to_equity` (the run-time, equity-scaled refusal) is `deploy/seat_inventory.sh`'s job at the pre-open check,
not this file's: the equity is a host fact this tree does not hold. The policy carries the number; the host enforces it.

Usage:
    python3 tools/gate/check_seats.py --check
    python3 tools/gate/check_seats.py --self-test
"""
import argparse
import json
import sys
import tempfile
from pathlib import Path

import yaml

ROOT = Path(__file__).resolve().parents[2]
SEATS_DIR = ROOT / "config" / "seats"
POLICY = ROOT / "config" / "account_policy.yaml"
FLOORS = ROOT / "config" / "liquidity_floors.json"

REQUIRED = ("instrument", "profile", "ceiling", "floor", "ports", "contract_size",
            "tick_size", "lot_size", "window", "venue", "bar")


def minute_of(clock):
    """`HH:MM` as minutes from midnight; `24:00` is the day's end (1440)."""
    hour, minute = str(clock).strip().split(":")
    return int(hour) * 60 + int(minute)


def clock_text(minutes):
    """The reverse, keeping `24:00` for the day's end rather than wrapping it to `00:00`."""
    return f"{minutes // 60:02d}:{minutes % 60:02d}"


def merged_sessions(sessions):
    """(start, stop) minute pairs merged into sorted disjoint coverage; a zero-length session is the full day."""
    merged = []
    for start, stop in sorted(sessions):
        if stop <= start:
            stop += 1440
        if merged and start <= merged[-1][1]:
            merged[-1] = (merged[-1][0], max(merged[-1][1], stop))
        else:
            merged.append((start, stop))
    return merged


def schedule_sessions(profile):
    """A profile `schedule:` block's ACTIVE coverage as (start, stop) minute pairs, or None when it has no block.

    Rows are `<start>-<stop> <mode> <clip> <cap> <spread> <skew>` (the engine's own table, `live_config.schedule_rows`);
    the STANDBY rows are the HALTED lock's day-clear window and are not trading time.
    """
    schedule = profile.get("schedule")
    if not isinstance(schedule, dict):
        return None
    sessions = []
    for row in schedule.values():
        parts = str(row).split()
        if len(parts) < 2 or parts[1] != "active" or "-" not in parts[0]:
            continue
        start, stop = parts[0].split("-", 1)
        sessions.append((minute_of(start), minute_of(stop)))
    return sessions


def manifest_sessions(manifest):
    """The manifest's `window:` comma lists as (start, stop) minute pairs, or None when the lists are not paired."""
    window = manifest.get("window") or {}
    starts = [part.strip() for part in str(window.get("start") or "").split(",") if part.strip()]
    stops = [part.strip() for part in str(window.get("stop") or "").split(",") if part.strip()]
    if len(starts) != len(stops) or not starts:
        return None
    try:
        return [(minute_of(start), minute_of(stop)) for start, stop in zip(starts, stops)]
    except ValueError:
        return None


def session_text(sessions):
    """`00:01-06:00,06:00-24:00` -- the coverage as a reader compares it."""
    return ",".join(f"{clock_text(start)}-{clock_text(stop)}" for start, stop in sessions)


def port_of(endpoint):
    """The port of a `host:port` endpoint, or None when the shape is not one."""
    text = str(endpoint)
    if ":" not in text:
        return None
    tail = text.rsplit(":", 1)[1]
    return int(tail) if tail.isdigit() else None


def validate(seats, policy, floors, profiles_root):
    """One problem line per breach; an empty list is a clean mirror."""
    problems = []
    for name, manifest in sorted(seats.items()):
        prefix = f"{name}:"
        if not isinstance(manifest, dict):
            problems.append(f"{prefix} manifest is not a mapping")
            continue
        missing = [key for key in REQUIRED if key not in manifest]
        if missing:
            problems.append(f"{prefix} missing {', '.join(missing)}")
            continue
        profile_path = profiles_root / manifest["profile"]
        if not profile_path.is_file():
            problems.append(f"{prefix} profile {manifest['profile']} is not a file")
            continue
        prof = yaml.safe_load(profile_path.read_text(errors="replace")) or {}
        engine = prof.get("engine") or {}
        link = prof.get("link") or {}
        if engine.get("symbol") != manifest["instrument"]:
            problems.append(f"{prefix} instrument {manifest['instrument']!r} != profile symbol {engine.get('symbol')!r}")
        if float(engine.get("max_exposure_usd") or -1) != float(manifest["ceiling"]):
            problems.append(f"{prefix} ceiling {manifest['ceiling']} != profile max_exposure_usd "
                            f"{engine.get('max_exposure_usd')}")
        ports = manifest.get("ports") or {}
        market_port = port_of(link.get("market_endpoint"))
        order_port = port_of(link.get("venue_endpoint"))
        if market_port is not None and int(ports.get("market")) != market_port:
            problems.append(f"{prefix} market port {ports.get('market')} != profile {market_port}")
        if order_port is not None and int(ports.get("order")) != order_port:
            problems.append(f"{prefix} order port {ports.get('order')} != profile {order_port}")
        floor = floors.get(manifest["instrument"])
        if floor is None:
            problems.append(f"{prefix} instrument {manifest['instrument']!r} has no liquidity floor")
        elif float(floor) != float(manifest["floor"]):
            problems.append(f"{prefix} floor {manifest['floor']} != liquidity_floors {floor}")
        if not str(manifest.get("bar") or "").strip():
            problems.append(f"{prefix} bar is empty: a seat trades only with its admission citation on record")
        # Optional env facts the writer renders into live-<seat>.env when named (2026-12-29: AEON spent two set-env
        # dispatches on them after the render). Absent keys are allowed: the host's existing lines are preserved.
        inst_code = manifest.get("order_inst_code")
        if inst_code is not None and (isinstance(inst_code, bool) or not str(inst_code).isdigit()):
            problems.append(f"{prefix} order_inst_code {inst_code!r} is not the venue's numeric instrument id")
        cap_source = manifest.get("exposure_cap_source")
        if cap_source is not None and cap_source not in ("profile", "share"):
            problems.append(f"{prefix} exposure_cap_source {cap_source!r} is not profile or share")
        # Rule 7: a scheduled seat's report clock (the manifest window) must equal its trading clock (the profile's
        # schedule ACTIVE rows); an unscheduled seat has one clock, the env window, and nothing to compare.
        trading = schedule_sessions(prof)
        if trading is not None:
            reporting = manifest_sessions(manifest)
            if reporting is None:
                problems.append(f"{prefix} window start/stop is not a paired HH:MM comma list "
                                f"({(manifest.get('window') or {})})")
            elif merged_sessions(reporting) != merged_sessions(trading):
                problems.append(f"{prefix} reporting window {session_text(merged_sessions(reporting))} != the profile "
                                f"schedule's ACTIVE rows {session_text(merged_sessions(trading))}: a scheduled seat's "
                                f"two clocks must agree")
    # Rule 4: no two seats share a port.
    seen = {}
    for name, manifest in seats.items():
        for side in ("market", "order"):
            port = (manifest.get("ports") or {}).get(side)
            if port is None:
                continue
            if port in seen:
                problems.append(f"{name} {side} port {port} collides with {seen[port]}")
            else:
                seen[port] = f"{name} {side}"
    # Rule 5: the write-time ceiling budget.
    total = sum(float(manifest.get("ceiling") or 0) for manifest in seats.values())
    cap = float(policy.get("max_total_ceiling_usd") or 0)
    if cap <= 0:
        problems.append("account_policy: max_total_ceiling_usd is not positive")
    elif total > cap:
        problems.append(f"account_policy: sum(ceiling)={total:g} > max_total_ceiling_usd={cap:g}")
    exposure_ratio = policy.get("max_exposure_to_equity", policy.get("max_ceiling_to_equity"))
    if float(exposure_ratio or 0) <= 0:
        problems.append("account_policy: max_exposure_to_equity (or legacy max_ceiling_to_equity) is not positive")
    for key in ("single_seat_stop_to_equity", "combined_stop_to_equity"):
        if policy.get(key) is not None and float(policy.get(key) or 0) <= 0:
            problems.append(f"account_policy: {key} is not positive")
    return problems


def load_tree():
    policy = yaml.safe_load(POLICY.read_text(errors="replace")) or {}
    seats = {}
    for path in sorted(SEATS_DIR.glob("*.yaml")):
        seats[path.stem] = yaml.safe_load(path.read_text(errors="replace")) or {}
    floors = json.loads(FLOORS.read_text(errors="replace"))
    return seats, policy, floors


def cmd_check():
    try:
        seats, policy, floors = load_tree()
    except OSError as error:
        print(f"check_seats: {error}", file=sys.stderr)
        return 1
    if not seats:
        print(f"check_seats: {SEATS_DIR} has no manifests", file=sys.stderr)
        return 1
    problems = validate(seats, policy, floors, ROOT)
    for problem in problems:
        print(f"check_seats: {problem}", file=sys.stderr)
    if problems:
        print(f"check_seats: {len(problems)} problem(s)", file=sys.stderr)
        return 1
    total = sum(float(manifest.get("ceiling") or 0) for manifest in seats.values())
    print(f"[SEATS] seats={len(seats)} sum_ceiling={total:g} max_total_ceiling_usd={policy.get('max_total_ceiling_usd')} "
          f"max_exposure_to_equity={policy.get('max_exposure_to_equity', policy.get('max_ceiling_to_equity'))} "
          f"max_ceiling_to_equity={policy.get('max_ceiling_to_equity')} "
          f"single_seat_stop_to_equity={policy.get('single_seat_stop_to_equity')} "
          f"combined_stop_to_equity={policy.get('combined_stop_to_equity')}")
    return 0


def write_profile(root, symbol, ceiling, market, order, schedule=None):
    path = root / "profiles" / f"{symbol}.yaml"
    path.parent.mkdir(parents=True, exist_ok=True)
    text = (f"engine:\n  symbol: {symbol}\n  max_exposure_usd: {ceiling}\n"
            f"link:\n  market_endpoint: 127.0.0.1:{market}\n  venue_endpoint: 127.0.0.1:{order}\n")
    if schedule:
        text += "schedule:\n" + "".join(f"  {name}: \"{row}\"\n" for name, row in schedule.items())
    path.write_text(text)
    return path


def cmd_self_test():
    def base_manifest(symbol, ceiling, market, order, floor):
        return {"instrument": symbol, "profile": f"profiles/{symbol}.yaml", "ceiling": ceiling, "floor": floor,
                "ports": {"market": market, "order": order}, "contract_size": 10, "tick_size": 0.0001, "lot_size": 1,
                "window": {"start": "01:30", "stop": "04:30"}, "venue": "inherit", "bar": "the admission citation"}

    with tempfile.TemporaryDirectory() as scratch:
        root = Path(scratch)
        write_profile(root, "AAA-USDT-SWAP", 160, 8765, 8766)
        write_profile(root, "BBB-USDT-SWAP", 70, 8767, 8768)
        write_profile(root, "CCC-USDT-SWAP", 160, 8769, 8770)
        write_profile(root, "MISMATCH-USDT-SWAP", 999, 8801, 8802)
        # A scheduled seat: the profile's ACTIVE rows are the trading clock, and the manifest window must match them
        # (the NES shape, three adjacent rows whose coverage is 00:01-24:00).
        write_profile(root, "SCHED-USDT-SWAP", 30, 8771, 8772, schedule={
            "boundary": "00:00-00:01 standby 0 0 3 0",
            "night": "00:01-06:00 active 1 1 3 0",
            "morning": "06:00-09:00 active 1 1 3 0",
            "day": "09:00-24:00 active 1 1 3 0",
        })
        policy = {"max_total_ceiling_usd": 750, "max_ceiling_to_equity": 1.5}
        floors = {"AAA-USDT-SWAP": 50000, "BBB-USDT-SWAP": 50000, "CCC-USDT-SWAP": 50000,
                  "MISMATCH-USDT-SWAP": 50000, "SCHED-USDT-SWAP": 50000}
        good = {"aaa": base_manifest("AAA-USDT-SWAP", 160, 8765, 8766, 50000),
                "bbb": base_manifest("BBB-USDT-SWAP", 70, 8767, 8768, 50000)}
        scheduled = base_manifest("SCHED-USDT-SWAP", 30, 8771, 8772, 50000)
        scheduled["window"] = {"start": "00:01", "stop": "24:00"}
        good["sched"] = scheduled
        if validate(good, policy, floors, root):
            print("check_seats self-test: the clean mirror read red", file=sys.stderr)
            return 1
        # Symbol mismatch, ceiling mismatch, port collision, floor mismatch, empty bar, over-budget, and a missing key --
        # each must be named.
        bad_symbol = dict(good); bad_symbol["aaa"] = {**good["aaa"], "instrument": "CCC-USDT-SWAP"}
        bad_ceiling = dict(good); bad_ceiling["aaa"] = {**good["aaa"], "ceiling": 999}
        bad_floor = dict(good); bad_floor["aaa"] = {**good["aaa"], "floor": 1}
        collision = dict(good); collision["bbb"] = {**good["bbb"], "ports": {"market": 8765, "order": 8769}}
        no_bar = dict(good); no_bar["aaa"] = {**good["aaa"], "bar": ""}
        over = dict(good); over["ccc"] = base_manifest("CCC-USDT-SWAP", 160, 8769, 8770, 50000)  # 160+70+30+160=420 <= 750, still fine
        over_policy = {"max_total_ceiling_usd": 100, "max_ceiling_to_equity": 1.5}
        missing = dict(good); missing["aaa"] = {k: v for k, v in good["aaa"].items() if k != "ceiling"}
        # Rule 7: a scheduled seat whose reporting window names the old two sessions is refused by name, and so is an
        # unpaired list; a scheduled seat with no window at all is caught by the required-keys rule above.
        drift = dict(good)
        drift["sched"] = {**scheduled, "window": {"start": "06:00,15:00", "stop": "12:00,18:00"}}
        unpaired = dict(good)
        unpaired["sched"] = {**scheduled, "window": {"start": "00:01,06:00", "stop": "24:00"}}
        bad_code = dict(good)
        bad_code["aaa"] = {**good["aaa"], "order_inst_code": "AEON"}
        bad_cap = dict(good)
        bad_cap["aaa"] = {**good["aaa"], "exposure_cap_source": "ceiling"}
        with_code = dict(good)
        with_code["aaa"] = {**good["aaa"], "order_inst_code": 381878, "exposure_cap_source": "profile"}
        cases = [
            ("symbol mismatch", bad_symbol, "instrument"),
            ("bad order_inst_code", bad_code, "order_inst_code"),
            ("bad exposure_cap_source", bad_cap, "exposure_cap_source"),
            ("ceiling mismatch", bad_ceiling, "ceiling"),
            ("floor mismatch", bad_floor, "floor"),
            ("port collision", collision, "collides"),
            ("empty bar", no_bar, "bar is empty"),
            ("missing key", missing, "missing"),
            ("window drift", drift, "two clocks must agree"),
            ("unpaired window", unpaired, "not a paired"),
        ]
        for label, seats, needle in cases:
            problems = validate(seats, policy, floors, root)
            if not any(needle in problem for problem in problems):
                print(f"check_seats self-test: {label} was not named: {problems}", file=sys.stderr)
                return 1
        # An unscheduled seat is exempt: its env window is its trading clock and the old hours still pass.
        unscheduled = dict(good)
        unscheduled["aaa"] = {**good["aaa"], "window": {"start": "06:00,15:00", "stop": "12:00,18:00"}}
        if validate(unscheduled, policy, floors, root):
            print(f"check_seats self-test: an unscheduled seat's window was refused: "
                  f"{validate(unscheduled, policy, floors, root)}", file=sys.stderr)
            return 1
        if not any("sum(ceiling)" in problem for problem in validate(over, over_policy, floors, root)):
            print("check_seats self-test: an over-budget sum was not refused", file=sys.stderr)
            return 1
        # 2027-01-03 policy block: new exposure/stop thresholds are validated when present; a legacy policy with only
        # max_ceiling_to_equity still passes (the fallback is the compatibility path).
        bad_policy = {**policy, "max_exposure_to_equity": 0.0, "single_seat_stop_to_equity": 0.0,
                      "combined_stop_to_equity": 0.0}
        if not any("max_exposure_to_equity" in problem for problem in validate(good, bad_policy, floors, root)):
            print("check_seats self-test: a non-positive max_exposure_to_equity was not refused", file=sys.stderr)
            return 1
        if not any("single_seat_stop_to_equity" in problem for problem in validate(good, bad_policy, floors, root)):
            print("check_seats self-test: a non-positive single_seat_stop_to_equity was not refused", file=sys.stderr)
            return 1
        new_policy = {**policy, "max_exposure_to_equity": 2.5, "single_seat_stop_to_equity": 0.20,
                      "combined_stop_to_equity": 0.25}
        if validate(good, new_policy, floors, root):
            print(f"check_seats self-test: the 2027-01-03 policy block was refused: "
                  f"{validate(good, new_policy, floors, root)}", file=sys.stderr)
            return 1
        # The two optional env facts are accepted when well-formed and refused by name when not (cases above); a seat
        # that names neither stays valid (the host's own env lines are preserved by the writer).
        if validate(with_code, policy, floors, root):
            print(f"check_seats self-test: a manifest with order_inst_code/exposure_cap_source was refused: "
                  f"{validate(with_code, policy, floors, root)}", file=sys.stderr)
            return 1
    print("check_seats self-test OK (clean mirror green; symbol/ceiling/floor/port/bar/key refusals, the over-budget sum, "
          "the optional order_inst_code/exposure_cap_source checks, and the scheduled-seat two-clock refusals named)")
    return 0


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--check", action="store_true", help="reconcile the tree's manifests, policy, profiles and floors")
    parser.add_argument("--self-test", action="store_true", help="prove each refusal on a synthetic mirror")
    args = parser.parse_args()
    if args.self_test:
        return cmd_self_test()
    if args.check:
        return cmd_check()
    parser.error("give --check or --self-test")


if __name__ == "__main__":
    sys.exit(main())
