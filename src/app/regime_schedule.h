#pragma once

#include <string>
#include <vector>

#include "app/app_config.h"
#include "strategy/maker/regime_mode.h"

// Phase 5a: the seat's regime table, resolved to the regime in force at a UTC minute of the day. The table itself is
// the `--schedule` rows `parse_schedule` validated (a tiling of 00:00-24:00); an empty table is a run with no
// schedule, which its callers treat as "always Active at the base parameters". The state machine that switches the
// strategy between the regimes is the next increment; this class is the single place the tiling is turned into a
// state, so the replay and the live session cannot disagree about which row is in force.
struct RegimeState
{
    RegimeMode mode = RegimeMode::Active;
    uint64_t order_size = 0;
    uint64_t inventory_limit = 0;
    double spread_ticks = 0.0;
    double skew_bps = 0.0;
};

// What a regime boundary does to the session: whether the strategy's market-view state resets, and whether the
// carried position is closed out. A window run (the default) treats every boundary as a session edge. A continuous
// replay (`--continuous-replay`) treats an internal boundary as a pause: the first active window is its session
// start (cold, like a fresh process), later active<->standby boundaries carry the position, average entry, aging
// clock, budget and view state, and the feed-end close-out is what flattens while the schedule still pulls quotes at
// standby. The rule lives here, beside the tiling, so a unit test can pin every case without a session.
struct RegimeBoundaryAction
{
    bool reset_view{false};
    bool close_out{false};
};

inline RegimeBoundaryAction regime_boundary_action(bool continuous_replay, bool initial, bool entering_standby,
                                                   bool entering_active, bool active_seen)
{
    if (initial) return {true, false};  // a run starts cold, whatever its first row is
    if (entering_standby)
    {
        // Window run: the boundary is the session end (reset + close-out). Continuous: a pause that carries.
        return continuous_replay ? RegimeBoundaryAction{false, false} : RegimeBoundaryAction{true, true};
    }
    if (entering_active)
    {
        // The first active window is the session start; every later one resumes the carried state in continuous mode.
        return (continuous_replay && active_seen) ? RegimeBoundaryAction{false, false}
                                                  : RegimeBoundaryAction{true, false};
    }
    return {false, false};  // active <-> reduce_only/wind_down: the recorded behaviour, no reset and no close-out
}

class RegimeSchedule
{
public:
    RegimeSchedule() = default;
    explicit RegimeSchedule(std::vector<ScheduleRow> rows);

    bool empty() const { return rows_.empty(); }
    // The regime in force at `minute_of_day` (0..1439). A table that starts at 00:00 always answers.
    RegimeState at(int minute_of_day) const;
    // The minute of the day of the next transition after `minute_of_day`, or -1 if the table has none before 24:00.
    int next_boundary_after(int minute_of_day) const;

    const std::vector<ScheduleRow>& rows() const { return rows_; }

private:
    std::vector<ScheduleRow> rows_;
};
