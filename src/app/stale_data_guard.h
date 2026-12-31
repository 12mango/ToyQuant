#pragma once

#include <cstdint>

// The live session's stale-data guard: a pure state machine for a market-data silence, with the clock passed in.
//
// The failure it answers is a socket or relay that stops delivering rows while the engine's quotes stay at the venue.
// `max_quote_age` is not this guard: it is the strategy's quote-refresh age in market views (no views, nothing
// refreshes), and `L2Session::last_event_ts_` is the venue's own timestamp of the last event. The guard reads the
// local monotonic clock at the moment the consumer receives an event, and is ticked on the live feed's idle clock
// (100 ms). A gap of `timeout_ms` or more, measured from the last received market event, raises one Trigger; the
// next market event raises one Recovered. A timeout of 0 disables it, and nothing triggers before the first event.
//
// It is deliberately pure and header-only: the caller cancels orders and writes the log line, and a unit test
// drives every boundary with integers instead of sleeping. The replay path never constructs or ticks a guard.
enum class StaleDataAction
{
    None,
    Trigger,
    Recovered
};

class StaleDataGuard
{
   public:
    static constexpr std::uint64_t kDefaultTimeoutMs = 15'000;

    explicit StaleDataGuard(std::uint64_t timeout_ms = kDefaultTimeoutMs) : timeout_ms_(timeout_ms) {}

    std::uint64_t timeout_ms() const { return timeout_ms_; }
    bool enabled() const { return timeout_ms_ > 0; }
    bool paused() const { return paused_; }
    bool has_data() const { return has_data_; }
    std::uint64_t last_data_ms() const { return last_data_ms_; }
    std::uint64_t paused_since_ms() const { return paused_since_ms_; }
    std::uint64_t trigger_count() const { return trigger_count_; }

    // One market event reached the consumer at the local monotonic `now_ms`. Arms the data clock on the first event;
    // while paused this is the recovery, returned exactly once (the next event returns None). A timeout of 0 leaves
    // the guard inert: it neither arms nor recovers.
    StaleDataAction on_event(std::uint64_t now_ms)
    {
        if (!enabled()) return StaleDataAction::None;
        has_data_ = true;
        last_data_ms_ = now_ms;
        if (!paused_) return StaleDataAction::None;
        paused_ = false;
        return StaleDataAction::Recovered;
    }

    // One idle tick at `now_ms`: Trigger once the silence has lasted `timeout_ms` or more (inclusive at the exact
    // boundary), unless no event has been seen yet or the guard is already paused. The trigger does not advance the
    // data clock, so the log line can report the gap from the last event and further idle ticks while paused return
    // None rather than repeat the trigger.
    StaleDataAction on_idle_tick(std::uint64_t now_ms)
    {
        if (!enabled() || !has_data_ || paused_) return StaleDataAction::None;
        if (now_ms < last_data_ms_) return StaleDataAction::None;
        if (now_ms - last_data_ms_ < timeout_ms_) return StaleDataAction::None;
        paused_ = true;
        paused_since_ms_ = now_ms;
        ++trigger_count_;
        return StaleDataAction::Trigger;
    }

    // Age of the last received market event at `now_ms`, or 0 when no event has been seen (or the clock reads
    // backwards). Read before `on_event` on a recovery if the log needs the silence that recovery ended.
    std::uint64_t gap_ms(std::uint64_t now_ms) const
    {
        if (!has_data_ || now_ms < last_data_ms_) return 0;
        return now_ms - last_data_ms_;
    }

    // How long the guard has been paused at `now_ms`; 0 while it is not paused.
    std::uint64_t paused_ms(std::uint64_t now_ms) const
    {
        if (!paused_ || now_ms < paused_since_ms_) return 0;
        return now_ms - paused_since_ms_;
    }

   private:
    std::uint64_t timeout_ms_{kDefaultTimeoutMs};
    std::uint64_t last_data_ms_{0};
    std::uint64_t paused_since_ms_{0};
    std::uint64_t trigger_count_{0};
    bool has_data_{false};
    bool paused_{false};
};
