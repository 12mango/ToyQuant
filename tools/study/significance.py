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
* It does not estimate the null variance of the trials. `SR0` uses the cross-sectional variance of the Sharpes it is
  given, which mixes true differences into the null and raises the hurdle; `--trials` and the set of series are the
  caller's statement, not a property of the data.
* It does not decide a seat on a marginal test alone. The derivative is taken at weight zero, where a candidate with a
  negative Sharpe passes whenever its correlation is negative; the verdict needs `SR > max(0, rho * SR_P)` as well, and
  the venue's minimum size is what makes the position finite.

The return is `net_usd` a day, from the sweep CSVs. A row whose `net_usd` cannot be read is an error naming the file,
never a zero (docs/TOOLS.md, convention 3).
"""
import argparse
import csv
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


def expected_max_sharpe(sharpes, trials):
    """The Sharpe the best of `trials` zero-skill candidates would show: the expected maximum under the null."""
    if trials < 2:
        return 0.0
    if len(sharpes) < 2:
        raise SystemExit("significance: the expected maximum needs the cross-section of trial Sharpes")
    mean = sum(sharpes) / len(sharpes)
    variance = sum((value - mean) ** 2 for value in sharpes) / (len(sharpes) - 1)
    if variance <= 0.0:
        return 0.0
    return math.sqrt(variance) * ((1.0 - EULER) * phi_inverse(1.0 - 1.0 / trials) +
                                  EULER * phi_inverse(1.0 - 1.0 / (trials * math.e)))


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


def describe(name, rows, alpha, threshold):
    count, mean, deviation, skew, kurtosis, ratio = moments([net for _, net, _ in rows])
    error = sharpe_se(ratio, skew, kurtosis, count)
    deflated = phi((ratio - threshold) / error) if error > 0.0 else 0.0
    zero_days = sum(1 for _, _, fills in rows if fills == 0)
    verdict = "PASS" if ratio > 0.0 and deflated >= 1.0 - alpha else "fail"
    return {"name": name, "count": count, "mean": mean, "deviation": deviation, "skew": skew,
            "kurtosis": kurtosis, "ratio": ratio, "error": error, "deflated": deflated,
            "zero_days": zero_days, "verdict": verdict}


def line(stats, threshold, extra=""):
    return (f"{stats['name']:<28} T={stats['count']:>3} SR={stats['ratio']:>7.3f} "
            f"skew={stats['skew']:>6.2f} kurt={stats['kurtosis']:>6.2f} SE={stats['error']:>6.3f} "
            f"SR0={threshold:>6.3f} DSR={stats['deflated']:>6.3f} zero_days={stats['zero_days']:>3} "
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
    # The null's expected maximum rises with the number of trials and is zero for one.
    cross = [0.1, -0.2, 0.3, 0.05]
    assert expected_max_sharpe(cross, 1) == 0.0
    assert expected_max_sharpe(cross, 50) > expected_max_sharpe(cross, 5) > 0.0
    for probability in (0.05, 0.5, 0.9, 0.99):
        assert abs(phi(phi_inverse(probability)) - probability) < 1e-9, probability
    assert abs(correlation([1.0, 2.0, 3.0], [1.0, 2.0, 3.0]) - 1.0) < 1e-12
    assert correlation([1.0, 2.0, 3.0], [2.0, 2.0, 2.0]) == 0.0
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
    print("self-test OK")
    return 0


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--series", action="append", default=[], metavar="CSV", help="a sweep CSV; repeat for a set")
    parser.add_argument("--folder", metavar="DIR", help="every */f1_control.csv under DIR")
    parser.add_argument("--baseline", metavar="NAME", help="the portfolio series the marginal test is taken against")
    parser.add_argument("--alpha", type=float, default=0.10, help="the owner's significance level (default 0.10)")
    parser.add_argument("--trials", type=int, default=1,
                        help="independent candidates tested, for the multiple-testing hurdle (default 1)")
    parser.add_argument("--self-test", action="store_true")
    args = parser.parse_args()
    if args.self_test:
        return self_test()
    paths = list(args.series)
    if args.folder:
        paths += sorted(glob.glob(str(Path(args.folder) / "*" / "f1_control.csv")))
    if not paths:
        parser.error("--series or --folder is needed (or --self-test)")
    if args.trials < 1:
        parser.error("--trials is a count of independent candidates and cannot be below one")

    data = {Path(path).parent.name: load(path) for path in paths}
    described = [describe(name, rows, args.alpha, 0.0) for name, rows in data.items()]
    threshold = expected_max_sharpe([stats["ratio"] for stats in described], args.trials)
    described = [describe(name, rows, args.alpha, threshold) for name, rows in data.items()]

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
        print(line(stats, threshold, extra))
    passed = sum(1 for stats in described if stats["verdict"] == "PASS")
    print(f"significance: {passed} of {len(described)} pass at alpha={args.alpha}, trials={args.trials}, "
          f"baseline={base_name}, hurdle SR0={threshold:.3f}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
