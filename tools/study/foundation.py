#!/usr/bin/env python3
"""The unified research foundation: one contract, four layers, every strategy parameter derived from it.

The engine answers "does the execution leak?"; this module answers "is there an edge, in which state, at which
parameters?" and it is the single place those answers are defined. The four layers, bottom-up:

  1. TRUTH        -- the data/simulation/ledger contract: the PIT lane classification (cal / val / oos / reserved /
                    forward), the standard attribution ledger and its identity, and the measured physics (fee ladder,
                    latency, queue-position fill probabilities) every simulator must reproduce.
  2. SCREENING    -- judge a venue/time segment before any strategy work: the fee wall, the touch-vs-behind placement
                    audit, the capacity ceiling, the impulse-response (V liquidity rebound vs L informed persistence)
                    and the latency sensitivity.
  3. STATE        -- the orthogonal "market weather", strategy-free: slow (RV, direction efficiency, intraday
                    seasonality), medium (CUSUM change points) and fast (OFI, OBI, queue crowding).
  4. PRIMITIVES   -- the control primitives the layers above justify: A-S half-spread, inventory skew and cap, the
                    hysteresis band and the passive->wind-down->taker close ladder, and the registry publisher whose
                    gates (pre-registration, OOS flag, switch count, deflated Sharpe) guard the C++ engine's config.

Each layer names the existing tool that owns its measurement; this module composes, never re-implements. The ledger
schema and the registry entry shape are the contracts a new experiment and a new seat must satisfy.

    python3 tools/study/foundation.py --self-test
    python3 tools/study/foundation.py contract
    python3 tools/study/foundation.py screen --gross-bps 4.2 --fee-bps 2
    python3 tools/study/foundation.py derive --sigma-bps-per-min 4 --tau-s 900 --gamma 0.1 --fee-bps 2
    python3 tools/study/foundation.py publish --params '{"inventory_limit": 25}' --prereg x --dsr 0.96 --switches 9

publish emits `out/foundation/registry_patch.json`; it never writes `config/param_registry.json` (the owner applies a
green patch through the normal tracked-config path). `load_book(day, loader, lane)` is the data-layer contract: the
caller passes its loader and the foundation checks the PIT lane, so the tracked module stays portable.
"""
from __future__ import annotations

import argparse
import json
import math
import sys
import tempfile
from dataclasses import dataclass, field
from datetime import date
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "lib"))
try:  # the roots helper keeps machine paths out of this tracked file
    import roots  # type: ignore
except Exception:  # --self-test and the unit math must run without a data root
    roots = None  # type: ignore


# ----------------------------------------------------------------------------------------------------------------
# 1. TRUTH: the PIT contract, the ledger contract, the measured physics
# ----------------------------------------------------------------------------------------------------------------

CAL = ("2026-09-28", "2026-11-15")
RESERVED = ("2026-11-16", "2026-11-22")
VAL = ("2025-07-01", "2025-12-04")
OOS = ("2025-12-05", "2026-12-04")
FORWARD_START = "2026-12-06"       # the 15.5 h recording's first day
REGIME_BREAK = "2026-12-07T02:00:00Z"  # Nasdaq/NYSE Arca 23/5 (owner-declared, 2026-12-05)

LEDGER_COLUMNS = ("day", "window", "arm", "settled_net_usd", "markout5s_usd", "inventory_usd",
                  "maker_fees_usd", "settle_cost_usd", "es_bps", "rs_bps", "pi_bps", "fills", "notional_usd")


def _d(text: str) -> date:
    return date.fromisoformat(text)


def lane(day: str) -> str:
    """The physical lane a day belongs to. A day in exactly one lane; a gap day is 'unknown'."""
    if not day or len(day) < 10:
        raise ValueError(f"lane: {day!r} is not a date")
    d = _d(day[:10])
    if _d(CAL[0]) <= d <= _d(CAL[1]):
        return "cal"
    if _d(RESERVED[0]) <= d <= _d(RESERVED[1]):
        return "reserved"
    if _d(VAL[0]) <= d <= _d(VAL[1]):
        return "val"
    if _d(OOS[0]) <= d <= _d(OOS[1]):
        return "oos"
    if d >= _d(FORWARD_START):
        return "forward"
    return "unknown"


def assert_allowed(day: str, purpose: str = "cal") -> str:
    """Refuse a read the lane does not allow. 'cal' work may only read cal; 'forward' only forward."""
    got = lane(day)
    if purpose == "cal" and got != "cal":
        raise PermissionError(f"{day} is in the {got} lane; a cal experiment may read only cal")
    if purpose == "forward" and got != "forward":
        raise PermissionError(f"{day} is in the {got} lane; the forward re-check reads only forward")
    if got == "reserved":
        raise PermissionError(f"{day} is the reserved window; nothing reads it")
    return got


@dataclass
class Physics:
    """The measured execution physics a simulator must reproduce: fee ladder, latency, queue fill curve."""
    maker_fee_bps: float = 2.0
    taker_fee_bps: float = 5.0
    latency_p50_ms: float = 100.0
    latency_p99_ms: float = 250.0
    # the measured taker-close crossing at the live price (S3a: 1 tick slippage + 1 tick half spread ~ 10.5 bps)
    crossing_bps: float = 10.5
    # front/back fill probability at 1 s, 5 s, 30 s (the CME MBO calibration, 2026-12-01/02 RTH)
    front: tuple = (0.645, 0.868, 0.951)
    back: tuple = (0.214, 0.527, 0.808)

    @classmethod
    def from_calibration(cls, path):
        """Read the measured front/back fill curves from the CME MBO session calibration CSV (RTH rows averaged)."""
        import csv
        p = Path(path)
        if not p.exists():
            raise FileNotFoundError(f"{p} (the queue calibration; the CME MBO session script writes it)")
        rows = [r for r in csv.DictReader(p.open()) if "RTH" in (r.get("file") or "")]
        if not rows:
            raise ValueError(f"{p}: no RTH session rows to calibrate the fill curves")
        def mean(key: str) -> float:
            return sum(float(r[key]) for r in rows) / len(rows)
        return cls(front=(mean("front_p1"), mean("front_p5"), mean("front_p30")),
                   back=(mean("back_p1"), mean("back_p5"), mean("back_p30")))

    def fill_probability(self, horizon_s: float, position: str = "front") -> float:
        """P(fill within horizon) for a maker at the front/back of the touch queue, log-interpolated."""
        curve = self.front if position == "front" else self.back
        xs = (1.0, 5.0, 30.0)
        y = 0.0
        for i, x in enumerate(xs):
            if horizon_s >= x:
                y = curve[i]
            else:
                x0 = xs[i - 1] if i else 1.0
                y0 = curve[i - 1] if i else 0.0
                y = y0 + (curve[i] - y0) * (math.log(horizon_s / x0) / math.log(x / x0)) if horizon_s > 0 else y0
                break
        return float(min(1.0, max(0.0, y)))

    def close_cost_bps(self, position: str = "taker") -> float:
        """The switch cost the close primitive must clear: the taker fee, plus the measured crossing for a taker."""
        return self.taker_fee_bps + (self.crossing_bps if position == "taker" else 0.0)


def load_book(day: str, loader, expected_lane: str = "cal"):
    """The loader contract: validate the day's PIT lane, then call the caller's loader (sim.load_l2, a live reader,
    ...). The foundation never imports the data layer, so the tracked module stays portable; the caller keeps its own
    cleaning and time alignment."""
    got = lane(day)
    if expected_lane and got != expected_lane:
        raise PermissionError(f"{day} is in the {got} lane; this load expects {expected_lane}")
    return loader(day)


def check_ledger_identity(row: dict, tol: float = 1e-6) -> float:
    """settled = markout + inventory - fees - settle. Returns the residual; raises on a missing column."""
    for c in ("settled_net_usd", "markout5s_usd", "inventory_usd", "maker_fees_usd", "settle_cost_usd"):
        if c not in row:
            raise KeyError(f"ledger row has no {c}; the identity cannot be checked")
    residual = row["settled_net_usd"] - (row["markout5s_usd"] + row["inventory_usd"]
                                          - row["maker_fees_usd"] - row["settle_cost_usd"])
    if abs(residual) > tol:
        raise ValueError(f"ledger identity breaks by {residual:+.6f} USD")
    return residual


# ----------------------------------------------------------------------------------------------------------------
# 2. SCREENING: judge the venue/window before any strategy exists
# ----------------------------------------------------------------------------------------------------------------

def fee_wall(gross_bps: float, fee_bps: float) -> dict:
    """The fee wall: a quote whose gross edge does not clear the fee cannot pay its own fee."""
    net = gross_bps - fee_bps
    return {"gross_bps": gross_bps, "fee_bps": fee_bps, "net_bps": net, "pass": net > 0}


def placement_audit(touch: dict, behind: dict) -> dict:
    """Touch vs behind: the winner's curse is the markout gap between the fill and the same quote unfilled."""
    gap = touch.get("rs_bps", 0.0) - behind.get("rs_bps", 0.0)
    return {"touch_rs_bps": touch.get("rs_bps"), "behind_rs_bps": behind.get("rs_bps"),
            "winner_curse_bps": gap, "behind_wins": gap < 0}


def capacity_ceiling(prints_per_hour: float, depth_contracts: float, net_edge_bps: float,
                     price: float, contract_size: float = 10.0) -> dict:
    """prints x depth x net edge: the theoretical USD/hour ceiling before any strategy work."""
    usd_per_fill = depth_contracts * contract_size * price * net_edge_bps * 1e-4
    return {"usd_per_hour": prints_per_hour * usd_per_fill, "usd_per_fill": usd_per_fill}


def impulse_response(returns: list[float], flow: list[float], horizon: int = 3, quantile: float = 0.9) -> dict:
    """V vs L: after a signed-flow impulse, does the mid rebound (V, liquidity) or persist (L, informed)?"""
    if len(returns) != len(flow) or len(returns) < horizon + 5:
        raise ValueError("impulse_response needs aligned returns/flow longer than the horizon")
    signed = [r * (1 if f > 0 else -1) for r, f in zip(returns, flow)]
    ordered = sorted(signed)
    k = max(1, int(len(ordered) * quantile))
    threshold = ordered[k - 1]
    impulses = [i for i, v in enumerate(signed) if v >= threshold and i + horizon < len(returns)]
    if not impulses:
        return {"v_ratio": float("nan"), "kind": "no-impulse"}
    rebound = sum(sum(returns[i + 1:i + 1 + horizon]) for i in impulses) / len(impulses)
    impulse = sum(signed[i] for i in impulses) / len(impulses)
    ratio = rebound / impulse if impulse else float("nan")
    kind = "V" if ratio >= 0.5 else ("L" if ratio <= 0.2 else "mixed")
    return {"v_ratio": ratio, "kind": kind, "n": len(impulses)}


def latency_sensitivity(pnls_by_latency_ms: dict) -> dict:
    """The decay curve and the latency at which the edge halves."""
    xs = sorted(pnls_by_latency_ms)
    if len(xs) < 2:
        raise ValueError("latency_sensitivity needs at least two latencies")
    base = pnls_by_latency_ms[xs[0]]
    half = base / 2
    break_even = None
    for x in xs:
        if pnls_by_latency_ms[x] <= 0:
            break_even = x
            break
    halved = next((x for x in xs if pnls_by_latency_ms[x] <= half), None)
    return {"decay": [(x, pnls_by_latency_ms[x]) for x in xs], "half_edge_ms": halved, "break_even_ms": break_even}


# ----------------------------------------------------------------------------------------------------------------
# 3. STATE: the orthogonal market weather, strategy-free
# ----------------------------------------------------------------------------------------------------------------

def slow_state(mid_5m: list[float], tod: int | None = None, seasonal_median: float | None = None) -> dict:
    """Slow layer: the no-direction energy (RV), the direction efficiency, and the seasonality residual."""
    if len(mid_5m) < 3:
        raise ValueError("slow_state needs at least three 5-minute mids")
    rets = [math.log(mid_5m[i] / mid_5m[i - 1]) for i in range(1, len(mid_5m)) if mid_5m[i] > 0 and mid_5m[i - 1] > 0]
    rv = math.sqrt(sum(r * r for r in rets))
    path = sum(abs(r) for r in rets)
    net = abs(math.log(mid_5m[-1] / mid_5m[0]))
    eff = net / path if path > 0 else 0.0
    z = (rv - seasonal_median) if seasonal_median is not None else None
    return {"rv_5m": rv, "eff": eff, "seasonal_z": z, "tod": tod}


def medium_cusum(returns: list[float], k: float = 0.5, h: float = 3.0) -> list[dict]:
    """Medium layer: one-sided CUSUM change points on standardized returns (Page/Lorden)."""
    if len(returns) < 10:
        raise ValueError("medium_cusum needs at least ten returns")
    mu = sum(returns) / len(returns)
    sd = math.sqrt(sum((r - mu) ** 2 for r in returns) / (len(returns) - 1)) or 1.0
    up = down = 0.0
    alarms = []
    for i, r in enumerate(returns):
        z = (r - mu) / sd
        up = max(0.0, up + z - k)
        down = max(0.0, down - z - k)
        if up > h:
            alarms.append({"i": i, "dir": 1, "stat": up}); up = 0.0
        elif down > h:
            alarms.append({"i": i, "dir": -1, "stat": down}); down = 0.0
    return alarms


def fast_state(bid: list[float], ask: list[float], bid_sz: list[float], ask_sz: list[float],
               queue_ahead: list[float] | None = None) -> dict:
    """Fast layer: OFI (size-change imbalance), OBI (depth imbalance) and the queue crowding share."""
    if not (len(bid) == len(ask) == len(bid_sz) == len(ask_sz)) or len(bid) < 2:
        raise ValueError("fast_state needs aligned BBO/size rows")
    ofi = 0.0
    for i in range(1, len(bid)):
        ofi += (bid_sz[i] - bid[i] * 0) - bid_sz[i - 1] if bid[i] >= bid[i - 1] else bid_sz[i - 1] - bid_sz[i]
        ofi -= (ask_sz[i] - ask_sz[i - 1]) if ask[i] <= ask[i - 1] else ask_sz[i - 1] - ask_sz[i]
    depth = sum(bid_sz) + sum(ask_sz) or 1.0
    obi = (sum(bid_sz) - sum(ask_sz)) / depth
    crowd = (sum(queue_ahead) / len(queue_ahead)) if queue_ahead else None
    return {"ofi": ofi, "obi": obi, "queue_crowding": crowd}


# ----------------------------------------------------------------------------------------------------------------
# 4. PRIMITIVES: derive the engine's parameters from the layer outputs, then publish through the gates
# ----------------------------------------------------------------------------------------------------------------

def as_half_spread_ticks(kappa_per_tick: float, sigma_per_sec: float, tau_hold_s: float, gamma: float,
                         fee_bps: float, price: float, tick: float) -> float:
    """A-S reserve-price half spread in ticks, floored by the maker fee and rounded up to the tick."""
    if kappa_per_tick <= 0 or sigma_per_sec < 0 or tau_hold_s < 0 or gamma <= 0 or price <= 0 or tick <= 0:
        raise ValueError("A-S inputs must be positive (kappa, gamma, price, tick) and non-negative (sigma, tau)")
    raw = (1.0 / gamma) * math.log(1.0 + gamma / kappa_per_tick) + (gamma / 2.0) * sigma_per_sec ** 2 * tau_hold_s
    fee_ticks = fee_bps * 1e-4 * price / tick
    return float(math.ceil(max(raw, fee_ticks) * 1e6) / 1e6)


def inventory_skew_slope(gamma: float, sigma_per_sec: float, tau_hold_s: float) -> float:
    """The A-S skew slope: how many bps the quote shifts per unit of normalized inventory."""
    return float(gamma * sigma_per_sec ** 2 * tau_hold_s)


def inventory_cap(risk_budget_usd: float, price: float, contract_size: float = 10.0) -> int:
    """The contract cap the owner's risk budget implies at the current price."""
    if price <= 0 or contract_size <= 0:
        raise ValueError("price and contract size must be positive")
    return int(max(0, math.floor(risk_budget_usd / (price * contract_size))))


def hysteresis_band_bps(switch_cost_bps: float, edge_per_hour_bps: float) -> float:
    """Dixit: the band must cover the switch cost, so band = cost / the edge the band would wait for per hour."""
    if edge_per_hour_bps <= 0:
        raise ValueError("the edge rate must be positive to convert a switch cost into a band")
    return switch_cost_bps / edge_per_hour_bps


def close_ladder(physics: Physics, passive_cost_bps: float) -> list[dict]:
    """The passive -> wind-down -> taker ladder, ordered by the measured cost of each step."""
    taker = physics.close_cost_bps("taker")
    return [{"step": "passive_settle", "cost_bps": passive_cost_bps},
            {"step": "wind_down", "cost_bps": (passive_cost_bps + taker) / 2.0},
            {"step": "taker_close", "cost_bps": taker}]


def derive(sigma_bps_per_min: float, tau_hold_s: float, gamma: float, fee_bps: float, price: float,
           tick: float, kappa_per_tick: float, risk_budget_usd: float, switch_cost_bps: float,
           edge_per_hour_bps: float) -> dict:
    """Derive the engine parameters from the measured physics. Every value carries its evidence contract."""
    sigma_per_sec = sigma_bps_per_min * 1e-4 / 60.0 ** 0.5
    width = as_half_spread_ticks(kappa_per_tick, sigma_per_sec, tau_hold_s, gamma, fee_bps, price, tick)
    cap = inventory_cap(risk_budget_usd, price)
    band = hysteresis_band_bps(switch_cost_bps, edge_per_hour_bps)
    return {
        "width_ticks": {"value": width, "unit": "ticks", "derivation": "A-S half spread floored at the maker fee"},
        "inventory_limit": {"value": cap, "unit": "contracts", "derivation": "risk budget / notional"},
        "skew_slope": {"value": inventory_skew_slope(gamma, sigma_per_sec, tau_hold_s), "unit": "bps/unit",
                       "derivation": "gamma * sigma^2 * tau_hold"},
        "hysteresis_bps": {"value": band, "unit": "bps", "derivation": "switch cost / edge rate (Dixit)"},
    }


REGISTRY_QUADRANT = ("efficacy", "risk", "cost", "safety")


def registry_entry(name: str, value, unit: str, evidence_ref: str, quadrant: str = "efficacy") -> dict:
    """The config/param_registry.json entry shape (authority is AGENT_TUNABLE until the owner promotes it)."""
    if quadrant not in REGISTRY_QUADRANT:
        raise ValueError(f"registry quadrant must be one of {REGISTRY_QUADRANT}")
    return {name: {"authority": "AGENT_TUNABLE", "evidence_ref": evidence_ref, "kind": "derived",
                   "quadrant": quadrant, "unit": unit, "value": value}}


def publish_gates(prereg: str, oos_untouched: bool, switches: int, switch_bound: int, dsr: float,
                  dsr_floor: float = 0.90) -> dict:
    """The four gates a derived parameter passes before the C++ engine may see it."""
    return {
        "preregistration": {"ok": bool(prereg), "ref": prereg},
        "oos_budget": {"ok": bool(oos_untouched), "detail": "the OOS sample must be unread"},
        "switch_count": {"ok": switches <= switch_bound, "value": switches, "bound": switch_bound},
        "deflated_sharpe": {"ok": dsr >= dsr_floor, "value": dsr, "floor": dsr_floor},
    }


def publish(params: dict, patch_path: Path, gates: dict, write: bool = False) -> dict:
    """Emit a registry patch only if every gate is green. The foundation NEVER writes config/param_registry.json:
    the patch lands in out/foundation/ and the owner applies it through the normal tracked-config path (decision
    2026-12-05, so a research run cannot silently move the engine's live parameters)."""
    failed = [k for k, v in gates.items() if not v.get("ok")]
    out = {"ok": not failed, "failed": failed, "written": False, "patch": str(patch_path),
           "target": "out/foundation/registry_patch.json (the owner applies / merges into config/param_registry.json)"}
    if failed:
        out["detail"] = f"refused: {', '.join(failed)} not green"
        return out
    if not write:
        out["detail"] = "dry-run: all gates green, no patch written"
        return out
    patch_path.parent.mkdir(parents=True, exist_ok=True)
    patch_path.write_text(json.dumps({"params": params, "gates": gates}, indent=1, sort_keys=True) + "\n")
    out["written"] = True
    return out


# ----------------------------------------------------------------------------------------------------------------
# self-test and CLI
# ----------------------------------------------------------------------------------------------------------------

def self_test() -> int:
    n = 0
    assert lane("2026-10-01") == "cal"; n += 1
    assert lane("2025-08-01") == "val"; n += 1
    assert lane("2026-03-01") == "oos"; n += 1
    assert lane("2026-11-18") == "reserved"; n += 1
    assert lane("2026-12-06") == "forward"; n += 1
    for day, purpose in (("2026-10-01", "cal"), ("2026-12-06", "forward")):
        try:
            assert_allowed(day, purpose)
        except PermissionError:
            raise AssertionError(f"{day} should be allowed for {purpose}")
    for day, purpose in (("2026-12-06", "cal"), ("2026-10-01", "forward"), ("2026-11-18", "cal")):
        try:
            assert_allowed(day, purpose)
            raise AssertionError(f"{day} should be refused for {purpose}")
        except PermissionError:
            n += 1
    row = {"settled_net_usd": 10.0, "markout5s_usd": 3.0, "inventory_usd": 9.0, "maker_fees_usd": 1.5,
           "settle_cost_usd": 0.5}
    assert abs(check_ledger_identity(row)) < 1e-9; n += 1
    bad = dict(row, settled_net_usd=11.0)
    try:
        check_ledger_identity(bad); raise AssertionError("a broken ledger identity must raise")
    except ValueError:
        n += 1
    p = Physics()
    assert p.fill_probability(1.0, "front") == 0.645; n += 1
    assert p.fill_probability(10.0, "front") > p.fill_probability(2.0, "front"); n += 1
    assert fee_wall(4.2, 2.0)["pass"] and not fee_wall(1.5, 2.0)["pass"]; n += 1
    assert capacity_ceiling(100, 1.0, 2.0, 0.2)["usd_per_hour"] > 0; n += 1
    ir = impulse_response([0.001, -0.0005, 0.0004, -0.0003, 0.0006, -0.0002, 0.0003, -0.0004, 0.0002,
                           -0.0001, 0.0005, -0.0002], [3, -2, 2, -1, 4, -1, 2, -3, 1, -1, 3, -1], horizon=2)
    assert ir["kind"] in ("V", "L", "mixed"); n += 1
    ls = latency_sensitivity({50: 1.0, 100: 0.7, 300: 0.3})
    assert ls["half_edge_ms"] == 300; n += 1
    st = slow_state([1.0, 1.01, 1.02, 1.015, 1.03])
    assert st["rv_5m"] > 0 and 0.0 <= st["eff"] <= 1.0; n += 1
    alarms = medium_cusum([0.0] * 10 + [3.0, 3.0, 3.0, 3.0])
    assert alarms and alarms[0]["dir"] == 1; n += 1
    fs = fast_state([1.0, 1.0], [1.01, 1.01], [10, 20], [10, 5])
    assert fs["obi"] != 0.0; n += 1
    w_hi = as_half_spread_ticks(0.5, 1e-4, 900, 0.1, 2, 0.2, 0.0001)
    w_lo = as_half_spread_ticks(0.5, 2e-4, 900, 0.1, 2, 0.2, 0.0001)
    assert w_lo >= w_hi; n += 1
    assert inventory_cap(10.0, 0.2) == 5; n += 1
    assert hysteresis_band_bps(10, 2.5) == 4.0; n += 1
    ladder = close_ladder(p, 1.0)
    assert [x["step"] for x in ladder] == ["passive_settle", "wind_down", "taker_close"]; n += 1
    d = derive(4.0, 900, 0.1, 2.0, 0.2, 0.0001, 0.5, 10.0, 10.0, 2.5)
    assert d["width_ticks"]["value"] > 0 and d["inventory_limit"]["value"] == 5; n += 1
    e = registry_entry("inventory_limit", 5, "contracts", "foundation self-test")
    assert "inventory_limit" in e and e["inventory_limit"]["authority"] == "AGENT_TUNABLE"; n += 1
    g_ok = publish_gates("prereg_x", True, 9, 10, 0.96)
    assert not publish({"inventory_limit": e["inventory_limit"]}, Path("/nonexistent/registry.json"), g_ok,
                       write=False)["written"]; n += 1
    g_bad = publish_gates("prereg_x", True, 9, 10, 0.50)
    assert not publish({}, Path("/nonexistent/registry.json"), g_bad)["ok"]; n += 1
    # the loader contract checks the lane before the caller's loader runs
    assert load_book("2026-10-01", lambda d: {"day": d}, "cal")["day"] == "2026-10-01"; n += 1
    try:
        load_book("2026-12-06", lambda d: {}, "cal"); raise AssertionError("a forward day must not load as cal")
    except PermissionError:
        n += 1
    # the measured calibration is read from the CSV, non-RTH rows excluded
    import csv as _csv
    with tempfile.TemporaryDirectory() as td:
        cal_path = Path(td) / "queue.csv"
        with cal_path.open("w", newline="") as fh:
            w = _csv.writer(fh)
            w.writerow(["file", "front_p1", "front_p5", "front_p30", "back_p1", "back_p5", "back_p30"])
            w.writerow(["ES_RTH.dbn.zst", "0.64", "0.86", "0.95", "0.21", "0.52", "0.80"])
            w.writerow(["ES_RTH2.dbn.zst", "0.66", "0.88", "0.95", "0.23", "0.54", "0.82"])
            w.writerow(["ES_OVN.dbn.zst", "0.10", "0.10", "0.10", "0.10", "0.10", "0.10"])
        cal = Physics.from_calibration(cal_path)
        assert abs(cal.front[0] - 0.65) < 1e-9 and abs(cal.front[1] - 0.87) < 1e-9; n += 1
        assert abs(cal.back[2] - 0.81) < 1e-9; n += 1
        # publish emits a patch, not a registry write
        patch = Path(td) / "registry_patch.json"
        res = publish({"inventory_limit": 5}, patch, g_ok, write=True)
        assert res["written"] and patch.exists(); n += 1
        body = json.loads(patch.read_text())
        assert body["params"] == {"inventory_limit": 5} and body["gates"]["deflated_sharpe"]["ok"]; n += 1
    assert "config/param_registry.json" in publish({}, Path("/tmp/p.json"), g_ok)["target"]; n += 1
    print(f"foundation self-test OK: {n} checks")
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description="the unified research foundation: four layers, one contract")
    ap.add_argument("--self-test", action="store_true")
    sub = ap.add_subparsers(dest="cmd")
    sub.add_parser("contract")
    sp = sub.add_parser("screen"); sp.add_argument("--gross-bps", type=float, required=True)
    sp.add_argument("--fee-bps", type=float, default=2.0)
    st = sub.add_parser("state"); st.add_argument("--returns", required=True, help="comma-separated 5-min returns")
    dv = sub.add_parser("derive"); dv.add_argument("--sigma-bps-per-min", type=float, required=True)
    dv.add_argument("--tau-s", type=float, default=900); dv.add_argument("--gamma", type=float, default=0.1)
    dv.add_argument("--fee-bps", type=float, default=2.0); dv.add_argument("--price", type=float, default=0.2)
    dv.add_argument("--tick", type=float, default=0.0001); dv.add_argument("--kappa", type=float, default=0.5)
    dv.add_argument("--risk-budget-usd", type=float, default=10.0); dv.add_argument("--switch-cost-bps", type=float,
                                                                                   default=10.0)
    dv.add_argument("--edge-per-hour-bps", type=float, default=2.5)
    pub = sub.add_parser("publish"); pub.add_argument("--params", required=True)
    pub.add_argument("--prereg", default=""); pub.add_argument("--dsr", type=float, default=0.0)
    pub.add_argument("--switches", type=int, default=0); pub.add_argument("--switch-bound", type=int, default=10)
    pub.add_argument("--oos-untouched", action="store_true"); pub.add_argument("--write", action="store_true")
    args = ap.parse_args()
    if args.self_test:
        return self_test()
    if args.cmd == "contract":
        print(json.dumps({"lanes": {"cal": CAL, "val": VAL, "oos": OOS, "reserved": RESERVED,
                                    "forward_start": FORWARD_START, "regime_break": REGIME_BREAK},
                          "ledger_columns": list(LEDGER_COLUMNS),
                          "registry_shape": "name -> {authority, evidence_ref, kind, quadrant, unit, value}"},
                         indent=1))
        return 0
    if args.cmd == "screen":
        print(json.dumps(fee_wall(args.gross_bps, args.fee_bps), indent=1)); return 0
    if args.cmd == "state":
        r = [float(x) for x in args.returns.split(",")]
        print(json.dumps({"cusum": medium_cusum(r), "slow": slow_state([1.0] + [1.0 + x for x in
                                                                                 range(1, len(r) + 1)])}, indent=1))
        return 0
    if args.cmd == "derive":
        print(json.dumps(derive(args.sigma_bps_per_min, args.tau_s, args.gamma, args.fee_bps, args.price, args.tick,
                                args.kappa, args.risk_budget_usd, args.switch_cost_bps,
                                args.edge_per_hour_bps), indent=1)); return 0
    if args.cmd == "publish":
        params = json.loads(args.params)
        gates = publish_gates(args.prereg, args.oos_untouched, args.switches, args.switch_bound, args.dsr)
        path = (roots.out_dir() if roots else Path("out")) / "foundation" / "registry_patch.json"
        path.parent.mkdir(parents=True, exist_ok=True)
        print(json.dumps({"gates": gates, **publish(params, path, gates, write=args.write)}, indent=1))
        return 0
    ap.print_help()
    return 0


if __name__ == "__main__":
    sys.exit(main())
