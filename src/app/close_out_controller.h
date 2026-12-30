#pragma once

#include "lines/session_shutdown.h"

class Logger;
class Pipeline;
class Portfolio;
class LiveVenueDriver;
class TickRecorder;
struct AppConfig;

// The two close-out decisions, in one place so a test can pin the split without a venue:
//  * a live clean stop uses `close_out_on_stop` (default false, cancel-only); a replay's end-of-feed close keeps
//    the legacy `close_out` (owner 2026-12-30: the live stop and the replay end are different events);
//  * a scheduled boundary uses the legacy `close_out` master AND `close_out_on_boundary` (default true); a reload /
//    patrol `apply=now` never closes (`from_reload`).
bool close_out_on_stop_requested(const AppConfig& cfg, bool live_enabled);
bool close_out_on_boundary_requested(const AppConfig& cfg, bool from_reload);

// The session's end: the graceful stop on a signal, the close-out, the final mark, the reduction slice's
// last period and the residual settlement. It is one object because those are one sequence, and because the
// stop machine needs the venue's answers applied on the same thread that owns the accounting.
class CloseOutController
{
   public:
    // `live_enabled` is the caller's verdict on the venue leg (`LiveVenueDriver::enabled()` in production). It is a
    // parameter rather than a call here because the pump the close-out manages belongs to the session, and a test can
    // then pin the live path without a socket (2026-12-24 audit: the close-out used to clear the session pump).
    CloseOutController(const AppConfig& cfg, Logger& logger, Pipeline& pipeline, Portfolio& portfolio,
                       LiveVenueDriver* live, TickRecorder& recorder, bool live_enabled);

    // The graceful stop, driven from the consumer and the feed's idle hook.
    void tick();

    // The session's end, before the final mark: closing the position is what makes [PNL] a realized result.
    // `deliver_at_end` is true for the close that runs once the feed has ended: with --flatten-reduce-only a replay
    // delivers the flatten order at the last book there, because its arrival time is past the tape (see Pipeline).
    void close_out(bool deliver_at_end = false);

    // The final mark, and the missing-midpoint line when the feed ended on a book with no bid or offer.
    void final_mark(double final_mid);

    // The reduction slice's last period, then the residual settlement the replay cannot execute.
    void finalize_inventory_cap();
    void settle_residual();

    [[nodiscard]] bool finished() const;

   private:
    const AppConfig& cfg_;
    Logger& logger_;
    Pipeline& pipeline_;
    Portfolio& portfolio_;
    LiveVenueDriver* live_;
    bool live_enabled_{false};
    TickRecorder& recorder_;
    SessionShutdown shutdown_;
    bool shutdown_flushed_{false};
};
