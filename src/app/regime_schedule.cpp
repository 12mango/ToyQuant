#include "app/regime_schedule.h"

#include <stdexcept>
#include <utility>

namespace
{
RegimeMode mode_of(const std::string& text)
{
    if (text == "active")
    {
        return RegimeMode::Active;
    }
    if (text == "reduce_only")
    {
        return RegimeMode::ReduceOnly;
    }
    if (text == "wind_down")
    {
        return RegimeMode::WindDown;
    }
    if (text == "standby")
    {
        return RegimeMode::Standby;
    }
    throw std::invalid_argument("regime_schedule: unknown mode '" + text + "'");
}
}  // namespace

RegimeSchedule::RegimeSchedule(std::vector<ScheduleRow> rows) : rows_(std::move(rows)) {}

RegimeState RegimeSchedule::at(int minute_of_day) const
{
    if (rows_.empty())
    {
        return RegimeState{};
    }
    for (const ScheduleRow& row : rows_)
    {
        if (row.start_minute <= minute_of_day && minute_of_day < row.stop_minute)
        {
            return RegimeState{mode_of(row.mode), row.order_size, row.inventory_limit, row.spread_ticks,
                               row.skew_bps};
        }
    }
    // The table tiles the day, so a minute inside it is always covered; keep the safe state if a caller asks
    // for one that is not (an unvalidated table), rather than quoting on a missing row.
    return RegimeState{};
}

int RegimeSchedule::next_boundary_after(int minute_of_day) const
{
    int best = -1;
    for (const ScheduleRow& row : rows_)
    {
        if (row.start_minute > minute_of_day && (best < 0 || row.start_minute < best))
        {
            best = row.start_minute;
        }
    }
    return best;
}
