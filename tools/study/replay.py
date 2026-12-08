#!/usr/bin/env python3
"""The shared replay runner: dataset window tape + the engine invocation + the validated canonical result.

Every Stage C cell, market probe and candidate probe runs this one path, so the 2026-12-09 class of failures -- a
window replay handed the full-day tape, a driver reading the wrong field name, a window tape whose coverage stopped
early -- is a single place. The caller owns the experiment (the symbol, the window, the flags, the cut); the runner owns
the mechanics.

    python3 tools/study/replay.py --self-test
"""
from __future__ import annotations

import argparse
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import dataset  # noqa: E402
import results  # noqa: E402

ROOT = HERE.parents[1]
DEFAULT_BIN = ROOT / "out" / "build" / "linux-debug" / "toy_quant"


def replay(sym: str, day: str, cut: Path, h0: float, h1: float, flags: list[str], strategy: str = "active_l2",
           trades: Path | None = None, binary: Path | None = None, record_prefix: Path | None = None,
           extra: list[str] | None = None, min_coverage: float = 0.8) -> dict:
    """One window replay, the validated canonical result. `trades` defaults to the dataset's covered window slice."""
    bin_path = Path(binary or DEFAULT_BIN)
    if not bin_path.exists():
        raise SystemExit(f"replay: the engine binary is not built at {bin_path} (run `bash .run.sh build`)")
    if trades is None:
        trades, coverage = dataset.tape_window(sym, day, h0, h1, min_coverage=min_coverage)
        if trades is None:
            raise ValueError(f"replay: {sym} {day} {h0:g}-{h1:g}: the tape coverage {coverage:.0%} < {min_coverage:.0%}")
    cut = Path(cut)
    if not cut.exists():
        raise SystemExit(f"replay: the cut does not exist: {cut}")
    hh, mm = int(h0), int(round((h0 - int(h0)) * 60))
    prefix = Path(record_prefix) if record_prefix else (Path.home() / "tq-roots/out/records" /
                                                       f"{sym}-{day}-{h0:g}_{h1:g}")
    prefix.parent.mkdir(parents=True, exist_ok=True)  # a missing parent silently truncates the engine's settle summary
    cmd = [str(bin_path), "l2_replay", str(trades), str(cut), sym, "0", strategy, "1", "prorata",
           *flags, f"--record-orders={prefix}", f"--session-start={hh:02d}:{mm:02d}", *(extra or [])]
    run = subprocess.run(cmd, cwd=str(bin_path.parents[2]), capture_output=True, text=True)
    if run.returncode != 0:
        raise RuntimeError(f"replay: {sym} {day} h0={h0}: exit {run.returncode}: "
                           f"{(run.stderr or run.stdout).strip().splitlines()[-1:]}")
    return results.from_stdout(run.stdout)


def _self_test() -> int:
    # the tape coverage: a missing tape is refused with the reason, not a run
    try:
        replay("NO-SUCH-SYMBOL", "2026-12-01", Path("/nonexistent"), 15.0, 18.0, [])
        raise AssertionError("a missing tape must be refused")
    except SystemExit as error:
        assert "engine binary" in str(error) or "cut" in str(error), str(error)
    except ValueError as error:
        assert "coverage" in str(error), str(error)
    print("replay self-test OK")
    return 0


if __name__ == "__main__":
    ap = argparse.ArgumentParser()
    ap.add_argument("--self-test", action="store_true")
    args = ap.parse_args()
    if args.self_test:
        sys.exit(_self_test())
    sys.exit(0)
