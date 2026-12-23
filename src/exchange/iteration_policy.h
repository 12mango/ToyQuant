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
  * Chain 1 USD cap (replay-only, default off): --usd-cap-k=K sets L_max,USD = K*TargetNotional and the contract cap
              L0_ct(P) = max(1, floor(K*TargetNotional/(P*ct_val))) at the view's reference mid P; the linked session
              stop/exposure are s*L_max,USD and e*L_max,USD with s=32/17.20, e=132.8/17.20 (the 1x K=4 anchor).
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

// M2a clip taper (--clip-taper-p=P) and the A1 v3.1 soft-age substitute (--aging-add-stop-mode=soft): the adding-side
// quantity is multiplied by factor = (1-u)^P with u = |position|/L0 clamped to [0, 1] (under --usd-cap-k,
// u = |q|*P*ctVal/(K*N0), i.e. |q|/L0_ct(P)), floored to the contract lot, raised to the venue minimum (never above
// the untapered quantity) and never zero unless the input was zero. The minimum clamp is the engine min-lot floor
// m_floor = min_order_quantity/base_clip: no separate constant is introduced and the effective factor is at least
// one lot. The existing continuous taper calls this with the same arithmetic it always used.
inline double clip_taper_factor(double u, double p)
{
    const double clamped = std::min(1.0, std::max(0.0, u));
    return std::pow(1.0 - clamped, std::max(0.0, p));
}

inline uint64_t clip_taper_quantity(uint64_t quantity, double u, double p, double upc, uint64_t min_order_quantity)
{
    if (quantity == 0) return 0;
    const double factor = clip_taper_factor(u, p);
    const double units = upc > 0.0 ? upc : 1.0;
    const uint64_t lot = std::max<uint64_t>(1, static_cast<uint64_t>(std::llround(units)));
    uint64_t t = (static_cast<uint64_t>(std::floor(static_cast<double>(quantity) * factor)) / lot) * lot;
    if (t < min_order_quantity) t = std::min(quantity, min_order_quantity);
    return t;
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

// Chain 1 USD-ized position cap (replay-only, default off; `--usd-cap-k=K` + `--target-notional-usd=N0`):
//   L_max,USD = K * N0
//   L0_ct(P)  = max(1, floor(K * N0 / (P * ct_val)))
// P is the view's reference mid 0.5*(bid+ask) -- the same price the I1 clip reads -- so the conversion is causal
// (no look-ahead) and the cap moves with the mid. ct_val is the instrument's contract size in tokens (UP: 10, i.e.
// 1 ct = 10 tokens = 1e7 engine units). Flooring keeps the contract cap at or below L_max,USD; the 1e-9 epsilon only
// absorbs a binary division landing a hair under an integer at the exact boundary (K=4, N0=4.30, P=0.0344 -> 50).
inline double usd_cap_l_max_usd(double k, double n0)
{
    if (!(k > 0.0) || !(n0 > 0.0)) return 0.0;
    return k * n0;
}

inline int64_t usd_cap_contracts(double k, double n0, double price, double ct_val)
{
    if (!(k > 0.0) || !(n0 > 0.0) || !(price > 0.0) || !(ct_val > 0.0)) return 0;
    const double raw = (k * n0) / (price * ct_val);
    return std::max<int64_t>(1, static_cast<int64_t>(std::floor(raw + 1e-9)));
}

// The linked session risk envelope (Chain 1): the 1x live anchor is K=4, N0=4.30 -> L_max,USD=17.20, stop $32 and
// exposure $132.80 (the 1x declared tree values), so s = 32/17.20 and e = 132.8/17.20. At K=4 those reproduce the
// 1x values exactly; the overrides `--usd-cap-stop-mult`/`--usd-cap-exposure-mult` replace s/e.
inline constexpr double kUsdCapAnchorLMaxUsd = 17.20;
inline constexpr double kUsdCapStopMult = 32.0 / kUsdCapAnchorLMaxUsd;
inline constexpr double kUsdCapExposureMult = 132.8 / kUsdCapAnchorLMaxUsd;

inline double usd_cap_linked_loss_usd(double l_max_usd, double stop_mult)
{
    if (!(l_max_usd > 0.0) || !(stop_mult > 0.0)) return 0.0;
    return l_max_usd * stop_mult;
}

inline double usd_cap_linked_exposure_usd(double l_max_usd, double exposure_mult)
{
    if (!(l_max_usd > 0.0) || !(exposure_mult > 0.0)) return 0.0;
    return l_max_usd * exposure_mult;
}

// ---------------------------------------------------------------------------------------------------------
// NES native Phase 0: aging clocks and the position-time budget (replay-only, default off)
// ---------------------------------------------------------------------------------------------------------
// Port of the two 2026-12-21 aging-clock branches (out/agingdistwork 565308b, out/agingclockwork be32dd8) and the
// new integral u dt budget.  Pure arithmetic so the strategy, the unit tests and the design note read one formula.
//
// Diffusion clock (aging-add-stop-diffusion-k): tau*_s = clamp(60*K*(d_eff/sigma_min)^2, min_s, max_s), where d_eff
// is the snap-to-tick quote half width in bps and sigma_min = sigma_short*sqrt(60) (causal 30 s EWMA); while sigma is
// not warm the threshold falls back to 300 s.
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
    if (!(sigma_min_bps > 0.0) || !std::isfinite(sigma_min_bps) || !(d_eff_bps > 0.0) || !std::isfinite(d_eff_bps))
        return kAgingDiffusionWarmupFallbackS;
    const double ratio = d_eff_bps / sigma_min_bps;
    const double tau = 60.0 * kappa * ratio * ratio;
    if (!std::isfinite(tau)) return max_s;
    return std::clamp(tau, min_s, max_s);
}

// Distance-scaled window (aging-add-stop-tick-scale=linear|sqrt): tau*_s = min(tau_max, tau0 * f(max(1, d_actual/d_target))).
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

// The activity/turnover clock rate: r = clamp(short/median, lo, hi) where short is the traded-notional proxy over the
// short window and median is the rolling median of the short-window buckets across the median window.  A dead book
// (no trades anywhere in the window) runs at lo; a burst on a quiet book runs at hi; a book with no median yet is the
// dead-book case unless the short window has traded (then it is a burst).  The proxy is price*quantity in engine
// units; the ratio is scale-free.
inline double activity_clock_rate(double short_notional, double median_bucket_notional, double lo, double hi)
{
    if (!(lo > 0.0) || !(hi >= lo) || !std::isfinite(lo) || !std::isfinite(hi) || !(short_notional >= 0.0) ||
        !std::isfinite(short_notional))
        return 1.0;
    double r;
    if (median_bucket_notional > 0.0 && std::isfinite(median_bucket_notional))
        r = short_notional / median_bucket_notional;
    else
        r = short_notional > 0.0 ? hi : lo;
    if (!std::isfinite(r)) r = hi;
    return std::clamp(r, lo, hi);
}

// Tick-scaled budget clock rate: the analog of tau*_s = tau0*f(max(1, d_actual/d_target)) is a clock that runs
// slower when the quote snaps wider than the target: rate = 1 / f(max(1, d_actual/d_target)).  Invalid distances leave
// the clock at wall speed.
inline double aging_budget_tick_rate(double d_target_bps, double d_actual_bps, bool sqrt_scale)
{
    if (!(d_target_bps > 0.0) || !(d_actual_bps > 0.0) || !std::isfinite(d_target_bps) || !std::isfinite(d_actual_bps))
        return 1.0;
    const double ratio = std::max(1.0, d_actual_bps / d_target_bps);
    return 1.0 / (sqrt_scale ? std::sqrt(ratio) : ratio);
}

// The ∫u dt budget's add-side taper: m(b) = 1 - (b/B_u)^p while b < B_u, and m = 0 (hard seal) at or after B_u.
inline double aging_budget_factor(double b, double b_u, double p)
{
    if (!(b_u > 0.0) || !(p > 0.0) || !std::isfinite(b) || !std::isfinite(b_u) || !std::isfinite(p)) return 1.0;
    if (b <= 0.0) return 1.0;
    if (b >= b_u) return 0.0;
    return std::clamp(1.0 - std::pow(b / b_u, p), 0.0, 1.0);
}

// Apply the budget to an adding-side quantity (engine units): hard seal at b >= B_u; otherwise round(quantity*m) to the
// nearest contract, raised to the taper-min floor in contracts (min_ct; 0 = none), never above the base quantity, and
// never below the venue minimum.  Rounding to the nearest contract (not floor) keeps a small b from dropping a whole
// contract while m is still ~1.  Quantities are the same engine units `clip_taper_quantity` takes; upc = units per
// contract (1 in unit tests).
inline uint64_t aging_budget_quantity(uint64_t quantity, double b, double b_u, double p, double min_ct, double upc,
                                      uint64_t min_order_quantity)
{
    if (quantity == 0) return 0;
    if (b_u > 0.0 && b >= b_u) return 0;
    const double factor = aging_budget_factor(b, b_u, p);
    const double units = upc > 0.0 ? upc : 1.0;
    const uint64_t lot = std::max<uint64_t>(1, static_cast<uint64_t>(std::llround(units)));
    // Round in contracts (not in raw units): 10 ct * 0.75 = 7.5 ct -> 8 ct, not 7.5 ct floored to 7 ct.
    const double base_ct = static_cast<double>(quantity) / units;
    uint64_t t = static_cast<uint64_t>(std::llround(base_ct * factor)) * lot;
    if (t > quantity) t = (quantity / lot) * lot;
    if (min_ct > 0.0 && upc > 0.0)
    {
        const uint64_t floor_units = static_cast<uint64_t>(std::llround(min_ct * upc));
        if (floor_units > 0) t = std::max(t, std::min(quantity, floor_units));
    }
    if (t < min_order_quantity) t = std::min(quantity, min_order_quantity);
    return t;
}
}  // namespace iteration
