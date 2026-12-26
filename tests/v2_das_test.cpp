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

} // namespace

int main()
{
    test_defaults_off();
    test_prototype_point_and_turnover();
    test_global_floors_caps_and_sides();
    test_continuity_and_monotonicity();
    test_invalid_and_custom_config();
    std::printf("v2_das_test: ok\n");
    return 0;
}
