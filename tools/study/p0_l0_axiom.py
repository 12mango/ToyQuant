#!/usr/bin/env python3
"""The owner-P0 L0 axiom: derive each seat's inventory cap from one global rule and measured inputs.

Owner P0 (2026-12-20) retires the per-coin inventory literals (UP 50, DNA 147, NES 19) with one axiom:

    L0 = min(L_capital, L_liquidity)
    L_capital   = floor( MaxLoss_USD / (k * sigma_base * ctVal * P) )
    L_liquidity = floor( lambda_natural * T_unwind )

where MaxLoss_USD (the 15-min 1-sigma volatility loss a seat may carry at its cap) and T_unwind (the max allowed
passive unwind time) are the two **globally fixed** quantities; k = sqrt(horizon_min) is the loss horizon in
sqrt(min); sigma_base, P and lambda_natural are **measured per seat**:
  sigma_base      = locked RMS-1s rv15 p50 (bps/sqrt(min), 900-s trailing RMS of 1-s log mid returns x sqrt(60));
  P               = the seat's reference price;
  lambda_natural  = natural aggressive volume traded at the seat's 3-tick quote levels, contracts/min, mean of the
                    bid-side and ask-side daily means (not scaled by our own share).
`L_capital` is the cap whose 1-sigma move over the horizon costs `MaxLoss_USD`; `L_liquidity` is the inventory the
natural flow at our levels can absorb in `T_unwind`.  The derived L0 is compared with the current literal and the
margin is printed; an "implied MaxLoss" column shows what the current literal itself implies, which is how the
literals are shown to be more than one risk tolerance rather than one axiom.

The inputs are measured by `research/okx_p0_hardcode/measure_l0.py` into
`~/tq-roots/out/windows/okx-p0-hardcode/l0_inputs.csv` (the research lane); this tracked tool is the derivation
arithmetic and its self-test, and it reads that CSV (or `--inputs`).  It edits nothing: the L0 table is a proposal
for the owner, and no profile/seat/set-key/cap is changed here.

  python3 tools/study/p0_l0_axiom.py                 # the table + the sensitivity grid
  python3 tools/study/p0_l0_axiom.py --self-test     # the arithmetic pin (no data read)
  python3 tools/study/p0_l0_axiom.py --max-loss-usd 0.5 --t-unwind-min 5
"""
from __future__ import annotations
import argparse
import csv
import json
import math
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
DEFAULT_INPUTS = Path.home() / "tq-roots" / "out" / "windows" / "okx-p0-hardcode" / "l0_inputs.csv"
REQUIRED = ("seat", "instrument", "current_l0", "ct_val", "sigma_base_bps", "price_ref", "lambda_natural_ct_min")
SENS_MAX_LOSS = (0.25, 0.5, 1.0, 1.67, 2.0)
SENS_T_UNWIND = (5.0, 15.0, 30.0)


def derive(row: dict, max_loss_usd: float, t_unwind_min: float, k_horizon_min: float) -> dict:
    """The axiom for one seat (pure arithmetic; inputs are floats already in their stated units)."""
    sigma = float(row["sigma_base_bps"]) / 1e4
    ct_val = float(row["ct_val"])
    price = float(row["price_ref"])
    per_contract = math.sqrt(k_horizon_min) * sigma * ct_val * price  # USD: 1-sigma move over the horizon, one contract
    capital = math.floor(max_loss_usd / per_contract) if per_contract > 0.0 and max_loss_usd > 0.0 else 0
    liquidity = math.floor(float(row["lambda_natural_ct_min"]) * t_unwind_min)
    derived = min(capital, liquidity)
    current = int(round(float(row["current_l0"])))
    return {
        "seat": row["seat"], "instrument": row.get("instrument", ""), "current_l0": current,
        "sigma_base_bps": float(row["sigma_base_bps"]), "price_ref": price,
        "lambda_natural_ct_min": float(row["lambda_natural_ct_min"]),
        "per_contract_15min_usd": per_contract,
        "l_capital": capital, "l_liquidity": liquidity, "derived_l0": derived,
        "binding": "L_capital" if capital <= liquidity else "L_liquidity",
        "margin_vs_current": derived - current,
        "implied_maxloss_at_current_cap_usd": current * per_contract,
    }


def read_inputs(path: Path) -> list[dict]:
    if not path.exists():
        raise SystemExit(f"p0_l0_axiom: inputs not found: {path}\n"
                         "  measure them with: python3 research/okx_p0_hardcode/measure_l0.py")
    with path.open(newline="", encoding="utf-8") as fh:
        rows = [r for r in csv.DictReader(fh) if r and r.get("seat")]
    if not rows:
        raise SystemExit(f"p0_l0_axiom: inputs empty: {path}")
    missing = [c for c in REQUIRED if c not in rows[0]]
    if missing:
        raise SystemExit(f"p0_l0_axiom: inputs {path} lacks {', '.join(missing)}")
    return rows


def table(rows: list[dict], max_loss: float, t_unwind: float, k_horizon: float) -> list[dict]:
    return [derive(r, max_loss, t_unwind, k_horizon) for r in rows]


def render(out: list[dict], max_loss: float, t_unwind: float, k_horizon: float, sensitivity: bool) -> str:
    lines = [f"L0 axiom: MaxLoss_USD={max_loss:.2f}, T_unwind={t_unwind:g} min, k=sqrt({k_horizon:g})={math.sqrt(k_horizon):.4f} "
             f"(15-min 1-sigma loss at the cap <= MaxLoss; natural flow at the 3-tick levels in T_unwind).", "",
             "| seat | current L0 | sigma_base bps | lambda_nat ct/min | P_ref | L_capital | L_liquidity | derived L0 | binding | margin vs current | implied MaxLoss at current cap |",
             "|---|---:|---:|---:|---:|---:|---:|---:|---|---:|---:|"]
    for r in out:
        lines.append(f"| {r['seat']} | {r['current_l0']} | {r['sigma_base_bps']:.1f} | {r['lambda_natural_ct_min']:.1f} | "
                     f"{r['price_ref']:.4f} | {r['l_capital']} | {r['l_liquidity']} | **{r['derived_l0']}** | "
                     f"{r['binding']} | {r['margin_vs_current']:+d} | ${r['implied_maxloss_at_current_cap_usd']:.2f} |")
    if sensitivity:
        lines += ["", "Sensitivity — derived L0 by MaxLoss_USD x T_unwind_min (base row marked *):", ""]
        head = "| seat | maxloss | " + " | ".join(f"T={t:g}" for t in SENS_T_UNWIND) + " |"
        lines += [head, "|---|---:|" + "---:|" * len(SENS_T_UNWIND)]
        for r in out:
            src = next(x for x in out if x["seat"] == r["seat"])
            row = {"seat": src["seat"], "instrument": src["instrument"], "current_l0": src["current_l0"],
                   "ct_val": 10.0, "sigma_base_bps": src["sigma_base_bps"], "price_ref": src["price_ref"],
                   "lambda_natural_ct_min": src["lambda_natural_ct_min"]}
            for ml in SENS_MAX_LOSS:
                cells = [str(derive(row, ml, t, k_horizon)["derived_l0"]) for t in SENS_T_UNWIND]
                mark = "*" if abs(ml - max_loss) < 1e-9 else ""
                lines.append(f"| {src['seat']} | {ml:.2f}{mark} | " + " | ".join(cells) + " |")
    return "\n".join(lines) + "\n"


def self_test() -> int:
    """Pure arithmetic pins (no data read): the formula, the binding term, floors and the two edges."""
    base = {"current_l0": 50.0, "ct_val": 10.0, "sigma_base_bps": 27.5, "price_ref": 0.0450,
            "lambda_natural_ct_min": 69.6, "instrument": "UP-USDT-SWAP"}
    up = derive(dict(base, seat="UP"), 1.0, 15.0, 15.0)
    assert up["l_capital"] == 208, up
    assert up["l_liquidity"] == 1044, up
    assert up["derived_l0"] == 208 and up["binding"] == "L_capital" and up["margin_vs_current"] == 158, up
    assert abs(up["implied_maxloss_at_current_cap_usd"] - 0.2396) < 0.001, up
    dna = derive({"seat": "DNA", "current_l0": 147.0, "ct_val": 10.0, "sigma_base_bps": 19.2, "price_ref": 0.1530,
                  "lambda_natural_ct_min": 80.0}, 1.0, 15.0, 15.0)
    assert dna["l_capital"] == 87 and dna["l_liquidity"] == 1200 and dna["derived_l0"] == 87, dna
    assert dna["margin_vs_current"] == -60 and abs(dna["implied_maxloss_at_current_cap_usd"] - 1.6724) < 0.001, dna
    nes = derive({"seat": "NES", "current_l0": 19.0, "ct_val": 10.0, "sigma_base_bps": 37.3, "price_ref": 0.2555,
                  "lambda_natural_ct_min": 141.1}, 1.0, 15.0, 15.0)
    assert nes["l_capital"] == 27 and nes["l_liquidity"] == 2116 and nes["derived_l0"] == 27, nes
    assert nes["margin_vs_current"] == +8 and abs(nes["implied_maxloss_at_current_cap_usd"] - 0.7013) < 0.001, nes
    # L_liquidity binds for a thin seat: 1 ct/min x 15 min = 15 < L_capital 208.
    thin = derive(dict(base, seat="THIN", lambda_natural_ct_min=1.0), 1.0, 15.0, 15.0)
    assert thin["l_liquidity"] == 15 and thin["derived_l0"] == 15 and thin["binding"] == "L_liquidity", thin
    # T_unwind scales liquidity only: 5 min -> 348 for UP; L_capital unchanged.
    assert derive(dict(base, seat="UP"), 1.0, 5.0, 15.0)["l_liquidity"] == 348
    # MaxLoss scales capital only: $0.50 -> 104; $0 -> 0; a zero price/ctVal yields 0 rather than a division error.
    assert derive(dict(base, seat="UP"), 0.5, 15.0, 15.0)["l_capital"] == 104
    assert derive(dict(base, seat="UP"), 0.0, 15.0, 15.0)["l_capital"] == 0
    bad = derive(dict(base, seat="UP", price_ref=0.0), 1.0, 15.0, 15.0)
    assert bad["l_capital"] == 0 and bad["derived_l0"] == 0, bad
    # The horizon: k^2 scales the loss; a 60-min horizon divides L_capital by 2 at the same MaxLoss.
    assert derive(dict(base, seat="UP"), 1.0, 15.0, 60.0)["l_capital"] == 104
    # A L_liquidity of 0 (no natural flow) floors the derived L0 at 0 -- the table then shows the seat is not
    # supportable at this MaxLoss/T_unwind; no silent clamp to 1.
    assert derive(dict(base, seat="UP", lambda_natural_ct_min=0.0), 1.0, 15.0, 15.0)["derived_l0"] == 0
    print("p0_l0_axiom self-test OK (L_capital, L_liquidity, binding, margins, implied MaxLoss, edges)")
    return 0


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(description="Owner-P0 L0 axiom derivation (proposal only; edits nothing).")
    ap.add_argument("--inputs", default=str(DEFAULT_INPUTS), help="measured inputs CSV (default: the research artifact)")
    ap.add_argument("--max-loss-usd", type=float, default=1.0, help="global per-seat 15-min 1-sigma loss ceiling (default 1.00)")
    ap.add_argument("--t-unwind-min", type=float, default=15.0, help="global max allowed passive unwind time, minutes (default 15)")
    ap.add_argument("--k-horizon-min", type=float, default=15.0, help="loss horizon in minutes; k = sqrt(horizon) (default 15)")
    ap.add_argument("--no-sensitivity", action="store_true", help="skip the MaxLoss x T_unwind grid")
    ap.add_argument("--json", action="store_true", help="print the derived rows as JSON instead of the tables")
    ap.add_argument("--self-test", action="store_true", help="run the arithmetic pin and exit")
    args = ap.parse_args(argv)
    if args.self_test:
        return self_test()
    if not (args.max_loss_usd > 0.0) or not (args.t_unwind_min > 0.0) or not (args.k_horizon_min > 0.0):
        ap.error("--max-loss-usd, --t-unwind-min and --k-horizon-min must be positive")
    rows = read_inputs(Path(args.inputs))
    out = table(rows, args.max_loss_usd, args.t_unwind_min, args.k_horizon_min)
    if args.json:
        print(json.dumps({"max_loss_usd": args.max_loss_usd, "t_unwind_min": args.t_unwind_min,
                          "k_horizon_min": args.k_horizon_min, "rows": out}, indent=2))
    else:
        print(render(out, args.max_loss_usd, args.t_unwind_min, args.k_horizon_min, not args.no_sensitivity))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
