#!/usr/bin/env python3
"""The canonical replay-result schema: one name per engine field, validated before a driver reads it.

The 2026-12-09 failure: a driver read `fills` from the engine's output, the engine prints `trade_reports`, and the
fills column was silently 0 -- a rule (`fills >= 80% of the reference`) went vacuous and no run failed. The schema here
maps the engine's tokens to the canonical names once, requires the fields a verdict depends on, and raises with the
names when one is missing -- a missing number is an error, never a zero.

    python3 tools/study/results.py --self-test
"""
from __future__ import annotations

import argparse
import sys

# The canonical name -> the engine tokens that may carry it (the first present wins). A new engine field that a driver
# needs is added HERE, not re-spelled in the driver.
CANONICAL = {
    "settled": ("settled_net_usd", "net_pnl_usd"),
    "net": ("net_pnl_usd",),
    "gross": ("gross_pnl_usd",),
    "fees": ("fees_paid_usd", "fees_paid"),
    "fills": ("trade_reports",),
    "maker_fills": ("maker_trade_count",),
    "taker_fills": ("taker_trade_count",),
    "submitted": ("submitted_orders",),
    "cancels": ("cancel_requests",),
    "capture_usd": ("captured_edge_usd",),
    "capture_ticks": ("captured_edge_per_unit_ticks",),
    "markout_ticks": ("markout_per_unit_ticks",),
    "inventory": ("strategy_net_position",),
    "kill_triggered": ("kill_switch_triggered",),
}
# The fields a Stage C verdict reads: a run without them is not a result.
REQUIRED = ("settled", "fills", "maker_fills", "submitted")


def parse(stdout: str) -> dict:
    """The engine's `key=value` tokens, the same parse the research drivers use, with the `[TAG]` prefix stripped."""
    raw = {}
    for token in (stdout or "").split():
        if "=" not in token:
            continue
        key, value = token.split("=", 1)
        raw[key.lstrip("[")] = value
    return raw


def normalize(raw: dict) -> dict:
    """The canonical view: each name resolved, its value a float when it parses, else the raw string (never a zero)."""
    out = {"raw": raw}
    for name, tokens in CANONICAL.items():
        value = next((raw[t] for t in tokens if t in raw), None)
        if value is None:
            out[name] = None
            continue
        try:
            out[name] = float(value)
        except (TypeError, ValueError):
            out[name] = value
    return out


def validate(result: dict, required: tuple[str, ...] = REQUIRED) -> dict:
    """Refuse a result missing a required field, naming the canonical names and the tokens that were looked for."""
    missing = [name for name in required if result.get(name) is None]
    if missing:
        looked = ", ".join(f"{n} ({'/'.join(CANONICAL[n])})" for n in missing)
        raise ValueError(f"replay result is missing the required field(s): {looked}; the output carried {len(result['raw'])} tokens")
    return result


def from_stdout(stdout: str, required: tuple[str, ...] = REQUIRED) -> dict:
    return validate(normalize(parse(stdout)), required)


def _self_test() -> int:
    sample = ("[EXECUTION] submitted_orders=538 cancel_requests=517 trade_reports=1101 captured_edge_usd=10.406 "
              "[STRATEGY_METRICS] fill_count=0 [PORTFOLIO] maker_trade_count=130 taker_trade_count=0 "
              "[PNL] settled_net_usd=0.30 gross_pnl_usd=1.20 net_pnl_usd=0.30")
    r = from_stdout(sample)
    assert r["settled"] == 0.30 and r["fills"] == 1101 and r["maker_fills"] == 130.0 and r["submitted"] == 538.0, r
    # the capture in USD is the spread the fills earned (the fee/capture bar's numerator is fees against it, never
    # gross PnL, which also carries the inventory path)
    assert r["capture_usd"] == 10.406, r
    # a flat close carries net_pnl_usd and no settled_net_usd: the settled falls back to the net, never to zero
    flat = from_stdout("[EXECUTION] submitted_orders=10 trade_reports=0 [PORTFOLIO] maker_trade_count=0 "
                       "[PNL] net_pnl_usd=-0.07")
    assert flat["settled"] == -0.07, flat
    # the alias: an output carrying the derived "fills" token is not the engine's (the schema has one source)
    try:
        from_stdout("[EXECUTION] fills=5")
        raise AssertionError("a result missing the canonical fields must raise")
    except ValueError as error:
        assert "trade_reports" in str(error), str(error)
    print("results self-test OK")
    return 0


if __name__ == "__main__":
    ap = argparse.ArgumentParser()
    ap.add_argument("--self-test", action="store_true")
    ap.add_argument("--stdout", help="parse this engine stdout")
    args = ap.parse_args()
    if args.self_test:
        sys.exit(_self_test())
    if args.stdout:
        print(from_stdout(args.stdout))
    sys.exit(0)
