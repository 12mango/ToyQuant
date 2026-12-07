#pragma once

// Phase 5a: the regime a seat's strategy is in, resolved from its `schedule` table by the session (or the replay) and
// handed to the strategy. `Active` quotes both sides at the row's parameters; `ReduceOnly` keeps only the side that
// closes the carried position; `WindDown` is the reduce-only under the row's skew (the plan's ramped exit); `Standby`
// pulls every quote and waits, the session still reading the market and the clock. The engine's own risk rules (the
// hard cap, the flatten band, the wind-down's reduce-only exit) keep running inside each mode.
enum class RegimeMode
{
    Active,
    ReduceOnly,
    WindDown,
    Standby,
};
