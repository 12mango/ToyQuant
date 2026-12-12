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

**The order venue is the second question, and it is asked here because it is the same one.** The floor above measures the
instrument on the venue this tree reads its tapes from; the orders go to the venue the seat's `RELAY_ORDER_LIVE` names.
Measured 2026-12-01 08:45Z: NES on the demo (the seats' order venue) read **ask 0.2322 x 97 and no bid, 24h volume 0**,
while production read **0.3308/0.3312 and 61.2M USD** -- so the seat quoted a book 30 percent above the market its orders
reached, and the 01:30Z window placed 2,730 orders and filled none. A maker needs two sides and a trade to stand behind
them, so the order venue's own public ticker is read first: no volume or one side and the window is skipped, whatever the
production series says. An instrument the order venue's public API does not list is `unknown` -- the private leg can still
serve an instrument the public one hides (UP is one), so `unknown` falls through to the floor rather than closing a seat on
a fact about the public API.

    python3 tools/live/liquidity_gate.py --instrument NES-USDT-SWAP --floor-usd 50000
    RELAY_ORDER_LIVE=0 python3 tools/live/liquidity_gate.py --config /etc/toyquant/live-nes.yaml --row
    python3 tools/live/liquidity_gate.py --self-test
"""
import argparse
import json
import os
import sys
import urllib.parse
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools" / "live"))
import live_config  # noqa: E402  (the config reader, one implementation)
import venue_context  # noqa: E402  (the fetcher, one implementation)

PASS = 0
SKIP = 3
# The only code that fails the unit. `ExecCondition` treats 1-254 as "not met, skip"; 255 (or a signal) is a failure.
FAIL = 255


def seat_of(config_path):
    """The seat a config path names: `/etc/toyquant/live.yaml` is seat 1, `live-<name>.yaml` the name."""
    name = os.path.basename(config_path or "")
    if name == "live.yaml":
        return "1"
    if name.startswith("live-") and name.endswith(".yaml"):
        return name[5:-5]
    return ""


def locked(lock_dir, seat):
    """The dirty lock a failed close-out leaves, or None: the window after a bad close does not start itself."""
    if not seat:
        return None
    lock = os.path.join(lock_dir, seat + ".dirty")
    try:
        if os.path.isfile(lock):
            with open(lock, encoding="utf-8", errors="replace") as handle:
                first = (handle.readline() or "").strip()
            return f"{lock}: {first or 'no reason written'}"
    except OSError:
        return None
    return None


def turnover_with_source(found, venue):
    """The 24h turnover the gate reads, and which endpoint it came from.

    The venue's hourly series is the primary: it is the series the floor was derived against. When it is empty or
    refused, the order venue's own ticker `volCcy24h` -- the 24h quote-currency volume, which for a USDT-margined swap is
    the dollar turnover -- is the fallback, so a gate that cannot read the series does not silently close a live market.
    The line says which one it read, because a floor compared against two different series is a measurement whose basis a
    reader must see.
    """
    value = (found or {}).get("turnover_24h_usd")
    if value is not None:
        return value, "venue_24h"
    numbers = (venue[1] if venue else {}) or {}
    fallback = numbers.get("volCcy24h")
    if fallback:
        return float(fallback), "venue_ticker"
    return None, "none"


def decide(turnover, floor, venue=None):
    """The whole decision as a value: `(exit code, the one line a journal keeps)`.

    Three outcomes and no fourth. A missing series is a skip, because "cannot see" is not "live"; a figure below the floor
    is a skip, because a quiet instrument is the case this exists for; anything else passes. The order venue's own market
    is checked first: a dead or one-sided book skips the window whatever the floor says, because a maker with no
    counterparty is not a quiet season, it is a window that cannot trade. Nothing here returns 255: an internal error is
    the caller's, so the failure code keeps its meaning.
    """
    if venue is not None and venue[0] in ("dead", "one_sided"):
        return SKIP, f"{venue[2]}: the order venue cannot fill a maker, so this window is skipped"
    if turnover is None:
        return SKIP, ("turnover_24h_usd unmeasurable (the venue's series is empty or refused): a gate that cannot see "
                      "does not open")
    if turnover < floor:
        return SKIP, (f"turnover_24h_usd={turnover:.0f} < floor {floor:.0f}: the instrument's last day is a dead season, "
                      f"so this window is skipped")
    return PASS, f"turnover_24h_usd={turnover:.0f} >= floor {floor:.0f}"


def order_venue_ticker(instrument, simulated, timeout=10):
    """The order venue's own public ticker, or `(None, why)`. The demo is the same host with its header."""
    query = urllib.parse.urlencode({"instId": instrument})
    try:
        payload = venue_context.public_json("/api/v5/market/ticker?" + query, timeout=timeout,
                                            simulated=simulated)
    except OSError as error:
        return None, str(error)
    rows = payload.get("data") or []
    if not rows:
        return None, f"the order venue returned no ticker row for {instrument}"
    return rows[0], ""


def venue_status(ticker, error=""):
    """What the order venue's own ticker says about whether a maker can be filled there.

    `(status, numbers, reason)`, and the status is the decision: `dead` (no 24h volume) and `one_sided` (no bid or no
    ask) close the window; `tradable` passes it to the floor; `unknown` -- unreadable, or an instrument the public API
    does not list -- is "cannot see", which is not "dead" and must not close a seat whose private leg serves it.
    """
    if ticker is None:
        return "unknown", {}, error or "the order venue's public ticker is not readable"
    try:
        bids = str(ticker.get("bidPx") or "")
        asks = str(ticker.get("askPx") or "")
        contracts = float(ticker.get("vol24h") or 0.0)
        volume = float(ticker.get("volCcy24h") or 0.0)
    except (TypeError, ValueError):
        return "unknown", {}, "the order venue's ticker is not a shape this reader knows"
    numbers = {"vol24h": contracts, "volCcy24h": volume, "bid": bids or "none", "ask": asks or "none"}
    if contracts <= 0.0 and volume <= 0.0:
        return "dead", numbers, (f"the order venue's 24h volume is 0 (vol24h={contracts:g}, "
                                 f"volCcy24h={volume:g})")
    if not bids or not asks:
        return "one_sided", numbers, (f"the order venue's book is one sided (bid={bids or 'none'}, "
                                      f"ask={asks or 'none'})")
    return "tradable", numbers, (f"the order venue trades (vol24h={contracts:g}, bid={bids}, ask={asks})")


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
    # The order venue's own market. The four shapes, with the demo's NES ticker of 2026-12-01 as the dead case and the
    # production one as the tradable case; the numbers are the venue's, the decision is this file's.
    # The seat from the config path, and the dirty lock it can leave: the plain file is seat 1, the templated one the
    # name after `live-`, and a lock file skips that seat's next window with its reason in the line.
    import tempfile
    assert seat_of("/etc/toyquant/live.yaml") == "1", seat_of("/etc/toyquant/live.yaml")
    assert seat_of("/etc/toyquant/live-nes.yaml") == "nes", seat_of("/etc/toyquant/live-nes.yaml")
    assert seat_of("") == "", seat_of("")
    with tempfile.TemporaryDirectory() as locks:
        assert locked(locks, "nes") is None
        with open(os.path.join(locks, "nes.dirty"), "w", encoding="utf-8") as handle:
            handle.write("residual 3 contracts\n")
        reason = locked(locks, "nes")
        assert reason and "residual 3 contracts" in reason, reason
        assert locked(locks, "1") is None
    # The source: the hourly series first, the order venue's ticker as the fallback, and `none` only when neither
    # answered -- the line names which one the floor was compared against.
    assert turnover_with_source({"turnover_24h_usd": 5e6}, ("tradable", {"volCcy24h": 9e6}, "")) == (5e6, "venue_24h")
    assert turnover_with_source({}, ("tradable", {"volCcy24h": 9e6}, "")) == (9e6, "venue_ticker")
    assert turnover_with_source({}, ("unknown", {}, "")) == (None, "none")
    assert venue_status(None, "ticker: timed out")[0] == "unknown"
    assert venue_status({"vol24h": "0", "volCcy24h": "0", "bidPx": "", "askPx": "0.2322"})[0] == "dead"
    assert venue_status({"vol24h": "6119532", "volCcy24h": "61195320", "bidPx": "0.3308",
                         "askPx": "0.3312"})[0] == "tradable"
    one_sided = venue_status({"vol24h": "2", "volCcy24h": "2", "bidPx": "", "askPx": "0.2322"})
    assert one_sided[0] == "one_sided"
    assert "bid=none" in one_sided[2], one_sided
    # A dead order venue closes a window the production floor would have opened; an unlisted one -- the public API's
    # 51001 -- is cannot-see and falls through rather than closing a seat the private leg serves.
    dead = venue_status({"vol24h": "0", "volCcy24h": "0", "bidPx": "", "askPx": "0.2322"})
    assert decide(9e8, 8e6, dead)[0] == SKIP, decide(9e8, 8e6, dead)
    unknown = venue_status(None, "the venue answered code 51001 (Instrument ID does not exist)")
    assert decide(9e8, 8e6, unknown)[0] == PASS, decide(9e8, 8e6, unknown)
    tradable = venue_status({"vol24h": "9", "volCcy24h": "9", "bidPx": "1", "askPx": "2"})
    assert decide(9e8, 8e6, tradable)[0] == PASS
    # The reason names the venue's own numbers, so a skipped window costs no round trip.
    assert "volume is 0" in dead[2] and "one sided" in one_sided[2], (dead, one_sided)
    print("liquidity_gate self-test OK (pass, dead season and unmeasurable are 0/3/3; a dead or one-sided order venue "
          "skips whatever the floor says and an unlisted one does not; no reading yields 255; the reason names the "
          "number and the floor; a zoneless bound is refused)")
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
    parser.add_argument("--lock-dir", default="/var/lib/toyquant/locks",
                        help="where a failed close-out leaves <seat>.dirty; a locked seat skips its next window")
    parser.add_argument("--self-test", action="store_true")
    args = parser.parse_args(argv)
    if args.self_test:
        return self_test()
    seat = seat_of(args.config)
    # The dirty lock's lifecycle was inverted on 2026-12-12: the engine writes the lock when a session starts and removes
    # it only after a clean end recon with a flat position, so a *running* seat always has one. The unit's own
    # `ExecCondition` (the start) must keep reading it -- a lock left by a bad close blocks the next start -- but the
    # patrol re-evaluates the gates while the seat runs, and under the new lifecycle the session's own lock would hold the
    # seat in standby forever (measured 2026-12-12 08:58Z: the UP was degraded one minute after a clean restart and stayed
    # dark for 1 h 50 min). The patrol sets this variable for its re-evaluation only.
    dirty = None if os.environ.get("TOYQUANT_GATE_RUNNING") == "1" else locked(args.lock_dir, seat)
    if dirty:
        # The close-out's dirty lock: a window whose previous session did not reconcile (or left a position) does not
        # start itself. The operator flattens, verifies and deletes the lock; the reason is in the journal line.
        print(f"liquidity_gate: seat {seat} is locked dirty ({dirty}); the previous window did not close cleanly, so "
              f"this one is skipped until the lock is cleared")
        return SKIP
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
    # The order venue first: the venue the orders reach is the one a quote has to be fillable on. `RELAY_ORDER_LIVE`
    # is the seat's own environment (the unit's EnvironmentFile), the same name the relay and the probe read.
    simulated = os.environ.get("RELAY_ORDER_LIVE", "").strip().lower() not in ("1", "true", "yes")
    ticker, ticker_error = order_venue_ticker(symbol, simulated)
    venue = venue_status(ticker, ticker_error)
    found = venue_context.context(symbol, window_open(args.at))
    turnover, source = turnover_with_source(found, venue)
    code, reason = decide(turnover, args.floor_usd, venue)
    numbers = venue[1]
    if args.row:
        line = (f"instrument={symbol} turnover_24h_usd={'-' if turnover is None else f'{turnover:.0f}'} "
                f"floor_usd={args.floor_usd:.0f} order_venue={'simulated' if simulated else 'live'} "
                f"order_venue_vol24h={numbers.get('vol24h', 0):g} order_venue_bid={numbers.get('bid', 'none')} "
                f"order_venue_ask={numbers.get('ask', 'none')} venue_status={venue[0]} "
                f"verdict={'open' if code == PASS else 'skip'}")
    else:
        line = f"liquidity_gate: instrument={symbol} source={source} {reason}"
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
