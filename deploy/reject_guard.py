#!/usr/bin/env python3
"""The rejection guard: a seat that quotes all window and never trades is a fault, not a quiet market.

The NES's last session (2026-12-03 02:35-04:30 UTC) was 4,028 orders, 1,337 `venue:51006` rejections and **zero
fills** -- the line retired on what looked like a symbol verdict and was a price-band accident. This guard reads a
seat's order record and flags the silent-dead shape: a rejection rate over 20 % or a run of more than 50 consecutive
rejections. Read-only; it prints and exits non-zero on a flag so a timer or a report can act on it.

**The record cannot see an adapter cap refusal.** An order the adapter refuses before the wire emits no `report` row,
so a session that spent its session budget reads as thousands of `order` rows and ~0 rejects (NES 2026-12-18: ~750k
refusals invisible to the record scan). The engine now writes `adapter_cap`, `orders_sent`/`max_orders` and the last
beat's `refused_delta` in `runtime-<seat>.json`; `--runtime` reads that latch and a refusal storm (`refused_delta >= 10`
while active and neither risk-paused nor kill-switched) from the same file, and a normal risk pause or scheduled
standby alarms nothing. The stall pass already names a missing or stale runtime.

Usage:
  python3 deploy/reject_guard.py --file /var/lib/toyquant/live_orders.csv
  python3 deploy/reject_guard.py --file /var/lib/toyquant/live-nes_orders.csv --runtime /var/lib/toyquant/runtime-nes.json
  python3 deploy/reject_guard.py --file out/runtime/record-up-w1.csv --rate 0.2 --run 50
"""
from __future__ import annotations

import argparse
import csv
import json
import sys
import time
from contextlib import nullcontext
from pathlib import Path

# The same threshold the heartbeat uses for `state=refusing` (src/app/heartbeat.h): the refusal storm is the per-beat
# delta, not the cumulative counter. A risk pause or a standby beat cannot reach it, because the seat is not sending.
REFUSAL_STORM_DELTA = 10
# The runtime file is rewritten at every heartbeat (60 s); an older file is a stalled seat, which the stall pass names.
RUNTIME_MAX_AGE_S = 600.0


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


def runtime_alarms(path: Path, seat: str = "", max_age_s: float = RUNTIME_MAX_AGE_S,
                   now: float | None = None) -> tuple[list[str], dict, str]:
    """The runtime-state half of the guard: the adapter cap latch and a refusal storm, read from the engine's JSON.

    Returns `(alarms, summary, note)`. A missing/stale/unreadable file alarms nothing and says why in the note; the
    stall pass is what names a stalled or dark seat. The latch is `adapter_cap` or, as a fallback for an engine that
    wrote only the budget, `max_orders > 0 and orders_sent >= max_orders`. A refusal storm is the last beat's
    `refused_delta >= REFUSAL_STORM_DELTA` while the seat is active and neither risk-paused nor kill-switched: a
    normal risk pause (`risk_paused=true`) and a scheduled standby (`regime=standby`) never reach this branch.
    """
    clock = time.time() if now is None else now
    if not path.exists():
        return [], {}, "runtime state is absent"
    age = clock - path.stat().st_mtime
    if max_age_s > 0 and age > max_age_s:
        return [], {}, f"runtime state is {age:.0f}s old (over {max_age_s:.0f}s)"
    try:
        data = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, ValueError) as error:
        return [], {}, f"runtime state could not be read: {error}"
    label = seat or (path.stem[len("runtime-"):] if path.stem.startswith("runtime-") else path.stem)
    orders_sent = data.get("orders_sent") or 0
    max_orders = data.get("max_orders") or 0
    refused = data.get("refused_by_adapter") or 0
    refused_delta = data.get("refused_delta") or 0
    risk_paused = bool(data.get("risk_paused"))
    kill_switch = bool(data.get("kill_switch"))
    halted = bool(data.get("halted"))
    regime = str(data.get("regime") or "")
    position = data.get("position_units", "n/a")
    cap = bool(data.get("adapter_cap")) or (
        isinstance(max_orders, (int, float)) and max_orders > 0
        and isinstance(orders_sent, (int, float)) and orders_sent >= max_orders)
    alarms: list[str] = []
    if cap:
        alarms.append(f"ADAPTER_CAP seat={label} orders_sent={orders_sent} max_orders={max_orders} "
                      f"refused_by_adapter={refused} position={position} state=adapter_cap")
    elif (refused_delta >= REFUSAL_STORM_DELTA and regime == "active" and not risk_paused and not kill_switch
          and not halted):
        alarms.append(f"REFUSAL_STORM seat={label} refused_delta={refused_delta} refused_by_adapter={refused} "
                      f"orders_sent={orders_sent} max_orders={max_orders} position={position} state=refusing")
    summary = {"seat": label, "adapter_cap": cap, "orders_sent": orders_sent, "max_orders": max_orders,
               "refused_by_adapter": refused, "refused_delta": refused_delta,
               "risk_paused": risk_paused, "kill_switch": kill_switch, "regime": regime}
    return alarms, summary, ""


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--file", default="",
                    help="the seat's order record; absent with --runtime runs the runtime checks only")
    ap.add_argument("--runtime", default="",
                    help="the engine's runtime-<seat>.json (adapter cap latch and refusal storm)")
    ap.add_argument("--seat", default="", help="the seat name for messages (default: from the runtime file name)")
    ap.add_argument("--runtime-max-age", type=float, default=RUNTIME_MAX_AGE_S,
                    help="treat an older runtime file as stale; the stall pass names it")
    ap.add_argument("--rate", type=float, default=0.20, help="the rejection-rate alarm (default 0.20)")
    ap.add_argument("--run", type=int, default=50, help="the consecutive-rejection alarm (default 50)")
    ap.add_argument("--tail-rows", type=int, default=0,
                    help="scan only the most recent N data rows (0 = whole record; the wrapper passes 200000)")
    a = ap.parse_args()
    if not a.file and not a.runtime:
        print("reject_guard: needs --file, --runtime, or both", file=sys.stderr)
        return 2
    alarms: list[str] = []
    runtime_summary: dict = {}
    if a.runtime:
        rt_alarms, runtime_summary, rt_note = runtime_alarms(Path(a.runtime), a.seat, a.runtime_max_age)
        alarms.extend(rt_alarms)
        if rt_alarms:
            for line in rt_alarms:
                print(f"reject_guard: {line}")
        elif runtime_summary:
            print(f"reject_guard: runtime {runtime_summary['seat']}: adapter_cap={runtime_summary['adapter_cap']} "
                  f"orders_sent={runtime_summary['orders_sent']} max_orders={runtime_summary['max_orders']} "
                  f"refused_by_adapter={runtime_summary['refused_by_adapter']} "
                  f"refused_delta={runtime_summary['refused_delta']}")
        elif rt_note:
            print(f"reject_guard: runtime {rt_note}", file=sys.stderr)
    if a.file:
        path = Path(a.file)
        if path.exists():
            s = scan(path, a.tail_rows)
            top = ", ".join(f"{k}={v}" for k, v in sorted(s["reasons"].items(), key=lambda kv: -kv[1])[:3]) or "none"
            scope = f"; scanned {s['scanned']} rows" + (f" (last {s['tail']})" if s["tail"] else "")
            print(f"reject_guard: {path}: orders {s['orders']}, rejects {s['rejects']} "
                  f"({s['rate']:.1%}), longest run {s['longest_run']}; reasons: {top}{scope}")
            if s["rate"] > a.rate:
                alarms.append(f"the rejection rate {s['rate']:.1%} is over {a.rate:.0%}")
            if s["longest_run"] > a.run:
                alarms.append(f"{s['longest_run']} consecutive rejections are over {a.run}")
        elif not alarms:
            print(f"reject_guard: {path} does not exist -- named, not zeroed", file=sys.stderr)
            return 2
        else:
            print(f"reject_guard: {path} does not exist -- the runtime alarm above still stands", file=sys.stderr)
    if alarms:
        print("reject_guard: ALARM -- " + "; ".join(alarms), file=sys.stderr)
        return 1
    print("reject_guard: OK")
    return 0


if __name__ == "__main__":
    sys.exit(main())
