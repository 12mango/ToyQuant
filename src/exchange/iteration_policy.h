#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <utility>
#include <vector>

#include "strategy/decouple/seat_envelope.h"
#include "strategy/decouple/market_state.h"
#include "strategy/decouple/quoting_core.h"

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
  * Chain 1 USD cap (replay-only, default off): --usd-cap-k=K sets L_max,USD = K*TargetNotional and the contract cap
              L0_ct(P) = max(1, floor(K*TargetNotional/(P*ct_val))) at the view's reference mid P; the linked session
              stop/exposure are s*L_max,USD and e*L_max,USD with s=32/17.20, e=132.8/17.20 (the 1x K=4 anchor).
*/
namespace iteration
{
// Engine-decouple layer 2 (QuotingCore) owns the quoting arithmetic and the skew curve; layer 1 owns sample_median;
// re-exported here so the strategy, the config and the unit tests keep one spelling (moved verbatim, bit-exact).
using decouple::quoting::SkewCurve;
using decouple::quoting::kFeeMakerBps;
using decouple::quoting::kAs5FloorBps;
using decouple::quoting::kAs5B;
using decouple::quoting::kAs5Tau;
using decouple::quoting::kAsAllInTicks;
using decouple::quoting::kRiskC;
using decouple::quoting::kLatencyRiskS;
using decouple::quoting::skew_curve_value;
using decouple::quoting::as5_q_bps;
using decouple::quoting::e_as_bps;
using decouple::quoting::delta0_bps;
using decouple::quoting::delta0_ticks;
using decouple::quoting::layer_split_contracts;
using decouple::quoting::clip_taper_factor;
using decouple::quoting::clip_taper_quantity;
using decouple::quoting::p1_clip_contracts;
using decouple::quoting::adding_room_contracts;
using decouple::quoting::target_notional_contracts;
using decouple::quoting::aging_budget_factor;
using decouple::quoting::aging_budget_quantity;
using decouple::market::sample_median;

inline constexpr double kSecondsPerMinute = 60.0;
inline constexpr double kDynBudgetVolRefBps = 25.94;  // sigma_ref, bps/sqrt(min), 31d cut-grid rv15 p50
inline constexpr double kDynBudgetLo = 0.25;
inline constexpr double kDynBudgetHi = 2.0;
inline constexpr double kDefaultCaptureTicks = 3.0;  // draft anchor; measured 2.962 on 12-19

struct PolicyConfig
{
    bool delta0_spread{false};
    double target_notional_usd{0.0};
    // Owner P1 (2026-12-20) merged rule: the two constraints on the I1 target-notional path, no second size mode.
    // `own_share_cap` = `--own-share-cap=S_MAX` (a fraction in (0, 1]; 0 = off): the thin-book cap
    // clip <= S_MAX * q_med (q_med = the per-side rolling median queue ahead over the trailing `q_med_window_sec`
    // seconds); `q_med_window_sec` = `--q-med-window-sec=W` (default 60).  The room lock (clip <= L0 - |position| on
    // the adding side) rides with the cap.  With --own-share-cap off this is inert and the target-notional path is
    // the old one; a normal replay or live session evaluates it, a recorded-leg --replay-orders run refuses it.
    double own_share_cap{0.0};
    double q_med_window_sec{60.0};
    // Chain 1 (replay-only, default off): `--usd-cap-k=K` (K > 0) makes the position cap USD-ized,
    // L_max,USD = K * target_notional_usd (N0), with the contract cap recomputed from the reference mid on every view
    // (usd_cap_contracts below). It overrides the contract-unit inventory cap and turns the I1 room lock on so
    // |position| + same-side working + new clip <= L0_ct(P). 0 = off: the configured contract cap and every
    // recorded run are unchanged.
    double usd_cap_k{0.0};
    // Owner P1 (2026-12-20) skew curve: replay-only, default linear (the recorded arithmetic); see SkewCurve above.
    SkewCurve skew_curve{SkewCurve::Linear};
    double skew_power{2.0};
    double skew_knee_frac{0.5};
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
        return delta0_spread || target_notional_usd > 0.0 || own_share_cap > 0.0 || skew_curve != SkewCurve::Linear ||
               l5_guard || dyn_budget || usd_cap_k > 0.0;
    }
};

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

// Engine-decouple layer 4 (SeatEnvelope) owns the USD envelope arithmetic; the names stay in `iteration` so the
// strategy, the app config and the unit tests keep one spelling (moved verbatim, bit-exact).
using decouple::seat::kAnchorLMaxUsd;
using decouple::seat::kStopMult;
using decouple::seat::kExposureMult;
inline constexpr double kUsdCapAnchorLMaxUsd = kAnchorLMaxUsd;
inline constexpr double kUsdCapStopMult = kStopMult;
inline constexpr double kUsdCapExposureMult = kExposureMult;

inline double usd_cap_l_max_usd(double k, double n0) { return decouple::seat::l_max_usd(k, n0); }
inline int64_t usd_cap_contracts(double k, double n0, double price, double ct_val)
{
    return decouple::seat::contracts(k, n0, price, ct_val);
}
inline double usd_cap_linked_loss_usd(double l_max_usd, double stop_mult)
{
    return decouple::seat::linked_loss_usd(l_max_usd, stop_mult);
}
inline double usd_cap_linked_exposure_usd(double l_max_usd, double exposure_mult)
{
    return decouple::seat::linked_exposure_usd(l_max_usd, exposure_mult);
}

// ---------------------------------------------------------------------------------------------------------
// NES native Phase 0: aging clocks and the position-time budget (replay-only, default off)
// ---------------------------------------------------------------------------------------------------------
// Port of the two 2026-12-21 aging-clock branches (out/agingdistwork 565308b, out/agingclockwork be32dd8) and the
// new integral u dt budget.  Pure arithmetic so the strategy, the unit tests and the design note read one formula.
//
// Engine-decouple layer 1 (MarketState & Clocks) owns the tick/distance/clock arithmetic; re-exported here so the
// strategy, the unit tests and the design note keep one spelling (moved verbatim, bit-exact).
using decouple::market::kAgingDiffusionWarmupFallbackS;
using decouple::market::tick_bps_at;
using decouple::market::aging_effective_distance_bps;
using decouple::market::aging_diffusion_tau_s;
using decouple::market::aging_tick_scaled_tau_s;
using decouple::market::activity_clock_rate;
using decouple::market::aging_budget_tick_rate;

}  // namespace iteration
