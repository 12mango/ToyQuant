#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <utility>

/*
-------------------------------------------
 Engine-decouple layer 2: QuotingCore
-------------------------------------------

The quoting arithmetic from (market state, normalized inventory u) to half-width, skew, soft taper factor and size:
the A half-spread (E[AS], delta0), the inventory skew curve, the M2a/A1 clip taper, the ∫u dt budget taper and
quantity, the I1 target-notional/P1 clip/room rules, layer split, and the room arithmetic.  No order book, no clock and
no config object: the strategy feeds the values and places the orders.

One-way dependency: MarketState & Clocks (and SeatEnvelope where a USD cap is named).  RiskGuardrails may call this
layer (e.g. the L5 EV uses E[AS]); nothing here calls risk.  Everything is moved verbatim from iteration_policy.h
(2026-12-23, branch `refactor/engine-decouple`) so expression order, types and every replay stay bit-exact;
iteration_policy.h re-exports the names.
*/
namespace decouple::quoting
{
inline constexpr double kFeeMakerBps = 2.0;
// AS5(q) = 17.583 - 7.746*exp(-q/13.06) bps (33,141 fills); the 5 s AS floor is the asymptote 17.583 bps.
inline constexpr double kAs5FloorBps = 17.583;
inline constexpr double kAs5B = 7.745;
inline constexpr double kAs5Tau = 13.107;
inline constexpr double kAsAllInTicks = 2.4;  // 31-day all-in AS; 2.62 on 12-18
inline constexpr double kRiskC = 1.0;         // c at p90 498 ms
inline constexpr double kLatencyRiskS = 0.498;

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

// The A-S volatility scale, in one place: `scale = clamp((vol / R)^2, 0.5, 2.5)`.
//
// The reference is either a tick speed (`R` ticks/s, the recorded form) or a physical speed (`R_bps` bps/s). The
// physical form exists because a venue tick change moves the same tape's tick speed by the tick ratio: at 0.00001 a
// move that read 0.06 ticks/s at 0.0001 reads 0.6 ticks/s, and the square ratio against a fixed R=5 ticks/s moves the
// A-S skew from the 0.5 floor to the 2.5 clamp without any change in the market. `vol_bps = vol_ticks * tick_bps`
// makes the ratio the same physical flow speed over the same reference speed at either tick. `R_bps > 0` takes
// precedence when both are supplied (the parser refuses naming both); with `R_bps == 0` the arithmetic is the
// recorded `vol / R` expression, operation for operation, so every recorded run is unchanged. A non-positive volume or
// reference leaves the scale at 1.0 (the fixed bps every run without a reference carries).
inline double as_skew_vol_scale(double vol_ticks, double tick_bps, double ref_ticks, double ref_bps)
{
    if (ref_bps > 0.0)
    {
        if (!(vol_ticks > 0.0) || !(tick_bps > 0.0)) return 1.0;
        const double ratio = vol_ticks * tick_bps / ref_bps;
        return std::min(2.5, std::max(0.5, ratio * ratio));
    }
    if (!(ref_ticks > 0.0) || !(vol_ticks > 0.0)) return 1.0;
    const double ratio = vol_ticks / ref_ticks;
    return std::min(2.5, std::max(0.5, ratio * ratio));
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
}  // namespace decouple::quoting
