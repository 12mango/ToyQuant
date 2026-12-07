#include <cassert>
#include <filesystem>
#include <fstream>
#include <string>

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
    std::filesystem::remove_all(dir);
    return 0;
}
