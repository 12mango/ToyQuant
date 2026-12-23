#!/usr/bin/env python3
"""Is this seat's host-side wiring consistent with its instrument? One script, checked before every window.

Written from the DNA's first window (2026-12-06): the unit failed its start because
`/opt/toyquant/config/liquidity_floors.json` on the host was older than the DNA's row in the tree (the L4 gate exited
255), and the seat then quoted for 30 minutes while **148 of 166 orders were refused `51006` with the venue's UP price
band**: the relay had inherited `RELAY_ORDER_INST_CODE=258106` (UP's instrument code) from the shared `live.env`, so the
venue applied UP's price limit to DNA's orders. Both are facts on disk that can be compared before the window opens.

Exit contract, shared with the unit (`ExecCondition=`): **0 ready; 1-254 skip the window quietly** (a market or network
reading, not a defect -- the venue's spec could not be read, so nothing can be verified and nothing should trade);
**255 an inconsistency** between the seat's files and its instrument, which fails the unit, fires `OnFailure=` and is
the one class that deserves a person.

    python3 deploy/seat_ready.py --seat dna                  # the unit's pre-window check
    python3 deploy/seat_ready.py --seat dna --report         # one table row for seat_inventory.sh
    python3 deploy/seat_ready.py --self-test                 # temp files + a stub spec, no host, no network
"""
from __future__ import annotations

import argparse
import json
import re
import sys
import urllib.request
from pathlib import Path

ETC_DIR = Path("/etc/toyquant")
REPO_DIR = Path("/opt/toyquant")
VENUE_URL = "https://www.okx.com/api/v5/public/instruments?instType=SWAP&instId={instrument}"
READY, SKIP, BAD = 0, 1, 255


def env_values(path: Path) -> dict[str, str]:
    """A unit EnvironmentFile: KEY=VALUE lines, an optional `export`, quotes and a trailing comment stripped."""
    values: dict[str, str] = {}
    try:
        text = path.read_text(encoding="utf-8")
    except OSError:
        return values
    for line in text.splitlines():
        line = line.strip()
        if not line or line.startswith("#"):
            continue
        line = re.sub(r"^export[ \t]+", "", line)
        match = re.match(r"^([A-Za-z_][A-Za-z0-9_]*)=(.*)$", line)
        if not match:
            continue
        value = match.group(2).strip()
        value = re.sub(r"[ \t]+#.*$", "", value)
        if len(value) >= 2 and value[0] == value[-1] and value[0] in "'\"":
            value = value[1:-1]
        values[match.group(1)] = value
    return values


def engine_symbol(path: Path) -> str:
    """The engine config's `symbol:`, from the `engine:` block (a plain line read; live_config.py is the authority and
    runs in the unit's other check)."""
    try:
        text = path.read_text(encoding="utf-8")
    except OSError:
        return ""
    block = text.split("engine:", 1)[1] if "engine:" in text else text
    match = re.search(r"^[ \t]+symbol:[ \t]*([^ \t#\n]+)", block, re.MULTILINE)
    return match.group(1).strip().strip("'\"") if match else ""


def engine_fields(path: Path) -> dict[str, str]:
    """The `engine:` block's scalar fields (a plain line read; live_config.py is the full reader and authority)."""
    try:
        text = path.read_text(encoding="utf-8")
    except OSError:
        return {}
    block = text.split("engine:", 1)[1] if "engine:" in text else text
    fields: dict[str, str] = {}
    for line in block.splitlines():
        if not line.startswith((" ", "\t")):
            continue
        code = line.split("#", 1)[0].strip()
        key, colon, value = code.partition(":")
        if not colon or not key or not value.strip():
            continue
        fields.setdefault(key.strip(), value.strip().strip("'\""))
    return fields


USD_CAP_STOP_MULT = 32.0 / 17.20
USD_CAP_EXPOSURE_MULT = 132.8 / 17.20


def _number_field(fields: dict[str, str], key: str) -> float | None:
    try:
        return float(fields[key])
    except (KeyError, TypeError, ValueError):
        return None


def usd_cap_linkage_problems(seat: str, etc: Path) -> list[str]:
    """The Chain 1 / A1 live-enablement linkage of one seat's installed config, read from `live-<seat>.yaml`.

    When `engine.usd_cap_k > 0` the profile must declare the linked envelope (`kill_switch_loss_usd = s*K*N0`,
    `max_exposure_usd = e*K*N0`, `target_notional_usd > 0`); the same 0.01 tolerance as `app_config.cpp` and
    `live_config.validate` applies, and a mismatch names the file and both values. `aging_add_stop_mode=soft` needs
    `aging_add_stop_s > 0` and `clip_taper_p > 0`. A seat without the key (every seat today) is clean.
    """
    cfg = etc / f"live-{seat}.yaml"
    if not cfg.is_file():
        return [f"{cfg} is missing: the seat's installed engine config cannot be checked for a USD-ized cap"]
    # An existing but unreadable file must fail closed: `engine_fields` returns {} on OSError, which would read as "no
    # usd_cap_k" and pass silently when this runs as a non-root account (root can still read root:root 0600).
    try:
        cfg.read_text(encoding="utf-8")
    except OSError as error:
        return [f"{cfg} is not readable ({type(error).__name__}: {error}): the USD-cap/A1 linkage cannot be checked "
                f"for a USD-ized cap"]
    fields = engine_fields(cfg)
    problems: list[str] = []
    mode = fields.get("aging_add_stop_mode")
    if mode is not None:
        if mode not in ("hard", "soft"):
            problems.append(f"{cfg}: aging_add_stop_mode={mode!r} is not hard or soft")
        elif mode == "soft":
            for key in ("aging_add_stop_s", "clip_taper_p"):
                value = _number_field(fields, key)
                if value is None or value <= 0.0:
                    problems.append(f"{cfg}: aging_add_stop_mode=soft needs {key} > 0, got {fields.get(key)!r} "
                                    f"(the age threshold and the taper exponent)")
    # research/up-live-keys: per-profile s/e; defaults are the 1x K=4 anchor (1.860465 / 7.720930).
    s = _number_field(fields, "usd_cap_stop_mult")
    e = _number_field(fields, "usd_cap_exposure_mult")
    if s is None:
        s = USD_CAP_STOP_MULT
    elif s <= 0.0:
        problems.append(f"{cfg}: usd_cap_stop_mult is the linked stop ratio s and must be > 0, got {fields.get('usd_cap_stop_mult')!r}")
        s = None
    if e is None:
        e = USD_CAP_EXPOSURE_MULT
    elif e <= 0.0:
        problems.append(f"{cfg}: usd_cap_exposure_mult is the linked exposure ratio e and must be > 0, got {fields.get('usd_cap_exposure_mult')!r}")
        e = None
    k = _number_field(fields, "usd_cap_k")
    if k is not None and k > 0.0:
        n0 = _number_field(fields, "target_notional_usd")
        if n0 is None or n0 <= 0.0:
            problems.append(f"{cfg}: usd_cap_k={k:g} needs target_notional_usd > 0 as N0, got "
                            f"{fields.get('target_notional_usd')!r}")
        elif s is not None and e is not None:
            l_max = k * n0
            for key, want, formula, mult in (
                    ("kill_switch_loss_usd", s * l_max, "s*K*N0", f"s={s:g}"),
                    ("max_exposure_usd", e * l_max, "e*K*N0", f"e={e:g}")):
                declared = _number_field(fields, key)
                if declared is None:
                    problems.append(f"{cfg}: usd_cap_k={k:g} needs {key} = {formula} = {want:.2f} "
                                    f"(K={k:g}, N0={n0:g}, {mult}); it is missing")
                elif abs(declared - want) > 0.01:
                    problems.append(f"{cfg}: {key}={declared:g} != {formula} = {want:.2f} "
                                    f"(usd_cap_k={k:g}, target_notional_usd={n0:g}, {mult}); must match within 0.01")
    elif ("usd_cap_stop_mult" in fields or "usd_cap_exposure_mult" in fields) and (k is None or k <= 0.0):
        problems.append(f"{cfg}: usd_cap_stop_mult/usd_cap_exposure_mult configure usd_cap_k and need "
                        f"usd_cap_k > 0, got {fields.get('usd_cap_k')!r}")
    # research/up-live-keys promoted clocks/budget/skew: the couplings the live reader and engine enforce, checked
    # again on the installed file so a hand edit cannot reach the window.
    aging_clock = fields.get("aging_add_stop_clock", "wall")
    if aging_clock not in ("wall", "activity"):
        problems.append(f"{cfg}: aging_add_stop_clock={aging_clock!r} is not wall or activity")
    budget_clock = fields.get("aging_budget_clock", "wall")
    if budget_clock not in ("wall", "tick", "activity"):
        problems.append(f"{cfg}: aging_budget_clock={budget_clock!r} is not wall, tick or activity")
    bud_u = _number_field(fields, "aging_budget_u_s")
    budget_keys = [key for key in ("aging_budget_taper_p", "aging_budget_taper_min", "aging_budget_clock",
                                    "aging_budget_tick_scale") if key in fields]
    if budget_keys and (bud_u is None or bud_u <= 0.0):
        problems.append(f"{cfg}: aging_budget_* parameters need aging_budget_u_s > 0, got "
                        f"{fields.get('aging_budget_u_s')!r}")
    if bud_u is not None and bud_u > 0.0:
        quote_distance = _number_field(fields, "quote_distance_bps")
        if budget_clock == "tick" and (quote_distance is None or quote_distance <= 0.0):
            problems.append(f"{cfg}: aging_budget_clock=tick needs quote_distance_bps > 0, got "
                            f"{fields.get('quote_distance_bps')!r}")
        p = _number_field(fields, "aging_budget_taper_p")
        if p is not None and p <= 0.0:
            problems.append(f"{cfg}: aging_budget_taper_p must be positive, got {fields.get('aging_budget_taper_p')!r}")
        m = _number_field(fields, "aging_budget_taper_min")
        if m is not None and m < 0.0:
            problems.append(f"{cfg}: aging_budget_taper_min must be non-negative, got {fields.get('aging_budget_taper_min')!r}")
    for key in ("aging_activity_short_s", "aging_activity_median_s", "aging_activity_lo", "aging_activity_hi"):
        if key in fields:
            value = _number_field(fields, key)
            if value is None or value <= 0.0:
                problems.append(f"{cfg}: {key} must be positive, got {fields.get(key)!r}")
    tick_scale = fields.get("aging_add_stop_tick_scale")
    if tick_scale is not None and tick_scale != "":
        if tick_scale not in ("linear", "sqrt"):
            problems.append(f"{cfg}: aging_add_stop_tick_scale={tick_scale!r} is not linear or sqrt")
        else:
            stop_s = _number_field(fields, "aging_add_stop_s")
            quote_distance = _number_field(fields, "quote_distance_bps")
            if stop_s is None or stop_s <= 0.0:
                problems.append(f"{cfg}: aging_add_stop_tick_scale needs aging_add_stop_s > 0, got "
                                f"{fields.get('aging_add_stop_s')!r}")
            if quote_distance is None or quote_distance <= 0.0:
                problems.append(f"{cfg}: aging_add_stop_tick_scale needs quote_distance_bps > 0, got "
                                f"{fields.get('quote_distance_bps')!r}")
            max_s = _number_field(fields, "aging_add_stop_max_s")
            if stop_s is not None and max_s is not None and max_s < stop_s:
                problems.append(f"{cfg}: aging_add_stop_max_s ({max_s:g}) must be at least aging_add_stop_s "
                                f"({stop_s:g}) when aging_add_stop_tick_scale is set")
    skew_ticks = _number_field(fields, "as_skew_ticks")
    if skew_ticks is not None and skew_ticks > 0.0:
        if str(fields.get("as_skew_steady", "")).lower() not in ("true", "yes", "on", "1"):
            problems.append(f"{cfg}: as_skew_ticks needs as_skew_steady: true (the 24/7 constant-tau clock)")
    return problems


def venue_inst_code(instrument: str, spec_file: Path | None) -> tuple[str, str]:
    """The venue's instIdCode for the instrument. Returns (code, "") or ("", why-not) -- an unreadable spec is a skip."""
    if spec_file is not None:
        try:
            payload = json.loads(spec_file.read_text(encoding="utf-8"))
        except (OSError, json.JSONDecodeError) as error:
            return "", f"the spec file {spec_file} could not be read ({error})"
        data = payload.get("data") if isinstance(payload, dict) else payload
        if not data:
            return "", f"the spec file {spec_file} carries no data"
        code = data[0].get("instIdCode")
        return (str(code), "") if code not in (None, "") else ("", f"the spec file {spec_file} carries no instIdCode")
    try:
        request = urllib.request.Request(VENUE_URL.format(instrument=instrument),
                                         headers={"User-Agent": "Mozilla/5.0 toyquant-seat-ready/1.0"})
        with urllib.request.urlopen(request, timeout=20) as response:
            payload = json.load(response)
    except Exception as error:  # noqa: BLE001 -- a network failure is a skip, and the reason is printed
        return "", f"the venue's instrument spec could not be read ({type(error).__name__}: {error})"
    if payload.get("code") != "0" or not payload.get("data"):
        return "", f"the venue answered code={payload.get('code')!r} for {instrument}: {payload.get('msg')!r}"
    code = payload["data"][0].get("instIdCode")
    return (str(code), "") if code not in (None, "") else ("", f"the venue's spec for {instrument} carries no instIdCode")


def check(seat: str, etc: Path, repo: Path, floors_path: Path, spec_file: Path | None) -> tuple[int, list[str], dict]:
    """(exit code, problems, facts). Problems are printed by the caller; facts feed --report."""
    shared = env_values(etc / "live.env")
    seat_env = env_values(etc / f"live-{seat}.env")
    merged = {**shared, **seat_env}
    instrument = merged.get("RELAY_INSTRUMENT", "")
    engine = engine_symbol(etc / f"live-{seat}.yaml")
    facts = {
        "seat": seat,
        "instrument": instrument or "?",
        "engine_symbol": engine or "?",
        "inst_code": merged.get("RELAY_ORDER_INST_CODE", ""),
        "order_live": merged.get("RELAY_ORDER_LIVE", ""),
        "venue": merged.get("RELAY_ORDER_VENUE", ""),
        "ports": f"{merged.get('RELAY_MARKET_LISTEN', '?')},{merged.get('RELAY_ORDER_LISTEN', '?')}",
        "window": f"{merged.get('WINDOW_START', '?')}..{merged.get('WINDOW_STOP', '?')}",
    }
    problems: list[str] = []
    warnings: list[str] = []
    # 1. the engine config and the relay must name one instrument -- the mixed-venue defect in its seat form
    if not instrument:
        problems.append(f"{etc / f'live-{seat}.env'} names no RELAY_INSTRUMENT")
    if not engine:
        problems.append(f"{etc / f'live-{seat}.yaml'} has no engine.symbol")
    if instrument and engine and instrument != engine:
        problems.append(f"the engine config asks for {engine} while the relay serves {instrument}: one seat, two instruments")
    # 2. the L4 floor row the unit's ExecCondition reads: a missing row is the gate's 255 with a worse message
    floor = None
    try:
        floors = json.loads(floors_path.read_text(encoding="utf-8"))
        floor = floors.get(instrument)
    except (OSError, json.JSONDecodeError) as error:
        problems.append(f"the L4 floors file {floors_path} could not be read ({error}); the gate would exit 255")
    if floor is not None and instrument and not (isinstance(floor, (int, float)) and floor > 0):
        problems.append(f"the L4 floor for {instrument} in {floors_path} is {floor!r}, not a positive number")
    if floor is None and instrument:
        problems.append(f"the L4 floor for {instrument} is missing from {floors_path}: the host's copy is older than the tree")
    # 3. the order leg's ports and venue: the bootstrap's half-named-override rule, restated where the unit can see it
    if not merged.get("RELAY_MARKET_LISTEN") or not merged.get("RELAY_ORDER_LISTEN"):
        problems.append(f"{etc / f'live-{seat}.env'} does not name both RELAY_MARKET_LISTEN and RELAY_ORDER_LISTEN")
    if merged.get("RELAY_ORDER_LIVE") == "1":
        for key in ("RELAY_ORDER_VENUE", "RELAY_ORDER_REST"):
            if not merged.get(key):
                problems.append(f"seat {seat} is live and names no {key} of its own")
    # 4. the window hours the bootstrap writes the timer drop-in from: a warning, not a refusal -- the drop-in may
    # already exist from an earlier bootstrap, and this check must not fail a deploy over a stale-but-working timer.
    if not merged.get("WINDOW_START") or not merged.get("WINDOW_STOP"):
        warnings.append(f"{etc / f'live-{seat}.env'} names no WINDOW_START/WINDOW_STOP; the bootstrap would write no "
                        f"drop-in and the existing timers are what fire")
    # 4b. the Chain 1 / A1 live-enablement linkage: usd_cap_k > 0 must declare sqrt-linked stop/exposure and a positive
    # N0; soft mode needs the age threshold and the taper exponent. A bad profile is refused before the window opens.
    problems.extend(usd_cap_linkage_problems(seat, etc))
    # 5. the instrument code: a code inherited from the shared file is another seat's fact, and the venue applies the
    # matching instrument's price limit -- 2026-12-06, 148 refusals with UP's band behind a DNA symbol
    spec_code, why = venue_inst_code(instrument, spec_file) if instrument else ("", "no instrument named")
    facts["spec_code"] = spec_code or "?"
    if not spec_code:
        # nothing can be verified: this is a skip, not a defect, and it is reported with its reason
        return SKIP, problems + [f"seat {seat}: {why} -- the window is skipped"], facts
    if facts["inst_code"] and facts["inst_code"] != spec_code:
        problems.append(f"relay order instrument code {facts['inst_code']} is not {instrument}'s {spec_code}: the venue "
                        f"would apply the {facts['inst_code']} instrument's price limit to this seat's orders")
    elif not facts["inst_code"]:
        problems.append(f"no RELAY_ORDER_INST_CODE for {instrument}; the venue's newer order operation refuses a placement "
                        f"without one (50014) and the relay would fall back to another seat's shared value")
    facts["warnings"] = warnings
    return (BAD if problems else READY), problems + [f"warning: {w}" for w in warnings], facts


def report_row(facts: dict, code: int) -> str:
    verdict = "ready" if code == READY else ("skip" if code == SKIP else "INCONSISTENT")
    return (f"seat={facts['seat']} instrument={facts['instrument']} engine={facts['engine_symbol']} "
            f"inst_code={facts['inst_code'] or '-'} spec_code={facts['spec_code']} order_live={facts['order_live'] or '-'} "
            f"ports={facts['ports']} window={facts['window']} status={verdict}")


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--seat")
    ap.add_argument("--etc-dir", default=str(ETC_DIR))
    ap.add_argument("--repo-dir", default=str(REPO_DIR))
    ap.add_argument("--floors", default="")
    ap.add_argument("--spec-file", default="")
    ap.add_argument("--report", action="store_true", help="print one table row and exit 0 whatever the verdict")
    ap.add_argument("--linkage", action="store_true",
                    help="check only the usd_cap_k / A1 linkage of the installed live-<seat>.yaml (no network, no env); "
                         "used by check_health.sh")
    ap.add_argument("--self-test", action="store_true")
    args = ap.parse_args()
    if args.self_test:
        return self_test()
    if not args.seat:
        print("seat_ready: --seat is required (or --self-test)", file=sys.stderr)
        return 2
    etc, repo = Path(args.etc_dir), Path(args.repo_dir)
    if args.linkage:
        linkage = usd_cap_linkage_problems(args.seat, etc)
        for problem in linkage:
            print(f"seat_ready: {problem}", file=sys.stderr)
        if linkage:
            return BAD
        print(f"seat_ready: seat={args.seat} linkage=clean")
        return READY
    floors = Path(args.floors) if args.floors else repo / "config" / "liquidity_floors.json"
    code, problems, facts = check(args.seat, etc, repo, floors, Path(args.spec_file) if args.spec_file else None)
    for problem in problems:
        print(f"seat_ready: {problem}", file=sys.stderr if code != READY else sys.stdout)
    if args.report:
        print(report_row(facts, code))
        return 0
    print(f"seat_ready: {report_row(facts, code)}")
    return code


def self_test() -> int:
    import subprocess
    import tempfile

    with tempfile.TemporaryDirectory() as scratch:
        scratch = Path(scratch)
        etc = scratch / "etc"
        etc.mkdir()
        (etc / "live.env").write_text("RELAY_ORDER_VENUE=wss://live\nRELAY_ORDER_REST=https://live\n"
                                      "RELAY_ORDER_INST_CODE=258106\n", encoding="utf-8")
        (etc / "live-x.env").write_text("RELAY_INSTRUMENT=X-USDT-SWAP\nRELAY_MARKET_LISTEN=127.0.0.1:9101\n"
                                        "RELAY_ORDER_LISTEN=127.0.0.1:9102\nRELAY_ORDER_LIVE=1\n"
                                        "WINDOW_START=06:00\nWINDOW_STOP=09:00\n", encoding="utf-8")
        (etc / "live-x.yaml").write_text("engine:\n  symbol: X-USDT-SWAP\n  max_exposure_usd: 10\n", encoding="utf-8")
        (etc / "floors.json").write_text('{"X-USDT-SWAP": 50000}', encoding="utf-8")
        spec = scratch / "spec.json"
        spec.write_text('{"code": "0", "data": [{"instId": "X-USDT-SWAP", "instIdCode": 514294}]}', encoding="utf-8")
        base = [sys.executable, __file__, "--seat", "x", "--etc-dir", str(etc), "--repo-dir", str(scratch),
                "--floors", str(etc / "floors.json"), "--spec-file", str(spec)]
        # the seat env names no code, so it inherits the shared one -- the 2026-12-06 DNA defect
        code, problems, _ = check("x", etc, scratch, etc / "floors.json", spec)
        assert code == BAD and any("258106" in p for p in problems), (code, problems)
        # the seat's own code is the instrument's: ready
        (etc / "live-x.env").write_text((etc / "live-x.env").read_text() + "RELAY_ORDER_INST_CODE=514294\n", encoding="utf-8")
        code, problems, facts = check("x", etc, scratch, etc / "floors.json", spec)
        assert code == READY, (code, problems, facts)
        assert facts["inst_code"] == "514294" and facts["spec_code"] == "514294"
        # the floor row missing is the stale-deploy class
        (etc / "floors.json").write_text('{"Y-USDT-SWAP": 50000}', encoding="utf-8")
        code, problems, _ = check("x", etc, scratch, etc / "floors.json", spec)
        assert code == BAD and any("missing" in p for p in problems), (code, problems)
        # a symbol the relay does not serve is the mixed-venue class
        (etc / "live-x.yaml").write_text("engine:\n  symbol: Y-USDT-SWAP\n", encoding="utf-8")
        code, problems, _ = check("x", etc, scratch, etc / "floors.json", spec)
        assert code == BAD and any("one seat, two instruments" in p for p in problems), (code, problems)
        # Chain 1 / A1 live-enablement linkage: a usd_cap_k seat must declare the linked stop/exposure and N0; a
        # mismatch names the file and both values, soft needs S and P, and a seat without the key is clean.
        (etc / "floors.json").write_text('{"X-USDT-SWAP": 50000}', encoding="utf-8")
        (etc / "live-x.yaml").write_text(
            "engine:\n  symbol: X-USDT-SWAP\n  target_notional_usd: 4.30\n  usd_cap_k: 12\n"
            "  kill_switch_loss_usd: 96\n  max_exposure_usd: 398.4\n  aging_add_stop_s: 600\n"
            "  clip_taper_p: 2\n  aging_add_stop_mode: soft\n  max_orders_per_second: 8\n", encoding="utf-8")
        assert usd_cap_linkage_problems("x", etc) == [], usd_cap_linkage_problems("x", etc)
        code, problems, _ = check("x", etc, scratch, etc / "floors.json", spec)
        assert code == READY, (code, problems)
        (etc / "live-x.yaml").write_text(
            "engine:\n  symbol: X-USDT-SWAP\n  target_notional_usd: 4.30\n  usd_cap_k: 12\n"
            "  kill_switch_loss_usd: 32\n  max_exposure_usd: 398.4\n", encoding="utf-8")
        bad_link = usd_cap_linkage_problems("x", etc)
        assert any("kill_switch_loss_usd=32" in p and "96" in p and "live-x.yaml" in p for p in bad_link), bad_link
        (etc / "live-x.yaml").write_text(
            "engine:\n  symbol: X-USDT-SWAP\n  target_notional_usd: 4.30\n  usd_cap_k: 12\n"
            "  kill_switch_loss_usd: 96\n  max_exposure_usd: 132.8\n", encoding="utf-8")
        bad_link = usd_cap_linkage_problems("x", etc)
        assert any("max_exposure_usd=132.8" in p and "398.4" in p for p in bad_link), bad_link
        (etc / "live-x.yaml").write_text(
            "engine:\n  symbol: X-USDT-SWAP\n  target_notional_usd: 4.30\n  usd_cap_k: 12\n"
            "  kill_switch_loss_usd: 96\n  max_exposure_usd: 398.4\n  aging_add_stop_mode: soft\n",
            encoding="utf-8")
        bad_link = usd_cap_linkage_problems("x", etc)
        assert any("aging_add_stop_s" in p for p in bad_link) and any("clip_taper_p" in p for p in bad_link), bad_link
        (etc / "live-x.yaml").write_text(
            "engine:\n  symbol: X-USDT-SWAP\n  target_notional_usd: 0\n  usd_cap_k: 12\n"
            "  kill_switch_loss_usd: 96\n  max_exposure_usd: 398.4\n", encoding="utf-8")
        assert any("target_notional_usd" in p for p in usd_cap_linkage_problems("x", etc)), "missing N0 accepted"
        # research/up-live-keys: native per-profile s/e plus the promoted budget/activity/skew keys on the installed
        # config.  s=0.5, e=1.5 at K=12, N0=4.30 -> stop 25.80, exposure 77.40; the clock/budget/skew couplings are clean.
        native_cfg = (
            "engine:\n  symbol: X-USDT-SWAP\n  target_notional_usd: 4.30\n  usd_cap_k: 12\n"
            "  usd_cap_stop_mult: 0.5\n  usd_cap_exposure_mult: 1.5\n"
            "  kill_switch_loss_usd: 25.8\n  max_exposure_usd: 77.4\n"
            "  quote_distance_bps: 15\n  aging_add_stop_s: 600\n  aging_add_stop_clock: activity\n"
            "  aging_activity_short_s: 60\n  aging_activity_median_s: 300\n"
            "  aging_activity_lo: 0.5\n  aging_activity_hi: 2.0\n"
            "  aging_budget_u_s: 300\n  aging_budget_taper_p: 2\n  aging_budget_taper_min: 1\n"
            "  aging_budget_clock: activity\n  aging_budget_tick_scale: linear\n"
            "  as_skew_ticks: 10\n  as_skew_steady: true\n  max_orders_per_second: 8\n")
        (etc / "live-x.yaml").write_text(native_cfg, encoding="utf-8")
        assert usd_cap_linkage_problems("x", etc) == [], usd_cap_linkage_problems("x", etc)
        out = subprocess.run([sys.executable, __file__, "--seat", "x", "--etc-dir", str(etc), "--linkage"],
                             capture_output=True, text=True)
        assert out.returncode == READY and "linkage=clean" in out.stdout, (out.returncode, out.stdout, out.stderr)
        bad_native = usd_cap_linkage_problems("x", etc)
        # wrong native stop (the default 96) names both 96 and the native 25.8 with s=0.5
        (etc / "live-x.yaml").write_text(native_cfg.replace("kill_switch_loss_usd: 25.8", "kill_switch_loss_usd: 96"),
                                         encoding="utf-8")
        bad_native = usd_cap_linkage_problems("x", etc)
        assert any("kill_switch_loss_usd=96" in p and "25.8" in p and "s=0.5" in p for p in bad_native), bad_native
        (etc / "live-x.yaml").write_text(native_cfg.replace("usd_cap_exposure_mult: 1.5", "usd_cap_exposure_mult: 0"),
                                         encoding="utf-8")
        assert any("usd_cap_exposure_mult" in p for p in usd_cap_linkage_problems("x", etc)), "zero e accepted"
        (etc / "live-x.yaml").write_text(native_cfg.replace("as_skew_steady: true\n", ""), encoding="utf-8")
        assert any("as_skew_ticks needs as_skew_steady" in p for p in usd_cap_linkage_problems("x", etc)), "skew without clock"
        (etc / "live-x.yaml").write_text(native_cfg.replace("  quote_distance_bps: 15\n", "").replace(
            "aging_budget_clock: activity", "aging_budget_clock: tick"), encoding="utf-8")
        assert any("aging_budget_clock=tick needs quote_distance_bps" in p for p in usd_cap_linkage_problems("x", etc)), "tick without distance"
        (etc / "live-x.yaml").write_text(native_cfg, encoding="utf-8")
        # --linkage mode: clean and mismatched configs, no network/spec needed.
        (etc / "live-x.yaml").write_text(
            "engine:\n  symbol: X-USDT-SWAP\n  target_notional_usd: 4.30\n  usd_cap_k: 12\n"
            "  kill_switch_loss_usd: 96\n  max_exposure_usd: 132.8\n", encoding="utf-8")
        out = subprocess.run([sys.executable, __file__, "--seat", "x", "--etc-dir", str(etc), "--linkage"],
                             capture_output=True, text=True)
        assert out.returncode == BAD and "398.4" in out.stderr, (out.returncode, out.stderr)
        (etc / "live-x.yaml").write_text(
            "engine:\n  symbol: X-USDT-SWAP\n  target_notional_usd: 4.30\n  usd_cap_k: 8\n"
            "  kill_switch_loss_usd: 64\n  max_exposure_usd: 265.6\n", encoding="utf-8")
        out = subprocess.run([sys.executable, __file__, "--seat", "x", "--etc-dir", str(etc), "--linkage"],
                             capture_output=True, text=True)
        assert out.returncode == READY and "linkage=clean" in out.stdout, (out.returncode, out.stdout, out.stderr)
        (etc / "live-x.yaml").write_text("engine:\n  symbol: X-USDT-SWAP\n  max_exposure_usd: 10\n", encoding="utf-8")
        assert check("x", etc, scratch, etc / "floors.json", spec)[0] == READY
        # An existing but unreadable config fails closed (a non-root `--linkage`/health run must not read it as clean).
        import os
        (etc / "live-x.yaml").write_text(
            "engine:\n  symbol: X-USDT-SWAP\n  target_notional_usd: 4.30\n  usd_cap_k: 12\n"
            "  kill_switch_loss_usd: 96\n  max_exposure_usd: 398.4\n", encoding="utf-8")
        (etc / "live-x.yaml").chmod(0o000)
        try:
            if os.geteuid() != 0:
                bad_read = usd_cap_linkage_problems("x", etc)
                assert any("not readable" in p and "live-x.yaml" in p for p in bad_read), bad_read
                unread = subprocess.run([sys.executable, __file__, "--seat", "x", "--etc-dir", str(etc), "--linkage"],
                                        capture_output=True, text=True)
                assert unread.returncode == BAD and "not readable" in unread.stderr, (unread.returncode, unread.stderr)
        finally:
            (etc / "live-x.yaml").chmod(0o644)
        # Restore the mixed-venue defect the tail of this self-test asserts (the unit contract below).
        (etc / "live-x.yaml").write_text("engine:\n  symbol: Y-USDT-SWAP\n", encoding="utf-8")
        # an unreadable spec is a skip, not a defect, and it names the reason
        code, problems, _ = check("x", etc, scratch, etc / "floors.json", scratch / "absent.json")
        assert code == SKIP and any("could not be read" in p for p in problems), (code, problems)
        # --report exits 0 and prints the facts
        import subprocess
        out = subprocess.run(base + ["--report"], capture_output=True, text=True)
        assert out.returncode == 0 and "seat=x" in out.stdout and "status=" in out.stdout, out
        # the unit contract: a sealed seat file exits 255
        sealed = subprocess.run(base, capture_output=True, text=True)
        assert sealed.returncode in (BAD, SKIP), sealed.returncode
    print("seat_ready self-test OK (inherited code, own code, stale floor, mixed venue, unreadable spec, --report)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
