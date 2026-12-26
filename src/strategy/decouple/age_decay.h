#pragma once

// V2 carry H1 (replay-only, default off): continuous holding-age weighting for passive inventory decay.
//
//   age a = seconds since the current position opened (the strategy owns the clock; 0 while flat)
//   w(a)  = a / (a + tau)                                        in [0, 1)
//   S: both quote targets shift toward the reducing side by  age_decay_skew_bps * w  (bps of fair)
//   Z: adding-side order size scales by  1 - (1 - m_min) * w     (floor at the venue minimum after rounding)
//   O: adding-side target widens by  age_decay_offset_ticks * tick_size * w  (away from fair)
//
// Pure arithmetic only; the strategy gates on position != 0, applies the touch clamps and never takes liquidity.
// Defaults (skew 0, m_min 1, offset 0) are bit-identical to the recorded arithmetic.

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace iteration
{

// Saturation weight w(a) = a / (a + tau); non-positive age or tau gives 0.
inline double age_decay_weight(double age_s, double tau_s)
{
    if (!(age_s > 0.0) || !(tau_s > 0.0) || !std::isfinite(age_s) || !std::isfinite(tau_s)) return 0.0;
    return age_s / (age_s + tau_s);
}

// Adding-side size multiplier: 1 at w = 0, m_min at saturation (m_min is clamped to [0, 1]).
inline double age_decay_add_mult(double w, double m_min)
{
    const double f = std::min(1.0, std::max(0.0, m_min));
    return 1.0 - (1.0 - f) * std::min(1.0, std::max(0.0, w));
}

// Signed total_shift term toward the reducing side: positive for long (both targets lower), negative for short
// (both targets higher); 0 when flat or any input is off. Added to the inventory shift in the quoting arithmetic.
inline double age_decay_skew_usd(double w, double skew_bps, double fair_price, int64_t position)
{
    if (position == 0 || !(w > 0.0) || !(skew_bps > 0.0) || !(fair_price > 0.0) || !std::isfinite(fair_price)) return 0.0;
    return (position > 0 ? 1.0 : -1.0) * (skew_bps / 1e4) * fair_price * std::min(1.0, w);
}

// USD offset for the adding side, always away from fair (positive = further out).
inline double age_decay_offset_usd(double w, double ticks, double tick_size)
{
    if (!(w > 0.0) || !(ticks > 0.0) || !(tick_size > 0.0) || !std::isfinite(tick_size)) return 0.0;
    return ticks * tick_size * std::min(1.0, w);
}

}  // namespace iteration
