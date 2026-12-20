#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

/*
-------------------------------------------
 Iteration policy (Phase 0: I1 / I2 / I3, default off)
-------------------------------------------

The pure arithmetic of the owner-pinned OKX iteration plan (`private/docs/research/okx-iteration-plan-2026-12-19.md`,
2026-12-19): the dimensionless quote distance and size (I1), the L5 per-fill EV and auto-silent line (I2), and the
vol-scaled inventory budget (I3).  It is deliberately a header of free functions: a strategy, a unit test and a replay
can all call the same formula, and nothing here touches the order book, the account or the clock.

Every formula is the pinned draft's (`okx-dimensionless-config-draft-2026-12-19.md`) and matches
`research/okx_feature/draft_inputs.py`, so the Phase-0 invariant table can compare the engine's `[I1]/[I2]/[I3]` lines
against the profile's expected numbers:

  * tick_bps = tick_size / P * 1e4, P = the reference mid at the decision.
  * E[AS]    = max(AS5_floor, AS5(q), 2.4 * tick_bps) with AS5(q) = 17.583 - 7.746*exp(-q/13.06) bps.  The 5 s AS floor
              17.583 bps is the AS5 asymptote and a floor: AS5(q) can only lower the fitted value, so E[AS] is the
              draft's max(17.583, 2.4 * tick_bps).  q (the tracked/displayed external queue at the quote, contracts) is
              carried for the shadow columns and the log, not for a q-dependent floor.
  * delta0   = fee_maker (2) + E[AS] + c*sigma_short*sqrt(0.498), c = 1, sigma_short in bps/sqrt(s); the same risk
              term as c*sigma_15min*sqrt(0.498/60) because sigma_15min = sigma_short*sqrt(60) (bps/sqrt(min)).
              delta0_ticks = max(1, floor(delta0/tick_bps + 0.5)): nearest tick, ties up, at least one tick.
  * EV_L5    = capture_ticks*tick_bps - fee_maker (2) - E[AS], capture_ticks = 3.0 by default.  silent = EV_L5 <= margin
              (margin 0 by default): for margin 0 that is EV <= 0 with the restore at EV > 0; a positive margin is the
              same threshold (silent while EV <= margin), so the state cannot sit in a contradictory band.
  * I3 sigma object = rv15: sqrt(mean of squared 1-s mid log returns over the trailing 900 s) * 1e4 * sqrt(60) in
              bps/sqrt(min), warm-up 15 min.  This RMS-1s estimator is NOT the profile's cut-grid estimator (its 31d
              clock p50 is ~27.5 and its live order-time p50 ~40.3, against the profile's 25.94 / 34.95); the
              estimator and sigma_ref are the Phase-1 lock (lead 15:26Z: keep RMS, sigma_ref 25.94, report both curves).
              I1's risk term keeps the 30 s EWMA sigma_short (bps/sqrt(s)) with sqrt(0.498).
              s = clip(sigma_ref / rv15, lo, hi); L_eff = min(L0, max(1, round(L0*s))) with L0 = inventory_limit
              (cap); C_eff = min(C0, max(1, round(C0*s))) with C0 = the seat's dyn-off skew comfort: skew_limit when
              it names one, else inventory_limit (UP 50, NES 50, DNA 147; the 15:50Z "C0=50 for all" is superseded).
              Rounded in CONTRACTS (round half away from zero) then converted to engine units.  Only tightens:
              L_eff <= L0, C_eff <= C0 (at s >= 1 both are unchanged); the clip/order size is not scaled by I3; the
              hard layer is untouched.
  * TargetNotional: contracts = round(TargetNotional / (P*ct_val)), clipped to [lot, min] (min_order_quantity) and to
              the lot grid; no upper clip unless the instrument names one.
*/
namespace iteration
{
inline constexpr double kFeeMakerBps = 2.0;
// AS5(q) = 17.583 - 7.746*exp(-q/13.06) bps (33,141 fills); the 5 s AS floor is the asymptote 17.583 bps.
inline constexpr double kAs5FloorBps = 17.583;
inline constexpr double kAs5B = 7.745;
inline constexpr double kAs5Tau = 13.107;
inline constexpr double kAsAllInTicks = 2.4;  // 31-day all-in AS; 2.62 on 12-18
inline constexpr double kRiskC = 1.0;         // c at p90 498 ms
inline constexpr double kLatencyRiskS = 0.498;
inline constexpr double kSecondsPerMinute = 60.0;
inline constexpr double kDynBudgetVolRefBps = 25.94;  // sigma_ref, bps/sqrt(min), 31d cut-grid rv15 p50
inline constexpr double kDynBudgetLo = 0.25;
inline constexpr double kDynBudgetHi = 2.0;
inline constexpr double kDefaultCaptureTicks = 3.0;  // draft anchor; measured 2.962 on 12-19

struct PolicyConfig
{
    bool delta0_spread{false};
    double target_notional_usd{0.0};
    // Owner P0 (2026-12-20): `--target-own-share=S` sizes each side at the target own share of the level,
    // clip = S/(1-S) * queue_ahead, per side, clamped by the global `--max-order-notional-usd` ceiling; 0 = off
    // (the target-notional / fixed-clip path).  Both inert unless set; a normal replay or live session evaluates
    // them, a recorded-leg --replay-orders run refuses them like the other I1/I2/I3 flags.
    double target_own_share{0.0};
    double max_order_notional_usd{0.0};
    bool l5_guard{false};
    double l5_margin_bps{0.0};
    double l5_capture_ticks{kDefaultCaptureTicks};
    bool dyn_budget{false};
    double dyn_budget_vol_ref_bps{kDynBudgetVolRefBps};
    double dyn_budget_lo{kDynBudgetLo};
    double dyn_budget_hi{kDynBudgetHi};
    // Line-C condition-change arms (owner round 10; replay-only; default = the always-on behaviour above):
    // `--dyn-budget-activate=inventory` gates the tightening on rv15 > sigma_ref AND |position|/L0 >= inv_frac;
    // `--dyn-budget-keep-skew-at-L0` keeps the skew denominator at the configured comfort (C_eff = C0) while only
    // L_eff scales.  Both are inert unless --dyn-budget is on.
    bool dyn_budget_activate_inventory{false};
    double dyn_budget_activate_inv_frac{0.5};
    bool dyn_budget_keep_skew_at_l0{false};

    [[nodiscard]] bool any() const
    {
        return delta0_spread || target_notional_usd > 0.0 || target_own_share > 0.0 || l5_guard || dyn_budget;
    }
};

inline double tick_bps_at(double tick_size, double price)
{
    return price > 0.0 ? tick_size / price * 1e4 : 0.0;
}

inline double as5_q_bps(double q_contracts)
{
    return kAs5FloorBps - kAs5B * std::exp(-std::max(0.0, q_contracts) / kAs5Tau);
}

// The 5 s floor (17.583 bps) is a floor over the fitted AS5(q), so this equals max(17.583, 2.4*tick_bps).
inline double e_as_bps(double tick_bps, double q_contracts = 0.0)
{
    return std::max({kAs5FloorBps, as5_q_bps(q_contracts), kAsAllInTicks * tick_bps});
}

// I1: the continuous half-spread in bps: fee + E[AS] + c*sigma_short*sqrt(0.498).
inline double delta0_bps(double tick_bps, double sigma_short_bps_s, double q_contracts = 0.0)
{
    return kFeeMakerBps + e_as_bps(tick_bps, q_contracts) +
           kRiskC * std::max(0.0, sigma_short_bps_s) * std::sqrt(kLatencyRiskS);
}

// I1: the half-spread in ticks: nearest tick, ties up, at least one tick.
inline int delta0_ticks(double tick_bps, double sigma_short_bps_s, double q_contracts = 0.0)
{
    if (!(tick_bps > 0.0)) return 1;
    return std::max(1, static_cast<int>(std::floor(delta0_bps(tick_bps, sigma_short_bps_s, q_contracts) / tick_bps + 0.5)));
}

// I2: the L5 per-fill EV in bps.
inline double l5_ev_bps(double tick_bps, double capture_ticks, double q_contracts = 0.0)
{
    return capture_ticks * tick_bps - kFeeMakerBps - e_as_bps(tick_bps, q_contracts);
}

// I2: silent while EV <= margin.  With the default margin 0 this is EV <= 0, restored at EV > 0.
inline bool l5_silent(double ev_bps, double margin_bps)
{
    return ev_bps <= margin_bps;
}

// I3: s = clip(sigma_ref / rv15, lo, hi), both in bps/sqrt(min); 1.0 when rv15 is not warm yet (no change).
inline double dyn_scale_from_rv15(double rv15_bps_min, double ref_bps_min, double lo, double hi)
{
    if (!(rv15_bps_min > 0.0) || !(ref_bps_min > 0.0)) return 1.0;
    return std::min(std::max(ref_bps_min / rv15_bps_min, lo), hi);
}

// I3: round a contract count (half away from zero), clamp to [1, l0]; never above l0.
inline int64_t dyn_contracts(int64_t base_contracts, double s)
{
    if (base_contracts <= 0) return base_contracts;
    const int64_t rounded = static_cast<int64_t>(std::llround(static_cast<double>(base_contracts) * s));
    return std::min(base_contracts, std::max<int64_t>(1, rounded));
}

// I1 (owner P0, 2026-12-20): target own share of the price level at one side.
//   own_share = clip / (queue_ahead + clip)  =>  clip = S/(1-S) * queue_ahead.
// `queue_ahead_contracts` is the displayed external queue at the side's quote price (contracts).  The raw clip is
// rounded to the nearest lot, clamped to [min_contracts, ceiling_contracts] where
//   ceiling_contracts = floor(max_notional_usd / (price * ct_val));
// `ceiling_bound` is set when the ceiling clipped the clip.  When qa <= 0 (an empty level: own share is 1 for any
// clip, so the target is not defined) the configured clip `fallback_contracts` is used, clamped by the ceiling,
// and `fallback` is set.  If the ceiling is below the venue minimum (or the lot-floored ceiling is), the side is not
// quoted (0) rather than breaching the ceiling.  The function does not read the position or the cap: the caller's
// hard-cap gate and any I3 cap apply afterwards, exactly as for the fixed clip.
inline int64_t own_share_contracts(double target_share, double queue_ahead_contracts, int64_t fallback_contracts,
                                   int64_t lot_contracts, int64_t min_contracts, double max_notional_usd,
                                   double price, double ct_val, bool* ceiling_bound = nullptr,
                                   bool* fallback = nullptr)
{
    if (ceiling_bound) *ceiling_bound = false;
    if (fallback) *fallback = false;
    const int64_t lot = std::max<int64_t>(1, lot_contracts);
    const int64_t min_ct = std::max<int64_t>(1, min_contracts);
    const double cap_usd = std::max(0.0, max_notional_usd);
    if (cap_usd > 0.0 && !(price > 0.0) && !(ct_val > 0.0)) return 0;
    const int64_t ceiling_ct = (cap_usd > 0.0 && price > 0.0 && ct_val > 0.0)
                                   ? static_cast<int64_t>(std::floor(cap_usd / (price * ct_val) + 1e-9))
                                   : 0;
    if (cap_usd > 0.0 && ceiling_ct < min_ct) return 0;  // the ceiling cannot fund even the venue minimum
    int64_t ct = 0;
    if (!(target_share > 0.0) || !(queue_ahead_contracts > 0.0) || target_share >= 1.0)
    {
        ct = fallback_contracts > 0 ? fallback_contracts : min_ct;
        if (fallback) *fallback = true;
    }
    else
    {
        const double raw = target_share / (1.0 - target_share) * queue_ahead_contracts;
        ct = static_cast<int64_t>(std::llround(raw / static_cast<double>(lot))) * lot;
    }
    ct = std::max(ct, min_ct);
    if (cap_usd > 0.0 && ct > ceiling_ct)
    {
        ct = (ceiling_ct / lot) * lot;
        if (ceiling_bound) *ceiling_bound = true;
        if (ct < min_ct) return 0;
    }
    return std::max<int64_t>(0, ct);
}

// I1: TargetNotional / P / ct_val in contracts, rounded to the lot grid and clipped to [min, max] (0 = no upper clip).
inline int64_t target_notional_contracts(double target_usd, double price, double ct_val, int64_t min_contracts,
                                         int64_t max_contracts, int64_t lot_contracts)
{
    if (!(target_usd > 0.0) || !(price > 0.0) || !(ct_val > 0.0)) return 0;
    const int64_t lot = std::max<int64_t>(1, lot_contracts);
    int64_t contracts = static_cast<int64_t>(std::llround(target_usd / (price * ct_val)));
    if (lot > 1) contracts = (contracts / lot) * lot;
    contracts = std::max(contracts, std::max<int64_t>(1, min_contracts));
    if (max_contracts > 0) contracts = std::min(contracts, max_contracts);
    return contracts;
}
}  // namespace iteration
