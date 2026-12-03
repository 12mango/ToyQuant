#!/usr/bin/env python3
"""Derive a seat's strategy parameters from its measured physical quantities -- the white-box step.

The symmetric passive market maker's optimal half-spread is the Avellaneda-Stoikov reserve-price solution
(Gueant, Lehalle and Fernandez-Tapia, "Dealing with the inventory risk", 2012, eq. for the static spread):

    delta* = (1/gamma) * ln(1 + gamma/kappa) + (gamma/2) * sigma^2 * tau_hold

where `kappa` is the fill-probability decay per unit of *price* distance (the `A` of the queue model), `sigma` the
mid volatility per sqrt(time), `tau_hold` the mean time to unwind inventory, and `gamma` the owner's risk-aversion
coefficient. The quote is the wider of `delta*` and the maker-fee floor (a quote narrower than the fee cannot pay
its own fee), rounded up to the contract's tick.

The inventory skew follows the same reserve price: a position `q` tilts the quote by `-q * gamma * sigma^2 * tau_hold`,
so the closing side is pushed closer to the touch the longer the position is expected to sit.

Every parameter in is measured by `market_profile.py` (`sigma`, `kappa`, `tau_hold`); `gamma` and the fee are the
owner's. The derivation is a hypothesis generator, not a verdict: the replay + the admission rule are the judge.
"""
import argparse
import math
import sys


def kappa_from_fill_rates(rates):
    """Fit the fill-probability decay rate per tick from `[(distance_ticks, fill_rate), ...]` (least squares on
    log fill-rate against distance). Returns the slope `kappa` per tick, or None under two points."""
    import statistics
    xs, ys = [], []
    for dist, rate in rates:
        if rate > 0.0:
            xs.append(float(dist))
            ys.append(math.log(rate))
    if len(xs) < 2:
        return None
    mx, my = sum(xs) / len(xs), sum(ys) / len(ys)
    num = sum((x - mx) * (y - my) for x, y in zip(xs, ys))
    den = sum((x - mx) ** 2 for x in xs)
    return -num / den if den else None


def as_half_spread_ticks(kappa_per_tick, sigma_per_sec, tau_hold_s, gamma, tick, fee_bps, price):
    """The A-S optimal half-spread in ticks, floored at the maker fee, ready to ceil to an integer tick."""
    kappa_price = kappa_per_tick / tick
    delta = (1.0 / gamma) * math.log(1.0 + gamma / kappa_price) + (gamma / 2.0) * (sigma_per_sec ** 2) * tau_hold_s
    fee_ticks = (fee_bps / 1e4) * price / tick
    return max(delta / tick, fee_ticks)


def inventory_skew_slope(gamma, sigma_per_sec, tau_hold_s):
    """The per-unit-position tilt of the reserve price: `-q * slope` shifts both quotes against the position."""
    return gamma * (sigma_per_sec ** 2) * tau_hold_s


def self_test():
    # The adverse-selection term alone (no inventory risk, no fee): (1/gamma) ln(1 + gamma/kappa_price), in ticks.
    kappa_price = 1.0 / 0.0001
    adv_ticks = (1.0 / 1.0) * math.log(1.0 + 1.0 / kappa_price) / 0.0001
    assert abs(as_half_spread_ticks(1.0, 0.0, 0.0, 1.0, 0.0001, 0.0, 100.0) - adv_ticks) < 1e-12
    # A maker fee floors the spread at the fee (2 bps of 100 = 0.02 -> 200 ticks at 0.0001).
    assert abs(as_half_spread_ticks(1.0, 0.0, 0.0, 1.0, 0.0001, 2.0, 100.0) - 200.0) < 1e-9
    # The inventory term grows with gamma and sigma and tau_hold: doubling sigma quadruples the term.
    s1 = as_half_spread_ticks(1.0, 0.001, 1.0, 0.02, 0.0001, 0.0, 100.0)
    s2 = as_half_spread_ticks(1.0, 0.002, 1.0, 0.02, 0.0001, 0.0, 100.0)
    assert s2 > s1, (s1, s2)
    # The decay fit on a clean exponential: rate 1.0, 0.5, 0.25 at 0, 1, 2 ticks -> kappa = ln 2.
    k = kappa_from_fill_rates([(0, 1.0), (1, 0.5), (2, 0.25)])
    assert abs(k - math.log(2.0)) < 1e-9, k
    # The skew slope is linear in gamma: doubling gamma doubles the tilt.
    assert abs(inventory_skew_slope(0.04, 0.001, 1.0) - 2.0 * inventory_skew_slope(0.02, 0.001, 1.0)) < 1e-12
    print("self-test OK: the A-S half-spread (adverse-selection + inventory terms, fee floor), the decay fit, "
          "and the skew slope")
    return 0


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--self-test", action="store_true")
    ap.add_argument("--kappa-per-tick", type=float, default=0.6008, help="fill decay rate per tick (market_profile fit)")
    ap.add_argument("--sigma-per-sec", type=float, default=0.000681, help="mid 1s-return std (market_profile)")
    ap.add_argument("--tau-hold-s", type=float, default=2.4, help="mean time to unwind, seconds (market_profile)")
    ap.add_argument("--gamma", type=float, default=0.02, help="the owner's risk-aversion coefficient")
    ap.add_argument("--tick", type=float, default=0.0001)
    ap.add_argument("--fee-bps", type=float, default=2.0, help="the maker fee in basis points")
    ap.add_argument("--price", type=float, default=0.32, help="the reference price for the fee-to-tick floor")
    args = ap.parse_args()
    if args.self_test:
        return self_test()

    half = as_half_spread_ticks(args.kappa_per_tick, args.sigma_per_sec, args.tau_hold_s, args.gamma,
                                args.tick, args.fee_bps, args.price)
    skew = inventory_skew_slope(args.gamma, args.sigma_per_sec, args.tau_hold_s)
    print(f"A-S half-spread: {half:.3f} ticks -> ceil {math.ceil(half)} tick(s) "
          f"(adverse-selection + inventory terms, floored at the {args.fee_bps:g} bps maker fee)")
    print(f"inventory skew slope: {skew:.3e} price per unit position (quote tilts -q * slope)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
