#pragma once

// V2 Module 2: generic depth-adaptive sizing (DAS).
//
// Two modes share this pure module:
//   * LEGACY (default, --v2-das-h2=0; 5faae2c): USD floors/caps on target/L_max; diagnostic only.
//   * H2 (--v2-das-h2=1; 2026-12-27): risk / exposure-normalizer.  target and L_max are dimensionless fractions of
//     robust depth (and turnover support); no fixed-dollar target/L_max tiers; the only global risk caps are the
//     seat exposure ceiling (--max-exposure-usd), the kill switch (outer) and the physical lot/minimum order.
//
// The module has NO symbol, price, tick or contract constants.  It takes real-time USD depth per side (top-k levels)
// and recent natural turnover (rolling public-tape notional).  USD floors/caps in LEGACY mode are global portfolio
// risk limits (one set for every instrument), not per-coin values.
//
// LEGACY:
//   D_side = sum of price * size * ctVal / units_per_contract over the top k levels of that side   (USD)
//   R      = T_W / (D_bid + D_ask)           T_W = rolling natural traded notional over W seconds   (dimensionless)
//   m      = clamp(m_floor, (R / R_ref)^p, m_cap)                                                     [0.5, 1.0]
//   target_side = clamp(tgt_floor, tgt_frac * D_side * m, tgt_cap)                                    (USD/order)
//   L_max       = clamp(lmax_floor, lmax_frac * min(D_bid, D_ask) * m, lmax_cap)                      (USD)
//
// H2 (risk / exposure normalizer, pre-registered in V2_DAS_H2_PREREG.md):
//   D_*_rob = trailing median of D_* over W_d seconds (>= N_min samples; else raw)                    (USD)
//   R       = T_W / (D_bid_rob + D_ask_rob);  m = clamp(m_floor, (R / R_ref)^p, m_cap)
//   target_side = target_frac * D_side_rob * m                                                        (USD; no $ tier)
//   L_max_raw   = lmax_frac * min(D_bid_rob, D_ask_rob) * m                                           (USD; no $ tier)
//   L_max       = rate-limited L_max_raw: down <= r_dn/s, up <= r_up/s (dt capped at 5 s)              (USD)
//   E_eff       = E * (1 - headroom);  l0_ct = min(floor(L_max/(P*ctVal)), floor(E_eff/(P*ctVal)))
//   room_side   = adding side: max(0, l0_ct - |pos_ct| - working_side_ct); reducing side: unlimited
//   clip_side   = min(target_ct, lmax_ct, room_side)  (lot-rounded; 0 when the room cannot fund the minimum)
//   The P1 room lock and the risk pipeline's exposure ceiling/kill switch remain outer; H2 never forced-sells.
//
// Turnover confirms displayed depth, it never creates capacity above it (m <= 1.0).  With W=0 turnover is disabled
// (m=1) for attribution / prototype parity.  Both modes are piecewise-linear/continuous in the inputs; the only
// discrete steps are contract rounding and the rate limit.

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

    // ---- H2 (risk / exposure normalizer; replay-only; defaults inert) ------------------------------------------
    bool h2{false};
    // H2b (2026-12-27): base-like envelope + resting-add cancels + turnover-not-below-room. target = L_max_eff / K
    // with K = --usd-cap-k; lmax_frac 0.03; headroom 0.30; m_eff=1 when the exposure room binds.
    bool h2b{false};
    double target_k{0.0}; // K = --usd-cap-k (seat target/L_max anchor); 0 => H2b not ready
    // H2c (2026-12-27): H2b-1 base-envelope floor (L_max >= floor_frac * E_eff) and H2b-2 60 s L_max drop cap.
    double h2b_floor_frac{0.0};    // 0 = off; H2c-1F uses 0.80 (of E_eff)
    double h2b_drop_cap_frac{0.0}; // 0 = off; H2c-2C uses 0.25 (max 1-min L_max fall)
    uint64_t depth_window_s{60};      // trailing median window for robust depth
    uint64_t depth_min_samples{20};   // samples needed before the median is used (else raw)
    double lmax_rate_up_per_s{0.05};  // L_max may rise at most 5%/s
    double lmax_rate_down_per_s{0.01};// L_max may fall at most 1%/s
    double exposure_headroom_frac{0.20}; // 20% of E reserved for fill-price/mark moves
    double exposure_ceiling_usd{0.0};    // set from --max-exposure-usd (E); 0 => H2 cannot run

    bool armed() const { return target_frac > 0.0 && lmax_frac > 0.0; }
    bool turnover_on() const { return turnover_window_s > 0 && turnover_ref > 0.0 && turnover_exp > 0.0; }
    bool h2_ready() const
    {
        return h2 && armed() && exposure_ceiling_usd > 0.0 && std::isfinite(exposure_ceiling_usd) &&
               depth_min_samples > 0 && lmax_rate_up_per_s >= 0.0 && lmax_rate_down_per_s >= 0.0 &&
               exposure_headroom_frac >= 0.0 && exposure_headroom_frac < 0.9 &&
               (!h2b || (target_k > 0.0 && std::isfinite(target_k) && lmax_frac > 0.0 &&
                          h2b_floor_frac >= 0.0 && h2b_floor_frac < 0.9 &&
                          h2b_drop_cap_frac >= 0.0 && h2b_drop_cap_frac < 0.9));
    }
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

// ====================================================================================================================
// H2 mode: robust depth/turnover state -> dimensionless target / rate-limited L_max
// ====================================================================================================================

struct H2StateInputs
{
    double bid_depth_raw_usd{0.0};
    double ask_depth_raw_usd{0.0};
    double bid_depth_robust_usd{0.0}; // trailing median; 0/ignored when depth_warm == false
    double ask_depth_robust_usd{0.0};
    double turnover_usd{0.0};
    uint64_t prints{0};
    double prev_lmax_usd{0.0}; // 0 on the first valid view (no rate limit yet)
    double dt_s{0.0};          // seconds since the previous valid view; capped at 5 s internally
    bool depth_warm{false};    // caller: the trailing window has >= depth_min_samples
    // H2b only: exposure room inputs for m_eff=1 when the room binds (ignored when h2b=false).
    double exposure_ceiling_usd{0.0};
    double exposure_headroom_frac{0.30};
    double ref_price{0.0};
    double ct_val{0.0};
    double upc{1.0};
    double target_k{0.0};
    double rolling_lmax_max60_usd{0.0}; // H2c-2C: max L_max over the trailing 60 s (0 on first view)
};

struct H2StateOutputs
{
    bool valid{false};
    double bid_depth_usd{0.0}; // depth actually used (robust when depth_warm, else raw)
    double ask_depth_usd{0.0};
    double min_depth_usd{0.0};
    double total_depth_usd{0.0};
    double turnover_ratio{0.0};
    double multiplier{1.0};
    double target_bid_usd{0.0};
    double target_ask_usd{0.0};
    double lmax_raw_usd{0.0};
    double lmax_usd{0.0}; // rate-limited depth L_max
    bool turnover_floor{false};
    bool turnover_cap{false};
    bool rate_bound{false};
    bool depth_warm{false};
    bool h2b{false};
    bool room_bound_turnover{false}; // m_eff forced to 1 because the exposure room binds
    double floor_usd{0.0};           // H2c-1F: floor_frac * E_eff (0 when off)
    double roll60_usd{0.0};          // H2c-2C: rolling 60 s max L_max seen by this view
    bool drop_cap_applied{false};    // H2c-2C: the 60 s drop cap raised the rate-limited L_max
};

inline H2StateOutputs evaluate_h2(const Config& c, const H2StateInputs& in)
{
    H2StateOutputs o;
    if (!c.h2_ready()) return o;
    const bool use_rob = in.depth_warm && in.bid_depth_robust_usd > 0.0 && in.ask_depth_robust_usd > 0.0 &&
                         std::isfinite(in.bid_depth_robust_usd) && std::isfinite(in.ask_depth_robust_usd);
    const double db = use_rob ? in.bid_depth_robust_usd : in.bid_depth_raw_usd;
    const double da = use_rob ? in.ask_depth_robust_usd : in.ask_depth_raw_usd;
    if (!(db > 0.0) || !(da > 0.0) || !std::isfinite(db) || !std::isfinite(da)) return o;
    o.depth_warm = use_rob;
    o.valid = true;
    o.bid_depth_usd = db;
    o.ask_depth_usd = da;
    o.min_depth_usd = std::min(db, da);
    o.total_depth_usd = db + da;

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
    o.multiplier = m;
    if (c.h2b)
    {
        // H2b turnover semantics: when the exposure room binds, m_eff=1 so turnover does not shrink the cap/clip
        // below the room the seat is allowed to use.  Need P, ctVal, upc and E/headroom from the caller.
        o.h2b = true;
        double m_eff = m;
        if (in.exposure_ceiling_usd > 0.0 && in.ref_price > 0.0 && in.ct_val > 0.0 && in.upc > 0.0)
        {
            const double e_eff = in.exposure_ceiling_usd * (1.0 - in.exposure_headroom_frac);
            const double pv = in.ref_price * in.ct_val;
            const int64_t exposure_l0 = static_cast<int64_t>(std::floor(e_eff / pv + 1e-9));
            const double lmax_pre = c.lmax_frac * o.min_depth_usd * m;
            const int64_t lmax_pre_ct = static_cast<int64_t>(std::floor(lmax_pre / pv + 1e-9));
            if (exposure_l0 < lmax_pre_ct)
            {
                m_eff = 1.0;
                o.room_bound_turnover = true;
            }
        }
        o.multiplier = m_eff;
        o.turnover_floor = o.turnover_floor && (m_eff == m);
        o.turnover_cap = o.turnover_cap && (m_eff == m);
        // target is L_max_eff / K, computed in exposure_clips_h2 where the effective cap is known; keep zero here.
        o.target_bid_usd = 0.0;
        o.target_ask_usd = 0.0;
        o.lmax_raw_usd = c.lmax_frac * o.min_depth_usd * m_eff;
        // H2c-1F base-envelope floor: L_max cannot drop below floor_frac * E_eff (a fraction of the same seat
        // exposure envelope as the cap; 0.80 => 43.34 USD on UP/DNA, 6.72 on AIXBT which is below its 8.4 room).
        if (c.h2b_floor_frac > 0.0 && in.exposure_ceiling_usd > 0.0)
        {
            o.floor_usd = c.h2b_floor_frac * in.exposure_ceiling_usd * (1.0 - in.exposure_headroom_frac);
            if (o.floor_usd > o.lmax_raw_usd) o.lmax_raw_usd = o.floor_usd;
        }
        o.roll60_usd = in.rolling_lmax_max60_usd;
    }
    else
    {
        // Dimensionless fractions only: no USD target/L_max floors or caps in H2.
        o.target_bid_usd = c.target_frac * db * m;
        o.target_ask_usd = c.target_frac * da * m;
        o.lmax_raw_usd = c.lmax_frac * o.min_depth_usd * m;
    }

    // Rate-limited L_max: down <= r_dn/s, up <= r_up/s; dt capped at 5 s; first valid view uses raw.
    o.lmax_usd = o.lmax_raw_usd;
    if (in.prev_lmax_usd > 0.0 && in.dt_s > 0.0 &&
        (c.lmax_rate_up_per_s > 0.0 || c.lmax_rate_down_per_s > 0.0))
    {
        const double dt = std::min(in.dt_s, 5.0);
        const double lo = std::max(0.0, in.prev_lmax_usd * (1.0 - c.lmax_rate_down_per_s * dt));
        const double hi = in.prev_lmax_usd * (1.0 + c.lmax_rate_up_per_s * dt);
        o.lmax_usd = std::clamp(o.lmax_raw_usd, lo, hi);
        o.rate_bound = o.lmax_usd != o.lmax_raw_usd;
    }
    // H2c-2C 60 s drop cap: L_max cannot fall by more than drop_cap_frac from its max in the trailing 60 s.
    // Applied after the 1%/s rate limit (the rate limit alone allows up to ~45%/60 s); can raise L_max back toward
    // the recent maximum; the exposure room (l0 = min(lmax, exposure_l0)) and P1/risk/kill remain outer.
    if (c.h2b && c.h2b_drop_cap_frac > 0.0 && in.rolling_lmax_max60_usd > 0.0)
    {
        const double floor_cap = (1.0 - c.h2b_drop_cap_frac) * in.rolling_lmax_max60_usd;
        if (o.lmax_usd < floor_cap)
        {
            o.lmax_usd = floor_cap;
            o.drop_cap_applied = true;
            o.rate_bound = true;
        }
    }
    return o;
}

// ====================================================================================================================
// H2 exposure room and clips (before fills): bind clip and L_max to the remaining --max-exposure-usd room
// ====================================================================================================================

struct H2ExposureInputs
{
    double target_bid_usd{0.0};
    double target_ask_usd{0.0};
    double lmax_usd{0.0}; // rate-limited depth L_max
    double ref_price{0.0};
    double ct_val{0.0};
    double upc{1.0};
    double exposure_ceiling_usd{0.0}; // E = --max-exposure-usd
    double exposure_headroom_frac{0.20};
    int64_t min_ct{1};
    int64_t lot{1};
    double position_units{0.0}; // signed engine units
    double working_bid_units{0.0};
    double working_ask_units{0.0};
    uint64_t orders_per_side{1}; // the view sends this many orders per side; the room is split across them
};

struct H2ExposureOutputs
{
    bool valid{false};
    int64_t lmax_ct{0};
    int64_t exposure_l0_ct{0};
    int64_t l0_ct{0};
    int64_t target_bid_ct{0};
    int64_t target_ask_ct{0};
    int64_t room_bid_ct{-1}; // -1 = reducing side, unlimited
    int64_t room_ask_ct{-1};
    int64_t clip_bid_ct{0};
    int64_t clip_ask_ct{0};
    double l0_usd{0.0};
    bool exposure_bound{false};
    bool room_bound_bid{false};
    bool room_bound_ask{false};
};

inline int64_t h2_target_contracts(double usd, double price, double ct_val, int64_t min_ct, int64_t lot)
{
    if (!(usd > 0.0) || !(price > 0.0) || !(ct_val > 0.0)) return 0;
    const int64_t l = std::max<int64_t>(1, lot);
    const int64_t m = std::max<int64_t>(1, min_ct);
    int64_t ct = static_cast<int64_t>(std::llround(usd / (price * ct_val)));
    if (l > 1) ct = (ct / l) * l;
    ct = std::max(ct, m); // physical minimum order, not a fixed-dollar tier
    return ct;
}

inline H2ExposureOutputs exposure_clips_h2(const Config& c, const H2ExposureInputs& in)
{
    H2ExposureOutputs o;
    if (!c.h2_ready() || !(in.ref_price > 0.0) || !(in.ct_val > 0.0) || !(in.upc > 0.0) ||
        !(in.exposure_ceiling_usd > 0.0))
        return o;
    o.valid = true;
    const int64_t min_ct = std::max<int64_t>(1, in.min_ct);
    const int64_t lot = std::max<int64_t>(1, in.lot);
    const double pv = in.ref_price * in.ct_val; // USD per contract
    const double unit = static_cast<double>(std::max<int64_t>(1, static_cast<int64_t>(std::llround(in.upc))));
    const double e_eff = in.exposure_ceiling_usd * (1.0 - in.exposure_headroom_frac);
    o.exposure_l0_ct = static_cast<int64_t>(std::floor(e_eff / pv + 1e-9));
    if (o.exposure_l0_ct < 0) o.exposure_l0_ct = 0;
    o.lmax_ct = static_cast<int64_t>(std::floor(in.lmax_usd / pv + 1e-9));
    if (o.lmax_ct < 0) o.lmax_ct = 0;
    o.l0_ct = std::min(o.lmax_ct, o.exposure_l0_ct);
    o.exposure_bound = o.lmax_ct > 0 && o.exposure_l0_ct < o.lmax_ct;
    o.l0_usd = static_cast<double>(o.l0_ct) * pv;

    double target_bid_usd = in.target_bid_usd;
    double target_ask_usd = in.target_ask_usd;
    if (c.h2b && c.target_k > 0.0)
    {
        // H2b: target = L_max_eff / K for both sides (the seat's base target/L_max anchor; no fixed-$ tier).
        const double eff_lmax_usd = std::min(in.lmax_usd, o.l0_usd);
        target_bid_usd = eff_lmax_usd / c.target_k;
        target_ask_usd = target_bid_usd;
    }
    o.target_bid_ct = h2_target_contracts(target_bid_usd, in.ref_price, in.ct_val, min_ct, lot);
    o.target_ask_ct = h2_target_contracts(target_ask_usd, in.ref_price, in.ct_val, min_ct, lot);

    // Room is bounded on BOTH sides against the signed position, so a clip on the reducing side cannot flip through
    // flat and open the opposite side beyond l0 either (the 06:05 smoke cell showed a long 35 ct + two 81/88 ct sells
    // flipping to -134 ct when the reducing side was unbounded).  For the adding side this is the P1 rule
    // |pos| + same-side working + clip <= l0; for the reducing side it permits reducing to flat and then at most l0
    // on the other side.  The room is split across the view's orders_per_side orders, so the total new add is <= room.
    const double pos_ct_signed = in.position_units / unit;
    const double orders = static_cast<double>(std::max<uint64_t>(1, in.orders_per_side));
    const auto side_room = [&](bool bid) -> int64_t
    {
        // bid:  l0 - pos - working_bid   (long after buys <= l0)
        // ask:  l0 + pos - working_ask   (short after sells <= l0)
        const double held = bid ? (pos_ct_signed + in.working_bid_units / unit)
                                : (-pos_ct_signed + in.working_ask_units / unit);
        const double room_ct = static_cast<double>(o.l0_ct) - held;
        if (room_ct <= 0.0) return 0;
        return static_cast<int64_t>(std::floor(room_ct / orders + 1e-9));
    };
    o.room_bid_ct = side_room(true);
    o.room_ask_ct = side_room(false);

    const auto clip_for = [&](int64_t target_ct, int64_t room_ct, bool& room_bound) -> int64_t
    {
        room_bound = false;
        if (target_ct <= 0 || o.l0_ct <= 0) return 0;
        int64_t ct = std::min(target_ct, o.lmax_ct);
        if (ct <= 0) return 0;
        if (room_ct >= 0)
        {
            const int64_t room_floor = (room_ct / lot) * lot;
            if (room_floor < min_ct)
            {
                room_bound = true;
                return 0;
            }
            if (room_floor < ct)
            {
                ct = room_floor;
                room_bound = true;
            }
        }
        ct = (ct / lot) * lot;
        if (ct < min_ct) return 0;
        return ct;
    };
    o.clip_bid_ct = clip_for(o.target_bid_ct, o.room_bid_ct, o.room_bound_bid);
    o.clip_ask_ct = clip_for(o.target_ask_ct, o.room_ask_ct, o.room_bound_ask);
    return o;
}

} // namespace v2_das
