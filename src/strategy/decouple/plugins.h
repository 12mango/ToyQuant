#pragma once

#include <algorithm>
#include <cstdint>
#include <deque>
#include <utility>

#include "orderbook/l2_market_view.h"

/*
-------------------------------------------
 Engine-decouple Phase C: cold-mechanism plugins
-------------------------------------------

Cold mechanisms are the ones behind a default-off/neutral switch: depth_depletion, markout_cover, own_share_cap,
dyn_budget, edge_cover, wind_down/reduce_only_exit, max_hold, ...  They stay compiled and switchable (Phase A gives
each `okx_status: cold` + `reopen_conditions`); the seam here is deliberately light:

  * `ColdPluginSwitches` is the one place the strategy asks "is this cold mechanism on?"; the caller wraps each plugin
    call in `if (switch)` (or a plugin's own `needed` predicate), so a disabled mechanism performs no work, allocates
    nothing and takes no virtual call in the hot loop;
  * a plugin is a plain struct of state + free/static-dispatch methods over its inputs (no base-class virtuals, no
    per-view heap allocation when off); a mechanism moves behind its struct one at a time with a unit test in
    `tests/decouple_layers_test.cpp`, and the strategy calls the struct only when enabled;
  * flat YAML profiles are unchanged: every switch is derived from the existing flat keys, no new profile block is
    required, and a profile that does not name a cold key runs exactly the path it ran before the seam existed.

Covered here (Phase C subset): `DepthDepletionPlugin` (the #4 detector, shared 500 ms top-five window, per-side
retreat clocks and arming counters) and `apply_edge_cover_gate` (the edge_cover_ticks + markout_cover gate decision).
The remaining cold mechanisms still live in their original strategy/base methods and are listed in the report's
covered/uncovered table; their pure arithmetic (own_share P1 clip, dyn budget scale/contracts, aging) is already in
the QuotingCore/RiskGuardrails layers.
*/
namespace decouple::plugins
{
// The cold-mechanism switches, derived from the flat profile keys the engine already reads. No new YAML block.
struct ColdPluginSwitches
{
    bool depth_depletion{false};
    bool markout_cover{false};
    bool own_share_cap{false};
    bool dyn_budget{false};
    bool edge_cover{false};
    bool wind_down{false};
    bool max_hold{false};

    [[nodiscard]] bool any() const
    {
        return depth_depletion || markout_cover || own_share_cap || dyn_budget || edge_cover || wind_down || max_hold;
    }

    // The 500 ms top-five window is shared with the ML gate; a disabled #4 still needs it only when the ML gate runs.
    [[nodiscard]] bool depth_window_needed(bool ml_active) const
    {
        return depth_depletion || ml_active;
    }
};

struct DepthDepletionParams
{
    double pct{0.0};
    double ticks{0.0};
    uint64_t ttl_ms{0};
};

// The v2 #4 detector: the top-five depth drop over the 500 ms window, one side at a time. The retreat is the affected
// side only (a bid collapse retreats the bid; the ask is untouched -- the P1 two-sided lesson stands). The latch is the
// retreat's own until-bound; a side re-arms only after its drop has recovered below half the threshold, so a depth
// flickering at the threshold cannot turn into a cancel/place storm against the venue's rate limits.
struct DepthDepletionPlugin
{
    std::deque<std::pair<uint64_t, std::pair<uint64_t, uint64_t>>> samples;
    uint64_t bid_retreat_until{0};
    uint64_t ask_retreat_until{0};
    bool bid_recovered{true};
    bool ask_recovered{true};
    // Reporting counters: reset_view() leaves them alone (they are the run's observations, not view state).
    uint64_t triggers_bid{0};
    uint64_t triggers_ask{0};

    void reset_view()
    {
        samples.clear();
        bid_retreat_until = 0;
        ask_retreat_until = 0;
        bid_recovered = true;
        ask_recovered = true;
    }

    // The 500 ms top-five window the #4 trigger and the ML gate both read. The sample keeping lives here rather than
    // in the #4's method because the model-only arm turns the #4's flags off and still needs the window.  The caller
    // runs this only when `ColdPluginSwitches::depth_window_needed(ml_active)` is true (the old early-out condition).
    void update_window(const L2MarketView& view)
    {
        if (view.ts == 0) return;
        samples.emplace_back(view.ts, std::make_pair(view.bid_top5_depth, view.ask_top5_depth));
        // Keep the last sample at or before the window's start: the drop is measured against it (the study's
        // t - 500 ms ruler), so the trim must not drop it before the comparison.
        while (samples.size() > 1 && view.ts - samples[1].first > 500)
            samples.pop_front();
    }

    void update(const L2MarketView& view, const DepthDepletionParams& p)
    {
        if (p.pct <= 0.0 || p.ticks <= 0.0 || p.ttl_ms == 0 || view.ts == 0 || samples.empty()) return;
        const auto& baseline = samples.front();
        if (baseline.first >= view.ts) return;
        const double threshold = p.pct / 100.0;
        const auto drop = [](uint64_t before, uint64_t now)
        {
            return before > 0 ? (static_cast<double>(before) - static_cast<double>(now)) / static_cast<double>(before)
                              : 0.0;
        };
        const double bid_drop = drop(baseline.second.first, view.bid_top5_depth);
        const double ask_drop = drop(baseline.second.second, view.ask_top5_depth);
        if (bid_drop < threshold * 0.5) bid_recovered = true;
        if (view.ts >= bid_retreat_until && bid_drop >= threshold && bid_recovered)
        {
            bid_retreat_until = view.ts + static_cast<uint64_t>(p.ttl_ms);
            bid_recovered = false;
            // The v2 plan's counter (P0.1): every arming is one observation, so the live canary can compare the
            // retreat's rate with the replay's instead of guessing it from the order stream.
            ++triggers_bid;
        }
        if (ask_drop < threshold * 0.5) ask_recovered = true;
        if (view.ts >= ask_retreat_until && ask_drop >= threshold && ask_recovered)
        {
            ask_retreat_until = view.ts + static_cast<uint64_t>(p.ttl_ms);
            ask_recovered = false;
            ++triggers_ask;
        }
    }
};

// The markout estimate the edge gate reads (the base's markout_estimate_ fields, passed by value).
struct MarkoutCoverEstimate
{
    double buy_far_ticks{0.0};
    double buy_near_ticks{0.0};
    double sell_far_ticks{0.0};
    double sell_near_ticks{0.0};
    uint64_t samples{0};
};

struct EdgeCoverGateParams
{
    double tick_size{0.0};
    double multiplier{1.0};
    double maker_fee_rate{0.0};
    double fee_per_unit{0.0};
    double edge_cover_ticks{0.0};
    bool markout_cover{false};
    uint64_t markout_cover_min_samples{20};
};

struct EdgeCoverGateResult
{
    uint64_t edge_gate_skips{0};
    uint64_t markout_gate_skips{0};
};

// The edge gate: a side is quoted only when the distance it captures covers the fee plus edge_cover_ticks plus the
// measured adverse selection (markout_cover, once enough fills resolved).  Moved verbatim from the base's quote build
// (2026-12-23, Phase C): same fee formula, same far/near bucket, same strict `<` comparison, same skip counters.  The
// caller runs it only when edge_cover_ticks > 0 or markout_cover is on; at both zero the gate is not called.
inline EdgeCoverGateResult apply_edge_cover_gate(const EdgeCoverGateParams& p, const MarkoutCoverEstimate& markout,
                                                 double reference_price, double bid_price, double ask_price,
                                                 uint64_t& buy_quantity, uint64_t& sell_quantity)
{
    EdgeCoverGateResult result;
    const double tick_usd = p.tick_size * (p.multiplier > 0.0 ? p.multiplier : 1.0);
    const double fee_ticks = reference_price > 0.0 && p.tick_size > 0.0
                                 ? p.maker_fee_rate * reference_price / p.tick_size +
                                       (tick_usd > 0.0 ? p.fee_per_unit / tick_usd : 0.0)
                                 : 0.0;
    // A measured markout is a signed number, and the gate only cares about the cost: a distance whose passive fills have
    // been profitable so far needs no cover beyond the fee, and one whose fills have lost money needs the loss covered.
    const auto adverse_ticks_at = [&](double distance_ticks, bool buy)
    {
        const bool far = distance_ticks >= 1.0;
        const double measured = buy ? (far ? markout.buy_far_ticks : markout.buy_near_ticks)
                                    : (far ? markout.sell_far_ticks : markout.sell_near_ticks);
        return std::max(0.0, -measured);
    };
    const double buy_adverse_ticks =
        p.markout_cover && markout.samples >= p.markout_cover_min_samples
            ? adverse_ticks_at((reference_price - bid_price) / p.tick_size, true)
            : 0.0;
    const double sell_adverse_ticks =
        p.markout_cover && markout.samples >= p.markout_cover_min_samples
            ? adverse_ticks_at((ask_price - reference_price) / p.tick_size, false)
            : 0.0;
    const double required_buy_edge_ticks = fee_ticks + p.edge_cover_ticks + buy_adverse_ticks;
    const double required_sell_edge_ticks = fee_ticks + p.edge_cover_ticks + sell_adverse_ticks;
    if (p.edge_cover_ticks > 0.0 || p.markout_cover)
    {
        if ((reference_price - bid_price) / p.tick_size < required_buy_edge_ticks)
        {
            if (buy_quantity > 0) ++result.edge_gate_skips;
            if (buy_quantity > 0 && buy_adverse_ticks > 0.0) ++result.markout_gate_skips;
            buy_quantity = 0;
        }
        if ((ask_price - reference_price) / p.tick_size < required_sell_edge_ticks)
        {
            if (sell_quantity > 0) ++result.edge_gate_skips;
            if (sell_quantity > 0 && sell_adverse_ticks > 0.0) ++result.markout_gate_skips;
            sell_quantity = 0;
        }
    }
    return result;
}
}  // namespace decouple::plugins
