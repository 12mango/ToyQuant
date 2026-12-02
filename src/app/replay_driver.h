#pragma once

#include <memory>
#include <string>

#include "market/l2_replay_feed.h"

struct AppConfig;
struct InstrumentSpec;
struct MarketDataValidationSummary;
class IMarketEventReader;
class Logger;

// The data-driven path's two inputs and the feed settings that come from them. The live session swaps this
// object for a socket, and the rest of the delivery path is the same code in `L2Session`.
class ReplayDriver
{
   public:
    ReplayDriver(const AppConfig& cfg, const InstrumentSpec& instrument, Logger& logger, bool live);

    // The two files, and the format the depth file's own name reports.
    void resolve_inputs();

    void log_mode_line() const;

    const std::string& trades_file() const
    {
        return trades_file_;
    }

    const std::string& depth_file() const
    {
        return depth_file_;
    }

    const std::string& format() const
    {
        return format_;
    }

    bool okx() const
    {
        return okx_;
    }

    std::unique_ptr<IMarketEventReader> make_trade_reader() const;
    std::unique_ptr<IMarketEventReader> make_depth_reader() const;

    // The fifth positional argument has always been a delay in milliseconds, applied as a fixed sleep after
    // every event. A non-zero value now means "pace this replay" and the speed stays at real time, while
    // `--live-pacing` is the explicit form. A live session is paced by the venue, not by a file clock.
    ReplayPacing pacing() const;

    // A depth input that delivered no depth is a measurement of nothing; a live session is exempt because
    // "nothing yet" is a state a socket can be in.
    void check_depth_delivered(const MarketDataValidationSummary& validation) const;

   private:
    const AppConfig& cfg_;
    const InstrumentSpec& instrument_;
    Logger& logger_;
    bool live_;
    std::string trades_file_;
    std::string depth_file_;
    std::string format_;
    bool okx_{false};
};
