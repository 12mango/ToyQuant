#pragma once

#include <algorithm>
#include <cmath>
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

// Experiment D3-dimensionless of the NES signal lab (2026-12-25 late, replay-only, default off): the dimensionless
// post-trough / impact-exhaustion state. Every threshold is a multiple of a horizon-consistent sigma:
//   sigma_rolling = RMS of trailing 15-min 1 s log mid returns * sqrt(900)  (bps; = rv15 * sqrt(15))
//   sigma_local   = RMS of trailing  5-min 1 s log mid returns * sqrt(300)  (bps; = rv5  * sqrt(5))
// on a dense 1 s mid grid built from the strategy's two-sided L2 views (forward-filled across quiet seconds). The armed
// gate is `open_pnl_bps <= -k1*sigma_rolling` and `|pos|/L0 >= deep_ratio` (symmetric by position sign; no absolute
// PnL floor, no crash precondition); the stabilization band B is the origin extremum of the last bounce/pullback of at
// least k_b*sigma_local off the trailing 30-min adverse extremum (long: low, short: high), sticky and updated only by a
// lower/higher bounce; the break is k2*sigma_local beyond B with a 1-tick floor; severity is the break distance in
// sigma_local; the cap decays continuously `cap_frac = clip(1 - (sev-k2)/k3, floor, 1)`; the state unlocks when the
// mid re-enters B or sigma_local < unlock_ratio*sigma_armed. No fixed timer. `k1 <= 0 && budget_usd <= 0` is off and
// the strategy never calls the tracker, so every recorded run stays bit-identical.
//
// D3-Budget (2026-12-25 late, replay-only, default off; one lever over the dim state): when `budget_usd > 0` the
// armed gate becomes `open loss USD >= budget_usd` (the carried position's unrealized loss at its average entry, USD)
// instead of `open_pnl_bps <= -k1*sigma_rolling`; the sigma_rolling *value* is not read by the gate (k1 is ignored).
// Everything else -- the 15-min warm-up (the 900 s window must be full), the band, the break, the continuous cap, the
// slices, the deep gate, the unlock and the symmetry -- is unchanged.
struct DimD3Params
{
    double k1{0.0};                // adverse open-PnL multiple of sigma_rolling; <= 0 = off (ignored when budget_usd > 0)
    double budget_usd{0.0};        // risk-budget armed gate: open loss USD >= budget_usd; 0 = off
    double budget_deep_ratio{0.0}; // budget mode deep gate: |pos|/L0 >= ratio; 0 = no deep gate (primary D3-Budget)
    double k2{1.5};                // break multiple of sigma_local beyond the band
    double k3{2.0};                // cap-decay width in sigma_local after the break
    double floor_frac{0.25};       // L_eff floor as a fraction of L0
    double bounce_k{1.0};          // bounce/pullback that sets the band, in sigma_local
    double unlock_ratio{0.7};      // unlock when sigma_local < ratio * sigma_armed
    double sigma_rolling_s{900.0}; // 15-min horizon
    double sigma_local_s{300.0};   // 5-min horizon
    double band_s{1800.0};         // 30-min adverse-extremum ring
    double deep_ratio{0.5};        // |pos|/L0 deep gate
};

struct DimD3Observation
{
    bool armed{false};
    int side{0};              // +1 long, -1 short
    double severity{0.0};     // break distance in sigma_local
    double cap_frac{1.0};     // L_eff / L0 in [floor_frac, 1]
    double sigma_rolling{0.0};
    double sigma_local{0.0};
    double band{0.0};
    double sigma_armed{0.0};
    double open_loss_usd{0.0};
};

class DimD3Tracker
{
  public:
    DimD3Observation observe(double now_s, double mid, double tick_size, double open_pnl_bps, double pos_ratio,
                             const DimD3Params& p, double open_loss_usd = 0.0)
    {
        DimD3Observation out;
        if ((p.k1 <= 0.0 && p.budget_usd <= 0.0) || mid <= 0.0 || tick_size <= 0.0) return out;
        const int64_t sec = static_cast<int64_t>(std::floor(now_s));
        if (!have_grid_)
        {
            have_grid_ = true;
            last_sec_ = sec;
            last_mid_ = mid;
        }
        else if (sec > last_sec_)
        {
            // Seconds between views are forward-filled with the last mid (r = 0); the current second closes the move.
            const int64_t gap = sec - last_sec_;
            for (int64_t k = 0; k + 1 < gap; ++k) push_r2(0.0, p);
            const double r = std::log(mid / last_mid_) * 1e4;
            push_r2(r * r, p);
            last_sec_ = sec;
            last_mid_ = mid;
            // Re-sum the two windows once per new second: the running-sum subtraction accumulates rounding residue
            // and a quiet window left a tiny positive sigma that bypassed the sigma_local > 0 arm guard.
            double s9 = 0.0;
            for (const double x : r2_900_) s9 += x;
            double s3 = 0.0;
            for (const double x : r2_300_) s3 += x;
            sigma_roll_ = std::sqrt(s9);
            sigma_loc_ = std::sqrt(s3);
        }
        const size_t need_r = static_cast<size_t>(std::max<int64_t>(1, std::llround(p.sigma_rolling_s)));
        const size_t need_l = static_cast<size_t>(std::max<int64_t>(1, std::llround(p.sigma_local_s)));
        const bool ok_r = r2_900_.size() >= need_r;
        const bool ok_l = r2_300_.size() >= need_l;
        const double sr = ok_r ? sigma_roll_ : 0.0;
        const double sl = ok_l ? sigma_loc_ : 0.0;
        out.sigma_rolling = sr;
        out.sigma_local = sl;
        out.open_loss_usd = open_loss_usd;
        // trailing 30-min adverse extremum for each side (monotonic deques)
        while (!low_ring_.empty() && low_ring_.front().first < now_s - p.band_s) low_ring_.pop_front();
        while (!low_ring_.empty() && low_ring_.back().second >= mid) low_ring_.pop_back();
        low_ring_.emplace_back(now_s, mid);
        while (!high_ring_.empty() && high_ring_.front().first < now_s - p.band_s) high_ring_.pop_front();
        while (!high_ring_.empty() && high_ring_.back().second <= mid) high_ring_.pop_back();
        high_ring_.emplace_back(now_s, mid);
        if (ok_l && sl > 0.0)
        {
            const double rl = low_ring_.front().second;
            const double rh = high_ring_.front().second;
            if (mid >= rl * (1.0 + p.bounce_k * sl / 1e4) && (!has_blong_ || rl < blong_))
            {
                blong_ = rl;
                has_blong_ = true;
            }
            if (mid <= rh * (1.0 - p.bounce_k * sl / 1e4) && (!has_bshort_ || rh > bshort_))
            {
                bshort_ = rh;
                has_bshort_ = true;
            }
        }
        if (!armed_)
        {
            // Armed gate. Dim D3: open_pnl_bps <= -k1*sigma_rolling. D3-Budget (budget_usd > 0): open loss USD >=
            // budget_usd; sigma_rolling's value is not read. ok_r (900 s window full) is the shared 15-min warm-up, and
            // sl > 0 keeps an exactly quiet 5-min window from arming with sigma_armed = 0 (vacuous collapse unlock).
            const bool budget_mode = p.budget_usd > 0.0;
            const bool gate_ok = budget_mode ? (open_loss_usd >= p.budget_usd) : (open_pnl_bps <= -p.k1 * sr);
            // D3-Budget primary has NO deep gate: the USD risk budget already scales with position size. The old
            // |pos|/L0 >= 0.5 gate is kept only for the optional secondary arm (budget_deep_ratio=0.5).
            const double deep_req = budget_mode ? p.budget_deep_ratio : p.deep_ratio;
            const bool deep_ok = deep_req <= 0.0 || std::abs(pos_ratio) >= deep_req;
            if (ok_r && ok_l && sl > 0.0 && pos_ratio != 0.0 && deep_ok && gate_ok)
            {
                const int side = pos_ratio > 0.0 ? 1 : -1;
                const bool has_band = side > 0 ? has_blong_ : has_bshort_;
                if (has_band)
                {
                    armed_ = true;
                    side_ = side;
                    sigma_armed_ = sl;
                    band_ = side > 0 ? blong_ : bshort_;
                }
            }
        }
        else
        {
            const bool same_sign = pos_ratio != 0.0 && ((pos_ratio > 0.0) == (side_ > 0));
            const double cur_band = side_ > 0 ? blong_ : bshort_;
            const bool reentered = side_ > 0 ? (mid > cur_band) : (mid < cur_band);
            if (!same_sign || reentered || (ok_l && sl < p.unlock_ratio * sigma_armed_))
            {
                armed_ = false;
                side_ = 0;
                band_ = 0.0;
                sigma_armed_ = 0.0;
            }
            else
            {
                band_ = cur_band;
            }
        }
        out.armed = armed_;
        out.side = side_;
        out.band = band_;
        out.sigma_armed = sigma_armed_;
        if (armed_ && sl > 0.0)
        {
            if (side_ > 0)
            {
                out.severity = std::max(0.0, (band_ - mid) / mid * 1e4 / sl);
                const double brk = band_ - std::max(band_ * p.k2 * sl / 1e4, tick_size);
                if (mid <= brk && out.severity > p.k2)
                    out.cap_frac = std::min(1.0, std::max(p.floor_frac, 1.0 - (out.severity - p.k2) / p.k3));
            }
            else
            {
                out.severity = std::max(0.0, (mid - band_) / mid * 1e4 / sl);
                const double brk = band_ + std::max(band_ * p.k2 * sl / 1e4, tick_size);
                if (mid >= brk && out.severity > p.k2)
                    out.cap_frac = std::min(1.0, std::max(p.floor_frac, 1.0 - (out.severity - p.k2) / p.k3));
            }
        }
        return out;
    }
    void reset()
    {
        have_grid_ = false;
        last_sec_ = 0;
        last_mid_ = 0.0;
        r2_900_.clear();
        r2_300_.clear();
        sigma_roll_ = 0.0;
        sigma_loc_ = 0.0;
        low_ring_.clear();
        high_ring_.clear();
        has_blong_ = false;
        has_bshort_ = false;
        blong_ = 0.0;
        bshort_ = 0.0;
        armed_ = false;
        side_ = 0;
        sigma_armed_ = 0.0;
        band_ = 0.0;
    }
    bool armed() const { return armed_; }
    int side() const { return side_; }
    double band() const { return band_; }
    double sigma_rolling() const { return sigma_roll_; }
    double sigma_local() const { return sigma_loc_; }

  private:
    void push_r2(double r2, const DimD3Params& p)
    {
        r2_900_.push_back(r2);
        const size_t cap900 = static_cast<size_t>(std::max<int64_t>(1, std::llround(p.sigma_rolling_s)));
        while (r2_900_.size() > cap900) r2_900_.pop_front();
        r2_300_.push_back(r2);
        const size_t cap300 = static_cast<size_t>(std::max<int64_t>(1, std::llround(p.sigma_local_s)));
        while (r2_300_.size() > cap300) r2_300_.pop_front();
    }
    bool have_grid_{false};
    int64_t last_sec_{0};
    double last_mid_{0.0};
    std::deque<double> r2_900_;
    std::deque<double> r2_300_;
    double sigma_roll_{0.0};
    double sigma_loc_{0.0};
    std::deque<std::pair<double, double>> low_ring_;
    std::deque<std::pair<double, double>> high_ring_;
    bool has_blong_{false};
    bool has_bshort_{false};
    double blong_{0.0};
    double bshort_{0.0};
    bool armed_{false};
    int side_{0};
    double sigma_armed_{0.0};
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
