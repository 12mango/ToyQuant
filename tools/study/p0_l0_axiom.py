#!/usr/bin/env python3
"""The owner-P1 L0 axiom (v2): derive each seat's inventory cap from one global rule and measured inputs.

Owner P0/P1 (2026-12-20) retires the per-coin inventory literals (UP 50, DNA 147, NES 19) with one axiom:

    L0 = min(L_capital, L_liquidity)
    L_capital   = floor( MaxLoss_USD / (k * sigma_base * ctVal * P) ),   k = z * sqrt(T_unwind)
    L_liquidity = floor( lambda_natural * T_unwind * share_passive )

`MaxLoss_USD` (the z-sigma loss a seat may carry at its cap over T_unwind), `T_unwind` (max allowed passive unwind
time), the tail multiple `z` and the realistic passive-fill share `share_passive` are the **globally fixed** inputs;
`sigma_base`, `P` and `lambda_natural` are measured per seat:
  sigma_base      = locked RMS-1s rv15 p50 (bps/sqrt(min), 900-s trailing RMS of 1-s log mid returns x sqrt(60));
  P               = the seat's reference price;
  lambda_natural  = natural aggressive volume traded at the seat's 3-tick quote levels, contracts/min (bid/ask mean).
`k = z * sqrt(T_unwind)` is the tail multiple: the cap's loss is the z-sigma move over the unwind horizon, not 1-sigma
(v1 omitted z).  `L_liquidity` multiplies natural flow by the passive-fill share the quotes can realistically get
(10-20%, not 100%, which v1 assumed).  `L_capital` is the budget cap; `L_liquidity` is the inventory that flow can
absorb in `T_unwind`; the derived L0 is min(L_capital, L_liquidity).

Default proposal (owner 2026-12-20 ~03:30Z): z=3, MaxLoss_USD=$1.00, T_unwind=15 min, share_passive=15% -> UP 69 /
DNA 29 / NES 9 (L_capital binds).  The tool also prints the z x share grid, the implied MaxLoss at the current caps
(z=3 and the 1-sigma z=1 figure) and the ladder L0s' implied MaxLoss (the P1 ladder links L0 = k_L * clip: the
Convention A primary is L0 = 69 = the z=3 axiom for every level; Convention B is L0 = 5 x clip = 50/90/135/180).

The inputs are measured by `research/okx_p0_hardcode/measure_l0.py` into
`~/tq-roots/out/windows/okx-p0-hardcode/l0_inputs.csv` (the research lane); this tracked tool is the derivation
arithmetic and its self-test, and reads that CSV (or `--inputs`).  It edits nothing: live L0 stays 50 until P1 data,
and no profile/seat/set-key/cap is changed here.

  python3 tools/study/p0_l0_axiom.py                 # the table + the z x share grid + the ladder implied-MaxLoss table
  python3 tools/study/p0_l0_axiom.py --self-test     # the arithmetic pin (no data read)
  python3 tools/study/p0_l0_axiom.py --z 2.5 --share 0.15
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
Z_GRID = (2.5, 2.75, 3.0)
SHARE_GRID = (0.10, 0.15, 0.20)
LADDER_L0 = ((50.0, "off 10 ct / Convention B $4.5"), (90.0, "Convention B $8"),
             (135.0, "Convention B $12"), (180.0, "Convention B $16"))
AXIOM_LADDER_L0 = ((69.0, "Convention A $4.5-$16 (z=3, L0 fixed)"), (83.0, "z=2.5 sensitivity"))
EXPOSURE_USD = 132.8
STRESS_PRICE = 0.1155


def derive(row: dict, max_loss_usd: float, t_unwind_min: float, z: float, share_passive: float) -> dict:
    """The axiom for one seat (pure arithmetic; inputs in their stated units)."""
    sigma = float(row["sigma_base_bps"]) / 1e4
    ct_val = float(row["ct_val"])
    price = float(row["price_ref"])
    k = z * math.sqrt(t_unwind_min)
    per_contract_z = k * sigma * ct_val * price   # USD: the z-sigma move over T_unwind, one contract
    per_contract_1s = math.sqrt(t_unwind_min) * sigma * ct_val * price
    l_capital = math.floor(max_loss_usd / per_contract_z) if per_contract_z > 0.0 and max_loss_usd > 0.0 else 0
    l_liquidity = math.floor(float(row["lambda_natural_ct_min"]) * t_unwind_min * share_passive)
    l0 = min(l_capital, l_liquidity)
    current = int(round(float(row["current_l0"])))
    return {
        "seat": row["seat"], "instrument": row.get("instrument", ""), "current_l0": current,
        "sigma_base_bps": float(row["sigma_base_bps"]), "price_ref": price,
        "lambda_natural_ct_min": float(row["lambda_natural_ct_min"]),
        "k": k, "per_contract_z_usd": per_contract_z, "per_contract_1sigma_usd": per_contract_1s,
        "l_capital": l_capital, "l_liquidity": l_liquidity, "derived_l0": l0,
        "binding": "L_capital" if l_capital <= l_liquidity else "L_liquidity",
        "margin_vs_current": l0 - current,
        "implied_maxloss_z_usd": current * per_contract_z,
        "implied_maxloss_1sigma_usd": current * per_contract_1s,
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


def table(rows: list[dict], max_loss: float, t_unwind: float, z: float, share: float) -> list[dict]:
    return [derive(r, max_loss, t_unwind, z, share) for r in rows]


def render(out: list[dict], rows: list[dict], max_loss: float, t_unwind: float, z: float, share: float) -> str:
    lines = [f"L0 axiom v2: MaxLoss_USD={max_loss:.2f}, T_unwind={t_unwind:g} min, z={z:g} (k=z*sqrt(T)={z*math.sqrt(t_unwind):.4f}), "
             f"share_passive={share*100:.0f}%; L0 = min(L_capital, floor(lambda*T*share)).", "",
             "Default proposal: z=3, MaxLoss $1.00, T_unwind 15 min, share 15% -> UP 69 / DNA 29 / NES 9 (L_capital binds); live L0 stays 50 (proposal only, no profile edit).", "",
             "| seat | current L0 | sigma_base bps | lambda_nat ct/min | P_ref | L_capital | L_liquidity | derived L0 | binding | margin vs current | implied MaxLoss at current cap: z=3 (1-sigma) |",
             "|---|---:|---:|---:|---:|---:|---:|---:|---|---:|---:|"]
    for r in out:
        lines.append(f"| {r['seat']} | {r['current_l0']} | {r['sigma_base_bps']:.1f} | {r['lambda_natural_ct_min']:.1f} | "
                     f"{r['price_ref']:.4f} | {r['l_capital']} | {r['l_liquidity']} | **{r['derived_l0']}** | "
                     f"{r['binding']} | {r['margin_vs_current']:+d} | ${r['implied_maxloss_z_usd']:.2f} (${r['implied_maxloss_1sigma_usd']:.2f}) |")
    lines += ["", "L_capital by z (MaxLoss fixed):", "",
              "| seat | z=2.5 | z=2.75 | z=3 |", "|---|---:|---:|---:|"]
    for r in rows:
        cells = [str(derive(r, max_loss, t_unwind, zz, share)["l_capital"]) for zz in Z_GRID]
        lines.append(f"| {r['seat']} | " + " | ".join(cells) + " |")
    lines += ["", "L_liquidity by passive-fill share (lambda*T*share):", "",
              "| seat | 10% | 15% | 20% |", "|---|---:|---:|---:|"]
    for r in rows:
        cells = [str(derive(r, max_loss, t_unwind, z, ss)["l_liquidity"]) for ss in SHARE_GRID]
        lines.append(f"| {r['seat']} | " + " | ".join(cells) + " |")
    lines += ["", "Derived L0 across the z x share grid (min of the two; for these seats L_capital binds at every cell):", "",
              "| seat | " + " | ".join(f"z={zz:g}, {ss*100:.0f}%" for zz in Z_GRID for ss in SHARE_GRID) + " |",
              "|---|" + "---:|" * (len(Z_GRID) * len(SHARE_GRID))]
    for r in rows:
        cells = [str(derive(r, max_loss, t_unwind, zz, ss)["derived_l0"]) for zz in Z_GRID for ss in SHARE_GRID]
        lines.append(f"| {r['seat']} | " + " | ".join(cells) + " |")
    up = next((r for r in rows if r["seat"] == "UP"), rows[0])
    sigma = float(up["sigma_base_bps"]) / 1e4; ct_val = float(up["ct_val"]); price = float(up["price_ref"])
    lines += ["", "Ladder L0s and their implied MaxLoss (UP at P_ref; the P1 ladder links L0 to the clip):", "",
              "| L0 ct | role | implied z=3 MaxLoss | implied 1-sigma MaxLoss | notional at P_ref | notional at stress P=0.1155 | exposure 132.8 |",
              "|---:|---|---:|---:|---:|---:|---|"]
    for l0, label in AXIOM_LADDER_L0 + LADDER_L0:
        z3 = l0 * 3.0 * math.sqrt(t_unwind) * sigma * ct_val * price
        z1 = l0 * math.sqrt(t_unwind) * sigma * ct_val * price
        nref = l0 * ct_val * price; nstress = l0 * ct_val * STRESS_PRICE
        lines.append(f"| {l0:g} | {label} | ${z3:.2f} | ${z1:.2f} | ${nref:.2f} | ${nstress:.2f} | "
                     f"{'ok' if nref <= EXPOSURE_USD else 'binds'} at P_ref; {'ok' if nstress <= EXPOSURE_USD else 'binds'} at stress |")
    lines += ["", "Read: the z=3 default (69 ct) is the $1.00 budget at P_ref 0.045; the same 69 ct fixed in contracts carries",
              "implied z=3 MaxLoss $1.22-$2.55 on the stress high-price days (P 0.055-0.116), so those days are the stress",
              "frame, not the current-regime read.  Convention B (5 x clip = 50/90/135/180) has implied z=3 MaxLoss",
              "$0.72/$1.29/$1.94/$2.59 (the $0.24/$0.43/$0.65/$0.86 figures in the owner/lead bracket are the 1-sigma z=1",
              "values); only the off 10-ct/50 level sits under $1.00 at z=3.  Convention A is the owner's primary decision."]
    return "\n".join(lines) + "\n"


def self_test() -> int:
    """Pure arithmetic pins (no data read): the z-sigma formula, L_liq*share, floors, binding, caps and edges."""
    up = {"seat": "UP", "current_l0": 50.0, "ct_val": 10.0, "sigma_base_bps": 27.5, "price_ref": 0.0450,
          "lambda_natural_ct_min": 69.5781, "instrument": "UP-USDT-SWAP"}
    a = derive(up, 1.0, 15.0, 3.0, 0.15)
    assert a["l_capital"] == 69, a
    assert a["l_liquidity"] == 156, a
    assert a["derived_l0"] == 69 and a["binding"] == "L_capital" and a["margin_vs_current"] == 19, a
    assert abs(a["implied_maxloss_z_usd"] - 0.72) < 0.01, a
    assert abs(a["implied_maxloss_1sigma_usd"] - 0.24) < 0.01, a
    # z=2.5 -> L_capital 83; z=2.75 -> 75; the z=3 L0 69 carries $0.99 z-sigma at the cap (1.00 by construction).
    assert derive(up, 1.0, 15.0, 2.5, 0.15)["l_capital"] == 83
    assert derive(up, 1.0, 15.0, 2.75, 0.15)["l_capital"] == 75
    assert abs(a["derived_l0"] * a["per_contract_z_usd"] - 0.99) < 0.01, a
    # Passive share enters L_liquidity only: UP 104/156/208 at 10/15/20%.
    assert derive(up, 1.0, 15.0, 3.0, 0.10)["l_liquidity"] == 104
    assert derive(up, 1.0, 15.0, 3.0, 0.20)["l_liquidity"] == 208
    dna = {"seat": "DNA", "current_l0": 147.0, "ct_val": 10.0, "sigma_base_bps": 19.2078, "price_ref": 0.1530,
           "lambda_natural_ct_min": 79.9792}
    d = derive(dna, 1.0, 15.0, 3.0, 0.15)
    assert d["l_capital"] == 29 and d["l_liquidity"] == 179 and d["derived_l0"] == 29, d
    assert d["margin_vs_current"] == -118 and abs(d["implied_maxloss_z_usd"] - 5.02) < 0.02, d
    nes = {"seat": "NES", "current_l0": 19.0, "ct_val": 10.0, "sigma_base_bps": 37.3140, "price_ref": 0.2555,
           "lambda_natural_ct_min": 141.1377}
    n = derive(nes, 1.0, 15.0, 3.0, 0.15)
    assert n["l_capital"] == 9 and n["l_liquidity"] == 317 and n["derived_l0"] == 9, n
    assert n["margin_vs_current"] == -10 and abs(n["implied_maxloss_z_usd"] - 2.10) < 0.02, n
    # L_liquidity binds for a thin seat: 1 ct/min x 15 min x 15% = floor(2.25) = 2 < L_capital 69.
    thin = derive(dict(up, seat="THIN", lambda_natural_ct_min=1.0), 1.0, 15.0, 3.0, 0.15)
    assert thin["l_liquidity"] == 2 and thin["derived_l0"] == 2 and thin["binding"] == "L_liquidity", thin
    # T_unwind scales both terms; MaxLoss scales capital only; zero price -> 0 (no division error); zero flow -> L0 0.
    assert derive(up, 0.5, 15.0, 3.0, 0.15)["l_capital"] == 34
    assert derive(up, 1.0, 5.0, 3.0, 0.15)["l_capital"] == 120
    assert derive(dict(up, price_ref=0.0), 1.0, 15.0, 3.0, 0.15)["derived_l0"] == 0
    assert derive(dict(up, lambda_natural_ct_min=0.0), 1.0, 15.0, 3.0, 0.15)["derived_l0"] == 0
    # Ladder implied z=3 MaxLoss: 50 -> 0.72; 90 -> 1.29; 135 -> 1.94; 180 -> 2.59 (z=1: 0.24/0.43/0.65/0.86).
    k3 = 3.0 * math.sqrt(15.0) * 0.00275 * 10.0 * 0.0450
    assert abs(50 * k3 - 0.72) < 0.01 and abs(90 * k3 - 1.29) < 0.01
    assert abs(135 * k3 - 1.94) < 0.01 and abs(180 * k3 - 2.59) < 0.01
    # Exposure: 69 ct at P_ref $31.05 and at the stress P=0.1155 $79.70 are both <= 132.8; 180 ct at stress is $207.9.
    assert 69 * 10 * 0.045 <= 132.8 and 69 * 10 * 0.1155 <= 132.8
    assert 180 * 10 * 0.1155 > 132.8
    print("p0_l0_axiom self-test OK (z-sigma L_capital, passive-share L_liquidity, binding, margins, implied MaxLoss, ladder, edges)")
    return 0


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(description="Owner-P1 L0 axiom v2 derivation (proposal only; edits nothing).")
    ap.add_argument("--inputs", default=str(DEFAULT_INPUTS), help="measured inputs CSV (default: the research artifact)")
    ap.add_argument("--max-loss-usd", type=float, default=1.0, help="global per-seat z-sigma loss ceiling (default 1.00)")
    ap.add_argument("--t-unwind-min", type=float, default=15.0, help="global max allowed passive unwind time, minutes (default 15)")
    ap.add_argument("--z", type=float, default=3.0, help="tail multiple z in k = z*sqrt(T_unwind) (default 3; grid 2.5/2.75/3)")
    ap.add_argument("--share", type=float, default=0.15, help="passive-fill share of natural flow (default 0.15; grid 10/15/20 percent)")
    ap.add_argument("--json", action="store_true", help="print the derived rows as JSON instead of the tables")
    ap.add_argument("--self-test", action="store_true", help="run the arithmetic pin and exit")
    args = ap.parse_args(argv)
    if args.self_test:
        return self_test()
    if not (args.max_loss_usd > 0.0) or not (args.t_unwind_min > 0.0) or not (args.z > 0.0) or not (0.0 < args.share <= 1.0):
        ap.error("--max-loss-usd, --t-unwind-min, --z and --share (0,1] must be positive")
    rows = read_inputs(Path(args.inputs))
    out = table(rows, args.max_loss_usd, args.t_unwind_min, args.z, args.share)
    if args.json:
        print(json.dumps({"max_loss_usd": args.max_loss_usd, "t_unwind_min": args.t_unwind_min, "z": args.z,
                          "share_passive": args.share, "rows": out}, indent=2))
    else:
        print(render(out, rows, args.max_loss_usd, args.t_unwind_min, args.z, args.share))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
