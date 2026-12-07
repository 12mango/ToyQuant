#pragma once

#include <string>

// Phase 5a (S6): the SIGHUP sidecar. The engine has no YAML reader -- `tools/live/live_config.py` is the one that reads
// the seat's yaml -- so a hot reload is a small file the reader writes and the engine parses:
//
//   # written by live_config.py --write-schedule
//   hash=<sha256 of the schedule= line's value>
//   rows=<n>
//   schedule=<start-stop,mode,clip,cap,spread,skew;...>
//
// The `schedule=` value is exactly the flag the reader would emit (`--schedule=`), so the engine's own
// `parse_schedule` validates it and the tiling rules are one implementation.
[[nodiscard]] bool read_schedule_sidecar(const std::string& path, std::string& serialized, std::string& hash, int& rows,
                                         std::string& error);
bool write_schedule_sidecar(const std::string& path, const std::string& serialized, const std::string& hash, int rows,
                            std::string& error);
