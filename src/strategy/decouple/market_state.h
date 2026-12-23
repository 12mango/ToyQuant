#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

/*
-------------------------------------------
 Engine-decouple layer 1: MarketState & Clocks
-------------------------------------------

The pure market-state arithmetic: tick bps, the aging distance, the diffusion and tick-scaled clock thresholds, the
activity/turnover clock rate and the tick-scaled budget clock rate.  Nothing here places an order; the state the
strategy holds (rolling rv15/sigma_short, activity buckets, depth window) lives above it and is fed by trades/views.

One-way dependency: none (pure functions of tick/mid/distances/rates).  The functions are moved verbatim from
iteration_policy.h (2026-12-23, branch `refactor/engine-decouple`) so expression order, types and every replay stay
bit-exact; iteration_policy.h re-exports the names for the strategy, the unit tests and the design note.
*/
namespace decouple::market
{
inline double tick_bps_at(double tick_size, double price)
{
    return price > 0.0 ? tick_size / price * 1e4 : 0.0;
}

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
// NES signal-lab Experiment A (2026-12-24): the sliding-window signed trade-flow imbalance, (buy - sell) / (buy + sell),
// over the trades inside the window; 0 when the window holds no volume so an empty or invalid window cannot arm a side.
// The signed quantities are the venue's own aggressor side (+quantity for a buy aggressor, -quantity for a sell one),
// which makes this the trade-flow counterpart of the base's print-count `trade_imbalance()`.
inline double flow_imbalance(double buy_qty, double sell_qty)
{
    const double total = buy_qty + sell_qty;
    return total > 0.0 && std::isfinite(total) && std::isfinite(buy_qty) && std::isfinite(sell_qty)
               ? (buy_qty - sell_qty) / total
               : 0.0;
}

// Depth depletion over a window: the fractional fall from the baseline depth to the current depth; 0 without a
// baseline, so a missing earlier sample reads as "no drop", never as a full depletion.
inline double depth_drop_fraction(uint64_t before, uint64_t now)
{
    return before > 0 ? (static_cast<double>(before) - static_cast<double>(now)) / static_cast<double>(before) : 0.0;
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

}  // namespace decouple::market
