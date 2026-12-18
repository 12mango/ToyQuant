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
from contextlib import nullcontext
from pathlib import Path


def _tail_lines(path: Path, n: int) -> list[bytes]:
    """The last n lines of a file, reading backwards in 1 MiB blocks (bounded I/O for a multi-day all-day record)."""
    import os
    if n <= 0:
        return path.read_bytes().splitlines()
    with path.open("rb") as f:
        f.seek(0, os.SEEK_END); pos = f.tell(); data = b""
        while pos > 0 and data.count(b"\n") <= n:
            step = min(1 << 20, pos); pos -= step; f.seek(pos); data = f.read(step) + data
        lines = data.splitlines()
        if pos > 0 and lines:
            lines = lines[1:]          # the first line may be partial
        return lines[-n:] if n > 0 else lines


def scan(path: Path, tail_rows: int = 0) -> dict:
    """One pass over the record: orders and reports together, no second read.

    `tail_rows > 0` reads only the most recent `tail_rows` data rows **when the record is larger than 32 MiB** (the
    all-day seats' records keep growing; the alarm is about the session in force, and a bounded tail keeps the work
    bounded); a smaller record is read whole.  `tail_rows = 0` is the whole-record read used by the self-tests.
    """
    orders = 0
    rejects = 0
    longest_run = 0
    current_run = 0
    reasons: dict[str, int] = {}
    scanned = 0
    with path.open(newline="", encoding="utf-8") as handle:
        header = next(csv.reader(handle), None)
    if not header:
        return {"orders": 0, "rejects": 0, "rate": 0.0, "longest_run": 0, "reasons": {}, "scanned": 0, "tail": 0}
    col = {name: i for i, name in enumerate(header)}
    for needed in ("kind", "exec_type", "reject_reason"):
        if needed not in col:
            raise SystemExit(f"reject_guard: {path} has no {needed} column (header: {header[:6]})")
    kind_i, exec_i, reason_i = col["kind"], col["exec_type"], col["reject_reason"]
    # A record below 32 MiB is read whole (one pass is cheaper than a backward scan + decode); a larger one is read
    # from its recent tail only, so the guard's work is bounded even when an all-day seat has run for weeks.
    use_tail = bool(tail_rows and tail_rows > 0 and path.stat().st_size > 32 * 1024 * 1024)
    if use_tail:
        raw = _tail_lines(path, tail_rows + 1)
        rows = list(csv.reader(line.decode("utf-8", "replace") for line in raw))
        if rows and rows[0] == header:
            rows = rows[1:]
        if len(rows) > tail_rows:
            rows = rows[-tail_rows:]
        iterator = rows
        opened = nullcontext()
    else:
        opened = path.open(newline="", encoding="utf-8")

    with opened as handle:
        if not use_tail:
            reader = csv.reader(handle)
            next(reader, None)
            iterator = reader
        for row in iterator:
            if len(row) <= max(kind_i, exec_i, reason_i):
                continue
            scanned += 1
            kind = row[kind_i]
            if kind == "order":
                orders += 1
            elif kind == "report":
                if row[exec_i] == "rejected":
                    rejects += 1
                    current_run += 1
                    longest_run = max(longest_run, current_run)
                    reason = row[reason_i] or "unknown"
                    reasons[reason] = reasons.get(reason, 0) + 1
                else:
                    current_run = 0
    # A tail can start inside a rejection run and hold reports without their orders; a report rejection still
    # counts (the rate denominator is never below the rejected count).
    rate = rejects / orders if orders else (1.0 if rejects else 0.0)
    if orders and rejects > orders:
        rate = 1.0
    return {"orders": orders, "rejects": rejects, "rate": rate, "longest_run": longest_run, "reasons": reasons,
            "scanned": scanned, "tail": min(tail_rows, scanned) if use_tail else 0}


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--file", required=True)
    ap.add_argument("--rate", type=float, default=0.20, help="the rejection-rate alarm (default 0.20)")
    ap.add_argument("--run", type=int, default=50, help="the consecutive-rejection alarm (default 50)")
    ap.add_argument("--tail-rows", type=int, default=0,
                    help="scan only the most recent N data rows (0 = whole record; the wrapper passes 200000)")
    a = ap.parse_args()
    path = Path(a.file)
    if not path.exists():
        print(f"reject_guard: {path} does not exist -- named, not zeroed", file=sys.stderr)
        return 2
    s = scan(path, a.tail_rows)
    top = ", ".join(f"{k}={v}" for k, v in sorted(s["reasons"].items(), key=lambda kv: -kv[1])[:3]) or "none"
    scope = f"; scanned {s['scanned']} rows" + (f" (last {s['tail']})" if s["tail"] else "")
    print(f"reject_guard: {path}: orders {s['orders']}, rejects {s['rejects']} "
          f"({s['rate']:.1%}), longest run {s['longest_run']}; reasons: {top}{scope}")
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
