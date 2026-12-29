#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <deque>
#include <utility>

#include "strategy/decouple/quoting_core.h"

/*
-------------------------------------------
 Engine-decouple layer 3: RiskGuardrails
-------------------------------------------

The engine-internal risk state machine: the jump detector and its cooldown/directional freezes, the speed halt
(pause_ticks / pause_bps), and the pure risk arithmetic the strategy reads (L5 EV/silent, I3 dyn scale/contracts).
Host-level gates (calendar_gate, blackout_gate, gate_patrol, reject_guard) stay OUTSIDE the engine; reduce-only and
wind-down are the session/EOD layer.  The kill switch and the risk-pause counter stay in the base/strategy for now
(Phase C moves the remaining cold mechanisms behind the plugin seam).

One-way dependency: QuotingCore (L5 EV uses E[AS]) and MarketState & Clocks.  No order book, no base class, no
logging: the strategy passes (bid, ask, ts, clock units) and receives state.  The jump/pause state machine is moved
verbatim from ActiveL2MarketMaker (2026-12-23, branch `refactor/engine-decouple`): same arithmetic, same comparison
order, same reset semantics (reporting counters and last_jump_ts survive a view reset), same pause counters.
*/
namespace decouple::risk
{
inline constexpr double kDynBudgetVolRefBps = 25.94;  // sigma_ref, bps/sqrt(min), 31d cut-grid rv15 p50
inline constexpr double kDynBudgetLo = 0.25;
inline constexpr double kDynBudgetHi = 2.0;
inline constexpr double kDefaultCaptureTicks = 3.0;  // draft anchor; measured 2.962 on 12-19
// The floor of the tick-scaled jump threshold in bps: the first of the two bounds `max(20, K * tick_bps)` carries.
inline constexpr double kJumpFloorBps = 20.0;

// I2: the L5 per-fill EV in bps (capture*tick - fee - E[AS]).
inline double l5_ev_bps(double tick_bps, double capture_ticks, double q_contracts = 0.0)
{
    return capture_ticks * tick_bps - quoting::kFeeMakerBps - quoting::e_as_bps(tick_bps, q_contracts);
}

// I2: silent while EV <= margin.  With the default margin 0 this is EV <= 0, restored at EV > 0.
inline bool l5_silent(double ev_bps, double margin_bps)
{
    return ev_bps <= margin_bps;
}

// I3: s = clip(sigma_ref / rv15, lo, hi), both in bps/sqrt(min); 1.0 when rv15 is not warm yet (no change).
inline double dyn_scale_from_rv15(double rv15_bps_min, double ref_bps_min, double lo, double hi)
{
    if (!(rv15_bps_min > 0.0) || !(ref_bps_min > 0.0)) return 1.0;
    return std::min(std::max(ref_bps_min / rv15_bps_min, lo), hi);
}

// I3: round a contract count (half away from zero), clamp to [1, l0]; never above l0.
inline int64_t dyn_contracts(int64_t base_contracts, double s)
{
    if (base_contracts <= 0) return base_contracts;
    const int64_t rounded = static_cast<int64_t>(std::llround(static_cast<double>(base_contracts) * s));
    return std::min(base_contracts, std::max<int64_t>(1, rounded));
}

// The effective threshold of the tick-scaled jump ruler for one view's mid.  A non-positive tick size or mid has no
// computable ruler and returns a negative sentinel, which neither update() nor range_active() treats as a trigger
// (both require a positive threshold before comparing): invalid data cannot arm a jump.
inline double jump_threshold_bps(double jump_bps_per_tick, double tick_size, double mid)
{
    if (!(jump_bps_per_tick > 0.0) || !(tick_size > 0.0) || !(mid > 0.0)) return -1.0;
    return std::max(kJumpFloorBps, jump_bps_per_tick * tick_size / mid * 1.0e4);
}

// The speed halt: a tick speed is a price speed once the instrument is known; exactly one of the two rulers is live
// (the parser accepts one flag, the other threshold stays at its default of 0). The replay-only floor
// (--pause-floor-bps) is a third term under the *tick* ruler only: with it the halt fires when the tick speed crosses
// its tick threshold OR the price speed crosses the floor, i.e. max(pause_ticks_per_second * tick_bps, floor) bps/s.
// A coarse-tick instrument keeps its larger tick threshold; a fine-tick one whose tick threshold is under the floor
// halts at the floor instead of on ordinary noise. 0 leaves the tick ruler alone (every recorded run).
inline bool halted_by_speed(double pause_bps_per_second, double pause_ticks_per_second, double pause_floor_bps,
                            double volatility_ticks, double tick_size, double last_mid)
{
    if (pause_bps_per_second > 0.0 && last_mid > 0.0 && tick_size > 0.0)
    {
        const double speed_bps = volatility_ticks * tick_size / last_mid * 1.0e4;
        return speed_bps >= pause_bps_per_second;
    }
    if (pause_floor_bps > 0.0 && last_mid > 0.0 && tick_size > 0.0)
    {
        // max(ticks/s at the mid, floor) bps/s: the halt fires at the larger of the two thresholds, i.e. the tick
        // count must be reached AND the price speed must reach the floor (so the floor can only raise a threshold
        // whose tick form is under it, never lower a coarse-tick one).
        const double speed_bps = volatility_ticks * tick_size / last_mid * 1.0e4;
        return volatility_ticks >= pause_ticks_per_second && speed_bps >= pause_floor_bps;
    }
    return volatility_ticks >= pause_ticks_per_second;
}

// The jump/pause configuration the state machine reads for one view (the strategy's config fields, flattened).
struct JumpPauseParams
{
    double jump_ticks{0.0};
    double jump_bps{0.0};
    double jump_bps_per_tick{0.0};
    double tick_size{0.0};
    uint64_t jump_window_ms{0};
    uint64_t jump_cooldown_ms{0};
    bool jump_directional{false};
    bool jump_safe_reprice{false};
};

// The engine-internal jump/pause state: samples in the window, the last window's range/mid, the cooldown clocks and
// the trigger counter.  A reset clears the window and the freeze/cooldown state; reporting counters and the drift
// clock (last_jump_ts) survive it, exactly as the strategy's reset did.
struct JumpPauseState
{
    std::deque<std::pair<uint64_t, double>> samples;
    uint64_t last_jump_ts{0};
    uint64_t bid_cooldown_until{0};
    uint64_t ask_cooldown_until{0};
    uint64_t jump_cooldown_until{0};
    uint64_t jump_pauses{0};
    double range_ticks{0.0};
    double range_bps{0.0};
    double mid{0.0};

    void reset_view()
    {
        samples.clear();
        bid_cooldown_until = 0;
        ask_cooldown_until = 0;
        jump_cooldown_until = 0;
        range_ticks = 0.0;
        range_bps = 0.0;
    }

    // Whether the last window's range is wide enough to be called a jump (the amend's toxicity switch reads this).
    bool range_active(const JumpPauseParams& p) const
    {
        if (p.jump_bps_per_tick > 0.0)
        {
            // The same threshold update() compares against, recomputed from the window's ending mid so the state
            // and the pause trigger agree on one view's ruler.
            const double threshold = jump_threshold_bps(p.jump_bps_per_tick, p.tick_size, mid);
            return threshold > 0.0 && range_bps >= threshold;
        }
        if (p.jump_bps > 0.0) return range_bps >= p.jump_bps;
        return p.jump_ticks > 0.0 && range_ticks >= p.jump_ticks;
    }

    // The directional shield's state per side: a freeze armed by a downward jump covers only the bid, and the ask keeps
    // quoting (and vice versa). Both can be armed at once in a violent two-way tape, which is why there are two clocks.
    bool side_frozen(bool jump_directional, bool is_buy, uint64_t ts) const
    {
        if (!jump_directional || ts == 0) return false;
        return is_buy ? ts < bid_cooldown_until : ts < ask_cooldown_until;
    }

    // The cooldown half of should_pause: a quote during the sweep is the fill the rule exists to refuse, so the pause
    // holds until the window it was armed for has passed.  The speed halt is ORed by the caller.
    bool paused(uint64_t ts) const
    {
        return ts > 0 && ts < jump_cooldown_until;
    }

    // The jump detector: how far the mid travelled inside the last jump_window_ms.  The caller has already applied the
    // window/ruler/ts and bid/ask/tick guards and converted ts to clock units (clock_units_per_second); `request_refresh`
    // is set when the directional safe-reprice asks the strategy for a full refresh on this arming view.
    void update(const JumpPauseParams& p, double bid_price, double ask_price, uint64_t ts, uint64_t units,
                bool& request_refresh)
    {
        request_refresh = false;
        samples.emplace_back(ts, (bid_price + ask_price) / 2.0);
        const uint64_t window = p.jump_window_ms * units / 1'000ULL;
        while (!samples.empty() && ts - samples.front().first > window)
            samples.pop_front();
        // A bound on memory rather than on the rule: a window of tens of milliseconds holds a few samples, and this
        // only matters for a feed whose timestamps collapse.
        while (samples.size() > 256) samples.pop_front();
        double low = samples.front().second;
        double high = low;
        for (const auto& sample : samples)
        {
            low = std::min(low, sample.second);
            high = std::max(high, sample.second);
        }
        range_ticks = (high - low) / p.tick_size;
        const double mid_now = (bid_price + ask_price) / 2.0;
        mid = mid_now;
        range_bps = mid_now > 0.0 ? (high - low) / mid_now * 1.0e4 : 0.0;
        bool triggered = false;
        if (p.jump_bps_per_tick > 0.0)
        {
            const double threshold = jump_threshold_bps(p.jump_bps_per_tick, p.tick_size, mid_now);
            triggered = threshold > 0.0 && range_bps >= threshold;
        }
        else if (p.jump_bps > 0.0)
            triggered = range_bps >= p.jump_bps;
        else
            triggered = range_ticks >= p.jump_ticks;
        if (!triggered) return;
        // The state machine's drift clock: a trigger on either side opens the frozen 30 s window the base's
        // state-routed exit reads; it is recorded before the cooldown branches so a zero-cooldown detector still arms it.
        last_jump_ts = ts;
        // Without a cooldown the detector is a state rather than a pull: the toxicity switch reads the range and keeps
        // the quotes up, and the pause is what a cooldown asks for.
        if (p.jump_cooldown_ms == 0) return;
        const uint64_t until = ts + p.jump_cooldown_ms * units / 1'000ULL;
        if (p.jump_directional)
        {
            // The direction is the window's net move: the mid below where the window opened is a downward sweep (the
            // bid was hit), above is an upward one. Each side has its own freeze clock, so a down-then-up tape arms the
            // bid and then the ask instead of one overwriting the other.
            const bool downward = mid_now < samples.front().second;
            // The safe-side re-price: only on the view that arms the side (a freeze that was already standing does not
            // re-price again), force the base's next quote build to replace both resting sides.
            if (p.jump_safe_reprice && !side_frozen(true, downward, ts)) request_refresh = true;
            if (downward)
                bid_cooldown_until = std::max(bid_cooldown_until, until);
            else
                ask_cooldown_until = std::max(ask_cooldown_until, until);
            ++jump_pauses;
            return;
        }
        if (until > jump_cooldown_until)
        {
            jump_cooldown_until = until;
            ++jump_pauses;
        }
    }
};
}  // namespace decouple::risk
