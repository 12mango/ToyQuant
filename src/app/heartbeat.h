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
//   warmup   no market event has arrived yet (the session has nothing to quote from)
//   blocked  the risk path has stopped new orders: the strategy's own halt, or the pipeline's latched kill switch
//   paused   a working order's cancel is outstanding, so the next quote waits behind it
//   quoting  none of the above: the engine is placing and refreshing quotes
//
// `quote_age_ms` is the age of the last quote on the steady clock the session loop already runs on, or the
// time since the session began while no order has been sent yet. It is what turns "nothing happened" into
// "nothing happened for 3,900,000 ms".

struct HeartbeatTick
{
    // The three facts the state is derived from, read from the objects that own them.
    bool market_event_seen{false};
    bool risk_paused{false};
    bool blocked{false};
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
};

enum class HeartbeatState
{
    Quoting,
    Paused,
    Warmup,
    Blocked,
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
    // quoting, whatever the strategy's counters say (2026-12-11 audit).
    if (tick.halted) return HeartbeatState::Halted;
    if (tick.regime == "standby") return HeartbeatState::Standby;
    if (!tick.market_event_seen) return HeartbeatState::Warmup;
    if (tick.blocked || tick.risk_paused) return HeartbeatState::Blocked;
    if (tick.pending_cancel_orders > 0) return HeartbeatState::Paused;
    return HeartbeatState::Quoting;
}

inline std::string format_heartbeat(const HeartbeatTick& tick, std::uint64_t quote_age_ms)
{
    std::ostringstream stream;
    stream << "[HEARTBEAT] state=" << heartbeat_state_name(heartbeat_state_of(tick))
           << " quote_age_ms=" << quote_age_ms << " risk_pause=" << tick.risk_pause_count
           << " position=" << tick.position << " fills=" << tick.fill_count
           << " regime=" << tick.regime << " refused_by_adapter=" << tick.refused_by_adapter;
    return stream.str();
}

// The cadence, kept apart from the formatting so a test can drive it with a fake clock instead of a sleep.
// `beat` is called only when `due` says so, and it resets the clock; `observe_quote` is called on every tick
// and records the moment the pipeline's submission count moved.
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

    void observe_quote(std::uint64_t now_ms, std::uint64_t submitted_orders)
    {
        if (!enabled_ || submitted_orders == last_submitted_orders_) return;
        last_submitted_orders_ = submitted_orders;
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
