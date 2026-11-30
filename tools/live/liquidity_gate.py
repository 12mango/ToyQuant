#!/usr/bin/env python3
"""The L4 liquidity gate: is this instrument's last day a live market, or a dead season?

A seat whose volume has a season earns nothing in the dead one and pays the fee anyway -- NES is the worked example: 4
fills across 27 measured days in the two months before its live one, then 28 fills in a month. This checks that *before*
the window opens, from one public series the venue serves without a key, and it is a thin wrapper on
`tools/live/venue_context.py` rather than a second fetcher: `turnover_24h_usd` over the 24 hours before the window's open
is already what that tool measures, for the ledger's own columns.

**What each exit code means, and why the unit line is `ExecCondition=`.** A unit line is

    ExecCondition=/usr/bin/python3 /opt/toyquant/tools/live/liquidity_gate.py --config ... --floor-usd N

0 lets the window open. **1-254 tells systemd the condition was not met: the unit is skipped and is not marked failed**,
which is what a quiet instrument deserves -- an `ExecStartPre=` returning 3 marks the unit `Failed`, puts the manager in
`degraded` and fires the failure path (measured on this host, twice, before this file existed), which is a red alert for a
market that is simply closed for the season. **255 is the only code that fails the unit**, reserved for an internal error:
a bug in this file, not a reading about the venue. "Cannot see the series" is a skip and not a pass, because a gate that
opens when it is blind is not a gate.

    python3 tools/live/liquidity_gate.py --instrument NES-USDT-SWAP --floor-usd 8000000
    python3 tools/live/liquidity_gate.py --config /etc/toyquant/live.yaml --floor-usd 8000000 --row
    python3 tools/live/liquidity_gate.py --self-test

`--row` prints the one `key=value` line the journal keeps, so a skipped window still says which number and which floor.
The floor is a per-seat exogenous constant -- the owner's, like `Cap` -- derived from the instrument's own dead and live
months and never from a window that happened to be positive; the ROADMAP's L4 row carries the derivation.

The unit line names no number: `--floor-usd` defaults to `config/liquidity_floors.json`'s entry for the instrument, so a
second seat carries its own floor on one shared unit shape and a new instrument is a row in that file. An instrument with
no entry there is a configuration error and refuses the start (`255`), because a gate whose floor was not written for it is
not a gate.
"""
import argparse
import json
import sys
from pathlib import Path
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools" / "live"))
import live_config  # noqa: E402  (the config reader, one implementation)
import venue_context  # noqa: E402  (the fetcher, one implementation)

PASS = 0
SKIP = 3
# The only code that fails the unit. `ExecCondition` treats 1-254 as "not met, skip"; 255 (or a signal) is a failure.
FAIL = 255


def decide(turnover, floor):
    """The whole decision as a value: `(exit code, the one line a journal keeps)`.

    Three outcomes and no fourth. A missing series is a skip, because "cannot see" is not "live"; a figure below the floor
    is a skip, because a quiet instrument is the case this exists for; anything else passes. Nothing here returns 255: an
    internal error is the caller's, so the failure code keeps its meaning.
    """
    if turnover is None:
        return SKIP, ("turnover_24h_usd unmeasurable (the venue's series is empty or refused): a gate that cannot see "
                      "does not open")
    if turnover < floor:
        return SKIP, (f"turnover_24h_usd={turnover:.0f} < floor {floor:.0f}: the instrument's last day is a dead season, "
                      f"so this window is skipped")
    return PASS, f"turnover_24h_usd={turnover:.0f} >= floor {floor:.0f}"


def instrument_of(args):
    """`--instrument` or the seat's own `engine.symbol`; both, and they must agree."""
    symbol = args.instrument
    if args.config:
        values = live_config.parse(Path(args.config).read_text(encoding="utf-8"), args.config)
        named = values.get(("engine", "symbol"))
        if symbol and named and symbol != named:
            raise SystemExit(f"liquidity_gate: --instrument {symbol} and {args.config}'s engine.symbol {named} disagree")
        symbol = symbol or named
    if not symbol:
        raise SystemExit("liquidity_gate: name the instrument with --instrument or --config")
    return symbol



def window_open(text):
    """The window's open as an aware UTC instant; a bound with no zone is refused, as everywhere else in this tree."""
    from datetime import datetime, timezone
    if not text:
        return datetime.now(timezone.utc)
    cleaned = text.strip()
    if cleaned.endswith("Z"):
        cleaned = cleaned[:-1] + "+00:00"
    parsed = datetime.fromisoformat(cleaned)
    if parsed.tzinfo is None:
        raise SystemExit("liquidity_gate: --at needs its zone (…Z or +00:00); the window is named in UTC")
    return parsed.astimezone(timezone.utc)


def self_test():
    """The three outcomes, and the promise that no reading can produce the unit-failure code."""
    assert decide(9e8, 8e6)[0] == PASS, decide(9e8, 8e6)
    assert decide(1e6, 8e6)[0] == SKIP, decide(1e6, 8e6)
    assert decide(None, 8e6)[0] == SKIP, decide(None, 8e6)
    for turnover in (None, 0.0, 1e6, 1e9):
        code, reason = decide(turnover, 8e6)
        assert code in (PASS, SKIP) and reason, (turnover, code, reason)
        assert code != FAIL, "a reading must never produce the unit-failure code"
    # The reason names the number and the floor: a skipped window that says only "skipped" costs a round trip.
    assert "floor 8000000" in decide(1e6, 8e6)[1], decide(1e6, 8e6)
    # A bound with no zone is refused rather than read as local time, which is how a window moves by hours.
    try:
        window_open("2026-11-30T13:30")
    except SystemExit as refused:
        assert "zone" in str(refused), refused
    else:
        raise AssertionError("a bound with no zone was accepted")
    print("liquidity_gate self-test OK (pass, dead season and unmeasurable are 0/3/3; no reading yields 255; the reason "
          "names the number and the floor; a zoneless bound is refused)")
    return 0


ROOT = Path(__file__).resolve().parents[2]
FLOORS = ROOT / "config" / "liquidity_floors.json"


def floor_of(symbol):
    """The registered floor for one instrument, or None when the file has no entry for it."""
    try:
        data = json.loads(FLOORS.read_text())
    except (OSError, ValueError):
        return None
    value = data.get(symbol)
    return float(value) if isinstance(value, (int, float)) and value > 0 else None


def main(argv):
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--instrument", default="", help="the seat's instrument; taken from --config when omitted")
    parser.add_argument("--config", default="", help="the seat's live.yaml, for its engine.symbol")
    parser.add_argument("--floor-usd", type=float, default=0.0,
                        help="the per-seat turnover floor a live season must clear (the owner's constant)")
    parser.add_argument("--at", default="", help="the window's open, ISO-8601 UTC (default: now)")
    parser.add_argument("--row", action="store_true", help="print the one key=value line the journal keeps")
    parser.add_argument("--self-test", action="store_true")
    args = parser.parse_args(argv)
    if args.self_test:
        return self_test()
    symbol = instrument_of(args)
    if args.floor_usd <= 0.0:
        # A gate with no floor passes everything, which reads as a working gate. The floor is the instrument's row in
        # `config/liquidity_floors.json`, and a missing row is refused as a *failure* rather than a skip: the operator
        # asked for a gate and did not write one for this instrument.
        args.floor_usd = floor_of(symbol) or 0.0
        if args.floor_usd <= 0.0:
            print(f"liquidity_gate: no floor for {symbol} in config/liquidity_floors.json; a gate without a floor "
                  f"passes every market", file=sys.stderr)
            return FAIL
    found = venue_context.context(symbol, window_open(args.at))
    turnover = found.get("turnover_24h_usd")
    code, reason = decide(turnover, args.floor_usd)
    if args.row:
        line = (f"instrument={symbol} turnover_24h_usd={'-' if turnover is None else f'{turnover:.0f}'} "
                f"floor_usd={args.floor_usd:.0f} verdict={'open' if code == PASS else 'skip'}")
    else:
        line = f"liquidity_gate: instrument={symbol} {reason}"
    print(line, file=sys.stdout if code == PASS else sys.stderr)
    return code


if __name__ == "__main__":
    try:
        sys.exit(main(sys.argv[1:]))
    except SystemExit:
        raise
    except Exception as error:  # noqa: BLE001 -- the one place a bug becomes the unit-failure code
        print(f"liquidity_gate: internal error: {error}", file=sys.stderr)
        sys.exit(FAIL)
