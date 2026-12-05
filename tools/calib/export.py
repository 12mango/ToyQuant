#!/usr/bin/env python3
"""Export the UP-USDT-SWAP fill-probability calibration as a versioned JSON contract.

Reads the USD-notional observation table (`data/v2/okx_execution/calib_obs_usd.parquet`), fits the logistic on the
calibration window, scores it on the validation window, and writes `config/calib/UP-USDT-SWAP.json` with controlled
feature IDs, typed parameters, the real instrument spec, and end-to-end golden vectors.

Usage: python3 tools/calib/export.py [--data ...] [--out ...]
"""

from __future__ import annotations

import argparse
import hashlib
import json
import sys
from pathlib import Path

import numpy as np
import pandas as pd
import requests

ROOT = Path(__file__).resolve().parents[2]
DEFAULT_DATA = ROOT / "data" / "v2" / "okx_execution" / "calib_obs_usd.parquet"
DEFAULT_OUT = ROOT / "config" / "calib" / "UP-USDT-SWAP.json"
SYMBOL = "UP-USDT-SWAP"
CAL_END = "2026-11-15"
FEATURE_IDS = ["log1p_queue_usd", "log1p_flow_usd", "log1p_tau_usd", "spread_ticks"]


def instrument_spec() -> dict:
    r = requests.get("https://www.okx.com/api/v5/public/instruments",
                     params={"instType": "SWAP", "instId": SYMBOL}, timeout=30)
    r.raise_for_status()
    body = r.json()
    if body.get("code") != "0" or not body.get("data"):
        raise SystemExit(f"export: the venue did not return the instrument spec: {str(body)[:200]}")
    row = body["data"][0]
    return {"ct_val_base": float(row["ctVal"]), "ct_val_ccy": row["ctValCcy"],
            "tick": float(row["tickSz"]), "lot_sz": float(row["lotSz"]),
            "source": "OKX /api/v5/public/instruments (read 2026-12-05)"}


def fit_logit(X: np.ndarray, y: np.ndarray, iters: int = 40) -> np.ndarray:
    Xb = np.column_stack([np.ones(len(X)), X])
    b = np.zeros(Xb.shape[1])
    for _ in range(iters):
        p = 1.0 / (1.0 + np.exp(-np.clip(Xb @ b, -30, 30)))
        W = np.clip(p * (1 - p), 1e-9, None)
        H = Xb.T @ (Xb * W[:, None])
        g = Xb.T @ (y - p)
        b = b + np.linalg.solve(H + 1e-6 * np.eye(len(b)), g)
    return b


def ece(y: np.ndarray, p: np.ndarray, bins: int = 10):
    edges = np.unique(np.quantile(p, np.linspace(0, 1, bins + 1)))
    tot = 0.0
    mdev = 0.0
    for i in range(len(edges) - 1):
        m = (p >= edges[i]) & (p <= (edges[i + 1] if i == len(edges) - 2 else edges[i + 1]))
        if m.sum() < 20:
            continue
        d = abs(float(p[m].mean() - y[m].mean()))
        tot += d * m.sum()
        mdev = max(mdev, d)
    return tot / len(p), mdev


def feats(df: pd.DataFrame, ctval: float, tick: float, flow_s: float, eps: float):
    queue_usd = df.qa_contracts.to_numpy() * ctval * df.mid.to_numpy()
    flow_usd = df.flow_contracts.to_numpy() * ctval * df.mid.to_numpy()
    tau_usd = queue_usd / (flow_usd / flow_s + eps)
    spread = (df.ask.to_numpy() - df.bid.to_numpy()) / tick
    return queue_usd, flow_usd, tau_usd, spread


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--data", default=str(DEFAULT_DATA))
    ap.add_argument("--out", default=str(DEFAULT_OUT))
    ap.add_argument("--replay", default=str(ROOT / "tests" / "fixtures" / "calib_replay_sample.csv"))
    args = ap.parse_args()
    data_path = Path(args.data)
    if not data_path.exists():
        raise SystemExit(f"export: missing observation table {data_path}")
    spec = instrument_spec()
    df = pd.read_parquet(data_path)
    df["split"] = np.where(df["day"] <= CAL_END, "cal", "val")
    cal = df[df.split == "cal"]
    val = df[df.split == "val"]
    flow_s, eps, horizon_s = 5.0, 1e-6, 5.0
    cq, cf, ct, cs = feats(cal, spec["ct_val_base"], spec["tick"], flow_s, eps)
    vq, vf, vt, vs = feats(val, spec["ct_val_base"], spec["tick"], flow_s, eps)
    Xc = np.column_stack([np.log1p(cq), np.log1p(cf), np.log1p(ct), cs])
    Xv = np.column_stack([np.log1p(vq), np.log1p(vf), np.log1p(vt), vs])
    mu = Xc.mean(axis=0)
    sd = Xc.std(axis=0) + 1e-9
    Zc = (Xc - mu) / sd
    Zv = (Xv - mu) / sd
    yc = (cal.ttf <= horizon_s).to_numpy().astype(float)
    yv = (val.ttf <= horizon_s).to_numpy().astype(float)
    coef = fit_logit(Zc, yc)
    pv = 1.0 / (1.0 + np.exp(-np.clip(np.column_stack([np.ones(len(Zv)), Zv]) @ coef, -30, 30)))
    base = float(yc.mean())
    brier = float(((pv - yv) ** 2).mean())
    brier_const = float(((base - yv) ** 2).mean())
    bss = 1.0 - brier / brier_const
    ece_v, mdev = ece(yv, pv)
    per_side = {}
    for side, name in ((1, "buy"), (-1, "sell")):
        m = val.side.to_numpy() == side
        per_side[name] = {"brier": float(((pv[m] - yv[m]) ** 2).mean()), "n": int(m.sum())}

    # golden vectors: real calibration-window observations spanning the sides and the queue/flow range
    golden = []
    for side in (1, -1):
        sub = cal[cal.side == side].reset_index(drop=True)
        if len(sub) < 8:
            continue
        picks = np.linspace(0, len(sub) - 1, 4).round().astype(int)
        for k in picks:
            row = sub.iloc[int(k)]
            q, f, t, s = feats(sub.iloc[[int(k)]], spec["ct_val_base"], spec["tick"], flow_s, eps)
            z = [(np.log1p(q[0]) - mu[0]) / sd[0], (np.log1p(f[0]) - mu[1]) / sd[1],
                 (np.log1p(t[0]) - mu[2]) / sd[2], (s[0] - mu[3]) / sd[3]]
            score = coef[0] + sum(coef[i + 1] * z[i] for i in range(4))
            golden.append({
                "raw": {"queue_contracts": float(row.qa_contracts), "flow_contracts": float(row.flow_contracts),
                        "bid": float(row.bid), "ask": float(row.ask), "mid": float(row.mid),
                        "ct_val_base": spec["ct_val_base"], "tick": spec["tick"]},
                "features": {"queue_usd": float(q[0]), "flow_usd": float(f[0]), "tau_usd": float(t[0]),
                             "spread_ticks": float(s[0]), "z": [float(x) for x in z]},
                "p": float(1.0 / (1.0 + np.exp(-score))),
            })

    data_hash = "sha256:" + hashlib.sha256(data_path.read_bytes()).hexdigest()
    out = {
        "schema_version": 1,
        "symbol": SYMBOL,
        "venue": "okx",
        "units": {"queue": "usd", "flow": "usd", "tau": "usd_per_s", "spread": "ticks"},
        "instrument": {k: spec[k] for k in ("ct_val_base", "ct_val_ccy", "tick", "lot_sz", "source")},
        "windows": {"flow_s": flow_s, "horizon_s": horizon_s, "eps": eps},
        "features": [{"id": FEATURE_IDS[i], "mu": float(mu[i]), "sd": float(sd[i])} for i in range(4)],
        "model": {"type": "logistic", "intercept": float(coef[0]), "coef": [float(x) for x in coef[1:]]},
        "calibration": {"window": [str(cal.day.min()), str(cal.day.max())], "n": int(len(cal)),
                        "fit": "irls", "data_hash": data_hash},
        "validation": {"window": [str(val.day.min()), str(val.day.max())], "n": int(len(val)),
                       "brier": brier, "bss": bss, "ece": ece_v, "max_bin_dev": mdev, "per_side": per_side},
        "buy_side_caveat": "the logistic is side-pooled; the validation buy-side Brier is higher than the sell-side",
        "golden": golden,
    }
    out_path = Path(args.out)
    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_text(json.dumps(out, indent=2) + "\n")
    print(f"export: {out_path} ({len(golden)} golden cases; val Brier {brier:.4f}, BSS {bss:.1%}, ECE {ece_v:.4f}, "
          f"max dev {mdev:.4f}; buy {per_side['buy']['brier']:.4f} / sell {per_side['sell']['brier']:.4f})")
    print(f"instrument: ctVal {spec['ct_val_base']} {spec['ct_val_ccy']}, tick {spec['tick']}")

    # per-event replay fixture: a few representative days (cal and val; the reserved window is absent by construction)
    sample_days = [d for d in ("2026-09-28", "2026-10-15", "2026-11-25") if (df.day == d).any()]
    replay_rows = []
    for day in sample_days:
        sub = df[df.day == day].iloc[:: max(1, len(df[df.day == day]) // 60)].head(60)
        q, f, t, s = feats(sub, spec["ct_val_base"], spec["tick"], flow_s, eps)
        z = np.column_stack([(np.log1p(q) - mu[0]) / sd[0], (np.log1p(f) - mu[1]) / sd[1],
                             (np.log1p(t) - mu[2]) / sd[2], (s - mu[3]) / sd[3]])
        p = 1.0 / (1.0 + np.exp(-np.clip(np.column_stack([np.ones(len(z)), z]) @ coef, -30, 30)))
        for i in range(len(sub)):
            replay_rows.append((int(sub.iloc[i].side), float(sub.iloc[i].qa_contracts),
                                float(sub.iloc[i].flow_contracts), float(sub.iloc[i].bid),
                                float(sub.iloc[i].ask), float(sub.iloc[i].mid), float(p[i])))
    replay_path = Path(args.replay)
    replay_path.parent.mkdir(parents=True, exist_ok=True)
    with replay_path.open("w") as fh:
        fh.write("side,queue_contracts,flow_contracts,bid,ask,mid,expected_p\n")
        for row in replay_rows:
            fh.write(",".join(str(x) for x in row) + "\n")
    print(f"replay fixture: {replay_path} ({len(replay_rows)} rows from {sample_days})")
    return 0


if __name__ == "__main__":
    sys.exit(main())
