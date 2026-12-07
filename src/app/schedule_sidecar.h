#pragma once

#include <string>

// Phase 5a (S6): the SIGHUP sidecar. The engine has no YAML reader -- `tools/live/live_config.py` is the one that reads
// the seat's yaml -- so a hot reload is a small file the reader writes and the engine parses:
//
//   # written by live_config.py --write-schedule
//   hash=<sha256 of the schedule= line's value>
//   rows=<n>
//   schedule=<start-stop,mode,clip,cap,spread,skew;...>
//   apply=now            (optional; absent means the next boundary, which is the operator path)
//
// `apply=now` is the control-plane patrol's line: a gate that triggers mid-window (a black-swan pre-window, a dead
// book) has to cancel the seat's resting quotes at once, not at the row's next boundary hours away. The operator's
// `--write-schedule` carries no `apply=` line, so a planned reload keeps the safe boundary semantics.
//
// The `schedule=` value is exactly the flag the reader would emit (`--schedule=`), so the engine's own
// `parse_schedule` validates it and the tiling rules are one implementation.
[[nodiscard]] bool read_schedule_sidecar(const std::string& path, std::string& serialized, std::string& hash, int& rows,
                                         bool& apply_now, std::string& error);
bool write_schedule_sidecar(const std::string& path, const std::string& serialized, const std::string& hash, int rows,
                            std::string& error);
