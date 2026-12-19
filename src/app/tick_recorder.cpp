#include "app/tick_recorder.h"

#include <utility>

#include "app/app_config.h"
#include "lines/recorded_venue.h"
#include "market/market_event_recorder.h"
#include "utils/logger.h"

TickRecorder::TickRecorder(const AppConfig& cfg) : cfg_(cfg) {}

TickRecorder::~TickRecorder() = default;

IMatchingEngine* TickRecorder::wrap_orders(IMatchingEngine& venue, const BookQueueState* book_queue,
                                           ShadowState* shadow_state)
{
    if (!cfg_.order_log_path.empty())
    {
        order_log_ = std::make_unique<RecordingEngine>(venue, to_abs_path(cfg_.order_log_path), book_queue,
                                                       shadow_state);
        return order_log_.get();
    }
    return &venue;
}

void TickRecorder::open_market_recording()
{
    if (!cfg_.record_prefix.empty())
        recorder_ = std::make_unique<MarketEventRecorder>(to_abs_path(cfg_.record_prefix));
}

void TickRecorder::record(const MarketEvent& event)
{
    if (recorder_) recorder_->record(event);
}

void TickRecorder::flush_orders_for_shutdown(Logger& logger)
{
    if (order_log_)
    {
        order_log_->recorder().flush();
        logger.log("[SHUTDOWN] step=record path=", order_log_->recorder().path(), " ",
                   order_log_->recorder().summary().to_log_string());
    }
    else
    {
        logger.log("[SHUTDOWN] step=begin (this run writes no order record)");
    }
}

void TickRecorder::flush_and_log(Logger& logger)
{
    if (!recorder_) return;
    // Flushed before the line is logged, because the line's claim is about the files on disk.
    recorder_->flush();
    logger.log("[REC] ", recorder_->summary().to_log_string(),
               " trades_path=", recorder_->trades_path(), " depth_path=", recorder_->depth_path());
}

void TickRecorder::flush_orders_and_log(Logger& logger)
{
    if (!order_log_) return;
    // The order leg written down, flushed first because the line's claim is about the file on disk. Read
    // next to `[REC]`, and read differently: that one is the market the run saw, this one is what the run
    // did in it, and it is the only record that can turn a live session into a replay.
    order_log_->recorder().flush();
    logger.log("[ORDER-LOG] path=", order_log_->recorder().path(), " ",
               order_log_->recorder().summary().to_log_string());
}

bool TickRecorder::recording() const
{
    return recorder_ != nullptr;
}

bool TickRecorder::has_order_log() const
{
    return order_log_ != nullptr;
}
