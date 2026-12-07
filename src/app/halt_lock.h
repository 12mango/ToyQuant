#pragma once

#include <cstdint>
#include <string>

// Phase 5a (the plan's S3, the highest safety item): the HALTED lock. The kill switch's trip writes
// `<state_dir>/halted-<seat>-<utcday>.lock`; a unit restart that finds the day's lock starts HALTED -- the process
// alive, the feed read, nothing quoted -- so the unit's `Restart=always` cannot turn a kill into a silent re-arm. The
// UTC day in the name is the lock's own expiry: a Tuesday lock is invisible to Wednesday, and the daily STANDBY clears
// the day it lands on. The reason line is archived by the manual unlock, never overwritten silently.
[[nodiscard]] std::string halted_lock_name(const std::string& seat, int64_t utc_ms);
[[nodiscard]] std::string halted_lock_path(const std::string& state_dir, const std::string& seat, int64_t utc_ms);
[[nodiscard]] bool halted_lock_present(const std::string& path);
bool write_halted_lock(const std::string& path, const std::string& reason, std::string& error);
bool clear_halted_lock(const std::string& path, std::string& error);
