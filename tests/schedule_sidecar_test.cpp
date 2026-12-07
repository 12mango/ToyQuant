#include <cassert>
#include <filesystem>
#include <fstream>
#include <string>
#include <utility>
#include <vector>

#include "app/app_config.h"
#include "app/regime_schedule.h"
#include "app/schedule_sidecar.h"

// Phase 5a (S6): the SIGHUP sidecar the reader writes and the engine parses.
int main()
{
    const auto dir = std::filesystem::temp_directory_path() / "tq_schedule_sidecar_test";
    std::filesystem::remove_all(dir);
    const std::string path = (dir / "schedule-nes.txt").string();
    const std::string serialized =
        "00:00-06:00,standby,0,0,3,0;06:00-09:00,active,10000000,190000000,3,0;"
        "09:00-18:00,standby,0,0,3,0;18:00-21:00,active,10000000,190000000,3,0;"
        "21:00-24:00,standby,0,0,3,0";
    std::string error;
    assert(write_schedule_sidecar(path, serialized, "abc123", 5, error));
    assert(!std::filesystem::exists(path + ".tmp"));
    std::string read_back;
    std::string hash;
    int rows = 0;
    assert(read_schedule_sidecar(path, read_back, hash, rows, error));
    assert(read_back == serialized);
    assert(hash == "abc123");
    assert(rows == 5);

    // A file with no schedule= line is refused by name.
    const std::string bad = (dir / "empty.txt").string();
    { std::ofstream out(bad); out << "hash=x\nrows=0\n"; }
    std::string s2, h2;
    int r2 = 0;
    assert(!read_schedule_sidecar(bad, s2, h2, r2, error));
    assert(!error.empty());

    // S8-2, the mid-regime swap: the reload reads the sidecar, validates it and replaces the table, so the row in force
    // and the next boundary both come from the new table. The refused sidecar is the other half -- a bad reload keeps the
    // table the process already had, because a reload that can exit the session is a kill wearing a reload's name.
    const std::string serialized_a = "00:00-06:00,standby,0,0,3,0;06:00-12:00,active,1,2,3,0;12:00-24:00,standby,0,0,3,0";
    const std::string serialized_b = "00:00-09:00,standby,0,0,3,0;09:00-12:00,active,1,2,3,0;12:00-24:00,standby,0,0,3,0";
    std::vector<ScheduleRow> rows_a, rows_b;
    assert(parse_schedule(serialized_a, rows_a, error));
    assert(parse_schedule(serialized_b, rows_b, error));
    RegimeSchedule table(rows_a);
    assert(table.at(7 * 60).mode == RegimeMode::Active);
    assert(table.next_boundary_after(7 * 60) == 12 * 60);
    const std::string reload_path = (dir / "schedule-nes-reload.txt").string();
    assert(write_schedule_sidecar(reload_path, serialized_b, "def456", 3, error));
    std::string reloaded_text, reloaded_hash, reloaded_error;
    int reloaded_rows = 0;
    assert(read_schedule_sidecar(reload_path, reloaded_text, reloaded_hash, reloaded_rows, reloaded_error));
    assert(reloaded_text == serialized_b && reloaded_hash == "def456" && reloaded_rows == 3);
    std::vector<ScheduleRow> reloaded;
    assert(parse_schedule(reloaded_text, reloaded, reloaded_error));
    table = RegimeSchedule(std::move(reloaded));
    assert(table.at(7 * 60).mode == RegimeMode::Standby);
    assert(table.next_boundary_after(7 * 60) == 9 * 60);
    std::vector<ScheduleRow> refused;
    std::string refused_error;
    assert(!parse_schedule("00:00-06:00,standby,0,0,3,0;08:00-24:00,standby,0,0,3,0", refused, refused_error));
    assert(!refused_error.empty());
    assert(table.at(7 * 60).mode == RegimeMode::Standby);
    assert(table.next_boundary_after(7 * 60) == 9 * 60);

    std::filesystem::remove_all(dir);
    return 0;
}
