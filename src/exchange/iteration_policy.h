#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <utility>
#include <vector>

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

// Owner P1 (2026-12-20): the inventory skew's shape.  The linear curve is the recorded arithmetic (f(u) = u); convex
// and stepped give less skew at low/mid inventory and reach the same give at |u| = 1 (the inventory cap / comfort).
//   convex:  f(u) = sign(u) * |u|^power        (power >= 1; power = 1 is linear)
//   stepped: f(u) = sign(u) * max(0, |u| - knee) / (1 - knee)   (zero skew below the knee, linear to full at 1)
// u = position_ratio() = position / comfort (C_eff when I3 is on), clamped to [-1, 1]; replay-only flags.
enum class SkewCurve : uint8_t
{
    Linear = 0,
    Convex = 1,
    Stepped = 2,
};

inline double skew_curve_value(double inventory_ratio, SkewCurve curve, double power, double knee_frac)
{
    const double u = std::clamp(inventory_ratio, -1.0, 1.0);
    if (curve == SkewCurve::Convex)
    {
        const double p = std::max(1.0, power);
        return (u < 0.0 ? -1.0 : 1.0) * std::pow(std::abs(u), p);
    }
    if (curve == SkewCurve::Stepped)
    {
        const double k = std::clamp(knee_frac, 0.0, 0.999);
        const double a = std::abs(u);
        const double f = a <= k ? 0.0 : (a - k) / (1.0 - k);
        return u < 0.0 ? -f : f;
    }
    return u;
}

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
               l5_guard || dyn_budget;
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

// M4 layer allocation (--layer-frac=F, protocol §6): split Base's per-side total T (contracts) into L1 (primary quote)
// and L2 (the extra layer one tick deeper): T=0 -> (0,0); T=1 -> (1,0); T>=2 -> L1 = clamp(round_half_away(F*T), 1, T-1),
// L2 = T - L1.  F=0.50 with even T gives L1 = L2 = T/2, which is Base's primary + layer pair exactly.
inline std::pair<int64_t, int64_t> layer_split_contracts(int64_t total_ct, double frac)
{
    if (total_ct <= 0) return {0, 0};
    if (total_ct == 1) return {1, 0};
    int64_t l1 = static_cast<int64_t>(std::llround(frac * static_cast<double>(total_ct)));
    l1 = std::min(std::max<int64_t>(l1, 1), total_ct - 1);
    return {l1, total_ct - l1};
}

// I3: round a contract count (half away from zero), clamp to [1, l0]; never above l0.
inline int64_t dyn_contracts(int64_t base_contracts, double s)
{
    if (base_contracts <= 0) return base_contracts;
    const int64_t rounded = static_cast<int64_t>(std::llround(static_cast<double>(base_contracts) * s));
    return std::min(base_contracts, std::max<int64_t>(1, rounded));
}

// Median of a sample (even count: the mean of the two middle values; empty: 0).  The strategy builds the per-side
// queue samples and this is the one median the q_med estimator uses.
inline double sample_median(std::vector<double> values)
{
    if (values.empty()) return 0.0;
    std::sort(values.begin(), values.end());
    const size_t n = values.size();
    return n % 2 == 1 ? values[n / 2] : 0.5 * (values[n / 2 - 1] + values[n / 2]);
}

// Owner P1 (2026-12-20) merged clip rule on the I1 target-notional path:
//   clip = min(target_notional_contracts, floor_lot(S_MAX * q_med), room)
// per side, in contracts.  `target_ct` is the I1 target-notional clip (already lot-rounded and >= min, or 0);
// `q_med_ct` is the side's rolling-median queue ahead at the side's candidate quote price; `s_max` is
// --own-share-cap (0 = the share cap is off; the rule then reduces to min(target, room)); `room_ct` is the adding
// side's remaining room L0 - |position| in contracts, or < 0 for a reducing side (the lock never blocks a reduce or
// an exit).  `target_ct <= 0` returns 0.
//   * q_med <= 0: the share cap is inactive and `fallback` is set (an empty/zero queue cannot define a share; the
//     clip is min(target, room), never zeroed by the share term alone).
//   * q_med > 0 and floor_lot(S_MAX * q_med) < min: the thin-book cap cannot fund the venue minimum, so the side is
//     not quoted (0) rather than breaching the cap.
//   * room >= 0 and floor_lot(room) < min: the remaining room cannot fund the venue minimum, so the adding side is
//     not quoted (0) rather than crossing L0.
// `share_bound` / `room_bound` report which term reduced the clip.  Lot flooring: target is lot-rounded by
// target_notional_contracts; the share cap and the room are floored to the lot; the minimum is the venue minimum.
inline int64_t p1_clip_contracts(int64_t target_ct, double q_med_ct, double s_max, int64_t room_ct,
                                 int64_t lot_contracts, int64_t min_contracts, bool* share_bound = nullptr,
                                 bool* room_bound = nullptr, bool* fallback = nullptr)
{
    if (share_bound) *share_bound = false;
    if (room_bound) *room_bound = false;
    if (fallback) *fallback = false;
    const int64_t lot = std::max<int64_t>(1, lot_contracts);
    const int64_t min_ct = std::max<int64_t>(1, min_contracts);
    int64_t ct = std::max<int64_t>(0, target_ct);
    if (ct <= 0) return 0;
    if (s_max > 0.0)
    {
        if (q_med_ct > 0.0)
        {
            const int64_t cap_ct =
                static_cast<int64_t>(std::floor(s_max * q_med_ct / static_cast<double>(lot) + 1e-9)) * lot;
            if (cap_ct < min_ct) return 0;  // the thin-book cap cannot fund the venue minimum
            if (cap_ct < ct)
            {
                ct = cap_ct;
                if (share_bound) *share_bound = true;
            }
        }
        else
        {
            if (fallback) *fallback = true;
        }
    }
    if (room_ct >= 0)
    {
        const int64_t room_floor = (room_ct / lot) * lot;
        if (room_floor < min_ct)
        {
            if (room_bound) *room_bound = true;
            return 0;
        }
        if (room_floor < ct)
        {
            ct = room_floor;
            if (room_bound) *room_bound = true;
        }
    }
    ct = (ct / lot) * lot;
    if (ct < min_ct) return 0;
    return ct;
}

// Owner P1 room lock (2026-12-20 fix): the per-order room of an adding quote.  Total room = limit - |position| -
// same-side working/pending quantity (all in engine units; `working_units` is the sum of the working set on that side,
// from submit before the venue ack through the terminal report, reduced by partial fills).  The view sends
// `orders_per_side` orders on that side (1 primary + extra layers; the depth ladder's worst-case rungs when it is
// on), so the room is split across them: per-order room = floor(room_units / (upc * orders_per_side)) contracts.
// A fill moves quantity from working to position, a cancel drops working, a reducing fill drops |position|, so
//   |position| + same-side working + new clip <= limit
// is preserved and a position can never exceed the limit.  Returns 0 when the room is exhausted or below one contract
// (the caller's clip helper then suppresses the side when the room cannot fund the venue minimum).
inline int64_t adding_room_contracts(int64_t limit_units, int64_t position_units, uint64_t working_units, double upc,
                                     uint64_t orders_per_side)
{
    if (!(limit_units > 0) || !(upc > 0.0) || orders_per_side == 0) return 0;
    const uint64_t position = static_cast<uint64_t>(position_units >= 0 ? position_units : -position_units);
    const uint64_t held = position + working_units;
    if (static_cast<uint64_t>(limit_units) <= held) return 0;
    const uint64_t room_units = static_cast<uint64_t>(limit_units) - held;
    return static_cast<int64_t>(std::floor(static_cast<double>(room_units) / (upc * static_cast<double>(orders_per_side)) + 1e-9));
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

// ---------------------------------------------------------------------------------------------------------
// Aging-clock phase-2 diffusion threshold (replay-only, owner prereg 2026-12-21 22:22 HKT; default off)
// ---------------------------------------------------------------------------------------------------------
// The owner's clock: tau*_s = clamp(60 * kappa * (d_eff / sigma_min)^2, min_s, max_s), where
//   * d_eff is the primary quote's half-width in bps after the tick-grid snap:
//     d_eff = max(2, round(quote_distance_bps / tick_bps)) * tick_bps,
//     tick_bps = tick_size / reference_price * 1e4 (reference = (bid+ask)/2, the same price I1's tick_bps uses);
//   * sigma_min is the existing causal online sigma_min_bps in bps/sqrt(min): the shadow's 30 s EWMA of squared
//     1 s mid log returns, sigma_short in bps/sqrt(s), times sqrt(60) (the value I1 logs as sigma_min_bps; warm
//     after kSigmaShortWarmup=30 one-second returns, 0 before);
//   * kappa is dimensionless and (d_eff / sigma_min)^2 has units of minutes, hence the 60 s/min factor to seconds.
// While sigma is not warm or invalid (<= 0 / non-finite) or d_eff is invalid, the threshold falls back to the fixed
// 300 s warm-up constant. K <= 0 is off. These are pure functions so the unit test pins the arithmetic and the
// strategy reads the same formulas it documents.
inline constexpr double kAgingDiffusionWarmupFallbackS = 300.0;

inline double aging_effective_distance_bps(double quote_distance_bps, double tick_bps)
{
    if (!(quote_distance_bps > 0.0) || !(tick_bps > 0.0) || !std::isfinite(quote_distance_bps) ||
        !std::isfinite(tick_bps))
        return 0.0;
    const double ticks = std::max(2.0, std::round(quote_distance_bps / tick_bps));
    return ticks * tick_bps;
}

inline double aging_diffusion_tau_s(double kappa, double d_eff_bps, double sigma_min_bps, double min_s, double max_s)
{
    if (!(kappa > 0.0)) return 0.0;
    // Warm-up / invalid fallback is the fixed 300 s constant, independent of the clamps: it is the static C1_as10
    // threshold the arms are compared against, not an estimate of the diffusion clock.
    if (!(sigma_min_bps > 0.0) || !std::isfinite(sigma_min_bps) || !(d_eff_bps > 0.0) || !std::isfinite(d_eff_bps))
        return kAgingDiffusionWarmupFallbackS;
    const double ratio = d_eff_bps / sigma_min_bps;
    const double tau = 60.0 * kappa * ratio * ratio;
    if (!std::isfinite(tau)) return max_s;  // a vanishing sigma runs to the cap
    return std::clamp(tau, min_s, max_s);
}

// Distance-scaled aging window (owner 23:33 HKT, task-57; replay-only, default off):
//   tau*_s = min(tau_max, tau0 * max(1, d_actual / d_target))                    (linear)
//   tau*_s = min(tau_max, tau0 * sqrt(max(1, d_actual / d_target)))               (sqrt)
// tau0 = --aging-add-stop-s (>0, required), d_target = --quote-distance-bps (>0, required), tau_max =
// --aging-add-stop-max-s, d_actual = aging_effective_distance_bps(quote_distance_bps, tick_bps) = the engine's
// actual quote-distance ticks max(2, round(quote_distance_bps/tick_bps)) * tick_bps at the reference mid. No sigma,
// no warm-up, no look-ahead: pure arithmetic from the current view's tick_bps and the configured distances. The
// max(1, ratio) floor keeps a quote that snaps no wider than d_target at tau0; the min(tau_max, .) cap bounds a wide
// tick regime. tau0 <= 0 or invalid distances return 0 (the caller's validation refuses them before a run).
inline double aging_tick_scaled_tau_s(double tau0_s, double d_target_bps, double d_actual_bps, double tau_max_s,
                                      bool sqrt_scale)
{
    if (!(tau0_s > 0.0) || !(d_target_bps > 0.0) || !(d_actual_bps > 0.0) || !std::isfinite(tau0_s) ||
        !std::isfinite(d_target_bps) || !std::isfinite(d_actual_bps))
        return 0.0;
    const double ratio = std::max(1.0, d_actual_bps / d_target_bps);
    const double factor = sqrt_scale ? std::sqrt(ratio) : ratio;
    const double tau = tau0_s * factor;
    return (tau_max_s > 0.0 && std::isfinite(tau_max_s)) ? std::min(tau, tau_max_s) : tau;
}
}  // namespace iteration
