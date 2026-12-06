#!/usr/bin/env python3
"""The rejection guard: a seat that quotes all window and never trades is a fault, not a quiet market.

The NES's last session (2026-12-03 02:35-04:30 UTC) was 4,028 orders, 1,337 `venue:51006` rejections and **zero
fills** -- the line retired on what looked like a symbol verdict and was a price-band accident. This guard reads a
seat's order record and flags the silent-dead shape: a rejection rate over 20 % or a run of more than 50 consecutive
rejections. Read-only; it prints and exits non-zero on a flag so a timer or a report can act on it.

Usage:
  python3 deploy/reject_guard.py --file /var/lib/toyquant/live_orders.csv
  python3 deploy/reject_guard.py --file out/runtime/record-up-w1.csv --rate 0.2 --run 50
"""
from __future__ import annotations

import argparse
import csv
import sys
from pathlib import Path


def scan(path: Path) -> dict:
    orders = 0
    rejects = 0
    longest_run = 0
    current_run = 0
    reasons: dict[str, int] = {}
    with path.open(newline="", encoding="utf-8") as handle:
        reader = csv.DictReader(handle)
        for row in reader:
            if row.get("kind") != "report":
                continue
            if row.get("exec_type") == "rejected":
                rejects += 1
                current_run += 1
                longest_run = max(longest_run, current_run)
                reasons[row.get("reject_reason", "") or "unknown"] = reasons.get(
                    row.get("reject_reason", "") or "unknown", 0) + 1
            else:
                current_run = 0
            # the submission count is the order rows; count them on the same pass by their own kind
        # a second pass is not needed: the order rows are counted from the reader below
    with path.open(newline="", encoding="utf-8") as handle:
        for row in csv.DictReader(handle):
            if row.get("kind") == "order":
                orders += 1
    rate = rejects / orders if orders else 0.0
    return {"orders": orders, "rejects": rejects, "rate": rate, "longest_run": longest_run, "reasons": reasons}


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--file", required=True)
    ap.add_argument("--rate", type=float, default=0.20, help="the rejection-rate alarm (default 0.20)")
    ap.add_argument("--run", type=int, default=50, help="the consecutive-rejection alarm (default 50)")
    a = ap.parse_args()
    path = Path(a.file)
    if not path.exists():
        print(f"reject_guard: {path} does not exist -- named, not zeroed", file=sys.stderr)
        return 2
    s = scan(path)
    top = ", ".join(f"{k}={v}" for k, v in sorted(s["reasons"].items(), key=lambda kv: -kv[1])[:3]) or "none"
    print(f"reject_guard: {path}: orders {s['orders']}, rejects {s['rejects']} "
          f"({s['rate']:.1%}), longest run {s['longest_run']}; reasons: {top}")
    alarms = []
    if s["rate"] > a.rate:
        alarms.append(f"the rejection rate {s['rate']:.1%} is over {a.rate:.0%}")
    if s["longest_run"] > a.run:
        alarms.append(f"{s['longest_run']} consecutive rejections are over {a.run}")
    if alarms:
        print("reject_guard: ALARM -- " + "; ".join(alarms), file=sys.stderr)
        return 1
    print("reject_guard: OK")
    return 0


if __name__ == "__main__":
    sys.exit(main())
