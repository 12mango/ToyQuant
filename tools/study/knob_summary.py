#!/usr/bin/env python3
"""One line per arm for a `tools/study/live_knobs_ab.py` log: the four columns a knob is judged on.

The tool prints, one block a day, the engine's own `[EXECUTION]`, `[PNL]` and `[STRATEGY_METRICS]` lines. Read by eye,
twenty-one of those blocks is a wall; the ladder's arms, though, differ in one number each and are compared on four:
the median fill count, the median closed P&L in bps of the maker notional, how many days were positive, and the median
pause count. This prints exactly those, one line an arm, so a ladder is a table.

    python3 tools/study/knob_summary.py out/jobs/halt6-60d-100ms.log out/jobs/halt9-60d-100ms.log

`CE(0.02)` is the owner's registered risk-aversion coefficient (docs/ROADMAP.md, "the rulers"): the column that decides a
risk lever when the tail cost ratio does not. It is the same number `tools/study/sweep_summary.py` prints for a sweep row.

**Why it is tracked rather than a `/tmp` script.** The first version of this lived in `/tmp` and a reboot would have taken
it, which is the same failure the queue's four cells exist to prevent: a number whose derivation is gone is a number
nobody can re-derive. `\\b` before `closed_pnl_usd` matters -- `gross_closed_pnl_usd` contains the same substring and is a
different number.
"""
import argparse
import re
import statistics
import sys

GAMMA = 0.02
FIELDS = ("trade_reports", "closed_pnl_usd", "maker_notional_usd", "risk_pause_count", "submitted_orders")


def days_of(path):
    """The day blocks of one log, each a dict of the fields above."""
    text = open(path, encoding="utf-8", errors="replace").read().splitlines()
    days, block = [], None
    for line in text:
        if line.startswith("=== "):
            if block:
                days.append(block)
            block = {}
            continue
        if block is None:
            continue
        for name in FIELDS:
            match = re.search(r"\b" + name + r"=([-0-9.eE+]+)", line)
            if match:
                block[name] = float(match.group(1))
    if block:
        days.append(block)
    return [day for day in days if day.get("maker_notional_usd")]


def summary(path):
    days = days_of(path)
    if not days:
        raise SystemExit(f"{path}: no day block with a maker notional -- not a live_knobs_ab log")
    closed = [day["closed_pnl_usd"] / day["maker_notional_usd"] * 1e4 for day in days]
    fills = [day.get("trade_reports", 0.0) for day in days]
    pauses = [day.get("risk_pause_count", 0.0) for day in days]
    mean = statistics.mean(closed)
    variance = statistics.variance(closed) if len(closed) > 1 else 0.0
    return {
        "days": len(days),
        "fills": statistics.median(fills),
        "closed": statistics.median(closed),
        "positive": sum(1 for value in closed if value > 0),
        "worst": min(closed),
        "pauses": statistics.median(pauses),
        "ce": mean - 0.5 * GAMMA * variance,
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("logs", nargs="+", help="one or more live_knobs_ab logs, one line an arm")
    args = parser.parse_args()
    print(f"{'log':>34} {'days':>4} {'fills':>6} {'closed':>8} {'pos':>6} {'worst':>8} {'pauses':>7} {'CE(.02)':>8}")
    for path in args.logs:
        row = summary(path)
        name = path.rsplit("/", 1)[-1]
        print(f"{name:>34} {row['days']:>4} {row['fills']:>6.0f} {row['closed']:>+8.2f} "
              f"{row['positive']:>3}/{row['days']:<2} {row['worst']:>+8.2f} {row['pauses']:>7.0f} {row['ce']:>+8.2f}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
