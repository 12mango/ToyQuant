#include <cassert>
#include <string>
#include <vector>

#include "app/app_config.h"
#include "app/regime_schedule.h"

// Phase 5a: the regime table resolved to the state in force, the single place the replay and the live session read.
int main()
{
    const std::string text =
        "00:00-06:00,standby,0,0,3,0;06:00-09:00,active,10000000,190000000,3,0;"
        "09:00-18:00,standby,0,0,3,0;18:00-21:00,active,10000000,190000000,3,0;"
        "21:00-24:00,standby,0,0,3,0";
    std::vector<ScheduleRow> rows;
    std::string error;
    assert(parse_schedule(text, rows, error));
    const RegimeSchedule schedule(rows);
    assert(!schedule.empty());
    assert(schedule.at(0).mode == RegimeMode::Standby);
    assert(schedule.at(5 * 60 + 59).mode == RegimeMode::Standby);
    assert(schedule.at(6 * 60).mode == RegimeMode::Active);
    assert(schedule.at(6 * 60).order_size == 10000000);
    assert(schedule.at(8 * 60 + 59).mode == RegimeMode::Active);
    assert(schedule.at(9 * 60).mode == RegimeMode::Standby);
    assert(schedule.at(18 * 60 + 30).mode == RegimeMode::Active);
    assert(schedule.at(21 * 60).mode == RegimeMode::Standby);
    assert(schedule.at(23 * 60 + 59).mode == RegimeMode::Standby);
    // The next boundary: 06:00 from midnight, 09:00 inside the first active window, -1 after the last row starts.
    assert(schedule.next_boundary_after(0) == 6 * 60);
    assert(schedule.next_boundary_after(7 * 60) == 9 * 60);
    assert(schedule.next_boundary_after(22 * 60) == -1);
    // The reduce-only's own mode parses to its state with the row's parameters.
    std::vector<ScheduleRow> reduce;
    assert(parse_schedule("00:00-12:00,reduce_only,1,1,2,5;12:00-24:00,wind_down,2,2,2,0", reduce, error));
    const RegimeSchedule second(reduce);
    assert(second.at(60).mode == RegimeMode::ReduceOnly && second.at(60).skew_bps == 5.0);
    assert(second.at(12 * 60 + 1).mode == RegimeMode::WindDown);
    // An empty table is a run without a schedule: no row to read and no boundary to switch on.
    const RegimeSchedule none;
    assert(none.empty());
    assert(none.next_boundary_after(0) == -1);
    return 0;
}
