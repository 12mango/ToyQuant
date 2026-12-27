#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstdio>

#include "strategy/maker/v2_das.h"

// V2 Module 2 generic DAS: the pure module arithmetic.  No engine, no symbol/price constants: the same inputs must
// give the same outputs for every instrument, the outputs are continuous/monotone in depth and turnover, the global
// USD floors/caps bind exactly as documented, and the default-off configuration returns an invalid (inert) result.
namespace
{

bool near(double a, double b, double eps = 1e-9) { return std::abs(a - b) <= eps; }

v2_das::Config armed_defaults()
{
    v2_das::Config c;
    c.target_frac = 0.001;
    c.lmax_frac = 0.008;
    return c;
}

void test_defaults_off()
{
    v2_das::Config c; // all defaults: fracs 0 -> not armed
    assert(!c.armed());
    assert(!c.turnover_on() == false); // default turnover window 300: on when armed
    const auto o = v2_das::evaluate(c, v2_das::Inputs{1000.0, 1000.0, 2000.0, 10});
    assert(!o.valid);
    assert(o.target_bid_usd == 0.0 && o.target_ask_usd == 0.0 && o.lmax_usd == 0.0);
    // A levels-only config (levels != default) still is not armed: the parity check relies on this.
    v2_das::Config c2;
    c2.levels = 2;
    assert(!c2.armed());
}

void test_prototype_point_and_turnover()
{
    auto c = armed_defaults();
    // Depth $1000 per side, 5-min turnover $2000 = total depth -> R=1, m=1.  target=0.1%*1000=$1, L_max=0.8%*1000=$8.
    auto o = v2_das::evaluate(c, v2_das::Inputs{1000.0, 1000.0, 2000.0, 10});
    assert(o.valid);
    assert(near(o.min_depth_usd, 1000.0));
    assert(near(o.total_depth_usd, 2000.0));
    assert(near(o.turnover_ratio, 1.0));
    assert(near(o.multiplier, 1.0));
    assert(near(o.target_bid_usd, 1.0) && near(o.target_ask_usd, 1.0));
    assert(near(o.lmax_usd, 8.0));
    assert(!o.turnover_floor && o.turnover_cap);
    // Turnover zero -> R=0, m=0.5 floor: target 0.1%*1000*0.5=$0.5 -> floor $0.75; L_max 0.8%*1000*0.5=$4 -> floor $6.
    o = v2_das::evaluate(c, v2_das::Inputs{1000.0, 1000.0, 0.0, 0});
    assert(near(o.multiplier, 0.5));
    assert(o.turnover_floor && !o.turnover_cap);
    assert(near(o.target_bid_usd, 0.75) && o.target_bid_floor && o.target_ask_floor);
    assert(near(o.lmax_usd, 6.0) && o.lmax_floor);
    // Turnover $500 = 0.25 * total -> R=0.25, m=sqrt(0.25)=0.5 (same floor boundary).
    o = v2_das::evaluate(c, v2_das::Inputs{1000.0, 1000.0, 500.0, 3});
    assert(near(o.turnover_ratio, 0.25) && near(o.multiplier, 0.5));
    // Turnover $5000 -> R=2.5 -> m=1.0 (turnover confirms, never exceeds depth).
    o = v2_das::evaluate(c, v2_das::Inputs{1000.0, 1000.0, 5000.0, 20});
    assert(near(o.turnover_ratio, 2.5) && near(o.multiplier, 1.0));
    // Turnover disabled (W=0): m=1 regardless of turnover; ratio reports 0.
    c.turnover_window_s = 0;
    assert(!c.turnover_on());
    o = v2_das::evaluate(c, v2_das::Inputs{1000.0, 1000.0, 0.0, 0});
    assert(near(o.multiplier, 1.0) && near(o.turnover_ratio, 0.0) && !o.turnover_floor && !o.turnover_cap);
}

void test_global_floors_caps_and_sides()
{
    auto c = armed_defaults();
    // Huge two-sided depth, full turnover: target raw 0.1%*50000=$50 -> cap $4.30; L_max raw 0.8%*50000=$400 -> cap $60.
    auto o = v2_das::evaluate(c, v2_das::Inputs{50000.0, 50000.0, 100000.0, 100});
    assert(o.target_bid_cap && o.target_ask_cap && near(o.target_bid_usd, 4.30) && near(o.target_ask_usd, 4.30));
    assert(o.lmax_cap && near(o.lmax_usd, 60.0));
    // Own-side target uses its own depth; L_max uses the thinner side.
    o = v2_das::evaluate(c, v2_das::Inputs{2000.0, 500.0, 2500.0, 5}); // R=1, m=1
    assert(near(o.target_bid_usd, 2.0)); // 0.1% * 2000
    assert(near(o.target_ask_usd, 0.75) && o.target_ask_floor); // 0.1% * 500 = 0.5 -> floor
    assert(near(o.lmax_usd, 6.0) && o.lmax_floor); // 0.8% * 500 = 4 -> floor 6
    // Thin side on the bid, thick ask: L_max still uses min; targets differ by side.
    o = v2_das::evaluate(c, v2_das::Inputs{500.0, 2000.0, 2500.0, 5});
    assert(near(o.target_bid_usd, 0.75) && near(o.target_ask_usd, 2.0));
    assert(near(o.lmax_usd, 6.0));
    // Tiny depth: both floors bind.
    o = v2_das::evaluate(c, v2_das::Inputs{10.0, 10.0, 20.0, 1});
    assert(o.target_bid_floor && o.target_ask_floor && o.lmax_floor);
    assert(near(o.target_bid_usd, 0.75) && near(o.lmax_usd, 6.0));
}

void test_continuity_and_monotonicity()
{
    auto c = armed_defaults();
    double prev_tgt = -1.0, prev_lmax = -1.0, prev_m = -1.0;
    for (int i = 0; i <= 2000; ++i)
    {
        const double d = 100.0 + static_cast<double>(i) * 5.0; // 100 .. 10100 USD per side
        const double turn = 2.0 * d;                           // R=1 -> m=1
        const auto o = v2_das::evaluate(c, v2_das::Inputs{d, d, turn, 10});
        assert(o.valid);
        assert(o.target_bid_usd >= prev_tgt - 1e-12);
        assert(o.lmax_usd >= prev_lmax - 1e-12);
        assert(o.target_bid_usd >= 0.75 - 1e-12 && o.target_bid_usd <= 4.30 + 1e-12);
        assert(o.lmax_usd >= 6.0 - 1e-12 && o.lmax_usd <= 60.0 + 1e-12);
        prev_tgt = o.target_bid_usd;
        prev_lmax = o.lmax_usd;
    }
    // Turnover sweep at fixed depth: m is monotone non-decreasing in turnover, bounded by [floor, cap].
    for (int i = 0; i <= 1000; ++i)
    {
        const double turn = static_cast<double>(i) * 10.0;
        const auto o = v2_das::evaluate(c, v2_das::Inputs{2000.0, 2000.0, turn, 10});
        assert(o.multiplier >= prev_m - 1e-12);
        assert(o.multiplier >= 0.5 - 1e-12 && o.multiplier <= 1.0 + 1e-12);
        prev_m = o.multiplier;
    }
    // Continuity check across the turnover floor boundary: no jump larger than the slope*step (m ~ sqrt(R)).
    c.target_frac = 0.001;
    auto lo = v2_das::evaluate(c, v2_das::Inputs{2000.0, 2000.0, 999.0, 1});
    auto hi = v2_das::evaluate(c, v2_das::Inputs{2000.0, 2000.0, 1001.0, 1});
    assert(hi.multiplier >= lo.multiplier - 1e-12);
    assert(hi.multiplier - lo.multiplier < 0.01);
}

void test_invalid_and_custom_config()
{
    auto c = armed_defaults();
    // Zero/negative/NaN depth is invalid (caller falls back to the fixed profile without arming DAS).
    assert(!v2_das::evaluate(c, v2_das::Inputs{0.0, 1000.0, 100.0, 1}).valid);
    assert(!v2_das::evaluate(c, v2_das::Inputs{1000.0, -1.0, 100.0, 1}).valid);
    assert(!v2_das::evaluate(c, v2_das::Inputs{std::nan(""), 1000.0, 100.0, 1}).valid);
    // Only one fraction set is not armed: no partial activation.
    v2_das::Config half;
    half.target_frac = 0.001;
    assert(!half.armed());
    assert(!v2_das::evaluate(half, v2_das::Inputs{1000.0, 1000.0, 2000.0, 1}).valid);
    // The same function serves any scale: 100x deeper book gives caps, not coin-specific scaling; a 0.1x book floors.
    auto small = v2_das::evaluate(c, v2_das::Inputs{100.0, 100.0, 200.0, 1});
    auto big = v2_das::evaluate(c, v2_das::Inputs{10000.0, 10000.0, 20000.0, 1});
    assert(small.valid && big.valid);
    assert(big.lmax_usd > small.lmax_usd);
    // Non-default floors/caps and a linear turnover exponent are honoured without any hidden coin constant.
    c.target_floor_usd = 0.5;
    c.target_cap_usd = 6.0;
    c.lmax_floor_usd = 8.0;
    c.lmax_cap_usd = 100.0;
    c.turnover_exp = 1.0;
    c.turnover_ref = 2.0;
    auto o = v2_das::evaluate(c, v2_das::Inputs{1000.0, 1000.0, 1000.0, 1}); // R=0.5, raw m=0.25 -> floor 0.5
    assert(near(o.multiplier, 0.5));
    assert(near(o.target_bid_usd, 0.75) || near(o.target_bid_usd, 0.5)); // 0.1%*1000*0.5=0.5 -> floor 0.5
    assert(near(o.lmax_usd, 8.0)); // 0.8%*1000*0.5=4 -> floor 8
}

v2_das::Config h2_config()
{
    v2_das::Config c;
    c.h2 = true;
    c.target_frac = 0.001;
    c.lmax_frac = 0.008;
    c.exposure_ceiling_usd = 12.0;
    return c;
}

void test_h2_dimensionless_and_rate()
{
    // H2 is off until h2=true and both fractions are set; a legacy config with h2=false is not H2.
    v2_das::Config off;
    off.h2 = true;
    assert(!off.h2_ready());
    assert(!v2_das::evaluate_h2(off, v2_das::H2StateInputs{1000, 1000, 2000, 2000, 4000, 1, 0, 1, true}).valid);
    auto c = h2_config();
    assert(c.h2_ready());
    // Robust depth is used when warm: raw 1000/1000 but robust 2000/2000, R=1 -> m=1.
    auto o = v2_das::evaluate_h2(c, v2_das::H2StateInputs{1000, 1000, 2000, 2000, 4000, 10, 0.0, 1.0, true});
    assert(o.valid && o.depth_warm);
    assert(near(o.bid_depth_usd, 2000.0) && near(o.min_depth_usd, 2000.0) && near(o.total_depth_usd, 4000.0));
    assert(near(o.turnover_ratio, 1.0) && near(o.multiplier, 1.0));
    assert(near(o.target_bid_usd, 2.0) && near(o.target_ask_usd, 2.0)); // 0.001 * 2000
    assert(near(o.lmax_raw_usd, 16.0) && near(o.lmax_usd, 16.0));     // 0.008 * 2000, no $ caps
    // No fixed-dollar target/L_max tiers: a huge book gives > $4.30 / > $60 (the old caps), a tiny book gives < $0.75 / < $6.
    auto big = v2_das::evaluate_h2(c, v2_das::H2StateInputs{100000, 100000, 100000, 100000, 200000, 10, 0.0, 1.0, true});
    assert(big.valid && near(big.target_bid_usd, 100.0) && near(big.lmax_usd, 800.0));
    auto small = v2_das::evaluate_h2(c, v2_das::H2StateInputs{100, 100, 100, 100, 200, 10, 0.0, 1.0, true});
    assert(small.valid && near(small.target_bid_usd, 0.1) && near(small.lmax_usd, 0.8));
    // Not warm: raw depth is used and the robust fields ignored.
    auto cold = v2_das::evaluate_h2(c, v2_das::H2StateInputs{1000, 1000, 9000, 9000, 2000, 10, 0.0, 1.0, false});
    assert(cold.valid && !cold.depth_warm && near(cold.bid_depth_usd, 1000.0) && near(cold.lmax_usd, 8.0));
    // Turnover floor: zero turnover -> m=0.5; target/lmax scale by 0.5, no floor is applied.
    auto low = v2_das::evaluate_h2(c, v2_das::H2StateInputs{2000, 2000, 2000, 2000, 0.0, 0, 0.0, 1.0, true});
    assert(low.valid && near(low.multiplier, 0.5) && low.turnover_floor);
    assert(near(low.target_bid_usd, 1.0) && near(low.lmax_usd, 8.0));
    // Turnover off (W=0): m=1 regardless.
    c.turnover_window_s = 0;
    auto no_turn = v2_das::evaluate_h2(c, v2_das::H2StateInputs{2000, 2000, 2000, 2000, 0.0, 0, 0.0, 1.0, true});
    assert(near(no_turn.multiplier, 1.0) && near(no_turn.turnover_ratio, 0.0) && !no_turn.turnover_floor);
    c.turnover_window_s = 300;
    // Rate limit: prev 100, raw 800, dt 1 s -> up <= 5%/s -> 105; raw 0.8 -> down <= 1%/s -> 99.
    auto up = v2_das::evaluate_h2(c, v2_das::H2StateInputs{100000, 100000, 100000, 100000, 200000, 10, 100.0, 1.0, true});
    assert(up.valid && up.rate_bound && near(up.lmax_raw_usd, 800.0) && near(up.lmax_usd, 105.0));
    auto dn = v2_das::evaluate_h2(c, v2_das::H2StateInputs{100, 100, 100, 100, 200, 10, 100.0, 1.0, true});
    assert(dn.valid && dn.rate_bound && near(dn.lmax_raw_usd, 0.8) && near(dn.lmax_usd, 99.0));
    // dt is capped at 5 s: prev 100, raw 800 -> at most 100*(1+0.05*5)=125.
    auto slow = v2_das::evaluate_h2(c, v2_das::H2StateInputs{100000, 100000, 100000, 100000, 200000, 10, 100.0, 100.0, true});
    assert(slow.valid && slow.rate_bound && near(slow.lmax_usd, 125.0));
    // First valid view (prev 0) is not rate-limited.
    auto first = v2_das::evaluate_h2(c, v2_das::H2StateInputs{100000, 100000, 100000, 100000, 200000, 10, 0.0, 1.0, true});
    assert(first.valid && !first.rate_bound && near(first.lmax_usd, 800.0));
    // H2 requires the exposure ceiling: E=0 -> not ready, invalid.
    auto no_e = h2_config();
    no_e.exposure_ceiling_usd = 0.0;
    assert(!no_e.h2_ready());
    assert(!v2_das::evaluate_h2(no_e, v2_das::H2StateInputs{1000, 1000, 1000, 1000, 2000, 1, 0, 1, true}).valid);
}

void test_h2_exposure_room()
{
    auto c = h2_config(); // E=12, headroom .20 -> E_eff 9.6; ref .01, ctVal 10 -> 96 ct at 9.6
    v2_das::H2ExposureInputs in{};
    in.target_bid_usd = 4.0;
    in.target_ask_usd = 4.0;
    in.lmax_usd = 20.0; // 200 ct depth L_max, exposure room binds to 96
    in.ref_price = 0.01;
    in.ct_val = 10.0;
    in.upc = 1e7;
    in.exposure_ceiling_usd = 12.0;
    in.exposure_headroom_frac = 0.20;
    in.min_ct = 1;
    in.lot = 1;
    auto o = v2_das::exposure_clips_h2(c, in);
    assert(o.valid);
    assert(o.exposure_l0_ct == 96 && o.lmax_ct == 200 && o.l0_ct == 96 && o.exposure_bound);
    assert(near(o.l0_usd, 9.6));
    assert(o.target_bid_ct == 40 && o.target_ask_ct == 40);
    assert(o.room_bid_ct == 96 && o.room_ask_ct == 96);
    assert(o.clip_bid_ct == 40 && o.clip_ask_ct == 40 && !o.room_bound_bid && !o.room_bound_ask);
    // Long 80 ct (800,000,000 units): bid room 96-80=16 -> clip 16; ask room 96+80=176 -> clip 40 (a sell may
    // reduce to flat and at most l0 on the short side, so a 40 ct sell is not room-bound).
    in.position_units = 800000000.0;
    o = v2_das::exposure_clips_h2(c, in);
    assert(o.room_bid_ct == 16 && o.room_bound_bid && o.clip_bid_ct == 16);
    assert(o.room_ask_ct == 176 && !o.room_bound_ask && o.clip_ask_ct == 40);
    // Long 96 ct: bid room 0 -> clip 0; ask room 192 -> clip 40 (reducing/flip bounded by l0, not unbounded).
    in.position_units = 960000000.0;
    o = v2_das::exposure_clips_h2(c, in);
    assert(o.room_bid_ct == 0 && o.clip_bid_ct == 0 && o.room_bound_bid);
    assert(o.room_ask_ct == 192 && o.clip_ask_ct == 40);
    // Short 50 ct: ask room 96-50=46 -> target 40 fits; bid room 96+50=146 -> 40.
    in.position_units = -500000000.0;
    o = v2_das::exposure_clips_h2(c, in);
    assert(o.room_bid_ct == 146 && o.clip_bid_ct == 40);
    assert(o.room_ask_ct == 46 && o.clip_ask_ct == 40 && !o.room_bound_ask);
    // Depth L_max below the exposure room: l0 = lmax, no exposure bind; a long 40 ct leaves room 10 -> clip 10.
    in.lmax_usd = 5.0; // 50 ct
    in.position_units = 400000000.0;
    o = v2_das::exposure_clips_h2(c, in);
    assert(o.lmax_ct == 50 && o.exposure_l0_ct == 96 && o.l0_ct == 50 && !o.exposure_bound);
    assert(o.room_bid_ct == 10 && o.clip_bid_ct == 10 && o.room_bound_bid);
    assert(o.room_ask_ct == 90 && o.clip_ask_ct == 40);
    // Two orders per side split the room: flat, l0 96 -> 48 per order; target 60 -> clip 48 (room-bound).  In the
    // flip case long 80, orders 2: bid room 8, ask room 88 -> clips 8/40.
    in.lmax_usd = 20.0;
    in.position_units = 0.0;
    in.target_bid_usd = 6.0;
    in.target_ask_usd = 6.0;
    in.orders_per_side = 2;
    o = v2_das::exposure_clips_h2(c, in);
    assert(o.room_bid_ct == 48 && o.clip_bid_ct == 48 && o.room_bound_bid && o.room_bound_ask);
    in.position_units = 800000000.0;
    o = v2_das::exposure_clips_h2(c, in);
    assert(o.room_bid_ct == 8 && o.clip_bid_ct == 8);
    assert(o.room_ask_ct == 88 && o.clip_ask_ct == 60 && !o.room_bound_ask);
    in.orders_per_side = 1;
    // No fixed-dollar floor: a $0.01 target is one physical contract; a sub-contract L_max gives no adds.
    in.lmax_usd = 0.05; // 0 ct at .01*10 (sub-contract L_max -> no adds)
    in.position_units = 0.0;
    in.target_bid_usd = 0.01;
    in.target_ask_usd = 0.01;
    o = v2_das::exposure_clips_h2(c, in);
    assert(o.lmax_ct == 0 && o.l0_ct == 0 && o.clip_bid_ct == 0 && o.clip_ask_ct == 0);
    // A target below one contract is raised to the physical minimum only when L_max/room can fund it.
    in.lmax_usd = 20.0;
    o = v2_das::exposure_clips_h2(c, in);
    assert(o.target_bid_ct == 1 && o.clip_bid_ct == 1 && o.clip_ask_ct == 1);
    // H2 is off when exposure ceiling is missing; legacy config is not H2.
    auto no_e = c;
    no_e.exposure_ceiling_usd = 0.0;
    assert(!v2_das::exposure_clips_h2(no_e, in).valid);
}

v2_das::Config h2b_config()
{
    auto c = h2_config(); // E=12, h2=true, target/lmax fracs .001/.008
    c.h2b = true;
    c.target_k = 8.0;
    c.lmax_frac = 0.03;
    c.exposure_headroom_frac = 0.30; // E_eff = 8.4
    return c;
}

void test_h2b_turnover_room_and_target()
{
    auto c = h2b_config();
    assert(c.h2_ready());
    // AIXBT-like: E=12, 30% headroom -> E_eff 8.4; ref .01, ctVal 10 -> 84 ct exposure room.
    // Dmin 5000, m=.5 -> Lmax_pre=.03*5000*.5=75 USD = 750 ct > room -> m_eff=1, Lmax_raw=.03*5000=150.
    v2_das::H2StateInputs in{};
    in.bid_depth_raw_usd = 5000; in.ask_depth_raw_usd = 5000;
    in.bid_depth_robust_usd = 5000; in.ask_depth_robust_usd = 5000;
    in.turnover_usd = 5000; in.depth_warm = true; // R = 5000/10000 = .5 -> m=sqrt(.5)=.7071 (>floor)
    in.exposure_ceiling_usd = 12.0; in.exposure_headroom_frac = 0.30; in.ref_price = 0.01; in.ct_val = 10.0;
    in.upc = 1e7; in.target_k = 8.0;
    auto o = v2_das::evaluate_h2(c, in);
    assert(o.valid && o.h2b);
    // m_eff=1 because 750 ct > 84 ct room; Lmax_raw overwritten with m_eff=1.
    assert(o.room_bound_turnover && near(o.multiplier, 1.0));
    assert(near(o.lmax_raw_usd, 150.0) && near(o.lmax_usd, 150.0));
    // Exposure clips: l0=84 ct (8.4 USD), target=8.4/8=1.05 USD -> 10.5 ct -> 11 ct (llround half away).
    v2_das::H2ExposureInputs ex{};
    ex.target_bid_usd = o.target_bid_usd; ex.target_ask_usd = o.target_ask_usd; ex.lmax_usd = o.lmax_usd;
    ex.ref_price = 0.01; ex.ct_val = 10.0; ex.upc = 1e7; ex.exposure_ceiling_usd = 12.0;
    ex.exposure_headroom_frac = 0.30; ex.min_ct = 1; ex.lot = 1;
    auto eo = v2_das::exposure_clips_h2(c, ex);
    assert(eo.valid && eo.exposure_l0_ct == 84 && eo.l0_ct == 84 && eo.exposure_bound);
    assert(near(eo.l0_usd, 8.4));
    assert(eo.target_bid_ct == 11 && eo.target_ask_ct == 11);
    assert(eo.clip_bid_ct == 11 && eo.clip_ask_ct == 11 && eo.room_bid_ct == 84 && eo.room_ask_ct == 84);
    // UP-like: E=77.4, headroom .30 -> E_eff 54.18; ref .25, ctVal 10 -> 21 ct room. Dmin=1000, m=.707 -> Lmax_pre=21.2<54.18
    // so m_eff = m (.7071); Lmax_raw=.03*1000*.7071=21.21; lmax_ct=floor(21.21/2.5)=8; l0=8; l0_usd=20; target=20/12.
    auto u = h2b_config();
    u.exposure_ceiling_usd = 77.4; u.target_k = 12.0;
    v2_das::H2StateInputs ui{};
    ui.bid_depth_raw_usd = 1000; ui.ask_depth_raw_usd = 1000;
    ui.bid_depth_robust_usd = 1000; ui.ask_depth_robust_usd = 1000;
    ui.turnover_usd = 1414.2; ui.depth_warm = true; // R=.7071 -> m=.8409; Lmax_pre=.03*1000*.8409=25.23<54.18
    ui.exposure_ceiling_usd = 77.4; ui.exposure_headroom_frac = 0.30; ui.ref_price = 0.25; ui.ct_val = 10.0;
    ui.upc = 1e7; ui.target_k = 12.0;
    auto uo = v2_das::evaluate_h2(u, ui);
    assert(uo.valid && uo.h2b && !uo.room_bound_turnover);
    const double m_u = std::pow(1414.2 / 2000.0, 0.5); // .8409
    assert(near(uo.multiplier, m_u, 1e-6));
    assert(near(uo.lmax_raw_usd, 0.03 * 1000.0 * m_u, 1e-6));
    v2_das::H2ExposureInputs ux{};
    ux.target_bid_usd = uo.target_bid_usd; ux.target_ask_usd = uo.target_ask_usd; ux.lmax_usd = uo.lmax_usd;
    ux.ref_price = 0.25; ux.ct_val = 10.0; ux.upc = 1e7; ux.exposure_ceiling_usd = 77.4;
    ux.exposure_headroom_frac = 0.30; ux.min_ct = 1; ux.lot = 1;
    auto ue = v2_das::exposure_clips_h2(u, ux);
    assert(ue.valid && ue.exposure_l0_ct == 21);
    const int64_t expect_lmax_ct = static_cast<int64_t>(std::floor(uo.lmax_usd / 2.5 + 1e-9));
    assert(ue.lmax_ct == expect_lmax_ct && ue.l0_ct == expect_lmax_ct && !ue.exposure_bound);
    assert(ue.target_bid_ct == static_cast<int64_t>(std::llround((ue.l0_usd / 12.0) / 2.5)));
    // H2b needs target_k > 0 and the room-binding m_eff rule needs E/P/ctVal: without them it is not ready / m_eff=m.
    auto bad = h2b_config(); bad.target_k = 0.0;
    assert(!bad.h2_ready());
    // H2b with target_k, E, headroom: must still respect the hard exposure room (l0 <= floor(0.70E/(P*ctVal))).
    assert(ue.l0_ct <= 21);
}

void test_h2c_floor_and_drop_cap()
{
    // H2c-1F: UP-like E=77.4, headroom .30 -> E_eff 54.18; floor 0.80 -> 43.344; Dmin=400, m=1 -> Lmax_raw=max(28,43.344).
    auto c = h2b_config();
    c.exposure_ceiling_usd = 77.4; c.target_k = 12.0;
    c.h2b_floor_frac = 0.80; c.h2b_drop_cap_frac = 0.0;
    assert(c.h2_ready());
    v2_das::H2StateInputs in{};
    in.bid_depth_raw_usd = 400; in.ask_depth_raw_usd = 400;
    in.bid_depth_robust_usd = 400; in.ask_depth_robust_usd = 400;
    in.turnover_usd = 10000; in.depth_warm = true; // R=10000/800=12.5 -> m=1
    in.exposure_ceiling_usd = 77.4; in.exposure_headroom_frac = 0.30; in.ref_price = 0.25; in.ct_val = 10.0;
    in.upc = 1e7; in.target_k = 12.0;
    auto o = v2_das::evaluate_h2(c, in);
    assert(o.valid && o.h2b && near(o.multiplier, 1.0));
    assert(near(o.floor_usd, 0.80 * 54.18, 1e-6) && near(o.lmax_raw_usd, 0.80 * 54.18, 1e-6));
    assert(near(o.lmax_usd, 0.80 * 54.18, 1e-6) && !o.drop_cap_applied);
    // H2c-2C: 60 s drop cap. prev L_max after a 1%/s fall for 60 s = 54.18*0.99^60 = 29.6; raw now 21 (Dmin=300);
    // rolling 60 s max = 54.18 -> floor_cap = 0.75*54.18 = 40.635; rate-limited 29.3 is raised to 40.635.
    auto d = h2b_config();
    d.exposure_ceiling_usd = 77.4; d.target_k = 12.0; d.h2b_floor_frac = 0.0; d.h2b_drop_cap_frac = 0.25;
    v2_das::H2StateInputs di{};
    di.bid_depth_raw_usd = 300; di.ask_depth_raw_usd = 300;
    di.bid_depth_robust_usd = 300; di.ask_depth_robust_usd = 300;
    di.turnover_usd = 10000; di.depth_warm = true;
    di.exposure_ceiling_usd = 77.4; di.exposure_headroom_frac = 0.30; di.ref_price = 0.25; di.ct_val = 10.0;
    di.upc = 1e7; di.target_k = 12.0;
    di.prev_lmax_usd = 54.18 * std::pow(0.99, 60.0);
    di.dt_s = 1.0;
    di.rolling_lmax_max60_usd = 54.18;
    auto od = v2_das::evaluate_h2(d, di);
    assert(od.valid && od.h2b && od.drop_cap_applied);
    assert(near(od.lmax_usd, 0.75 * 54.18, 1e-6));
    // The floor does not affect AIXBT: floor .80*8.4=6.72 < room 8.4, Lmax_depth huge -> room still binds.
    auto a = h2b_config();
    a.exposure_ceiling_usd = 12.0; a.target_k = 8.0; a.h2b_floor_frac = 0.80;
    v2_das::H2StateInputs ai{};
    ai.bid_depth_raw_usd = 5000; ai.ask_depth_raw_usd = 5000;
    ai.bid_depth_robust_usd = 5000; ai.ask_depth_robust_usd = 5000;
    ai.turnover_usd = 10000; ai.depth_warm = true;
    ai.exposure_ceiling_usd = 12.0; ai.exposure_headroom_frac = 0.30; ai.ref_price = 0.01; ai.ct_val = 10.0;
    ai.upc = 1e7; ai.target_k = 8.0;
    auto ao = v2_das::evaluate_h2(a, ai);
    assert(ao.valid && near(ao.floor_usd, 0.80 * 8.4, 1e-6) && ao.lmax_usd > 100.0);
    // H2c flags require H2b; a zero-flag config is H2b-identical (validated in app_config; h2_ready covers ranges).
    auto z = h2b_config(); z.h2b_floor_frac = 0.0; z.h2b_drop_cap_frac = 0.0;
    assert(z.h2_ready());
}

} // namespace

int main()
{
    test_defaults_off();
    test_prototype_point_and_turnover();
    test_global_floors_caps_and_sides();
    test_continuity_and_monotonicity();
    test_invalid_and_custom_config();
    test_h2_dimensionless_and_rate();
    test_h2_exposure_room();
    test_h2b_turnover_room_and_target();
    test_h2c_floor_and_drop_cap();
    std::printf("v2_das_test: ok\n");
    return 0;
}
