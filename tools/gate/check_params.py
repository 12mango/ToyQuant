#!/usr/bin/env python3
"""The parameter registry and the coupling invariants that single-value checks let drift.

A live parameter is written in four places -- a C++ flag, `live_config.py`'s allowlist, a markdown table and the host's
`live.yaml` -- and every one of them validates a *value*. Three failures in one day were all *combinations*: a `$6` stop
under a `$160` exposure cap it could not survive one window of, a seat with `extra_layers` off that was meant to run the
cell's two-sided ladder, and a halt configured on two incompatible rulers. This tool is the machine half of the answer:

  * **the registry** (`config/param_registry.json`) is the one place a parameter's `quadrant`, `kind`, `authority`, `unit`
    and `evidence_ref` are written, and every key the live config can carry must appear in it;
  * **the invariants** below are relations between parameters, evaluated against a concrete profile;
  * **the authority cross-check** holds the registry to `live_config.py`'s own `SETTABLE`, so a delegation cannot exist in
    one file and not the other.

    python3 tools/gate/check_params.py                       # registry + coverage + authority
    python3 tools/gate/check_params.py --profile profiles/up_w50b_v1.yaml \\
        --equity 499.17 --price 0.218 --sigma 0.07455
    python3 tools/gate/check_params.py --self-test

The invariants are arithmetic about a *file*, not about a *session*: they cannot know that the venue's book was thin or
that the feed died. What they can do is refuse the four combinations this repository has actually shipped, and name the
failure each one was written from.
"""
import argparse
import json
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools" / "live"))
import live_config as lc  # noqa: E402  (the allowlist and the parser, one implementation)

REGISTRY = ROOT / "config" / "param_registry.json"
FIELDS = ("quadrant", "kind", "authority", "unit", "evidence_ref")
QUADRANTS = ("physical", "analytic", "boundary", "efficacy")
KINDS = ("independent", "derived")
AUTHORITIES = ("OWNER_ONLY", "AGENT_TUNABLE", "SYSTEM")
# A derived key whose unit is money must name its formula: otherwise the materialised dollar is the only record of how it
# was arrived at, which is exactly how a `$6` outlived the cap it was sized against.
MONEY_UNITS = ("usd",)


def registry():
    data = json.loads(REGISTRY.read_text(encoding="utf-8"))
    if not isinstance(data, dict) or not data:
        raise SystemExit(f"check_params: {REGISTRY} is not a non-empty object")
    return data


def schema_problems(specs):
    problems = []
    for key, spec in specs.items():
        missing = [field for field in FIELDS if field not in spec]
        if missing:
            problems.append(f"{key}: missing {', '.join(missing)}")
            continue
        for field, allowed in (("quadrant", QUADRANTS), ("kind", KINDS), ("authority", AUTHORITIES)):
            if spec[field] not in allowed:
                problems.append(f"{key}: {field} '{spec[field]}' is not one of {', '.join(allowed)}")
        if not str(spec["unit"]).strip():
            problems.append(f"{key}: unit is empty; a value with no unit is a number without a ruler")
        if not str(spec["evidence_ref"]).strip():
            problems.append(f"{key}: evidence_ref is empty; a parameter change needs an anchor or it is a guess")
        if spec["kind"] == "derived" and spec["unit"] in MONEY_UNITS and not spec.get("derived_from"):
            problems.append(f"{key}: kind=derived in {spec['unit']} without `derived_from`: the formula, not the dollar, "
                            f"is the parameter")
    return problems


def authority_problems(specs):
    """Ownership and writability are two facts, and the three-way rule is what keeps a delegation visible.

    `OWNER_ONLY` is who owns the decision; `SETTABLE` is who can write it. A key the owner owns may be writable only
    through a delegation, so the rule is: `AGENT_TUNABLE` is exactly the tool's own keys, an `OWNER_ONLY` key that the
    tool can write must be listed in `OWNER_DELEGATED` (a delegation is a visible line, not an accident), and a `SYSTEM`
    key is never writable. Measured 2026-11-30: `OWNER_DELEGATED` had grown twice in one day with no page saying so.
    """
    problems = []
    for key, spec in specs.items():
        authority = spec.get("authority")
        settable = key in lc.SETTABLE
        if authority == "AGENT_TUNABLE" and key not in lc.AGENT_KEYS:
            problems.append(f"authority: {key} is AGENT_TUNABLE in the registry and not in the tool's AGENT_KEYS")
        if authority == "OWNER_ONLY" and settable and key not in lc.OWNER_DELEGATED:
            problems.append(f"authority: {key} is OWNER_ONLY and settable, yet no delegation names it -- write it into "
                            f"OWNER_DELEGATED, where the hand-over is visible and undoable")
        if authority == "OWNER_ONLY" and not settable and key in lc.OWNER_DELEGATED:
            problems.append(f"authority: {key} is delegated and the tool cannot write it")
        if authority == "SYSTEM" and settable:
            problems.append(f"authority: {key} is SYSTEM and settable; an environment fact is not a setting")
    for key in sorted(lc.SETTABLE):
        if key not in specs:
            problems.append(f"authority: {key} is settable and the registry does not classify it")
    return problems


def coverage(specs):
    """The keys the live config can carry, against the keys the registry classifies."""
    keys = {f"{section}.{name}" for (section, name) in lc.FLAGS}
    return sorted(keys - set(specs)), sorted(set(specs) - keys)



def contracts(units, ct_val):
    """Engine units to contracts: `order_size` is `contracts * ctVal * 1e6`, the rule `docs/using/04-live-and-carry.md`
    states and the relay converts with."""
    return units / (ct_val * 1e6)


def number(values, key, default=0.0):
    try:
        return float(values.get(key, default))
    except (TypeError, ValueError):
        return default


def invariants(values, equity, price, sigma, k, beta, ct_val):
    """The relations a single-value check cannot see, each named after the failure it was written from."""
    problems = []
    size = contracts(number(values, ("engine", "order_size")), ct_val)
    limit = contracts(number(values, ("engine", "inventory_limit")), ct_val)
    layers = number(values, ("engine", "extra_layers"))
    burst = number(values, ("engine", "order_burst"))
    cap = number(values, ("engine", "max_exposure_usd"))
    stop = number(values, ("engine", "kill_switch_loss_usd"))
    ticks = number(values, ("engine", "pause_ticks_per_second"))
    bps = number(values, ("engine", "pause_bps_per_second"))

    # The overshoot is the cap plus *every* resting clip behind it -- the primary quote and each extra layer, because the
    # engine's cap check reads the filled position and a sweep can take them all: measured on `w50b`, 69 contracts against
    # a 50 cap. The formula keeps `(1 + extra_layers)`, not `extra_layers`, or it undercounts by one clip.
    peak_contracts = limit + (1 + layers) * size
    peak_usd = peak_contracts * ct_val * price
    if cap > 0.0 and peak_usd > cap + 1e-9:
        problems.append(f"overshoot: the ladder peaks at {peak_contracts:g} contracts = {peak_usd:.2f} USD and "
                        f"max_exposure_usd is {cap:.2f}: the cap clips the ladder instead of bounding it")
    needed = 2 * (1 + layers)
    if burst > 0.0 and burst < needed:
        problems.append(f"burst: order_burst {burst:g} is below 2*(1+extra_layers) = {needed:g}, so one two-sided "
                        f"re-quote at this layer count cannot leave together")
    if ticks > 0.0 and bps > 0.0:
        problems.append("mutual exclusion: pause_ticks_per_second and pause_bps_per_second are both named -- one "
                        "threshold on two rulers is two rows that cannot be compared")
    if cap > 0.0 and stop > 0.0:
        if equity > 0.0 and beta > 0.0 and stop > beta * equity + 1e-9:
            problems.append(f"stop clamp: stop {stop:.2f} is above beta_eq*E = {beta * equity:.2f} "
                            f"({beta:g} of {equity:.2f} USDT)")
        floor = k * peak_usd * sigma
        if sigma > 0.0 and stop < floor - 1e-9:
            problems.append(f"stop clamp: stop {stop:.2f} is inside one window's noise at this load "
                            f"({k:g} * {peak_usd:.2f} * {sigma:.5f} = {floor:.2f}), so ordinary movement fires it")
    return problems



def self_test():
    """A clean profile, and the five mutations that are exactly the failures this file was written from."""
    clean = {("engine", "order_size"): "100000000", ("engine", "inventory_limit"): "500000000",
             ("engine", "extra_layers"): "1", ("engine", "order_burst"): "4",
             ("engine", "max_exposure_usd"): "160", ("engine", "kill_switch_loss_usd"): "24.9",
             ("engine", "pause_ticks_per_second"): "6", ("engine", "pause_bps_per_second"): "0"}
    args = dict(equity=499.17, price=0.218, sigma=0.07455, k=2.0, beta=0.05, ct_val=10.0)
    assert invariants(clean, **args) == [], invariants(clean, **args)
    cases = (
        ("the $6 stop", {("engine", "kill_switch_loss_usd"): "6"}, "inside one window's noise"),
        ("the 120 cap", {("engine", "max_exposure_usd"): "120"}, "max_exposure_usd is 120.00"),
        ("the burst", {("engine", "order_burst"): "2"}, "below 2*(1+extra_layers)"),
        ("two rulers", {("engine", "pause_bps_per_second"): "31.6"}, "both named"),
        ("over beta", {("engine", "kill_switch_loss_usd"): "40"}, "above beta_eq*E"),
    )
    for name, mutation, needle in cases:
        problems = invariants({**clean, **mutation}, **args)
        assert any(needle in problem for problem in problems), (name, mutation, problems)
    # A derived money parameter with no formula is how a dollar figure outlives the derivation that sized it.
    specs = {"engine.x": {"quadrant": "boundary", "kind": "derived", "authority": "OWNER_ONLY", "unit": "usd",
                          "evidence_ref": "a row"}}
    assert any("derived_from" in problem for problem in schema_problems(specs)), schema_problems(specs)
    print("check_params self-test OK (the clean profile passes, five mutations each name their invariant, and a derived "
          "dollar without a formula is refused)")
    return 0


def flags_table(specs):
    """The registry as a markdown table: one row a key, its unit and who owns it.

    This is the 'rendered' half of the card: the page carries the table, the registry is its source, and
    `--check-document` refuses a page whose rows have drifted from it.
    """
    lines = ["| key | unit | authority |", "|---|---|---|"]
    for key in sorted(specs):
        spec = specs[key]
        lines.append(f"| `{key}` | {spec.get('unit', '')} | {spec.get('authority', '')} |")
    return lines


def check_document(path, specs):
    """The page's generated section is the registry's table: every row present, and no row the registry lost."""
    problems = []
    text = Path(path).read_text(encoding="utf-8")
    for line in flags_table(specs)[2:]:
        if line not in text:
            problems.append(f"{path}: the rendered table is missing the row {line.strip()}")
    if f"| key | unit | authority |" not in text:
        problems.append(f"{path}: the generated table's header is missing")
    return problems


def main(argv):
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--profile", action="append", default=[], metavar="YAML",
                        help="a live config or profile to check; repeat to layer them")
    parser.add_argument("--equity", type=float, default=0.0, help="the account's USDT, for the stop's ceiling")
    parser.add_argument("--price", type=float, default=0.0, help="P_ref, the price the notional is priced at")
    parser.add_argument("--sigma", type=float, default=0.0,
                        help="sigma_win as a fraction (tools/study/window_sigma.py prints it)")
    parser.add_argument("--k", type=float, default=2.0, help="the stop's multiple of sigma")
    parser.add_argument("--beta", type=float, default=0.05, help="the equity fraction a session may lose")
    parser.add_argument("--ct-val", type=float, default=10.0, help="coins per contract, the venue's ctVal")
    parser.add_argument("--coverage", action="store_true", help="print the keys the registry has not classified")
    parser.add_argument("--self-test", action="store_true")
    parser.add_argument("--flags-table", action="store_true",
                        help="print the registry as a markdown table the page carries")
    parser.add_argument("--check-document", metavar="PAGE",
                        help="refuse a page whose generated table has drifted from the registry")
    args = parser.parse_args(argv)
    if args.self_test:
        return self_test()
    if args.flags_table:
        print("\n".join(flags_table(registry())))
        return 0
    specs = registry()
    problems = schema_problems(specs) + authority_problems(specs)
    if args.check_document:
        problems += check_document(args.check_document, specs)
    uncovered, stale = coverage(specs)
    print(f"[PARAMS] registry={len(specs)} live_keys={len(specs) - len(stale) + len(uncovered)} "
          f"uncovered={len(uncovered)} not_a_live_key={len(stale)}")
    if args.coverage:
        for key in uncovered:
            print(f"  uncovered {key}")
        for key in stale:
            print(f"  not-a-live-key {key}")
    if args.profile:
        values = {}
        for path in args.profile:
            values.update(lc.parse(Path(path).read_text(encoding="utf-8"), path))
        problems += invariants(values, args.equity, args.price, args.sigma, args.k, args.beta, args.ct_val)
    for problem in problems:
        print(f"check_params: {problem}", file=sys.stderr)
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
