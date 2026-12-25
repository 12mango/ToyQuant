#pragma once

#include <algorithm>
#include <cstdint>
#include <deque>
#include <utility>

#include "common/market_event.h"
#include "orderbook/l2_market_view.h"
#include "strategy/decouple/market_state.h"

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
    // NES signal-lab Experiment A (2026-12-24): the sliding-window signed trade-flow imbalance plugin. A switch of its
    // own so the hot trade/view callbacks run no work and allocate nothing while the plugin is off; `any()` includes
    // it so callers that ask "is any cold plugin on?" stay complete.
    bool flow_imbalance{false};

    [[nodiscard]] bool any() const
    {
        return depth_depletion || markout_cover || own_share_cap || dyn_budget || edge_cover || wind_down || max_hold ||
               flow_imbalance;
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

// Experiment A of the NES signal lab (2026-12-24, replay-only, default off): a local sliding-window signed trade-flow
// imbalance, with an optional 500 ms top-five depth-drop confirmation, drives a one-sided action on the side the flow
// is hitting. Buyers lifting the book arm the ask (the side they lift) and sellers hitting it arm the bid; the other
// side keeps its resting queue and its new quotes. The imbalance is the quantity-weighted signed trade share over
// `window_ms`, I = (Q_buy - Q_sell) / (Q_buy + Q_sell), read from the venue's own aggressor side -- unlike the base's
// print-count `trade_imbalance()` and the Hawkes nowcast (exponential decay, tau 1-3 s), the window is time-bounded.
// The `enter`/`exit` band and the optional `hold_ms` keep a flow hovering at the threshold from churning the side off
// and on. The optional depth component is a trigger confirmation only (the standalone #4 stays `DepthDepletionPlugin`,
// unchanged): `depth_and` false arms on flow OR depth, true only on both. The caller applies the side-specific cancel
// and the optional widen (`widen_ticks == 0` = cancel/withhold, N > 0 = cancel + re-quote N ticks further out); an
// unarmed side is never touched, and a plugin with window_ms == 0 does no work and changes no order.
struct SignedFlowParams
{
    uint64_t window_ms{0};    // sliding trade-flow window; 0 leaves the plugin off (the bit-identical default)
    double enter{0.0};        // |I| at or above which the hit side arms
    double exit{0.0};         // |I| at or below which a latched side releases (0 = no hysteresis: release below enter)
    double widen_ticks{0.0};  // 0 = cancel/withhold the hit side only; >0 = cancel and re-quote this many ticks further
    uint64_t hold_ms{0};      // minimum ms a latched side stays latched after arming (0 = none)
    double depth_pct{0.0};    // optional top-five depth-drop percentage over the 500 ms window (0 = no depth component)
    bool depth_and{false};    // false = flow OR depth; true = flow AND depth (only read when depth_pct > 0)
};

struct SignedFlowImbalancePlugin
{
    struct FlowTrade
    {
        uint64_t ts{0};
        double signed_qty{0.0};  // +quantity for a buy aggressor, -quantity for a sell aggressor
    };
    std::deque<FlowTrade> trades;
    double buy_qty{0.0};
    double sell_qty{0.0};
    // The 500 ms top-five depth window (the #4's ruler), kept only while a depth component is named.
    std::deque<std::pair<uint64_t, std::pair<uint64_t, uint64_t>>> depth_samples;
    // Per-side toxic latches and their arming clocks. The counters are run observations: reset_view() leaves them alone.
    bool bid_toxic{false};
    bool ask_toxic{false};
    uint64_t bid_armed_ts{0};
    uint64_t ask_armed_ts{0};
    uint64_t triggers_bid{0};
    uint64_t triggers_ask{0};
    uint64_t views_bid{0};
    uint64_t views_ask{0};
    uint64_t views_total{0};

    void reset_view()
    {
        trades.clear();
        buy_qty = 0.0;
        sell_qty = 0.0;
        depth_samples.clear();
        bid_toxic = false;
        ask_toxic = false;
        bid_armed_ts = 0;
        ask_armed_ts = 0;
    }

    // Drop trades at or before `now_ms - window_ms`, keeping the signed sums equal to the deque's contents. The
    // boundary is `ts + window_ms <= now_ms`, so a trade exactly one window old has left the window.
    void trim(uint64_t now_ms, uint64_t window_ms)
    {
        if (now_ms == 0 || window_ms == 0) return;
        while (!trades.empty() && trades.front().ts + window_ms <= now_ms)
        {
            const FlowTrade stale = trades.front();
            trades.pop_front();
            if (stale.signed_qty >= 0.0)
                buy_qty = std::max(0.0, buy_qty - stale.signed_qty);
            else
                sell_qty = std::max(0.0, sell_qty + stale.signed_qty);
        }
    }

    // Every aggressive trade enters the window (signed by its aggressor). The caller runs this only while the switch
    // is on; trimming on the trade's own clock keeps the deque bounded even if views are sparse.
    void on_trade(const MarketTrade& trade, const SignedFlowParams& p)
    {
        if (p.window_ms == 0 || trade.ts == 0) return;
        if (trade.aggressor_side != Side::Buy && trade.aggressor_side != Side::Sell) return;
        const double qty = static_cast<double>(trade.quantity);
        if (trade.aggressor_side == Side::Buy)
        {
            buy_qty += qty;
            trades.push_back({trade.ts, qty});
        }
        else
        {
            sell_qty += qty;
            trades.push_back({trade.ts, -qty});
        }
        trim(trade.ts, p.window_ms);
    }

    [[nodiscard]] double imbalance() const { return decouple::market::flow_imbalance(buy_qty, sell_qty); }
    [[nodiscard]] bool bid_hit() const { return bid_toxic; }
    [[nodiscard]] bool ask_hit() const { return ask_toxic; }

    // One view's latch update. The flow window is trimmed to the view's own clock (so a sparsely viewed book does not
    // carry stale trades), the optional 500 ms top-five drop is measured against the same baseline the #4 uses, and the
    // two components are combined into per-side arm/stay predicates. A latch arms on `arm` and releases when `stay` is
    // false and the optional hold has elapsed; `triggers_*` count arming transitions, `views_*` count latched views.
    void update_view(const L2MarketView& view, const SignedFlowParams& p)
    {
        if (view.ts == 0 || p.window_ms == 0) return;
        ++views_total;
        trim(view.ts, p.window_ms);
        bool depth_bid = false;
        bool depth_ask = false;
        if (p.depth_pct > 0.0)
        {
            depth_samples.emplace_back(view.ts, std::make_pair(view.bid_top5_depth, view.ask_top5_depth));
            while (depth_samples.size() > 1 && view.ts - depth_samples[1].first > 500) depth_samples.pop_front();
            const auto& baseline = depth_samples.front();
            if (baseline.first < view.ts)
            {
                const double threshold = p.depth_pct / 100.0;
                depth_bid =
                    decouple::market::depth_drop_fraction(baseline.second.first, view.bid_top5_depth) >= threshold;
                depth_ask =
                    decouple::market::depth_drop_fraction(baseline.second.second, view.ask_top5_depth) >= threshold;
            }
        }
        const double imb = imbalance();
        const bool bid_flow_arm = imb <= -p.enter;
        const bool ask_flow_arm = imb >= p.enter;
        const bool bid_flow_stay = p.exit > 0.0 ? imb < -p.exit : bid_flow_arm;
        const bool ask_flow_stay = p.exit > 0.0 ? imb > p.exit : ask_flow_arm;
        bool bid_arm = bid_flow_arm;
        bool bid_stay = bid_flow_stay;
        bool ask_arm = ask_flow_arm;
        bool ask_stay = ask_flow_stay;
        if (p.depth_pct > 0.0 && p.depth_and)
        {
            bid_arm = bid_flow_arm && depth_bid;
            bid_stay = bid_flow_stay && depth_bid;
            ask_arm = ask_flow_arm && depth_ask;
            ask_stay = ask_flow_stay && depth_ask;
        }
        else if (p.depth_pct > 0.0)
        {
            bid_arm = bid_flow_arm || depth_bid;
            bid_stay = bid_flow_stay || depth_bid;
            ask_arm = ask_flow_arm || depth_ask;
            ask_stay = ask_flow_stay || depth_ask;
        }
        const auto latch = [&](bool& latched, uint64_t& armed_ts, uint64_t& triggers, bool arm, bool stay)
        {
            const bool held = latched && p.hold_ms > 0 && armed_ts > 0 && view.ts >= armed_ts &&
                              view.ts - armed_ts < p.hold_ms;
            if (!latched)
            {
                if (arm)
                {
                    latched = true;
                    armed_ts = view.ts;
                    ++triggers;
                }
            }
            else if (!stay && !held)
            {
                latched = false;
                armed_ts = 0;
            }
        };
        latch(bid_toxic, bid_armed_ts, triggers_bid, bid_arm, bid_stay);
        latch(ask_toxic, ask_armed_ts, triggers_ask, ask_arm, ask_stay);
        if (bid_toxic) ++views_bid;
        if (ask_toxic) ++views_ask;
    }
};

// Experiment D2 of the NES signal lab (2026-12-24, replay-only, default off): the adverse-excursion taker-cut trigger.
// M3's state machine reads this in addition to rv15/move/retreat; either predicate can arm it (0 disables that
// predicate): the carried position's open PnL is at or below -adverse_bps (a mark-to-market loss of at least
// `adverse_bps`), or the carried episode's adverse mid displacement is at or above `episode_ticks`. Both inputs exist on
// the strategy (`open_pnl_bps()`, `episode_adverse_ticks()`); this pure predicate keeps the new trigger's arithmetic in
// one tested place, and 0/0 leaves every recorded run unchanged.
inline bool adverse_excursion_cut_active(double open_pnl_bps, double adverse_bps, double episode_adverse_ticks,
                                         double episode_ticks)
{
    if (adverse_bps > 0.0 && -open_pnl_bps >= adverse_bps) return true;
    if (episode_ticks > 0.0 && episode_adverse_ticks >= episode_ticks) return true;
    return false;
}

// Experiment D3 of the NES signal lab (2026-12-25, replay-only, default off): the post-trough / impact-exhaustion
// state. M3's latch, adding-side silence, passive walk and reduce-only IOC slice are reused unchanged; when
// `bounce_bps > 0` this state replaces M3's market-state predicate. It cannot arm at a crash trough: it needs a
// crash-level session drawdown, a stabilization low `band` (the origin low of the last bounce of at least
// `bounce_bps` off the trailing running low), and then either a material new low below `band` (the post-trough
// new-low leg: at least K ticks AND at least `break_bps` bps below) or a `deep_bps` displacement below `band` while
// the current mid is in a crash-level drawdown (the deep-displacement leg); both legs also need the carried position
// at or beyond the `adverse_bps` open-PnL floor. Every input is causal: the ring, the session high and `band` read
// only mids at or before the current view. The ring is a monotonic deque, so the running low is O(1) per view;
// `bounce_bps == 0` leaves every recorded run unchanged (the strategy does not call the tracker).
struct PostTroughParams
{
    double bounce_bps{0.0};    // R; 0 = the D3 state is off
    double ring_s{1800.0};     // trailing mid ring for the running low (>= 30 min)
    double low_ticks{2.0};     // K; new-low buffer in ticks
    double break_bps{200.0};   // X; material break below the stabilization low
    double crash_bps{1000.0};  // C; session drawdown for a crash-level low / current mid
    double adverse_bps{500.0}; // F; adverse open-PnL floor for both legs
    double deep_bps{300.0};    // D; deep-displacement break below the stabilization low
};

struct PostTroughObservation
{
    bool market_active{false}; // post-trough new low or deep displacement below the stabilization band
    bool state_active{false};  // market_active and the carried position is at/beyond the adverse floor
};

class PostTroughTracker
{
  public:
    PostTroughObservation observe(double now_s, double mid, double tick_size, double open_pnl_bps,
                                  const PostTroughParams& p)
    {
        PostTroughObservation out;
        if (p.bounce_bps <= 0.0 || mid <= 0.0 || tick_size <= 0.0) return out;
        while (!ring_.empty() && ring_.front().t < now_s - p.ring_s) ring_.pop_front();
        while (!ring_.empty() && ring_.back().m >= mid) ring_.pop_back();
        ring_.push_back({now_s, mid});
        if (!has_high_ || mid > high_)
        {
            high_ = mid;
            has_high_ = true;
        }
        const double running_low = ring_.front().m;
        // A bounce of at least R bps off the trailing running low sets (or lowers) the stabilization band.
        if (mid >= running_low * (1.0 + p.bounce_bps / 1e4))
        {
            if (!has_band_ || running_low < band_)
            {
                band_ = running_low;
                has_band_ = true;
            }
        }
        if (!has_band_ || high_ <= 0.0) return out;
        // (high - x) * 1e4 / high, not (1 - x/high) * 1e4: the latter lands a hair below the exact integer at a
        // 10 % boundary (e.g. 90/100) and would make the crash floor depend on the binary representation.
        const bool crash_low = (high_ - band_) * 1e4 / high_ >= p.crash_bps;
        const bool crash_now = (high_ - mid) * 1e4 / high_ >= p.crash_bps;
        const bool new_low = crash_low && mid <= band_ - p.low_ticks * tick_size &&
                             mid <= band_ * (1.0 - p.break_bps / 1e4);
        const bool deep_disp = crash_now && mid <= band_ * (1.0 - p.deep_bps / 1e4);
        out.market_active = new_low || deep_disp;
        out.state_active = out.market_active && open_pnl_bps <= -p.adverse_bps;
        return out;
    }
    bool has_band() const { return has_band_; }
    double band() const { return band_; }
    double high() const { return high_; }
    void reset()
    {
        ring_.clear();
        has_high_ = false;
        high_ = 0.0;
        has_band_ = false;
        band_ = 0.0;
    }

  private:
    struct Point
    {
        double t;
        double m;
    };
    std::deque<Point> ring_;
    bool has_high_{false};
    double high_{0.0};
    bool has_band_{false};
    double band_{0.0};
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
