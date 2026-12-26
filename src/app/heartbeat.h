#pragma once

#include <cstddef>
#include <cstdint>
#include <sstream>
#include <string>

// The live session's one periodic line: what the engine is doing right now, in one line a reader can hold.
//
// The failure this answers was measured on 2026-12-02 (the NES window): one order whose cancel was never
// answered froze quoting for 65 minutes, and nothing in the log said so -- `cancel_count=22081` read like a
// storm, and the end-of-run lines only arrived after the window. The heartbeat prints while the session
// runs, so the last line before an operator looks at the journal is the state, not a reconstruction of it.
//
// It is off in every replay and on in a live session, decided by the caller from the one mode fact the run
// already has (`AppMode::WebSocket`); a replay must stay byte-identical, so nothing here is printed when the
// session is not live. The values are the strategy's and the pipeline's existing counters -- no new statistic
// is kept -- and the state is derived from facts the engine already holds:
//
//   warmup        no market event has arrived yet (the session has nothing to quote from), or the active_l2 maker is
//                 still in its trade/view warmup (`strategy_warming`: it has not yet seen its warmup trades/views or
//                 the configured view-clock bound), so it is emitting no orders (2026-12-26, P3 DNA 0-order diagnosis)
//   blocked       the risk path has stopped new orders: the strategy's own risk pause, or the pipeline's latched
//                 kill switch (`risk_paused` and `kill_switch` say which)
//   refusing      ten or more adapter refusals between two beats while the seat is active and neither risk-paused
//                 nor kill-switched; an adapter refusal storm is not a risk halt
//   adapter_cap   the adapter's local session order cap is spent and has latched: opening orders are stopped for the
//                 rest of the process, the position is held, and only a restart re-arms the budget
//   paused        a working order's cancel is outstanding, so the next quote waits behind it
//   quoting       none of the above: the engine is placing and refreshing quotes
//
// `quote_age_ms` is the age of the last order that actually reached the wire (the adapter's `orders_sent`, or the
// pipeline's submission count where no live adapter exists), or the time since the session began while nothing has
// been sent. It is what turns "nothing happened" into "nothing happened for 3,900,000 ms"; an adapter refusal does
// not reset it, because a refused order was never a quote.

struct HeartbeatTick
{
    // The facts the state is derived from, read from the objects that own them.
    bool market_event_seen{false};
    bool risk_paused{false};
    // The pipeline's latched kill switch, kept apart from the strategy's risk pause so a silent line can say which.
    bool kill_switch{false};
    // The old single "new orders are stopped" word, kept for existing callers; the state derivation below also
    // consults `risk_paused` and `kill_switch` directly.
    bool blocked{false};
    // The active_l2 warmup: true while the strategy is still gathering its warmup trades/views and therefore emits
    // no orders; `heartbeat_state_of` reports `Warmup` for it even when market events have arrived. The counters say
    // how far it got (e.g. trades=3/16, views=2/2) so a warming seat can never read as `quoting, orders_sent=0`.
    bool strategy_warming{false};
    std::uint64_t warmup_trades_seen{0};
    std::uint64_t warmup_trades_needed{0};
    std::uint64_t warmup_views_seen{0};
    std::uint64_t warmup_views_needed{0};
    // The adapter's local session order cap is spent: the terminal latch that stops opening orders until a restart.
    bool adapter_cap{false};
    // Working orders whose cancel the strategy asked for and whose end it is still waiting on. A resting quote
    // on its own is not a pause: it is the quote. This is the wait that a stalled cancel turns into a freeze.
    std::size_t pending_cancel_orders{0};
    // The strategy's existing counters, the same ones `[STRATEGY_METRICS]` prints.
    std::uint64_t risk_pause_count{0};
    std::uint64_t fill_count{0};
    std::int64_t position{0};
    // The pipeline's existing submission count, read here so the quote's age can be tracked without calling
    // `summary()`, which copies the whole run's accounting.
    std::uint64_t submitted_orders{0};
    // The session's own state, so the line cannot say `quoting` through a scheduled STANDBY or a HALTED latch
    // (2026-12-11 audit): the regime name the runtime JSON carries and the session's lock latch.
    std::string regime{"active"};
    bool halted{false};
    // The adapter's cumulative refusals; a storm between two beats is not a quoting session, and the number itself is
    // what an operator needs when the venue is refusing without a fill.
    std::uint64_t refused_by_adapter{0};
    // The refusals between the previous beat and this one: the storm is the delta, not the cumulative count, and the
    // cumulative count alone read as if a frozen risk pause explained a growing cap loop (2026-12-18).
    std::uint64_t refused_delta{0};
    // The live adapter's successful sends and its session order budget: the two numbers that show how near the latch
    // was before it fired, and why a latch at exactly `max_orders` can read `refused_delta=0`.
    std::uint64_t orders_sent{0};
    std::uint64_t max_orders{0};
    // The adapter's rate-bound refusals, apart from the session cap and the other adapter refusals: the `[VENUE]` line
    // carries `rate_limited` only at process end, so a scheduled ACTIVE->STANDBY close had no process-end line and the
    // daily report's `adapter_rate_limited` clause was `n/a` for the normal shape. These travel on the beat so that a
    // standby close can be stamped from the run's own counters: cumulative since process start, the delta since the
    // previous beat, and the configured windows the allowance formula reads (`venue_orders_per_second` is the adapter's
    // rolling window; `risk_orders_per_second`/`risk_order_burst` are the local risk bucket's refill and burst). The
    // state derivation above still reads only `refused_delta`; these fields change no admission or state.
    std::uint64_t venue_rate_limited{0};
    std::uint64_t venue_rate_limited_delta{0};
    std::uint64_t venue_orders_per_second{0};
    double risk_orders_per_second{0.0};
    std::uint64_t risk_order_burst{0};
};

// The refusal count in one 60 s beat that separates a refusal storm from ordinary re-quoting; the same threshold the
// 2026-12-11 audit used when the storm was folded into `blocked`.
inline constexpr std::uint64_t kHeartbeatRefusalStorm = 10;

enum class HeartbeatState
{
    Quoting,
    Paused,
    Warmup,
    Blocked,
    Refusing,
    AdapterCap,
    Standby,
    Halted
};

inline const char* heartbeat_state_name(HeartbeatState state)
{
    switch (state)
    {
        case HeartbeatState::Quoting:
            return "quoting";
        case HeartbeatState::Paused:
            return "paused";
        case HeartbeatState::Warmup:
            return "warmup";
        case HeartbeatState::Blocked:
            return "blocked";
        case HeartbeatState::Refusing:
            return "refusing";
        case HeartbeatState::AdapterCap:
            return "adapter_cap";
        case HeartbeatState::Standby:
            return "standby";
        case HeartbeatState::Halted:
            return "halted";
    }
    return "quoting";
}

// The first true fact wins: a session that has not seen the market cannot be said to be paused or quoting.
inline HeartbeatState heartbeat_state_of(const HeartbeatTick& tick)
{
    // The session's own state comes first: a seat in a scheduled STANDBY or behind the day's HALTED lock is not
    // quoting, whatever the strategy's counters say (2026-12-11 audit). The adapter cap latch is a session-wide halt
    // that outranks a scheduled STANDBY: a latched seat is silently quoting nothing at ACTIVE rows too, and the line
    // has to say why (2026-12-18).
    if (tick.halted) return HeartbeatState::Halted;
    if (tick.adapter_cap) return HeartbeatState::AdapterCap;
    if (tick.regime == "standby") return HeartbeatState::Standby;
    if (!tick.market_event_seen) return HeartbeatState::Warmup;
    // A warming strategy is emitting nothing even though the market is arriving: `Warmup` outranks `quoting`, a
    // pending cancel and the refusal storm (it has no orders to cancel and cannot refuse) -- 2026-12-26, the P3 DNA
    // 0-order diagnosis, where a 17-23 minute warmup read as `state=quoting, orders_sent=0`.
    if (tick.strategy_warming) return HeartbeatState::Warmup;
    if (tick.blocked || tick.risk_paused || tick.kill_switch) return HeartbeatState::Blocked;
    // A refusal storm is not a risk halt: the risk pause and the kill switch are `blocked`, an adapter refusing the
    // orders while the seat is active is `refusing` (2026-12-18: the two shared one word and a frozen risk_pause
    // counter read as if it explained the state).
    if (tick.refused_delta >= kHeartbeatRefusalStorm) return HeartbeatState::Refusing;
    if (tick.pending_cancel_orders > 0) return HeartbeatState::Paused;
    return HeartbeatState::Quoting;
}

inline std::string format_heartbeat(const HeartbeatTick& tick, std::uint64_t quote_age_ms)
{
    std::ostringstream stream;
    stream << "[HEARTBEAT] state=" << heartbeat_state_name(heartbeat_state_of(tick))
           << " quote_age_ms=" << quote_age_ms << " risk_pause=" << tick.risk_pause_count
           << " position=" << tick.position << " fills=" << tick.fill_count
           << " regime=" << tick.regime << " refused_by_adapter=" << tick.refused_by_adapter
           << " refused_delta=" << tick.refused_delta << " risk_paused=" << (tick.risk_paused ? 1 : 0)
           << " kill_switch=" << (tick.kill_switch || tick.blocked ? 1 : 0) << " orders_sent=" << tick.orders_sent
           << " max_orders=" << tick.max_orders
           // Appended, so every field above keeps its place and an older reader still finds it where it was.
           << " venue_rate_limited=" << tick.venue_rate_limited
           << " venue_rate_limited_delta=" << tick.venue_rate_limited_delta
           << " venue_orders_per_second=" << tick.venue_orders_per_second
           << " risk_orders_per_second=" << tick.risk_orders_per_second
           << " risk_order_burst=" << tick.risk_order_burst
           // Appended (2026-12-26): the active_l2 warmup's progress, so a warming seat reads
           // `state=warmup ... strategy_warming=1 warmup_trades=3/16 warmup_views=2/2` rather than
           // `quoting, orders_sent=0`; default-off/other strategies print `strategy_warming=0 warmup_trades=0/0`.
           << " strategy_warming=" << (tick.strategy_warming ? 1 : 0)
           << " warmup_trades=" << tick.warmup_trades_seen << "/" << tick.warmup_trades_needed
           << " warmup_views=" << tick.warmup_views_seen << "/" << tick.warmup_views_needed;
    return stream.str();
}

// The cadence, kept apart from the formatting so a test can drive it with a fake clock instead of a sleep.
// `beat` is called only when `due` says so, and it resets the clock; `observe_quote` is called on every tick
// and records the moment the count of orders that reached the wire moved.
class Heartbeat
{
   public:
    static constexpr std::uint64_t kDefaultIntervalMs = 60'000;

    Heartbeat(bool enabled, std::uint64_t start_ms,
              std::uint64_t interval_ms = kDefaultIntervalMs)
        : enabled_(enabled),
          interval_ms_(interval_ms == 0 ? kDefaultIntervalMs : interval_ms),
          last_emit_ms_(start_ms),
          last_quote_ms_(start_ms)
    {
    }

    bool enabled() const
    {
        return enabled_;
    }

    void observe_quote(std::uint64_t now_ms, std::uint64_t orders_sent)
    {
        if (!enabled_ || orders_sent == last_submitted_orders_) return;
        last_submitted_orders_ = orders_sent;
        last_quote_ms_ = now_ms;
    }

    bool due(std::uint64_t now_ms) const
    {
        return enabled_ && now_ms >= last_emit_ms_ + interval_ms_;
    }

    std::string beat(std::uint64_t now_ms, const HeartbeatTick& tick)
    {
        last_emit_ms_ = now_ms;
        return format_heartbeat(tick, now_ms >= last_quote_ms_ ? now_ms - last_quote_ms_ : 0);
    }

   private:
    bool enabled_{false};
    std::uint64_t interval_ms_{kDefaultIntervalMs};
    std::uint64_t last_emit_ms_{0};
    std::uint64_t last_quote_ms_{0};
    std::uint64_t last_submitted_orders_{0};
};
