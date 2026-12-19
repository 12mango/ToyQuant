#pragma once

#include <memory>

#include "common/market_event.h"

class BookQueueState;
class Logger;
class ShadowState;
class IMatchingEngine;
class MarketEventRecorder;
class RecordingEngine;
struct AppConfig;

// The two recordings a session can write: the market stream the feed delivered, and the order leg the venue
// saw. Both used to live in `Application::run_l2_session_mode`; they are the run's own files rather than the
// pipeline's, which is why they are one object and why the shutdown's first step is a method here.
class TickRecorder
{
   public:
    explicit TickRecorder(const AppConfig& cfg);
    ~TickRecorder();

    TickRecorder(const TickRecorder&) = delete;
    TickRecorder& operator=(const TickRecorder&) = delete;

    // Wraps the venue with the order recorder when the run asked for one, and returns the engine the caller
    // must use from here on. The order log sits innermost of the decorators: it records what the venue itself
    // was asked and answered, not what the broker or the gateway made of it. A non-null `book_queue` (the
    // `--log-book-queue` switch) adds the five book-side queue columns; null leaves the record's shape unchanged.
    IMatchingEngine* wrap_orders(IMatchingEngine& venue, const BookQueueState* book_queue = nullptr,
                                 ShadowState* shadow_state = nullptr);

    // Opens the market recording. The files are created at the point the run reaches them rather than when
    // `TickRecorder` is constructed, so a replay that fails before its feed exists writes no recording.
    void open_market_recording();

    void record(const MarketEvent& event);

    // The graceful stop's first step: the record goes to disk once, before any cancel is sent.
    void flush_orders_for_shutdown(Logger& logger);

    // After the feed: flush first, because the line's claim is about the files on disk.
    void flush_and_log(Logger& logger);

    // At the end: the order leg written down, read next to the market recording and differently.
    void flush_orders_and_log(Logger& logger);

    [[nodiscard]] bool recording() const;
    [[nodiscard]] bool has_order_log() const;

   private:
    const AppConfig& cfg_;
    std::unique_ptr<MarketEventRecorder> recorder_;
    std::unique_ptr<RecordingEngine> order_log_;
};
