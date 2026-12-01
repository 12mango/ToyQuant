#!/usr/bin/env python3
"""The screening funnel's statistics: Sharpe, its non-normal standard error, the deflated Sharpe, and the marginal test.

The four stages are argued in `docs/METHODOLOGY_SCREENING.md`; this file is the arithmetic of stages one and two, with
the inputs the owner has to declare rather than guess:

    alpha     the significance level (the owner's, `--alpha`, default 0.10)
    trials    how many INDEPENDENT candidates were tested (the owner's, `--trials`)
    baseline  the live portfolio's series, for the marginal test (`--baseline NAME`)

    python3 tools/study/significance.py --folder out/windows --alpha 0.10 --trials 49
    python3 tools/study/significance.py --series out/windows/b2-1230-1430/f1_control.csv \\
        --baseline out/windows/b2-1330-1530/f1_control.csv
    python3 tools/study/significance.py --self-test

Three things this file deliberately does NOT do, each for a measured reason in the methodology page:

* It does not divide the returns by a capital base. `SR`, the skewness and the kurtosis are invariant to a constant
  divisor, so a `Cap` cancels in stage one; it matters in stages two and three, where seats are summed.
* It takes the null's variance as the estimator's own, `1/(T-1)`, rather than the cross-section of the trials' Sharpes:
  that cross-section converges to the differences between candidates, which turns the hurdle into a property of the
  candidate list and leaves a strategy below it unpassable at any sample size. `--trials` still counts only independent
  hypotheses, and a duplicate series is named on the output so the count can be audited.
* It does not decide a seat on a marginal test alone. The derivative is taken at weight zero, where a candidate with a
  negative Sharpe passes whenever its correlation is negative; the verdict needs `SR > max(0, rho * SR_P)` as well, and
  the venue's minimum size is what makes the position finite.

The return is `net_usd` a day, from the sweep CSVs. A row whose `net_usd` cannot be read is an error naming the file,
never a zero (docs/TOOLS.md, convention 3).
"""
import argparse
import csv
import json
import glob
import math
import sys
from pathlib import Path

EULER = 0.5772156649015329


def phi(value):
    return 0.5 * (1.0 + math.erf(value / math.sqrt(2.0)))


def phi_inverse(probability):
    """The standard normal quantile by bisection: no dependency, and the precision the formula needs."""
    if not 0.0 < probability < 1.0:
        raise ValueError("a probability outside (0, 1) has no quantile")
    low, high = -40.0, 40.0
    for _ in range(200):
        middle = (low + high) / 2.0
        if phi(middle) < probability:
            low = middle
        else:
            high = middle
    return (low + high) / 2.0


def load(path):
    """One day a row: the day, its net dollars, its fill count. A missing column is an error, not a zero."""
    rows = []
    with open(path, newline="", encoding="utf-8") as handle:
        reader = csv.DictReader(handle)
        if "net_usd" not in (reader.fieldnames or ()):
            raise SystemExit(f"significance: {path} has no net_usd column; the funnel reads a day's dollars")
        for row in reader:
            try:
                net = float(row["net_usd"])
            except (TypeError, ValueError):
                raise SystemExit(f"significance: {path} has a net_usd that is not a number: {row['net_usd']!r}")
            rows.append((row.get("day", ""), net, float(row.get("fills") or 0)))
    if not rows:
        raise SystemExit(f"significance: {path} has a header and no rows -- nothing was measured")
    return rows


def moments(returns):
    """Mean, sample deviation, skewness, raw kurtosis and the Sharpe ratio, all per observation."""
    count = len(returns)
    if count < 2:
        raise SystemExit("significance: a Sharpe ratio needs two observations")
    mean = sum(returns) / count
    centred = [value - mean for value in returns]
    variance = sum(value * value for value in centred) / (count - 1)
    if variance <= 0.0:
        return count, mean, 0.0, 0.0, 0.0, 0.0
    deviation = math.sqrt(variance)
    m2 = sum(value * value for value in centred) / count
    m3 = sum(value ** 3 for value in centred) / count
    m4 = sum(value ** 4 for value in centred) / count
    skew = m3 / m2 ** 1.5 if m2 > 0.0 else 0.0
    kurtosis = m4 / (m2 * m2) if m2 > 0.0 else 0.0
    return count, mean, deviation, skew, kurtosis, mean / deviation


def sharpe_se(ratio, skew, kurtosis, count):
    """Mertens (2002): the asymptotic standard error of a Sharpe ratio under skewness and kurtosis."""
    inner = 1.0 - skew * ratio + (kurtosis - 1.0) / 4.0 * ratio * ratio
    return math.sqrt(max(inner, 1e-12) / (count - 1))


def expected_max_sharpe(trials, count):
    """The Sharpe the best of `trials` zero-skill candidates would show, on a sample of `count` days.

    The variance under the null is the estimator's own, `1/(T-1)` (Lo 2002: the same expression as Mertens with
    `SR = 0`), and not the cross-section of the trials' Sharpes: that cross-section converges to the *differences
    between the candidates* as the sample grows, so using it makes the hurdle a property of the candidate list rather
    than of the sample, and a strategy below the hurdle can never pass at any `T`. Measured 2026-11-29 on this tree's
    49 series: the two estimators read 0.464 and 0.436 at `T = 28` (close only because the trial spread happened to be
    near the null's), and only the second one shrinks as `sqrt(1/T)`.
    """
    if trials < 2:
        return 0.0
    if count < 2:
        raise SystemExit("significance: the expected maximum needs at least two observations a series")
    null_deviation = math.sqrt(1.0 / (count - 1))
    return null_deviation * ((1.0 - EULER) * phi_inverse(1.0 - 1.0 / trials) +
                             EULER * phi_inverse(1.0 - 1.0 / (trials * math.e)))


def left_tail(rows, limit):
    """The days that carry the third moment, each with the skew the sample has when that day is removed.

    The share of an `m3` is unreadable -- a day's contribution can exceed the whole and is signed by the skew's own
    direction -- so the question a reader asks is answered directly: *without this day, what is the skew?* A sample whose
    skew collapses when one row is dropped is a sample whose skew is one day.
    """
    returns = [net for _, net, _ in rows]
    count = len(returns)
    if count < 3:
        return []
    mean = sum(returns) / count
    centred = [value - mean for value in returns]
    ranked = sorted(range(count), key=lambda index: centred[index] ** 3)
    out = []
    for index in ranked[:limit]:
        rest = [value for other, value in enumerate(returns) if other != index]
        *_, skew_without, _, _ = moments(rest)
        out.append((rows[index][0], returns[index], skew_without))
    return out


def correlation(left, right):
    """Pearson correlation of two aligned series; zero when either has no variance."""
    if len(left) < 3 or len(left) != len(right):
        return 0.0
    mean_left = sum(left) / len(left)
    mean_right = sum(right) / len(right)
    cov = sum((a - mean_left) * (b - mean_right) for a, b in zip(left, right)) / (len(left) - 1)
    var_left = sum((a - mean_left) ** 2 for a in left) / (len(left) - 1)
    var_right = sum((b - mean_right) ** 2 for b in right) / (len(right) - 1)
    if var_left <= 0.0 or var_right <= 0.0:
        return 0.0
    return cov / math.sqrt(var_left * var_right)


def filter_by_gate(data, tape, floor):
    """The rows whose day the L4 gate would open: `tape[day] >= floor`.

    The admission standard is the gated seat's, so the statistics are read on the days the machine would have run:
    a dead month's days are not trials the strategy lost, they are windows it never started. A day the tape cannot
    see is dropped, never counted as zero, which is the gate's own rule.
    """
    return {name: [row for row in rows if tape.get(row[0]) is not None and tape[row[0]] >= floor]
            for name, rows in data.items()}


def effective_trials(data):
    """How many independent hypotheses the trial set is worth: the participation ratio of its correlation matrix.

    `N_eff = N^2 / sum_ij c_ij^2`, which needs no eigen-decomposition (the trace of `C^2` *is* the sum of the squared
    entries) and is the same quantity as `(sum lambda)^2 / sum lambda^2`. Duplicates give `c = 1` everywhere among
    themselves, nested windows give a high `c`, so neither is counted twice and the number cannot be lowered by hand.
    """
    names = sorted(data)
    if len(names) < 2:
        return float(len(names))
    total = 0.0
    for left_index, left in enumerate(names):
        for right in names[left_index:]:
            days = {day: net for day, net, _ in data[left]}
            pairs = [(net, days[day]) for day, net, _ in data[right] if day in days]
            c = 1.0 if left == right else correlation([a for a, _ in pairs], [b for _, b in pairs])
            total += (c * c) * (1.0 if left == right else 2.0)
    return len(names) * len(names) / total if total > 0.0 else float(len(names))


def describe(name, rows, alpha, threshold):
    count, mean, deviation, skew, kurtosis, ratio = moments([net for _, net, _ in rows])
    error = sharpe_se(ratio, skew, kurtosis, count)
    deflated = phi((ratio - threshold) / error) if error > 0.0 else 0.0
    zero_days = sum(1 for _, _, fills in rows if fills == 0)
    verdict = "PASS" if ratio > 0.0 and deflated >= 1.0 - alpha else "fail"
    return {"name": name, "count": count, "mean": mean, "deviation": deviation, "skew": skew,
            "kurtosis": kurtosis, "ratio": ratio, "error": error, "deflated": deflated,
            "zero_days": zero_days, "verdict": verdict, "threshold": threshold}


def line(stats, extra=""):
    return (f"{stats['name']:<28} T={stats['count']:>3} SR={stats['ratio']:>7.3f} "
            f"skew={stats['skew']:>6.2f} kurt={stats['kurtosis']:>6.2f} SE={stats['error']:>6.3f} "
            f"SR0={stats['threshold']:>6.3f} DSR={stats['deflated']:>6.3f} zero_days={stats['zero_days']:>3} "
            f"{stats['verdict']}{extra}")


def self_test():
    """Hand-computable cases: the moments of [1, 2, 3], a flat Sharpe, and a file that must be refused by name."""
    import tempfile

    count, mean, deviation, skew, kurtosis, ratio = moments([1.0, 2.0, 3.0])
    assert count == 3 and abs(mean - 2.0) < 1e-12 and abs(deviation - 1.0) < 1e-12, (mean, deviation)
    assert abs(skew) < 1e-12 and abs(kurtosis - 1.5) < 1e-12, (skew, kurtosis)
    assert abs(ratio - 2.0) < 1e-12, ratio
    # SE = sqrt((1 - 0 + (1.5 - 1)/4 * 4) / 2) = sqrt(0.75)
    assert abs(sharpe_se(ratio, skew, kurtosis, count) - math.sqrt(0.75)) < 1e-12
    # A symmetric series has no Sharpe and no skewness.
    _, _, _, skew_flat, _, ratio_flat = moments([1.0, -1.0, 1.0, -1.0])
    assert abs(ratio_flat) < 1e-12 and abs(skew_flat) < 1e-12, (ratio_flat, skew_flat)
    # The null's expected maximum rises with the number of trials, is zero for one, and shrinks with the sample.
    assert expected_max_sharpe(1, 28) == 0.0
    assert expected_max_sharpe(50, 28) > expected_max_sharpe(5, 28) > 0.0
    assert expected_max_sharpe(50, 56) < expected_max_sharpe(50, 28)
    # The left tail names the day that carries a negative skew by dropping it, and a sample too short to drop a row has
    # no tail to name.
    tail = left_tail([("a", 1.0, 1), ("b", 1.0, 1), ("c", -4.0, 1)], 1)
    assert tail and tail[0][0] == "c" and abs(tail[0][2]) < 1e-9, tail
    assert left_tail([("a", 1.0, 1), ("b", -1.0, 1)], 1) == []
    for probability in (0.05, 0.5, 0.9, 0.99):
        assert abs(phi(phi_inverse(probability)) - probability) < 1e-9, probability
    assert filter_by_gate({"a": [("2026-10-30", 1.0, 3), ("2026-10-31", -1.0, 2)]},
                          {"2026-10-30": 140000.0, "2026-10-31": 22460.0}, 50000.0) == {"a": [("2026-10-30", 1.0, 3)]}
    assert abs(correlation([1.0, 2.0, 3.0], [1.0, 2.0, 3.0]) - 1.0) < 1e-12
    assert correlation([1.0, 2.0, 3.0], [2.0, 2.0, 2.0]) == 0.0
    # The effective trial count: two identical series are one hypothesis, and three orthogonal ones are three.
    identical = {"a": [("d1", 1.0, 1), ("d2", -2.0, 1), ("d3", 3.0, 1)],
                 "b": [("d1", 1.0, 1), ("d2", -2.0, 1), ("d3", 3.0, 1)]}
    assert abs(effective_trials(identical) - 1.0) < 1e-9, effective_trials(identical)
    orthogonal = {"a": [("d1", 1.0, 1), ("d2", 1.0, 1), ("d3", -1.0, 1), ("d4", -1.0, 1)],
                  "b": [("d1", 1.0, 1), ("d2", -1.0, 1), ("d3", 1.0, 1), ("d4", -1.0, 1)],
                  "c": [("d1", 1.0, 1), ("d2", -1.0, 1), ("d3", -1.0, 1), ("d4", 1.0, 1)]}
    assert abs(effective_trials(orthogonal) - 3.0) < 1e-9, effective_trials(orthogonal)
    # A CSV without net_usd is refused by name, not read as zeros.
    with tempfile.TemporaryDirectory() as scratch:
        path = Path(scratch) / "no_dollars.csv"
        path.write_text("day,fills\n2026-11-01,3\n", encoding="utf-8")
        try:
            load(path)
        except SystemExit as refused:
            assert str(path) in str(refused), refused
        else:
            raise AssertionError("a CSV without net_usd was accepted")
        good = Path(scratch) / "dollars.csv"
        good.write_text("day,net_usd,fills\n2026-11-01,1.0,3\n2026-11-02,-0.5,0\n", encoding="utf-8")
        assert load(good) == [("2026-11-01", 1.0, 3.0), ("2026-11-02", -0.5, 0.0)]
    # The trial book names the series, and a row that names none is refused rather than skipped.
    with tempfile.TemporaryDirectory() as scratch:
        a = Path(scratch) / "a.csv"
        b = Path(scratch) / "b.csv"
        a.write_text("day,net_usd,fills\n2026-11-01,1.0,3\n", encoding="utf-8")
        b.write_text("day,net_usd,fills\n2026-11-01,-1.0,2\n", encoding="utf-8")
        book = Path(scratch) / "experiments.jsonl"
        book.write_text(json.dumps({"series": str(a)}) + "\n" + json.dumps({"series": str(b)}) + "\n",
                        encoding="utf-8")
        assert ledger_paths(book) == [str(a), str(b)], ledger_paths(book)
        broken = Path(scratch) / "broken.jsonl"
        broken.write_text('{"name": "x"}\n', encoding="utf-8")
        try:
            ledger_paths(broken)
        except SystemExit as refused:
            assert "names no series" in str(refused), refused
        else:
            raise AssertionError("a trial row with no series was accepted")
    # The book: one row per configuration, a duplicate hash counted once, a file without one refused by name.
    with tempfile.TemporaryDirectory() as scratch:
        def cell(name, digest):
            path = Path(scratch) / name
            path.write_text(f"day,net_usd,fills,profile_hash\n2026-11-01,1.0,3,{digest}\n", encoding="utf-8")
            return path
        a, b, c = cell("a.csv", "aaa"), cell("b.csv", "bbb"), cell("c.csv", "aaa")
        rows, missing = book_rows([str(a), str(b), str(c)])
        assert [r["profile_hash"] for r in rows] == ["aaa", "bbb"], rows
        assert not missing
        old = Path(scratch) / "old.csv"
        old.write_text("day,net_usd,fills\n2026-11-01,1.0,3\n", encoding="utf-8")
        _, missing = book_rows([str(old)])
        assert missing == [str(old)], missing
    # Two series in one directory are two trials: the label falls back to the file's stem instead of collapsing.
    with tempfile.TemporaryDirectory() as scratch:
        first = Path(scratch) / "one.csv"
        second = Path(scratch) / "two.csv"
        first.write_text("day,net_usd,fills\n2026-11-01,1.0,3\n", encoding="utf-8")
        second.write_text("day,net_usd,fills\n2026-11-01,-1.0,3\n", encoding="utf-8")
        assert len(series_data([str(first), str(second)])) == 2, series_data([str(first), str(second)])
    print("self-test OK")
    return 0


def ledger_paths(book):
    """The series a trial book names: one JSON object a line, each carrying a `series` path.

    The book is the trial ledger's read side: a run that writes a row per candidate lets the funnel take `N_eff` from
    what was actually tried instead of re-scanning a folder. A row without `series` is refused by name, because a book
    that silently skips one is a count smaller than the trials.
    """
    paths = []
    for number, text in enumerate(Path(book).read_text(encoding="utf-8").splitlines(), 1):
        text = text.strip()
        if not text or text.startswith("#"):
            continue
        try:
            row = json.loads(text)
        except json.JSONDecodeError as broken:
            raise SystemExit(f"{book}:{number}: not a JSON object: {broken}")
        if "series" not in row:
            raise SystemExit(f"{book}:{number}: a trial row names no series")
        paths.append(str(row["series"]))
    return paths


def book_rows(paths):
    """One row per distinct configuration, from the profile_hash the sweep writes.

    A cell file is one configuration, so the book is one line a file; two files that share a hash are one trial and the
    duplicate is printed rather than counted. A file without the column is named rather than guessed: a book assembled
    from rows that cannot say what they ran is a trial count about nothing.
    """
    rows, missing, seen = [], [], {}
    for path in paths:
        with open(path, newline="", encoding="utf-8") as handle:
            first = next(csv.DictReader(handle), None)
        if first is None:
            raise SystemExit(f"{path}: no rows, so it names no configuration")
        digest = (first.get("profile_hash") or "").strip()
        if not digest:
            missing.append(path)
            continue
        if digest in seen:
            print(f"book: {path} shares profile {digest} with {seen[digest]}; one trial, not two")
            continue
        seen[digest] = path
        rows.append({"series": path, "profile_hash": digest})
    return rows, missing


def series_data(paths):
    """The series a run is judged on, labelled by the directory a cell writes.

    The directory is unique for a folder sweep. Two series in the same directory -- the `--series` and `--ledger` shapes
    -- would otherwise share a label and collapse to one trial, which lowers N and raises every DSR: measured
    2026-12-01 on a two-row book in one directory, the funnel read "1 distinct series" for two files.
    """
    data = {}
    for path in paths:
        label = Path(path).parent.name
        if label in data:
            label = f"{label}/{Path(path).stem}"
        data[label] = load(path)
    return data


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--series", action="append", default=[], metavar="CSV", help="a sweep CSV; repeat for a set")
    parser.add_argument("--folder", metavar="DIR", help="every */f1_control.csv under DIR")
    parser.add_argument("--ledger", metavar="JSONL",
                        help="a trial book: one JSON object a line naming the series it ran")
    parser.add_argument("--book-out", metavar="JSONL",
                        help="write the trial book: one row per distinct profile_hash across the files given")
    parser.add_argument("--baseline", metavar="NAME", help="the portfolio series the marginal test is taken against")
    parser.add_argument("--alpha", type=float, default=0.10, help="the owner's significance level (default 0.10)")
    parser.add_argument("--trials", type=int, default=0,
                        help="independent candidates; 0 (the default) uses the correlation matrix's participation ratio")
    parser.add_argument("--explicit-trials", type=int, default=0,
                        help="force a trial count instead of the participation ratio, for a sensitivity check")
    parser.add_argument("--turnover", metavar="CSV",
                        help="a day,prints,notional_usd series to condition the trials on (the L4 gate's own days)")
    parser.add_argument("--floor-usd", type=float, default=0.0,
                        help="the L4 floor; with --turnover, only days at or above it are trials")
    parser.add_argument("--tails", type=int, default=0,
                        help="print this many left-tail days a series, with the skew each removal leaves")
    parser.add_argument("--self-test", action="store_true")
    args = parser.parse_args()
    if args.self_test:
        return self_test()
    paths = list(args.series)
    if args.folder:
        paths += sorted(glob.glob(str(Path(args.folder) / "*" / "f1_control.csv")))
    if args.ledger:
        paths += ledger_paths(args.ledger)
    if not paths:
        parser.error("--series, --folder or --ledger is needed (or --self-test)")
    if args.trials < 0:
        parser.error("--trials is a count of independent candidates and cannot be negative")

    if args.book_out:
        rows, missing = book_rows(paths)
        if missing:
            raise SystemExit(f"{args.book_out}: no profile_hash in {missing[0]}"
                             + (f" (+{len(missing) - 1} more)" if len(missing) > 1 else ""))
        if len(rows) < 2:
            raise SystemExit(f"{args.book_out}: {len(rows)} configuration(s), and a trial book needs at least two")
        with open(args.book_out, "w", encoding="utf-8") as handle:
            for row in rows:
                handle.write(json.dumps(row, sort_keys=True) + "\n")
        print(f"book: {len(rows)} configuration(s) -> {args.book_out}")
        return 0

    data = series_data(paths)
    if args.turnover:
        if args.floor_usd <= 0.0:
            parser.error("--turnover needs a positive --floor-usd")
        try:
            with open(args.turnover, newline="", encoding="utf-8") as handle:
                tape = {row["day"]: float(row["notional_usd"]) for row in csv.DictReader(handle) if row.get("day")}
        except (OSError, ValueError) as error:
            raise SystemExit(f"{args.turnover}: {error}")
        before = sum(len(rows) for rows in data.values())
        data = filter_by_gate(data, tape, args.floor_usd)
        print(f"L4 gate: {sum(len(rows) for rows in data.values())} of {before} rows at or above {args.floor_usd:.0f} USD")
    # A duplicate is the same series twice (a re-run, a copy); nesting is a window inside another and cannot be read off
    # the series, so it stays the caller's to count. Printing the duplicates is the point: N is a claim about hypotheses.
    seen, kept = {}, {}
    for name, rows in data.items():
        signature = tuple((day, net) for day, net, _ in rows)
        if signature in seen:
            print(f"dedupe: {name} is the same series as {seen[signature]}; one trial, not two")
            continue
        seen[signature] = name
        kept[name] = rows
    data = kept
    count = min(len(rows) for rows in data.values())
    effective = effective_trials(data)
    trials = args.explicit_trials or args.trials or max(1, int(round(effective)))
    print(f"trials: {len(data)} distinct series, effective N={effective:.1f}, trials={trials}, shortest T={count}")

    described = [describe(name, rows, args.alpha, expected_max_sharpe(trials, len(rows)))
                 for name, rows in data.items()]
    # The hurdle is a property of a series' own sample: `SR0` carries `1/sqrt(T-1)`, so a seven-day row is held to a
    # higher Sharpe than a twenty-eight-day one, which is the honest reading and not a scale to normalise away.

    base_name = args.baseline or next(iter(data), None)
    base_rows = {day: net for day, net, _ in data.get(base_name, [])}
    base_ratio = next((stats["ratio"] for stats in described if stats["name"] == base_name), None)
    for stats in described:
        extra = ""
        if base_ratio is not None and stats["name"] != base_name:
            pairs = [(net, base_rows[day]) for day, net, _ in data[stats["name"]] if day in base_rows]
            if len(pairs) >= 3:
                rho = correlation([a for a, _ in pairs], [b for _, b in pairs])
                need = max(0.0, rho * base_ratio)
                extra = f" rho={rho:>6.2f} needs>{need:>7.3f} {'PASS' if stats['ratio'] > need else 'fail'}"
        print(line(stats, extra))
        for day, net, skew_without in left_tail(data[stats["name"]], args.tails):
            same_day = f" | baseline {base_rows[day]:+.4f}" if day in base_rows and stats["name"] != base_name else ""
            print(f"    tail {day} net={net:+.4f} skew_without={skew_without:+.2f}{same_day}")
    passed = sum(1 for stats in described if stats["verdict"] == "PASS")
    base_threshold = next((stats["threshold"] for stats in described if stats["name"] == base_name), 0.0)
    print(f"significance: {passed} of {len(described)} pass at alpha={args.alpha}, trials={trials}, "
          f"baseline={base_name} (SR0 {base_threshold:.3f})")
    return 0


if __name__ == "__main__":
    sys.exit(main())
