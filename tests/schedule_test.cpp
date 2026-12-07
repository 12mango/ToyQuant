#include <cassert>
#include <string>
#include <vector>

#include "app/app_config.h"

// Phase 5a: the regime table's parser. The table is a tiling of the UTC day; every refusal here is one the
// operator sees at the file's reader or the run's start, by name -- never a session that quotes the wrong
// parameters because a row was silently dropped.
int main()
{
    std::vector<ScheduleRow> rows;
    std::string error;
    const std::string good =
        "00:00-06:00,standby,0,0,3,0;06:00-09:00,active,10000000,190000000,3,0;"
        "09:00-18:00,standby,0,0,3,0;18:00-21:00,active,10000000,190000000,3,0;"
        "21:00-24:00,standby,0,0,3,0";
    assert(parse_schedule(good, rows, error));
    assert(rows.size() == 5);
    assert(rows.front().start_minute == 0);
    assert(rows.back().stop_minute == 24 * 60);
    assert(rows[1].mode == "active");
    assert(rows[1].order_size == 10000000);
    assert(rows[1].inventory_limit == 190000000);
    assert(rows[1].start_minute == 6 * 60 && rows[1].stop_minute == 9 * 60);
    assert(rows[2].start_minute == 9 * 60 && rows[2].stop_minute == 18 * 60);
    // A tiling given out of order is sorted, not refused: the reader's rows may be authored in any order.
    assert(parse_schedule("09:00-24:00,active,1,1,3,0;00:00-09:00,standby,0,0,3,25", rows, error));
    assert(rows.size() == 2 && rows.front().mode == "standby" && rows.back().skew_bps == 0.0);
    // Every refusal: a gap, a start after 00:00, an end before 24:00, an unknown mode, a malformed row, a clock that
    // runs backwards, a past-24:00 clock, a negative spread and an empty table.
    const std::vector<std::string> bad = {
        "00:00-06:00,standby,0,0,3,0;07:00-24:00,active,1,1,3,0",
        "01:00-24:00,active,1,1,3,0",
        "00:00-06:00,standby,0,0,3,0",
        "00:00-24:00,nope,1,1,3,0",
        "00:00-24:00,active,1,1,3",
        "09:00-06:00,active,1,1,3,0;06:00-24:00,standby,0,0,3,0",
        "00:00-25:00,active,1,1,3,0",
        "00:00-24:00,active,1,1,-3,0",
        "",
    };
    for (const std::string& text : bad)
    {
        rows.clear();
        error.clear();
        assert(!parse_schedule(text, rows, error));
        assert(!error.empty());
    }
    return 0;
}
