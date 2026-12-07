#include <cassert>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

#include "app/halt_lock.h"

// Phase 5a (S3): the HALTED lock's naming and life cycle. 1793610038691 is 2026-11-02T09:00:38Z.
int main()
{
    // The name carries the seat and the UTC day; the day is the lock's own expiry.
    assert(halted_lock_name("nes", 1793610038691) == "halted-nes-20261102.lock");
    assert(halted_lock_name("nes", 1793610038691 + 86'400'000) == "halted-nes-20261103.lock");
    assert(halted_lock_path("/var/lib/toyquant", "nes", 1793610038691) ==
           "/var/lib/toyquant/halted-nes-20261102.lock");
    assert(halted_lock_path("", "up", 1793610038691) == "/var/lib/toyquant/halted-up-20261102.lock");

    const auto dir = std::filesystem::temp_directory_path() / "tq_halt_lock_test";
    std::filesystem::remove_all(dir);
    const std::string path = (dir / halted_lock_name("nes", 1793610038691)).string();
    std::string error;
    assert(!halted_lock_present(path));
    assert(write_halted_lock(path, "kill switch: loss -24.9 usd at 2026-11-02T09:00:38Z", error));
    assert(halted_lock_present(path));
    assert(!std::filesystem::exists(path + ".tmp"));
    std::ifstream in(path);
    const std::string content((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    assert(content.find("kill switch") != std::string::npos);
    // The next day's lock is a different file: the day's lock cannot silently re-halt the next day.
    assert(!halted_lock_present((dir / halted_lock_name("nes", 1793610038691 + 86'400'000)).string()));
    assert(clear_halted_lock(path, error));
    assert(!halted_lock_present(path));
    // Clearing an absent lock is already clear.
    assert(clear_halted_lock(path, error));
    std::filesystem::remove_all(dir);
    return 0;
}
