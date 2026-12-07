#pragma once

#include <string>

// Phase 5a: the live session's operational identity, read from the environment the unit sets -- the seat
// (`TOYQUANT_SEAT`) and the state directory (`TOYQUANT_STATE_DIR`, default `/var/lib/toyquant`). These two name the ops
// files (the HALTED lock and the runtime state); the trading configuration stays in the flags. An empty seat is a
// replay or a test run, which carries no lock: the unit sets the variable, nothing else does.
[[nodiscard]] std::string live_seat();
[[nodiscard]] std::string live_state_dir();
