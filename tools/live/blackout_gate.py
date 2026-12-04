#!/usr/bin/env python3
"""The black-swan blackout: skip a window whose four hours before the open already moved the market past 8 percent.

**What this gate is, and what it is not.** It is an insurance policy and not a timing rule. It was approved on
2026-12-04 after the loss attribution (private/docs/archive/studies.md, "Loss attribution corrected"): the one live
loss, 2026-12-03 (-15.87 USD), was the only day in 60 whose four hours before the 12:30Z open carried an extreme BTC
move -- 10.39 percent range, -7.59 percent -- and its window then reversed +3.79 percent into a whipsaw. The other
deep losses, and the deepest amplitude days, were quiet on the pre-window backdrop; the weekend/holiday hypothesis was
refuted by the money (weekends +7.49 USD, holidays +3.09, weekdays -0.07 over 35 days). So the gate is **N = 1
evidence**: one day, one threshold that is a round number rather than a fitted one. It is deliberately coarse, it is
not validated by a sample, and it must not be quoted as a statistical result. It lives outside the strategy kernel:
a systemd `ExecCondition=` line, nothing in the C++ engine, no order-path change.

**The unit line and the exit codes** (the same shape as `liquidity_gate.py`, for the same reason):

    ExecCondition=/usr/bin/python3 /opt/toyquant/tools/live/blackout_gate.py --row

0 lets the window open. **1-254 tells systemd the condition was not met: the unit is skipped and not marked failed** --
a violent pre-window is a market fact, not a broken seat, and an `ExecStartPre=` returning 3 would mark the unit
Failed and fire the notifier. **255 is the only code that fails the unit**, reserved for an internal error. "Cannot
see the BTC series" is a skip and not a pass: a gate that opens when it is blind is not a gate.

    python3 tools/live/blackout_gate.py                      # measure now, exit 0 or 3
    python3 tools/live/blackout_gate.py --row --at 2026-12-03T12:30:00Z   # the day the gate would have skipped
    python3 tools/live/blackout_gate.py --self-test
"""
import argparse
import json
import sys
import urllib.request
from datetime import datetime, timezone, timedelta

BASE = "https://www.okx.com/api/v5/market/history-candles"
PASS = 0
SKIP = 3
ERROR = 255
# The coarse thresholds: a round number and a four-hour lookback. The record names the evidence and its N = 1 limit;
# a move of a different shape (a slow grind) is outside this gate by construction, and the in-window kill switch is
# still the hard bound.
DEFAULT_LEADER = "BTC-USDT-SWAP"
DEFAULT_LOOKBACK_HOURS = 4.0
DEFAULT_THRESHOLD_PCT = 8.0


def fetch(inst, start_ms, end_ms, timeout=30):
    url = f"{BASE}?instId={inst}&bar=15m&limit=100&after={end_ms}"
    request = urllib.request.Request(url, headers={"User-Agent": "Mozilla/5.0"})
    page = json.load(urllib.request.urlopen(request, timeout=timeout))["data"]
    # A venue candle row is [ts, open, high, low, close, ...]: the range reads the high and the low, not the open.
    bars = sorted((int(row[0]), float(row[2]), float(row[3])) for row in page)  # ts, high, low
    return [b for b in bars if start_ms <= b[0] < end_ms]


def range_pct(bars):
    """The lookback's range: the highest high over the lowest low, in percent. None when there is nothing to read."""
    bars = [b for b in bars if b[1] > 0 and b[2] > 0]
    if not bars:
        return None
    high = max(b[1] for b in bars)
    low = min(b[2] for b in bars)
    return (high / low - 1.0) * 100.0 if low else None


def verdict(measured, threshold):
    """PASS below the threshold, SKIP at or above it (the edge is the conservative side)."""
    if measured is None:
        return SKIP, "unreadable"
    return (PASS, "pass") if measured < threshold else (SKIP, "skip")


def self_test():
    closed = [(i * 900_000, 100.0 + i, 99.0 + i) for i in range(16)]
    assert range_pct(closed) is not None and range_pct(closed) > 8.0, range_pct(closed)
    flat = [(i * 900_000, 100.0 + (0.2 if i % 2 else 0.0), 100.0) for i in range(16)]
    measured = range_pct(flat)
    assert measured is not None and abs(measured - 0.2) < 1e-6, measured
    assert verdict(7.9, 8.0)[0] == PASS and verdict(7.9, 8.0)[1] == "pass"
    assert verdict(8.0, 8.0)[0] == SKIP and verdict(8.0, 8.0)[1] == "skip"
    assert verdict(None, 8.0)[0] == SKIP
    print("blackout_gate self-test OK (range arithmetic, the pass/skip edge, and an unreadable series skipping)")
    return 0


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--leader", default=DEFAULT_LEADER, help="the instrument whose pre-window move gates the seat")
    parser.add_argument("--lookback-hours", type=float, default=DEFAULT_LOOKBACK_HOURS)
    parser.add_argument("--threshold-pct", type=float, default=DEFAULT_THRESHOLD_PCT,
                        help="the four-hour range at or above which the window is skipped (a coarse integer)")
    parser.add_argument("--at", help="pretend it is this UTC instant (the window's open); default now")
    parser.add_argument("--row", action="store_true", help="print the one key=value line the journal keeps")
    parser.add_argument("--self-test", action="store_true")
    args = parser.parse_args()
    if args.self_test:
        return self_test()
    now = datetime.fromisoformat(args.at).replace(tzinfo=timezone.utc) if args.at else datetime.now(timezone.utc)
    start = now - timedelta(hours=args.lookback_hours)
    try:
        bars = fetch(args.leader, int(start.timestamp() * 1000), int(now.timestamp() * 1000))
        measured = range_pct(bars)
    except Exception as exc:  # noqa: BLE001 -- a venue that cannot be read is a skip with its reason, never a pass
        measured, error = None, f"{type(exc).__name__}: {exc}"
        code, reason = verdict(None, args.threshold_pct)
        if args.row:
            print(f"blackout_gate verdict=skip reason=unreadable leader={args.leader} at={now:%Y-%m-%dT%H:%M:%SZ} "
                  f"error={error}")
        else:
            print(f"blackout_gate: skip (unreadable {args.leader}: {error})", file=sys.stderr)
        return code
    code, reason = verdict(measured, args.threshold_pct)
    detail = (f"range_pct={measured:.2f} threshold_pct={args.threshold_pct:.2f} leader={args.leader} "
              f"lookback_h={args.lookback_hours:g} window={start:%Y-%m-%dT%H:%MZ}..{now:%Y-%m-%dT%H:%MZ}")
    if args.row:
        print(f"blackout_gate verdict={reason} {detail}")
    elif code == SKIP:
        print(f"blackout_gate: skip the window -- {detail}", file=sys.stderr)
    return code


if __name__ == "__main__":
    try:
        sys.exit(main())
    except SystemExit:
        raise
    except Exception:  # noqa: BLE001 -- an internal error is the only code that fails the unit
        import traceback
        traceback.print_exc()
        sys.exit(ERROR)
