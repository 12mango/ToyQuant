#pragma once

// V2 Module 2: generic depth-adaptive sizing (DAS) -- a coin-agnostic capacity layer.
//
// The module has NO symbol, price, tick or contract constants.  It takes real-time USD depth per side (top-k levels)
// and recent natural turnover (rolling public-tape notional), and returns a continuous per-order target and position
// cap in USD.  USD floors/caps are global portfolio risk limits (one set for every instrument), not per-coin values.
//
//   D_side = sum of price * size * ctVal / units_per_contract over the top k levels of that side   (USD)
//   R      = T_W / (D_bid + D_ask)           T_W = rolling natural traded notional over W seconds   (dimensionless)
//   m      = clamp(m_floor, (R / R_ref)^p, m_cap)                                                     [0.5, 1.0]
//   target_side = clamp(tgt_floor, tgt_frac * D_side * m, tgt_cap)                                    (USD/order)
//   L_max       = clamp(lmax_floor, lmax_frac * min(D_bid, D_ask) * m, lmax_cap)                      (USD)
//
// Turnover confirms displayed depth, it never creates capacity above it (m <= 1.0).  With W=0 turnover is disabled
// (m=1) for attribution / prototype parity.  Both outputs are piecewise-linear/continuous in the inputs; the only
// discrete step is the contract rounding the caller applies.

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace v2_das
{

struct Config
{
    // Depth source: top-k levels per side, k in [1, 10].  One global k; no per-coin setting.
    uint64_t levels{5};
    // Per-order target: clamp(floor, frac * own-side effective depth, cap).  frac = 0 keeps DAS off.
    double target_frac{0.0};
    double target_floor_usd{0.75};
    double target_cap_usd{4.30};
    // Position cap: clamp(floor, frac * thinner-side effective depth, cap).  frac = 0 keeps DAS off.
    double lmax_frac{0.0};
    double lmax_floor_usd{6.0};
    double lmax_cap_usd{60.0};
    // Recent natural turnover: rolling tape notional over W seconds; W = 0 disables the turnover term (m = 1).
    uint64_t turnover_window_s{300};
    double turnover_ref{1.0};   // R_ref: T_W / (D_bid + D_ask) at which support is full (dimensionless)
    double turnover_exp{0.5};   // p in (0, 2]; 0.5 = square root
    double turnover_floor{0.5}; // m_floor in (0, 1]
    double turnover_cap{1.0};   // m_cap in [m_floor, 10]; 1.0 = confirm depth, never exceed it

    bool armed() const { return target_frac > 0.0 && lmax_frac > 0.0; }
    bool turnover_on() const { return turnover_window_s > 0 && turnover_ref > 0.0 && turnover_exp > 0.0; }
};

struct Inputs
{
    double bid_depth_usd{0.0};
    double ask_depth_usd{0.0};
    double turnover_usd{0.0};
    uint64_t prints{0};
};

struct Outputs
{
    bool valid{false};
    double min_depth_usd{0.0};
    double total_depth_usd{0.0};
    double turnover_ratio{0.0}; // R; 0 when turnover is off
    double multiplier{1.0};     // m
    double eff_bid_usd{0.0};    // D_bid * m
    double eff_ask_usd{0.0};    // D_ask * m
    double target_bid_usd{0.0};
    double target_ask_usd{0.0};
    double lmax_usd{0.0};
    bool target_bid_cap{false};
    bool target_bid_floor{false};
    bool target_ask_cap{false};
    bool target_ask_floor{false};
    bool lmax_cap{false};
    bool lmax_floor{false};
    bool turnover_floor{false};
    bool turnover_cap{false};
};

inline Outputs evaluate(const Config& c, const Inputs& in)
{
    Outputs o;
    if (!c.armed()) return o;
    if (!(in.bid_depth_usd > 0.0) || !(in.ask_depth_usd > 0.0) || !std::isfinite(in.bid_depth_usd) ||
        !std::isfinite(in.ask_depth_usd))
        return o;
    o.valid = true;
    o.min_depth_usd = std::min(in.bid_depth_usd, in.ask_depth_usd);
    o.total_depth_usd = in.bid_depth_usd + in.ask_depth_usd;

    // Turnover support m: full at R >= R_ref, floor at low turnover, never above m_cap.
    double m = 1.0;
    if (c.turnover_on() && o.total_depth_usd > 0.0 && in.turnover_usd >= 0.0)
    {
        const double r = in.turnover_usd / o.total_depth_usd;
        o.turnover_ratio = r;
        const double raw = std::pow(std::max(0.0, r) / std::max(1e-12, c.turnover_ref), c.turnover_exp);
        m = std::clamp(raw, c.turnover_floor, c.turnover_cap);
        o.turnover_floor = raw <= c.turnover_floor;
        o.turnover_cap = raw >= c.turnover_cap;
    }
    else
    {
        o.turnover_ratio = 0.0;
    }
    o.multiplier = m;
    o.eff_bid_usd = in.bid_depth_usd * m;
    o.eff_ask_usd = in.ask_depth_usd * m;

    const auto clamp_side = [&](double depth, double& out, bool& cap, bool& floor)
    {
        const double raw = c.target_frac * depth;
        out = std::clamp(raw, c.target_floor_usd, c.target_cap_usd);
        cap = raw >= c.target_cap_usd;
        floor = raw <= c.target_floor_usd;
    };
    clamp_side(o.eff_bid_usd, o.target_bid_usd, o.target_bid_cap, o.target_bid_floor);
    clamp_side(o.eff_ask_usd, o.target_ask_usd, o.target_ask_cap, o.target_ask_floor);

    const double lraw = c.lmax_frac * o.min_depth_usd * m;
    o.lmax_usd = std::clamp(lraw, c.lmax_floor_usd, c.lmax_cap_usd);
    o.lmax_cap = lraw >= c.lmax_cap_usd;
    o.lmax_floor = lraw <= c.lmax_floor_usd;
    return o;
}

} // namespace v2_das
