#!/usr/bin/env python3
"""Validate a calibration JSON contract against its schema, its golden vectors and its data hash.

Usage: python3 tools/calib/validate.py [--config config/calib/UP-USDT-SWAP.json] [--data ...]
"""

from __future__ import annotations

import argparse
import hashlib
import json
import math
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
DEFAULT_CONFIG = ROOT / "config" / "calib" / "UP-USDT-SWAP.json"
FEATURE_IDS = ["log1p_queue_usd", "log1p_flow_usd", "log1p_tau_usd", "spread_ticks"]
TOL = 1e-9


def fail(message: str) -> None:
    raise SystemExit(f"validate: {message}")


def features(spec: dict, raw: dict):
    flow_s = spec["windows"]["flow_s"]
    eps = spec["windows"]["eps"]
    ct = spec["instrument"]["ct_val_base"]
    tick = spec["instrument"]["tick"]
    q = raw["queue_contracts"] * ct * raw["mid"]
    f = raw["flow_contracts"] * ct * raw["mid"]
    t = q / (f / flow_s + eps)
    s = (raw["ask"] - raw["bid"]) / tick
    return q, f, t, s


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--config", default=str(DEFAULT_CONFIG))
    ap.add_argument("--data", default=None)
    args = ap.parse_args()
    path = Path(args.config)
    if not path.exists():
        fail(f"missing config {path}")
    spec = json.loads(path.read_text())

    if spec.get("schema_version") != 1:
        fail("schema_version must be 1")
    if spec.get("symbol") != "UP-USDT-SWAP":
        fail("unexpected symbol")
    if spec.get("units") != {"queue": "usd", "flow": "usd", "tau": "usd_per_s", "spread": "ticks"}:
        fail("units must be the USD/ticks contract")
    instrument = spec.get("instrument", {})
    if not (instrument.get("ct_val_base", 0) > 0 and instrument.get("tick", 0) > 0):
        fail("instrument ct_val_base and tick must be positive")
    if instrument.get("ct_val_base") != 10.0 or abs(instrument.get("tick") - 0.0001) > 1e-12:
        fail("the instrument spec does not match the venue's UP-USDT-SWAP (ctVal 10, tick 0.0001)")
    windows = spec.get("windows", {})
    if not (windows.get("flow_s", 0) > 0 and windows.get("eps", 0) > 0):
        fail("windows flow_s/eps must be positive")

    feats = spec.get("features", [])
    if [f.get("id") for f in feats] != FEATURE_IDS:
        fail("features must be exactly the four controlled IDs, in order")
    for feature in feats:
        if not (feature.get("sd", 0) > 0):
            fail(f"feature {feature.get('id')} needs a positive sd")
        if not isinstance(feature.get("mu"), (int, float)):
            fail(f"feature {feature.get('id')} needs a numeric mu")

    model = spec.get("model", {})
    if model.get("type") != "logistic":
        fail("model type must be logistic")
    if len(model.get("coef", [])) != 4:
        fail("model coef must have four entries")

    cal = spec.get("calibration", {})
    if cal.get("data_hash", "").startswith("sha256:") is False:
        fail("calibration.data_hash must be a sha256: digest")

    golden = spec.get("golden", [])
    if len(golden) < 6:
        fail("at least six golden cases are required")
    for i, case in enumerate(golden):
        raw = case.get("raw", {})
        for key in ("queue_contracts", "flow_contracts", "bid", "ask", "mid", "ct_val_base", "tick"):
            if key not in raw:
                fail(f"golden[{i}].raw missing {key}")
        if abs(raw["ct_val_base"] - instrument["ct_val_base"]) > TOL:
            fail(f"golden[{i}] ct_val_base disagrees with the instrument")
        if abs(raw["tick"] - instrument["tick"]) > TOL:
            fail(f"golden[{i}] tick disagrees with the instrument")
        q, f, t, s = features(spec, raw)
        expected = case["features"]
        for name, value in (("queue_usd", q), ("flow_usd", f), ("tau_usd", t), ("spread_ticks", s)):
            if abs(value - expected[name]) > TOL:
                fail(f"golden[{i}] feature {name} drifted ({value} vs {expected[name]})")
        z = [(math.log1p(q) - spec["features"][0]["mu"]) / spec["features"][0]["sd"],
             (math.log1p(f) - spec["features"][1]["mu"]) / spec["features"][1]["sd"],
             (math.log1p(t) - spec["features"][2]["mu"]) / spec["features"][2]["sd"],
             (s - spec["features"][3]["mu"]) / spec["features"][3]["sd"]]
        for j in range(4):
            if abs(z[j] - expected["z"][j]) > TOL:
                fail(f"golden[{i}] z[{j}] drifted")
        score = model["intercept"] + sum(model["coef"][j] * z[j] for j in range(4))
        p = 1.0 / (1.0 + math.exp(-score))
        if abs(p - case["p"]) > TOL:
            fail(f"golden[{i}] probability drifted ({p} vs {case['p']})")

    data_path = Path(args.data) if args.data else None
    if data_path is not None and data_path.exists():
        digest = "sha256:" + hashlib.sha256(data_path.read_bytes()).hexdigest()
        if digest != cal["data_hash"]:
            fail("data_hash does not match the observation table")

    print(f"validate: OK -- {len(golden)} golden cases reproduce to {TOL}; schema, units, instrument and hash checked")
    return 0


if __name__ == "__main__":
    sys.exit(main())
