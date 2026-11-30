#!/usr/bin/env python3
"""What a wind-down really cost: the fills it produced against the book it was sent into.

The replay prices a residual with a constant (`--settle-taker-bps`, `--settle-slippage-ticks`) and the live session's
own statement is the only measurement of that assumption. Measured 2026-11-29: the close sold 7 contracts at 0.2177 for
-0.0889 USD, -58.3 bps of a 15.24 USD notional, against a replay assumption of 2.30 bps -- a factor of 25 -- so the
number a calibration needs is this one: the mid at the moment the wind-down began, the price the book actually offered
for that quantity, and the price the record shows it got.

    python3 tools/live/close_cost.py --depth data/v2/crypto/UP-USDT-SWAP/UP-USDT-SWAP-L2orderbook-400lv-2026-11-29.tar.gz \
        --day 2026-11-29 --at 15:30:00 --side sell --quantity 7 \
        --record /var/lib/toyquant/live_orders.csv --close-window 15:29:00-15:31:00 --symbol UP-USDT-SWAP
    python3 tools/live/close_cost.py --self-test

The other question the same archive answers is an admission rule's: on how many moments of a window could a given
quantity be taken out inside a given concession? That is a ladder -- the book sampled on a cadence, each sample walked
for every quantity -- and it runs in one pass:

    python3 tools/live/close_cost.py --depth data/v2/crypto/NES-USDT-SWAP/NES-USDT-SWAP-L2orderbook-400lv-2026-11-26.tar.gz \
        --day 2026-11-26 --from 01:00:00 --to 04:30:00 --every 900 --ladder 10,25,50,100 --side sell \
        --budget-bps 10 --tick 0.0001

The book is rebuilt from the archive's own shape -- one JSON object a line, `action=snapshot` then `action=update` with
the changed levels -- because a reader that assumed the websocket frame found nothing (measured 2026-11-27). `--quantity`
is in venue contracts, the unit the record's quantity is divided by 1e7 into.
"""
import argparse
import csv
import json
import sys
import tarfile
from datetime import datetime, timedelta, timezone
from pathlib import Path

HEADER = ("seq", "kind", "order_id", "symbol", "side", "price", "qty", "ts", "exec_type", "cancel_reason",
          "reject_reason", "liquidity_role", "fee", "owner", "tif")


def archive_lines(path):
    """The book records, one JSON object a line, whether the file is a tar.gz member or plain text."""
    if str(path).endswith((".tar.gz", ".tgz")):
        with tarfile.open(path, "r:gz") as archive:
            member = next((m for m in archive.getmembers() if m.isfile()), None)
            if member is None:
                raise SystemExit(f"close_cost: {path} carries no file")
            for line in archive.extractfile(member):
                yield line
    else:
        with open(path, "rb") as handle:
            yield from handle


def book_at(path, target_ms):
    """The two sides as price -> size, after the snapshot and every update up to `target_ms`."""
    asks, bids = {}, {}
    seen = False
    for raw in archive_lines(path):
        try:
            record = json.loads(raw)
        except json.JSONDecodeError:
            continue
        ts = int(record.get("ts", 0))
        if ts > target_ms:
            break
        if record.get("action") == "snapshot":
            asks.clear()
            bids.clear()
        seen = True
        for side, levels in ((asks, record.get("asks") or []), (bids, record.get("bids") or [])):
            for level in levels:
                price, size = float(level[0]), float(level[1])
                if size <= 0.0:
                    side.pop(price, None)
                else:
                    side[price] = size
    if not seen:
        raise SystemExit(f"close_cost: {path} has no book record at or before {target_ms}")
    return bids, asks


def walk(bids, asks, side, quantity):
    """The volume-weighted price for `quantity` contracts taken from the book, or None when it is too thin."""
    levels = sorted(bids.items(), key=lambda pair: -pair[0]) if side == "sell" \
        else sorted(asks.items(), key=lambda pair: pair[0])
    filled, cost = 0.0, 0.0
    for price, size in levels:
        take = min(size, quantity - filled)
        filled += take
        cost += take * price
        if filled >= quantity:
            return cost / quantity
    return None


def close_fills(path, since_ms, until_ms, symbol):
    """The wind-down's fills from the record: count, contracts, VWAP and fee."""
    with open(path, newline="", encoding="utf-8", errors="replace") as handle:
        reader = csv.DictReader(handle)
        if tuple(reader.fieldnames or ()) != HEADER:
            raise SystemExit(f"close_cost: {path} has columns {list(reader.fieldnames or [])}, not the recorder's fifteen")
        chosen = []
        for row in reader:
            if not (row["exec_type"] == "trade" or row["liquidity_role"]):
                continue
            if symbol and row["symbol"] != symbol:
                continue
            ts = int(row["ts"] or 0)
            if since_ms <= ts < until_ms:
                chosen.append(row)
    units = sum(int(row["qty"] or 0) for row in chosen)
    notional = sum(int(row["qty"] or 0) * float(row["price"] or 0) for row in chosen)
    fee = 0.0
    for row in chosen:
        try:
            fee += float(row["fee"] or 0)
        except ValueError:
            pass
    return {"n": len(chosen), "contracts": units / 1e7, "vwap": (notional / units) if units else None, "fee": fee}


def bps(price, mid):
    return 0.0 if mid <= 0 else (price - mid) / mid * 10000.0


def tokens(result):
    """The same measurement as one `key=value` line, because a document's marked block can only assert tokens.

    Measured 2026-11-30: the prose above is what a reader wants and the block cannot read it -- `check_docs` compares
    `key=value` fields -- so the calibration number had no way into a page except by being hand-copied. The line is
    written last and carries only numbers that are already printed above it.
    """
    fields = [f"mid={result['mid']:.6f}", f"bid={result['best_bid']:.6f}", f"ask={result['best_ask']:.6f}",
              f"quantity={result['quantity']:.0f}"]
    tick = result.get("tick")
    if tick:
        fields.append(f"spread_ticks={(result['best_ask'] - result['best_bid']) / tick:.2f}")
    walk = result["walk"]
    if walk is None:
        fields.append("walk=n/a")
    else:
        fields.append(f"walk={walk:.6f}")
        fields.append(f"walk_bps={bps(walk, result['mid']):+.2f}")
        if tick:
            fields.append(f"walk_ticks={(result['mid'] - walk) / tick:.2f}")
    fills = result.get("record")
    if fills is not None:
        fields.append(f"record_n={fills['n']}")
        if fills["vwap"] is not None:
            fields.append(f"record_vwap={fills['vwap']:.6f}")
            fields.append(f"record_bps={bps(fills['vwap'], result['mid']):+.2f}")
        fields.append(f"record_fee={fills['fee']:.6f}")
    return "close_cost: " + " ".join(fields)


def stamp(day, hhmmss):
    base = datetime.strptime(day, "%Y-%m-%d").replace(tzinfo=timezone.utc)
    hour, minute, second = (int(part) for part in hhmmss.split(":"))
    return base + timedelta(hours=hour, minutes=minute, seconds=second)


def measure(depth, day, at, side, quantity, record=None, close_window=None, symbol="", tick=None):
    """The mid, the book's price for the quantity and the record's own fill, in one dict."""
    target = stamp(day, at)
    target_ms = int(target.timestamp() * 1000)
    bids, asks = book_at(depth, target_ms)
    if not bids or not asks:
        raise SystemExit(f"close_cost: {depth} has one side empty at {day} {at}")
    best_bid, best_ask = max(bids), min(asks)
    mid = 0.5 * (best_bid + best_ask)
    result = {"mid": mid, "best_bid": best_bid, "best_ask": best_ask,
              "walk": walk(bids, asks, side, quantity), "quantity": quantity,
              "tick": tick if tick and tick > 0 else None}
    if record and close_window:
        start_text, end_text = close_window.split("-", 1)
        since = int(stamp(day, start_text).timestamp() * 1000)
        until = int(stamp(day, end_text).timestamp() * 1000)
        result["record"] = close_fills(record, since, until, symbol)
    return result


def report(result):
    lines = [f"mid at the wind-down: {result['mid']:.6f} (bid {result['best_bid']:.6f} / ask {result['best_ask']:.6f})",
             f"the book offers {result['quantity']:.0f} contract(s) at: "
             + ("-" if result["walk"] is None else f"{result['walk']:.6f}")]
    if result.get("record") is not None:
        fills = result["record"]
        vwap = "-" if fills["vwap"] is None else f"{fills['vwap']:.6f}"
        lines.append(f"the record: n={fills['n']} contracts={fills['contracts']:.0f} vwap={vwap} fee={fills['fee']:.6f}")
        if fills["vwap"] is not None:
            lines.append(f"the fill against the mid: {bps(fills['vwap'], result['mid']):+.1f} bps "
                         f"(the book's own price: "
                         + ("-" if result["walk"] is None else f"{bps(result['walk'], result['mid']):+.1f} bps") + ")")
    elif result["walk"] is not None:
        lines.append(f"the book against the mid: {bps(result['walk'], result['mid']):+.1f} bps")
    lines.append(tokens(result))
    return lines


def cost_bps(price, mid):
    """How far from the mid a walk lands, in bps, whichever side it took -- the number an admission rule compares."""
    return 0.0 if mid <= 0 else abs(price - mid) / mid * 10000.0


def sweep_samples(path, start_ms, end_ms, every_s, side, ladder):
    """The book, sampled once every `every_s` seconds, walked for each quantity on `ladder` -- in one pass.

    One pass and not one per moment, because `book_at` replays the day from its first record: that is what a single
    wind-down can afford and what a ladder of twenty-four moments across twenty-one days cannot (measured 2026-11-30:
    a 400-level day replays in seconds, so the per-moment shape would spend an hour of pure re-reading). A sample is
    taken with the book as it stood *before* the first record past that moment, so the row at 01:00:00 is the book a
    wind-down at 01:00:00 would have found. A moment whose book is empty on either side is not emitted: an absent row
    is honest, a row of zeros is not.
    """
    asks, bids = {}, {}
    samples = []
    next_ms = start_ms
    step_ms = int(every_s * 1000)
    seen = False
    for raw in archive_lines(path):
        try:
            record = json.loads(raw)
        except json.JSONDecodeError:
            continue
        ts = int(record.get("ts", 0))
        while next_ms <= end_ms and ts > next_ms:
            if seen and bids and asks:
                best_bid, best_ask = max(bids), min(asks)
                samples.append({"at_ms": next_ms, "mid": 0.5 * (best_bid + best_ask),
                                "best_bid": best_bid, "best_ask": best_ask,
                                "walks": {quantity: walk(bids, asks, side, quantity) for quantity in ladder}})
            next_ms += step_ms
        if ts > end_ms:
            break
        if record.get("action") == "snapshot":
            asks.clear()
            bids.clear()
        seen = True
        for book_side, levels in ((asks, record.get("asks") or []), (bids, record.get("bids") or [])):
            for level in levels:
                price, size = float(level[0]), float(level[1])
                if size <= 0.0:
                    book_side.pop(price, None)
                else:
                    book_side[price] = size
    return samples


def sweep_report(samples, ladder, budget_bps, day, start, end, every_s, tick=None):
    """One row a sample, then the token line: how often each quantity could be taken inside the budget."""
    lines = [f"# {day} {start}-{end} every {every_s:g} s: {len(samples)} sample(s) with a two-sided book"]
    for sample in samples:
        moment = datetime.fromtimestamp(sample["at_ms"] / 1000.0, timezone.utc).strftime("%H:%M:%S")
        fields = [moment, f"mid={sample['mid']:.6f}"]
        if tick:
            fields.append(f"spread_ticks={(sample['best_ask'] - sample['best_bid']) / tick:.2f}")
        for quantity in ladder:
            walked = sample["walks"][quantity]
            fields.append(f"q{quantity:g}=" + ("n/a" if walked is None else f"{cost_bps(walked, sample['mid']):.2f}"))
        lines.append(" ".join(fields))
    tokens_out = [f"samples={len(samples)}", f"from={start}", f"to={end}", f"every_s={every_s:g}",
                  "budget_bps=" + ("none" if budget_bps is None else f"{abs(budget_bps):.2f}")]
    for quantity in ladder:
        values = [cost_bps(sample["walks"][quantity], sample["mid"])
                  for sample in samples if sample["walks"][quantity] is not None]
        ok = len(values) if budget_bps is None else sum(1 for value in values if value <= abs(budget_bps))
        tokens_out.append(f"q{quantity:g}_ok={ok}/{len(samples)}")
        if values:
            tokens_out.append(f"q{quantity:g}_worst_bps={max(values):.2f}")
    lines.append("close_cost sweep: " + " ".join(tokens_out))
    return lines


def self_test():
    """A synthetic day and a synthetic record: the mid, the walk and the fill, re-derived."""
    import io
    import tempfile
    day = "2026-11-29"
    records = [
        {"instId": "UP-USDT-SWAP", "action": "snapshot", "ts": str(int(stamp(day, "15:00:00").timestamp() * 1000)),
         "bids": [["0.2176", "3"], ["0.2175", "10"], ["0.2170", "50"]],
         "asks": [["0.2178", "3"], ["0.2179", "20"]]},
        {"instId": "UP-USDT-SWAP", "action": "update", "ts": str(int(stamp(day, "15:30:00").timestamp() * 1000) - 1),
         "bids": [["0.2176", "3"]], "asks": [["0.2178", "3"]]},
        # A record past the last sampled moment, because the sweep's trailing sample is emitted when the *next*
        # record arrives -- without one the archive's tail would look like a gap.
        {"instId": "UP-USDT-SWAP", "action": "update", "ts": str(int(stamp(day, "15:31:00").timestamp() * 1000)),
         "bids": [], "asks": []},
    ]
    with tempfile.TemporaryDirectory() as root:
        depth = Path(root) / "UP-USDT-SWAP-L2orderbook-400lv-2026-11-29.tar.gz"
        with tarfile.open(depth, "w:gz") as archive:
            payload = ("\n".join(json.dumps(record) for record in records) + "\n").encode()
            info = tarfile.TarInfo("UP-USDT-SWAP-L2orderbook-400lv-2026-11-29.data")
            info.size = len(payload)
            archive.addfile(info, io.BytesIO(payload))
        record = Path(root) / "live_orders.csv"
        with open(record, "w", newline="") as handle:
            writer = csv.writer(handle)
            writer.writerow(HEADER)
            close_ts = int(stamp(day, "15:30:01").timestamp() * 1000)
            writer.writerow([1, "report", "e", "UP-USDT-SWAP", "S", "0.2177", "70000000", close_ts, "trade", "",
                             "", "taker", "0.007619", "1", "IOC"])
        result = measure(depth, day, "15:30:00", "sell", 7, record, "15:29:00-15:31:00", "UP-USDT-SWAP", 0.0001)
        assert abs(result["mid"] - 0.2177) < 1e-12, result
        expected = (3 * 0.2176 + 4 * 0.2175) / 7
        assert abs(result["walk"] - expected) < 1e-12, result
        # Three at the touch (-4.59 bps from the mid) and four one tick lower (-9.19): the walk's own price is -7.22.
        assert abs(bps(result["walk"], result["mid"]) - (-7.22)) < 0.05, bps(result["walk"], result["mid"])
        fills = result["record"]
        assert fills["n"] == 1 and abs(fills["contracts"] - 7.0) < 1e-12, fills
        assert abs(fills["vwap"] - 0.2177) < 1e-12 and abs(fills["fee"] - 0.007619) < 1e-12, fills
        # The block-readable line: every token a marked block can assert, and each one the number printed above it.
        parsed = dict(part.split("=", 1) for part in report(result)[-1].split()[1:])
        assert parsed["mid"] == "0.217700" and parsed["quantity"] == "7", parsed
        assert parsed["walk_bps"] == "-7.22", parsed
        assert parsed["walk_ticks"] == "1.57", parsed
        assert parsed["spread_ticks"] == "2.00", parsed
        assert parsed["record_n"] == "1" and parsed["record_vwap"] == "0.217700", parsed
        # The ladder mode: the same day sampled twice, the walk each quantity would have cost, and the summary counts
        # -- including the quantity the book cannot fill at all, which must read `n/a` in the rows and `0/2` in the
        # summary rather than a cheap-looking zero.
        ladder = [3.0, 7.0, 100.0]
        samples = sweep_samples(depth, int(stamp(day, "15:00:00").timestamp() * 1000),
                                int(stamp(day, "15:30:00").timestamp() * 1000), 1800.0, "sell", ladder)
        assert len(samples) == 2, len(samples)
        assert abs(samples[0]["mid"] - 0.2177) < 1e-12, samples[0]
        assert abs(samples[0]["walks"][7.0] - expected) < 1e-12, samples[0]
        assert samples[0]["walks"][100.0] is None, samples[0]
        lines = sweep_report(samples, ladder, 10.0, day, "15:00:00", "15:30:00", 1800.0, 0.0001)
        summary = dict(part.split("=", 1) for part in lines[-1].split()[2:])
        assert summary["samples"] == "2" and summary["budget_bps"] == "10.00", summary
        assert summary["q3_ok"] == "2/2" and summary["q7_ok"] == "2/2", summary
        assert summary["q100_ok"] == "0/2" and "q100_worst_bps" not in summary, summary
        assert summary["q7_worst_bps"] == "7.22", summary
    print("close_cost self-test OK (mid 0.2177, the book's own price for 7 below it, the record's fill at the touch, "
          "the ladder's 2/2 and 0/2)")


def main(argv):
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--depth", help="the day's book archive (.tar.gz) or a plain JSONL line file")
    parser.add_argument("--day", help="the UTC day")
    parser.add_argument("--at", help="HH:MM:SS, the moment the wind-down began")
    parser.add_argument("--side", choices=("sell", "buy"), help="the side the wind-down used")
    parser.add_argument("--quantity", type=float, help="contracts the wind-down had to take out")
    parser.add_argument("--record", help="the recorder's CSV, to compare its fill with the book")
    parser.add_argument("--close-window", help="HH:MM:SS-HH:MM:SS, which fills are the wind-down's")
    parser.add_argument("--symbol", help="the record's symbol")
    parser.add_argument("--tick", type=float, help="the instrument's tick, so the concession is also printed in ticks")
    # The ladder: the same book sampled on a cadence, each sample walked for every quantity. `--from/--to/--every`
    # rather than one `--at`, because an admission rule asks a fraction ("on how many of the window's moments could 50
    # contracts be taken out inside 10 bps"), which one moment cannot answer.
    parser.add_argument("--from", dest="since", help="sweep mode: HH:MM:SS the sampling starts")
    parser.add_argument("--to", dest="until", help="sweep mode: HH:MM:SS it ends")
    parser.add_argument("--every", type=float, help="sweep mode: seconds between samples (900 = a quarter hour)")
    parser.add_argument("--ladder", help="sweep mode: contracts to walk for, comma separated (10,25,50,100)")
    parser.add_argument("--budget-bps", type=float, help="sweep mode: the concession a walk must stay inside")
    # The docs tier runs a `tool:` block as `<interpreter> <tool> <args> --binary <the binary it is checking>`, so a
    # tool a page pins has to accept the flag even when it has no use for it.
    parser.add_argument("--binary", help="ignored: the docs tier passes the binary it is checking")
    parser.add_argument("--self-test", action="store_true")
    args = parser.parse_args(argv)
    if args.self_test:
        self_test()
        return 0
    if args.since or args.until or args.every or args.ladder:
        needed = [name for name in ("depth", "day", "side", "since", "until", "every", "ladder")
                  if getattr(args, name) in (None, "")]
        if needed:
            raise SystemExit(f"close_cost: sweep mode needs --{' --'.join(needed)}")
        try:
            ladder = [float(part) for part in args.ladder.split(",") if part.strip()]
        except ValueError:
            raise SystemExit(f"close_cost: --ladder '{args.ladder}' is not a comma-separated list of numbers")
        if not ladder or any(quantity <= 0 for quantity in ladder):
            raise SystemExit(f"close_cost: --ladder '{args.ladder}' must name positive quantities")
        samples = sweep_samples(args.depth, int(stamp(args.day, args.since).timestamp() * 1000),
                                int(stamp(args.day, args.until).timestamp() * 1000),
                                args.every, args.side, ladder)
        if not samples:
            raise SystemExit(f"close_cost: no moment in {args.since}-{args.until} had a two-sided book in "
                             f"{args.depth} -- the archive's span is narrower than the sweep, and a table of zeros "
                             f"is not the answer")
        print("\n".join(sweep_report(samples, ladder, args.budget_bps, args.day, args.since, args.until,
                                     args.every, args.tick)))
        return 0
    missing = [name for name in ("depth", "day", "at", "side", "quantity") if getattr(args, name) in (None, "")]
    if missing:
        raise SystemExit(f"close_cost: missing --{' --'.join(missing)}")
    result = measure(args.depth, args.day, args.at, args.side, args.quantity,
                     args.record, args.close_window, args.symbol or "", args.tick)
    print("\n".join(report(result)))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
