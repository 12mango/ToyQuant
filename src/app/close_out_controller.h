#pragma once

#include "lines/session_shutdown.h"

class Logger;
class Pipeline;
class Portfolio;
class LiveVenueDriver;
class TickRecorder;
struct AppConfig;

// The session's end: the graceful stop on a signal, the close-out, the final mark, the reduction slice's
// last period and the residual settlement. It is one object because those are one sequence, and because the
// stop machine needs the venue's answers applied on the same thread that owns the accounting.
class CloseOutController
{
   public:
    CloseOutController(const AppConfig& cfg, Logger& logger, Pipeline& pipeline, Portfolio& portfolio,
                       LiveVenueDriver* live, TickRecorder& recorder);

    // The graceful stop, driven from the consumer and the feed's idle hook.
    void tick();

    // The session's end, before the final mark: closing the position is what makes [PNL] a realized result.
    void close_out();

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
    TickRecorder& recorder_;
    SessionShutdown shutdown_;
    bool shutdown_flushed_{false};
};
