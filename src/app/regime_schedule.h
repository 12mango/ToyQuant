#pragma once

#include <string>
#include <vector>

#include "app/app_config.h"

// Phase 5a: the seat's regime table, resolved to the regime in force at a UTC minute of the day. The table itself is
// the `--schedule` rows `parse_schedule` validated (a tiling of 00:00-24:00); an empty table is a run with no
// schedule, which its callers treat as "always Active at the base parameters". The state machine that switches the
// strategy between the regimes is the next increment; this class is the single place the tiling is turned into a
// state, so the replay and the live session cannot disagree about which row is in force.
enum class RegimeMode
{
    Active,
    ReduceOnly,
    WindDown,
    Standby,
};

struct RegimeState
{
    RegimeMode mode = RegimeMode::Active;
    uint64_t order_size = 0;
    uint64_t inventory_limit = 0;
    double spread_ticks = 0.0;
    double skew_bps = 0.0;
};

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
