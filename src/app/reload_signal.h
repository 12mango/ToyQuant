#pragma once

// Phase 5a (S6): the SIGHUP request. The handler only sets an atomic flag (a signal handler may do little else); the
// session reads and clears it at the heartbeat, and a refused reload keeps the old table and logs the reason.
void install_reload_signal();
[[nodiscard]] bool reload_requested();
void clear_reload_request();
