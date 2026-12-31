#include <cassert>
#include <cstdint>

#include "app/stale_data_guard.h"

// A1: the pure stale-data state machine. The clock is an integer parameter, so every boundary is asserted exactly
// rather than slept for; the parser's flag surface is pinned in l2_replay_test and the live [STALE_DATA] lines live
// beside the guard in L2Session::heartbeat_tick.
int main()
{
    using Action = StaleDataAction;

    // Defaults: 15000 ms, enabled, armed by no event, nothing paused, nothing counted.
    {
        StaleDataGuard guard;
        assert(guard.timeout_ms() == 15'000);
        assert(guard.enabled());
        assert(!guard.paused());
        assert(!guard.has_data());
        assert(guard.trigger_count() == 0);
        assert(guard.last_data_ms() == 0);
        assert(guard.gap_ms(1'000'000) == 0);
        assert(guard.paused_ms(1'000'000) == 0);
    }

    // timeout=0 disables the guard: it is inert, never arms and never triggers however long the silence.
    {
        StaleDataGuard guard(0);
        assert(!guard.enabled());
        assert(guard.on_event(1'000) == Action::None);
        assert(guard.on_idle_tick(10'000'000) == Action::None);
        assert(guard.on_idle_tick(20'000'000) == Action::None);
        assert(!guard.has_data());
        assert(!guard.paused());
        assert(guard.trigger_count() == 0);
        assert(guard.last_data_ms() == 0);
        assert(guard.gap_ms(10'000'000) == 0);
        assert(guard.paused_ms(10'000'000) == 0);
        assert(guard.on_event(20'000'000) == Action::None);
        assert(!guard.paused());
    }

    // No trigger until at least one event has been seen: a socket that never delivered a row has no quote to pull,
    // and the guard does not report a silence it never measured.
    {
        StaleDataGuard guard;
        assert(guard.on_idle_tick(0) == Action::None);
        assert(guard.on_idle_tick(10'000'000) == Action::None);
        assert(!guard.paused());
        assert(guard.trigger_count() == 0);
        assert(guard.gap_ms(10'000'000) == 0);
    }

    // The threshold is inclusive at exactly timeout_ms; one millisecond short does not fire.
    {
        StaleDataGuard guard;
        assert(guard.on_event(1'000) == Action::None);
        assert(guard.has_data());
        assert(guard.last_data_ms() == 1'000);
        assert(guard.on_idle_tick(1'000 + 14'999) == Action::None);
        assert(!guard.paused());
        assert(guard.gap_ms(1'000 + 14'999) == 14'999);
        assert(guard.on_idle_tick(1'000 + 15'000) == Action::Trigger);
        assert(guard.paused());
        assert(guard.trigger_count() == 1);
        // The trigger does not advance the data clock, so the gap it reports stays the silence that caused it.
        assert(guard.last_data_ms() == 1'000);
        assert(guard.paused_since_ms() == 16'000);
        assert(guard.gap_ms(16'000) == 15'000);
        assert(guard.paused_ms(16'000) == 0);
    }

    // After the threshold: a later idle tick still triggers once, and a guard whose first event is at 0 arms normally.
    {
        StaleDataGuard guard;
        assert(guard.on_event(10'000) == Action::None);
        assert(guard.on_idle_tick(10'000 + 15'001) == Action::Trigger);
        assert(guard.trigger_count() == 1);
        StaleDataGuard from_zero;
        assert(from_zero.on_event(0) == Action::None);
        assert(from_zero.on_idle_tick(15'000) == Action::Trigger);
        assert(from_zero.paused());
    }

    // Idle ticks while paused return None: no duplicate trigger, and the gap/paused clocks keep moving.
    {
        StaleDataGuard guard;
        assert(guard.on_event(1'000) == Action::None);
        assert(guard.on_idle_tick(16'000) == Action::Trigger);
        assert(guard.on_idle_tick(16'000) == Action::None);
        assert(guard.on_idle_tick(16'100) == Action::None);
        assert(guard.on_idle_tick(60'000) == Action::None);
        assert(guard.paused());
        assert(guard.trigger_count() == 1);
        assert(guard.gap_ms(60'000) == 59'000);
        assert(guard.paused_ms(60'000) == 44'000);
    }

    // Recovery is returned once, on the first event after the trigger. The gap and the paused duration a log line
    // reports are read before that event moves the data clock.
    {
        StaleDataGuard guard;
        assert(guard.on_event(1'000) == Action::None);
        assert(guard.on_idle_tick(16'000) == Action::Trigger);
        const std::uint64_t gap = guard.gap_ms(18'500);
        const std::uint64_t paused_for = guard.paused_ms(18'500);
        assert(gap == 17'500);
        assert(paused_for == 2'500);
        assert(guard.on_event(18'500) == Action::Recovered);
        assert(!guard.paused());
        assert(guard.trigger_count() == 1);
        assert(guard.last_data_ms() == 18'500);
        assert(guard.gap_ms(18'500) == 0);
        assert(guard.paused_ms(18'500) == 0);
        // The next event is ordinary data, not a second recovery.
        assert(guard.on_event(18'600) == Action::None);
        assert(guard.last_data_ms() == 18'600);
    }

    // An event resets the clock: silence is measured from the latest event, not from the first one.
    {
        StaleDataGuard guard;
        assert(guard.on_event(1'000) == Action::None);
        assert(guard.on_idle_tick(10'000) == Action::None);
        assert(guard.on_event(11'000) == Action::None);
        assert(guard.on_idle_tick(11'000 + 14'999) == Action::None);
        assert(guard.on_idle_tick(11'000 + 15'000) == Action::Trigger);
        assert(guard.gap_ms(26'000) == 15'000);
        assert(guard.paused());
    }

    // Re-trigger after recovery: the guard re-arms on the recovery event and counts each silence separately.
    {
        StaleDataGuard guard;
        assert(guard.on_event(0) == Action::None);
        assert(guard.on_idle_tick(15'000) == Action::Trigger);
        assert(guard.on_event(17'000) == Action::Recovered);
        assert(guard.on_idle_tick(17'000 + 14'999) == Action::None);
        assert(guard.on_idle_tick(17'000 + 15'000) == Action::Trigger);
        assert(guard.trigger_count() == 2);
        assert(guard.paused_since_ms() == 32'000);
        assert(guard.gap_ms(32'000) == 15'000);
        assert(guard.on_event(33'000) == Action::Recovered);
        assert(guard.trigger_count() == 2);
        assert(!guard.paused());
        // A third silence is still allowed.
        assert(guard.on_idle_tick(33'000 + 15'000) == Action::Trigger);
        assert(guard.trigger_count() == 3);
    }

    // A backwards clock reading is not a silence: no gap and no trigger.
    {
        StaleDataGuard guard;
        assert(guard.on_event(10'000) == Action::None);
        assert(guard.on_idle_tick(9'999) == Action::None);
        assert(!guard.paused());
        assert(guard.gap_ms(9'999) == 0);
    }
}
