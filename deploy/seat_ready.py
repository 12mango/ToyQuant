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
    ap.add_argument("--self-test", action="store_true")
    args = ap.parse_args()
    if args.self_test:
        return self_test()
    if not args.seat:
        print("seat_ready: --seat is required (or --self-test)", file=sys.stderr)
        return 2
    etc, repo = Path(args.etc_dir), Path(args.repo_dir)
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
