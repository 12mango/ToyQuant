#!/usr/bin/env python3
"""One row per day per queue model for one L2 strategy on OKX's own archive, inside one UTC window.

`--strategy` defaults to the maker (`active_l2`); `trend_l2` and `execution_l2` read the same cut, the same queue
models and the same basis-point columns, so a row's provenance is the strategy name and not a second script.

The fill rule is the whole point of the table. `conservative` never removes a cancelled unit from the queue ahead
(`src/exchange/queue_model.h`), so a resting order fills only when trades consume everything in front of it; a cancel
that empties the level does not move it forward. `prorata` removes cancels in proportion. The gap between the two
columns is the optimism a touch-based fill would hide, and the reason both are printed rather than one.

Two things are refused rather than reported. A day whose trades and depth do not cover the same window -- which
`stale_trades` would show as prints with no book -- is cut from the depth file's own first timestamp, so the two agree
by construction. And a day whose depth cut is missing is built from the archive by
`tools/study/okx_book_window.py`, which is what makes a replay's book open on a snapshot.

Usage:
    python3 tools/sweep/okx_maker_baseline.py --days 2026-11-16,2026-11-17 --models conservative,prorata
    python3 tools/sweep/okx_maker_baseline.py --days ... --base-spread-grid 1,2,3 --refresh-grid 1,2,4

Two columns exist because the window's own P&L lies when a position is held: `gross_bps` marks the inventory and
`closed_bps` counts only the round trips, and on a thin book with a capped position the first can be twenty times the
second. `closed_bps` is the one to read against the fee, and the grid mode prints one row per cell so the two quote
flags can be asked together. A window cut left half-written by a concurrent run is detected and re-cut rather than
trusted, because a cut that starts mid-stream replays a book built from nothing.

Measured with it (2026-11-25, `UP-USDT-SWAP`, seven days at 13:30-15:30 UTC): the median net is -2.28 bps under
`conservative` and -2.49 under `prorata`, one day of seven positive either way, and the fee is 2.00 bps on every run
with no taker fill -- so what the window loses is gross, not fee. Tightening the inventory cap to three contracts and
closing out at the end of the window both made it worse or left it unchanged, which is why the tool takes `--inv-limit`
and `--extra` rather than a single fixed shape.
"""

import argparse
import atexit
import csv
import hashlib
import json
import os
import shutil
import subprocess
import sys
from datetime import datetime, timedelta, timezone
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
BIN = ROOT / "out/build/linux-debug/toy_quant"
WINDOW_TOOL = ROOT / "tools/study/okx_book_window.py"
SLICE_TOOL = ROOT / "tools/fetch/slice.py"
# The archive and the trade tape live in `<root>/<SYMBOL>/` or in the flat root; one module owns both layouts.
sys.path.insert(0, str(ROOT / "tools" / "lib"))
from okx_data import depth_archive, trade_tape  # noqa: E402
import roots  # noqa: E402
COLUMNS = ["day", "model", "strategy", "base", "refresh", "latency_us", "profile_hash", "data_sha", "fills", "submitted", "cancels", "fill_rate", "fees_bps", "gross_bps", "closed_bps",
           "closed_per_fill_bps", "net_bps", "net_usd", "notional_usd", "breakeven_bps", "capture_ticks", "markout_ticks", "zero_queue",
           "max_inv", "net_pos", "hold_s", "settle_bps", "settled_bps",
           "inv_above_frac", "seconds_above_inv_frac", "pnl_bps_above_cap",
           # The execution line's own decomposition, from the `[EXECUTION_ALGO]` block: `n/a` on every row a strategy other
           # than `execution_l2` produced. They are here because a close-out's cost can only be read against a benchmark
           # when the shortfall is beside the fee it paid, and a column that has to be grepped out of a log is not a table.
           "filled_ratio", "is_filled_bps", "is_fees_bps", "is_total_bps", "maker_share", "child_orders", "stale"]


def number_list(text, cast=float):
    """`1,2,3` -> [1.0, 2.0, 3.0]; an empty string is one cell meaning "the binary's own default"."""
    parts = [part.strip() for part in (text or "").split(",") if part.strip()]
    return [cast(part) for part in parts] or [None]


def end_of_window(day_text, end):
    day = datetime.strptime(day_text, "%Y-%m-%d").replace(tzinfo=timezone.utc)
    hour, minute = (int(part) for part in end.split(":"))
    return int(day.replace(hour=hour, minute=minute).timestamp() * 1000)


def first_timestamp(path):
    """The cut's first record, which is the window's true start because the cut opens on a snapshot.

    None means the file is absent, empty, or was read while it was still being written -- a cut is made without a
    temporary name, so a concurrent reader can see a truncated first line. The caller re-cuts rather than trusting it.
    """
    try:
        with Path(path).open("rb") as source:
            line = source.readline()
    except OSError:
        return None
    marker = b'"ts":"'
    if marker not in line:
        return None
    start = line.index(marker) + len(marker)
    return int(line[start:start + 13])


def summary_fields(text):
    fields = {}
    for line in text.splitlines():
        if not line.startswith("["):
            continue
        for token in line.strip().strip("[]").split():
            if "=" in token:
                key, _, value = token.partition("=")
                fields.setdefault(key, value)
    return fields


def cut_meta(cut):
    """The window tool's declared span for a cut, or None for a legacy cut written before the meta existed."""
    try:
        return json.loads(Path(str(cut) + ".meta.json").read_text(encoding="utf-8"))
    except (OSError, ValueError):
        return None


def ensure_cut(archive, cuts, start, end, tick):
    """The day's depth cut, made by the window tool when it is absent; returns its path or None.

    The cut's name carries the instrument, because a cuts directory is shared: `okx_2026-11-16_1330.jsonl` was keyed by
    day, start and tick only, so the first measurement of a second instrument silently replayed the *first* one's book --
    measured 2026-11-25, the DNA run read `fills=?` on three days and the cut's own `instId` said `UP-USDT-SWAP`.
    """
    day_text = archive.name.split("-400lv-")[-1].split(".tar.gz")[0]
    symbol = archive.name.split("-L2orderbook")[0]
    base = Path(cuts)
    stamped = start.replace(":", "")
    stamped_end = end.replace(":", "")
    # Both bounds in the name: the end is what a reused cache got wrong (a 12:30 cut made for two hours, replayed by
    # a three-hour window). The old name is still read so a warm cache is not thrown away; it carries no end, so it is
    # announced as legacy and its meta, when the window tool wrote one, is still enforced.
    new = base / f"okx_{symbol}_{day_text}_{stamped}_{stamped_end}.jsonl"
    legacy = base / f"okx_{symbol}_{day_text}_{stamped}.jsonl"
    cut = new if (new.exists() or not legacy.exists()) else legacy
    if cut == legacy:
        print(f"# {day_text}: legacy cut {legacy.name} (no end in the name, no meta) -- the writer's span is not "
              f"declared; re-cut with the current tool to stop reading it")
    if cut.exists() and first_timestamp(cut) is not None:
        meta = cut_meta(cut)
        if meta and (meta.get("start_utc") != start or meta.get("end_utc") != end):
            # A cut whose declared span is another window: refuse rather than replay a book the cut does not cover.
            raise SystemExit(f"{cut}: the cut's meta declares {meta.get('start_utc')}-{meta.get('end_utc')}, and this "
                             f"run asks for {start}-{end}; refusing to reuse it")
        return cut
    if cut.exists():
        # A cut without a readable first line is a partial write from another run; re-cutting is the only way to
        # know the book it replays starts from a snapshot.
        cut.unlink()
    made = subprocess.run([sys.executable, str(WINDOW_TOOL), str(archive), "--start", start, "--end", end,
                           "--tick", str(tick), "--emit", str(cuts)], cwd=ROOT, capture_output=True, text=True)
    if made.returncode != 0 or first_timestamp(new) is None:
        print(f"# {day_text}: no usable cut ({made.stderr.strip()[:160]})")
        return None
    return new


def trade_source(day_text, symbol, start_ms):
    """The trade file whose UTC+8 day covers `start_ms`.

    OKX cuts its trade archive on midnight UTC+8 while the book archive is cut on UTC, so a window that starts at or
    after 16:00 UTC on day D lives in the file named D+1. Reading only the file named D made an evening window
    two hours of book against zero trades, which the engine answered with zero quotes -- measured 2026-11-25, and the
    reason `trades=0` appears in a run whose book was intact.
    """
    day = datetime.strptime(day_text, "%Y-%m-%d").replace(tzinfo=timezone.utc)
    sixteen = int(day.replace(hour=16).timestamp() * 1000)
    name = day_text if start_ms < sixteen else (day + timedelta(days=1)).strftime("%Y-%m-%d")
    # `<root>/<SYMBOL>/` or the flat root; `tools/lib/okx_data.py` is the one place that knows both.
    found = trade_tape(roots.data("v2/crypto"), symbol, name)
    return found if found is not None else ROOT / f"data/v2/crypto/okx_trades_{name}_{symbol}.csv"


def slice_trades(day_text, symbol, start_ms, end_ms, cuts):
    """The window's trades, which is what keeps `stale_trades` from appearing at all."""
    source = trade_source(day_text, symbol, start_ms)
    if not source.exists():
        return None
    # The slice's name carries the instrument for the same reason the cut's does: one cuts directory serves every symbol.
    target = Path(cuts) / f"trades_{symbol}_{day_text}.csv"
    run = subprocess.run([sys.executable, str(SLICE_TOOL), "window", "--input", str(source), "--column", "6",
                          "--from", str(start_ms), "--to", str(end_ms), "--output", str(target)],
                         cwd=ROOT, capture_output=True, text=True)
    return target if run.returncode == 0 else None


def take_lock(cuts):
    """One sweep per cuts directory, because two of them write the same day files.

    Measured 2026-11-26: a batch that was thought killed was still running when the next one started, and both cut the
    same `--cuts` directory -- the same collision class the gate's "one verb at a time" rule exists for. The second
    sweep refuses and names the pid rather than producing a table from a cut whose writer changed underneath it.
    """
    cuts.mkdir(parents=True, exist_ok=True)
    lock = cuts / ".lock"
    if lock.exists():
        holder = lock.read_text().strip()
        if holder.isdigit() and Path(f"/proc/{holder}").exists():
            raise SystemExit(f"{cuts} is in use by pid {holder}: two sweeps sharing one cuts directory write the same "
                             f"day files, so this one refuses rather than corrupting the other's table")
    lock.write_text(str(os.getpid()))
    atexit.register(lambda: lock.unlink(missing_ok=True))


def require_free_space(cuts, threshold_gb=2.0):
    """A full /tmp is a failure with no message, so it is refused here while it still has one.

    Measured 2026-11-26: a fourteen-symbol sweep filled the 7.7 GB tmpfs and the two symbols that ran last died with
    exit 120 and an empty log -- the interpreter could not flush its own traceback either. A symbol's seven-day cut is
    about 1.5 GB, so the threshold is one symbol plus the room to write it.
    """
    free_gb = shutil.disk_usage(cuts).free / 1e9
    if free_gb < threshold_gb:
        raise SystemExit(f"{cuts} has {free_gb:.1f} GB free and one symbol's seven-day cut is about 1.5 GB; remove the "
                         f"previous symbol's cuts or point --cuts at a larger filesystem")


def data_sha(symbol, day, manifest=None):
    """The manifest's twelve-character hash for the files this row read: the symbol's and day's entries, sorted.

    `data_inventory.py --write-manifest` names every file with its fast hash; a row that carries the same twelve
    characters can be traced to the bytes it replayed. A tree without a manifest writes `n/a` -- the row says it cannot
    name its input rather than pretending to.
    """
    path = Path(manifest) if manifest else roots.out("study", "data_manifest.jsonl")
    try:
        pairs = []
        with open(path, encoding="utf-8") as handle:
            for line in handle:
                item = json.loads(line)
                if item.get("symbol") == symbol and item.get("day") == day:
                    pairs.append(f"{Path(item['file']).name}:{item['fast_sha256']}")
    except (OSError, ValueError, KeyError):
        return "n/a"
    if not pairs:
        return "n/a"
    return hashlib.sha256(",".join(sorted(pairs)).encode("utf-8")).hexdigest()[:12]


def profile_hash(flags):
    """The configuration a row ran, as twelve hex characters: one hash per shape, so a trial book is one grep."""
    return hashlib.sha256(",".join(flags).encode("utf-8")).hexdigest()[:12]


def self_test():
    """Everything this tool can check without a 1.5 GB archive: the two guards, and the shape arithmetic.

    The gate runs this on every edit, which is what makes the guards structural rather than remembered. The shape check
    exists because the first version of it raised on `max(1, str)`: argparse hands back strings, one line printed the
    resolved shape, and every sweep in the tree stopped -- with nothing in the gate able to see it.
    """
    import tempfile

    problems = []
    # The cut's meta: a legacy cut has none, a current one declares both bounds, and a meta for another window is what
    # the run refuses (the reused-cache defect the end in the name exists for).
    with tempfile.TemporaryDirectory() as name:
        cut = Path(name) / "okx_X_2026-01-01_1230_1530.jsonl"
        cut.write_text("x\n", encoding="utf-8")
        assert cut_meta(cut) is None, cut_meta(cut)
        Path(str(cut) + ".meta.json").write_text(json.dumps({"start_utc": "12:30", "end_utc": "15:30"}),
                                                encoding="utf-8")
        meta = cut_meta(cut)
        assert meta and meta["start_utc"] == "12:30" and meta["end_utc"] == "15:30", meta
        manifest = Path(name) / "m.jsonl"
        manifest.write_text(json.dumps({"symbol": "X", "day": "2026-01-01", "file": "a.tar.gz",
                                        "fast_sha256": "abc"}) + "\n"
                            + json.dumps({"symbol": "X", "day": "2026-01-02", "file": "b.tar.gz",
                                          "fast_sha256": "def"}) + "\n", encoding="utf-8")
        assert data_sha("X", "2026-01-01", manifest) != "n/a" and data_sha("X", "2026-01-02", manifest) != "n/a"
        assert data_sha("X", "2026-01-01", manifest) != data_sha("X", "2026-01-02", manifest)
        assert data_sha("Y", "2026-01-01", manifest) == "n/a" and data_sha("X", "2026-01-01", Path(name) / "none") == "n/a"
    with tempfile.TemporaryDirectory() as name:
        cuts = Path(name) / "cuts"
        take_lock(cuts)
        try:
            take_lock(cuts)
            problems.append("the lock did not refuse a second sweep on the same cuts directory")
        except SystemExit as refused:
            if str(os.getpid()) not in str(refused):
                problems.append(f"the lock refused without naming its holder: {refused}")
        try:
            require_free_space(cuts, threshold_gb=1e9)
            problems.append("the free-space guard did not refuse a filesystem that cannot hold a symbol")
        except SystemExit as refused:
            if "GB free" not in str(refused):
                problems.append(f"the free-space guard refused without naming the number: {refused}")

    for clip_text, cap_text, want in (("10000000", "100000000", 10), ("10000000", "10000000", 1)):
        try:
            clip = max(1, int(clip_text))
            cap = int(cap_text)
        except (TypeError, ValueError):
            problems.append(f"the shape arithmetic did not parse {clip_text!r}/{cap_text!r}")
            continue
        if abs(cap / clip - want) > 1e-9:
            problems.append(f"{clip_text}/{cap_text} read {cap / clip:g} clips to the cap, wanted {want}")
    # The profile hash names a configuration: one shape, one hash; one changed flag, another.
    if profile_hash(["--latency-us=100000", "--inv-limit=500000000"]) != profile_hash(["--latency-us=100000", "--inv-limit=500000000"]):
        problems.append("the profile hash is not stable for one shape")
    if len(profile_hash(["--a=1"])) != 12:
        problems.append("the profile hash is not twelve hex characters")
    if profile_hash(["--a=1"]) == profile_hash(["--a=2"]):
        problems.append("the profile hash ignores a changed flag")
    for problem in problems:
        print(f"  {problem}")
    print(f"okx_maker_baseline self-test: {'ok' if not problems else f'{len(problems)} problem(s)'}")
    return 0 if not problems else 1


def main():
    if "--self-test" in sys.argv[1:]:
        return self_test()
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--days", required=True, help="comma separated file days, as the archive names them")
    parser.add_argument("--symbol", default="UP-USDT-SWAP")
    parser.add_argument("--archives", default="data/v2/crypto", help="where the day archives live")
    parser.add_argument("--cuts", default="/tmp/tq/upwin", help="where the window cuts and trade slices go")
    # The guard's threshold. It is a flag because the batch that needs it is the one that fills a tmpfs: a 24-hour scan
    # of 28 days is ~700 cuts, which is why this batch points `--cuts` at `out/cuts` (886 GB free) and asks for 5 GB of
    # headroom instead of the 2 GB a one-symbol sweep had before.
    parser.add_argument("--min-free-gb", type=float, default=2.0, metavar="N",
                        help="refuse to start when the cut directory's filesystem has less free than this (default 2)")
    parser.add_argument("--models", default="conservative,prorata")
    # The line under the table. `active_l2` is the maker; `trend_l2` and `execution_l2` read the same cut, the same
    # queue models and the same bps columns, so one tool answers for all three and a row's strategy is part of its
    # provenance rather than a different script.
    parser.add_argument("--strategy", default="active_l2",
                        help="the l2_replay strategy name the rows are measured on")
    parser.add_argument("--start", default="13:30")
    parser.add_argument("--end", default="15:30")
    parser.add_argument("--tick", type=float, default=0.0001)
    parser.add_argument("--base-spread-grid", default="1",
                        help="quote half width in ticks, comma separated; empty leaves the strategy's own default")
    parser.add_argument("--refresh-grid", default="4",
                        help="how far the fair price must move to requote, in ticks, comma separated")
    parser.add_argument("--inv-limit", default="100000000", help="engine units of net position; one contract is ten million")
    parser.add_argument("--order-size", default="10000000")
    parser.add_argument("--latency-us", type=int, default=0,
                        help="order and cancel latency the replayer holds each leg for, in microseconds")
    parser.add_argument("--extra", default="", help="further l2_replay flags, space separated")
    parser.add_argument("--hold-time", action="store_true",
                        help="ask the run for --metrics, which is what makes it print the round trips' holding time")
    parser.add_argument("--settle-residual", action="store_true",
                        help="price the leftover position as a handover: the far touch, one tick past it, plus a taker "
                             "fee -- the exit a replay cannot fill")
    parser.add_argument("--settle-taker-bps", type=float, default=5.0,
                        help="the taker fee the handover pays, in basis points")
    parser.add_argument("--out", default="/tmp/tq/baseline.csv")
    args = parser.parse_args()

    # The flag is microseconds, and a sweep written in milliseconds passes 80 where it meant 80000. Measured on
    # 2026-11-25: a five-point grid labelled "0 to 80 ms" was five runs at 0 to 80 us, and every conclusion drawn from it
    # was a statement about zero latency. The number cannot be corrected for the caller, so it is named in both units.
    if 0 < args.latency_us < 1000:
        print(f"# warning: --latency-us={args.latency_us} is {args.latency_us / 1000.0:g} ms, which is not a round "
              f"trip; a millisecond value is 1000x this", file=sys.stderr)

    # One sweep per cuts directory, and room to write it, before the first day is cut.
    take_lock(Path(args.cuts))
    require_free_space(Path(args.cuts), threshold_gb=args.min_free_gb)
    # The resolved shape, in the log, because a unit slip here is invisible in the table: `--inv-limit` written a
    # factor of ten too small once turned a ten-contract cap into one, and nothing in the row said so. Both flags are
    # argparse strings (no `type=`), which is what made the first version of this line raise on `max(1, str)`.
    try:
        clip = max(1, int(args.order_size))
        cap = int(args.inv_limit)
    except (TypeError, ValueError):
        raise SystemExit(f"--order-size and --inv-limit must be integers in engine units; got "
                         f"{args.order_size!r} and {args.inv_limit!r}")
    print(f"# shape: strategy={args.strategy} clip={clip} cap={cap} "
          f"({cap / clip:g} clips to the cap, {args.latency_us} us a leg)", file=sys.stderr)


    Path(args.cuts).mkdir(parents=True, exist_ok=True)
    bases = number_list(args.base_spread_grid)
    refreshes = number_list(args.refresh_grid, cast=int)
    rows = []
    for day_text in [part.strip() for part in args.days.split(",") if part.strip()]:
        archive = depth_archive(ROOT / args.archives, args.symbol, day_text)
        if archive is None:
            print(f"# {day_text}: no {args.symbol}-L2orderbook-400lv-{day_text}.tar.gz under {args.archives}")
            continue
        cut = ensure_cut(archive, args.cuts, args.start, args.end, args.tick)
        if cut is None:
            continue
        trades = slice_trades(day_text, args.symbol, first_timestamp(cut), end_of_window(day_text, args.end), args.cuts)
        if trades is None:
            print(f"# {day_text}: no trades CSV for {args.symbol}")
            continue
        for model in args.models.split(","):
            for base in bases:
                for refresh in refreshes:
                    shape = []
                    if base is not None:
                        shape.append(f"--base-spread-ticks={base:g}")
                    if refresh is not None:
                        shape.append(f"--refresh-price-ticks={refresh:g}")
                    if args.latency_us > 0:
                        shape.append(f"--order-latency-us={args.latency_us}")
                        shape.append(f"--cancel-latency-us={args.latency_us}")
                    if args.hold_time:
                        # One line the run prints only when asked, because the sampling is a per-event cost.
                        shape.append("--metrics")
                    if args.settle_residual:
                        shape.append("--settle-residual")
                        shape.append(f"--settle-taker-bps={args.settle_taker_bps:g}")
                        shape.append("--settle-slippage-ticks=1")
                    # `--order-size` and `--inventory-limit` are the maker's names for two numbers every line reads: the
                    # clip and the cap. For `trend_l2` the factory maps them to the clip and the full-signal target, so
                    # the same sweep drives the non-maker line without a second tool.
                    command = [str(BIN), "l2_replay", str(trades), str(cut), args.symbol, "0", args.strategy, "1", model,
                               "--fast-validation", f"--order-size={args.order_size}",
                               f"--inventory-limit={args.inv_limit}"] + shape + [p for p in args.extra.split() if p]
                    run = subprocess.run(command, cwd=ROOT, capture_output=True, text=True)
                    # A failed replay used to become a row of `?` and 0.0000, which reads as "measured, nothing
                    # happened" and hides the cause: measured 2026-11-25, OL/PROS/BLUR ran with no instrument
                    # specification, every cell came out `?`, and the reason -- `Error: no instrument specification
                    # for L2 replay symbol: OL-USDT-SWAP`, exit 1 -- was in a stderr nobody printed. A missing input
                    # is an error that names the file or the symbol, never a table of zeros.
                    if run.returncode != 0 or "trade_reports" not in summary_fields(run.stdout):
                        detail = run.stderr.strip().splitlines()
                        detail = detail[-1] if detail else run.stdout.strip()[:200]
                        print(f"# {day_text} {model} base={base} refresh={refresh}: replay failed, exit "
                              f"{run.returncode}: {detail}")
                        return 2
                    fields = summary_fields(run.stdout)
                    notional = float(fields.get("maker_notional_usd", 0.0) or 0.0)

                    def bps(name):
                        value = float(fields.get(name, 0.0) or 0.0)
                        return f"{value / notional * 1e4:.2f}" if notional else "n/a"

                    row = {"day": day_text, "model": model, "strategy": args.strategy,
                           "base": "" if base is None else f"{base:g}",
                           "refresh": "" if refresh is None else f"{refresh:g}",
                           "latency_us": str(args.latency_us), "profile_hash": profile_hash(shape),
                           "data_sha": data_sha(args.symbol, day_text),
                           "fills": fields.get("trade_reports", "?"),
                           # What the session spent to get those fills. Latency and churn are one problem: a quote that
                           # arrives too late to be filled still costs a submission and a cancel, and on 2026-11-28 the live
                           # leg was rate-limited 11,086 times in one window -- so the columns that price a fill in messages
                           # belong beside the fills, not only in the raw summary.
                           "submitted": fields.get("submitted_orders", "?"),
                           "cancels": fields.get("cancel_requests", "?"),
                           "fill_rate": fields.get("fill_rate", "?"), "fees_bps": bps("fees_paid"),
                           "gross_bps": bps("gross_pnl_usd"), "closed_bps": bps("gross_closed_pnl_usd"),
                           "closed_per_fill_bps": bps("gross_closed_per_fill_usd"),
                           "net_bps": bps("net_pnl_usd"),
                           # The two absolute figures the bps columns divide away. A size ladder is a question about
                           # _dollars_ -- a rate that falls while the notional rises can still pay more -- and bps
                           # alone cannot answer it.
                           "net_usd": f"{float(fields.get('net_pnl_usd', 0.0) or 0.0):.4f}",
                           "notional_usd": f"{float(fields.get('maker_notional_usd', 0.0) or 0.0):.2f}",
                           "breakeven_bps": f"{float(fields.get('breakeven_maker_rate', 0.0) or 0.0) * 1e4:.2f}",
                           "capture_ticks": fields.get("captured_edge_per_unit_ticks", "?"),
                           "markout_ticks": fields.get("markout_per_unit_ticks", "?"),
                           "zero_queue": fields.get("queue_zero_orders", "?"),
                           "max_inv": fields.get("max_abs_inventory", "?"),
                           "net_pos": fields.get("strategy_net_position", "?"),
                           # How long an inventory lived before it came back, from the [ROUND_TRIPS] line `--metrics`
                           # prints; "n/a" when the run did not ask or completed no round trip.
                           "hold_s": fields.get("average_holding_seconds", "n/a"),
                           # The handover screen: what the leftover position would cost to cross out of, and the
                           # marked result with that cost taken out. Both are the engine's own figures.
                           "settle_bps": fields.get("settle_cost_bps", "n/a"),
                           "settled_bps": fields.get("settled_net_bps", "n/a"),
                           # The reduction slice, `n/a` for a run that did not ask for it: `seconds_above_inv_frac` is
                           # book time with the position at or above a fraction of the cap and `pnl_bps_above_cap` what
                           # the marked net did there. A zero here is a measured zero (the run asked and never crossed).
                           "inv_above_frac": fields.get("inv_above_frac", "n/a"),
                           "seconds_above_inv_frac": fields.get("seconds_above_inv_frac", "n/a"),
                           "pnl_bps_above_cap": fields.get("pnl_bps_above_cap", "n/a"),
                           # The execution decomposition, `n/a` for every other strategy: a run that is not working a
                           # parent prints no `[EXECUTION_ALGO]` line, and "0.00" there would read as a measured zero.
                           "filled_ratio": fields.get("filled_ratio", "n/a"),
                           "is_filled_bps": fields.get("is_filled_bps", "n/a"),
                           "is_fees_bps": fields.get("is_fees_bps", "n/a"),
                           "is_total_bps": fields.get("is_total_bps", "n/a"),
                           "maker_share": fields.get("maker_share", "n/a"),
                           "child_orders": fields.get("child_orders", "n/a"),
                           "stale": fields.get("stale_trades", "0")}
                    rows.append(row)
                    print(f"# {day_text} {model} base={row['base']} refresh={row['refresh']}: "
                          f"fills={row['fills']} gross_bps={row['gross_bps']} net_bps={row['net_bps']}")

    if not rows:
        print("no rows: nothing measured")
        return 1
    with open(args.out, "w", newline="") as handle:
        writer = csv.DictWriter(handle, fieldnames=COLUMNS)
        writer.writeheader()
        writer.writerows(rows)
    print(f"wrote {args.out} rows={len(rows)}")
    print("| " + " | ".join(COLUMNS) + " |")
    print("|" + "---|" * len(COLUMNS))
    for row in rows:
        print("| " + " | ".join(str(row[key]) for key in COLUMNS) + " |")
    if len(bases) * len(refreshes) * len(args.models.split(",")) > 1:
        print()
        print("| model | base | refresh | days | mean net bps | median net bps | positive | mean fills |")
        print("|---|---:|---:|---:|---:|---:|---:|---:|")
        cells = {}
        for row in rows:
            cells.setdefault((row["model"], row["base"], row["refresh"]), []).append(row)

        def as_float(text):
            try:
                return float(text)
            except (TypeError, ValueError):
                return None

        for (model, base, refresh), members in sorted(cells.items()):
            nets = [value for value in (as_float(member["net_bps"]) for member in members) if value is not None]
            fills = [value for value in (as_float(member["fills"]) for member in members) if value is not None]
            if not nets:
                continue
            nets.sort()
            median = nets[len(nets) // 2] if len(nets) % 2 else (nets[len(nets) // 2 - 1] + nets[len(nets) // 2]) / 2
            print(f"| {model} | {base or 'default'} | {refresh or 'default'} | {len(nets)} | "
                  f"{sum(nets) / len(nets):.2f} | {median:.2f} | {sum(1 for value in nets if value > 0)} | "
                  f"{sum(fills) / len(fills):.0f} |")
    return 0


if __name__ == "__main__":
    sys.exit(main())
