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
  6. the bar is present -- a seat trades only with its admission citation on record.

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
    if float(policy.get("max_ceiling_to_equity") or 0) <= 0:
        problems.append("account_policy: max_ceiling_to_equity is not positive")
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
          f"max_ceiling_to_equity={policy.get('max_ceiling_to_equity')}")
    return 0


def write_profile(root, symbol, ceiling, market, order):
    path = root / "profiles" / f"{symbol}.yaml"
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(
        f"engine:\n  symbol: {symbol}\n  max_exposure_usd: {ceiling}\n"
        f"link:\n  market_endpoint: 127.0.0.1:{market}\n  venue_endpoint: 127.0.0.1:{order}\n")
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
        policy = {"max_total_ceiling_usd": 750, "max_ceiling_to_equity": 1.5}
        floors = {"AAA-USDT-SWAP": 50000, "BBB-USDT-SWAP": 50000, "CCC-USDT-SWAP": 50000,
                  "MISMATCH-USDT-SWAP": 50000}
        good = {"aaa": base_manifest("AAA-USDT-SWAP", 160, 8765, 8766, 50000),
                "bbb": base_manifest("BBB-USDT-SWAP", 70, 8767, 8768, 50000)}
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
        over = dict(good); over["ccc"] = base_manifest("CCC-USDT-SWAP", 160, 8769, 8770, 50000)  # 160+70+160=390 <= 750, still fine
        over_policy = {"max_total_ceiling_usd": 100, "max_ceiling_to_equity": 1.5}
        missing = dict(good); missing["aaa"] = {k: v for k, v in good["aaa"].items() if k != "ceiling"}
        cases = [
            ("symbol mismatch", bad_symbol, "instrument"),
            ("ceiling mismatch", bad_ceiling, "ceiling"),
            ("floor mismatch", bad_floor, "floor"),
            ("port collision", collision, "collides"),
            ("empty bar", no_bar, "bar is empty"),
            ("missing key", missing, "missing"),
        ]
        for label, seats, needle in cases:
            problems = validate(seats, policy, floors, root)
            if not any(needle in problem for problem in problems):
                print(f"check_seats self-test: {label} was not named: {problems}", file=sys.stderr)
                return 1
        if not any("sum(ceiling)" in problem for problem in validate(over, over_policy, floors, root)):
            print("check_seats self-test: an over-budget sum was not refused", file=sys.stderr)
            return 1
    print("check_seats self-test OK (clean mirror green; symbol/ceiling/floor/port/bar/key refusals and the over-budget sum named)")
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
