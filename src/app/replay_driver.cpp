#include "app/replay_driver.h"

#include <stdexcept>
#include <utility>

#include "app/app_config.h"
#include "common/instrument_spec.h"
#include "common/types.h"
#include "market/market_data_adapter.h"
#include "market/market_data_validator.h"
#include "utils/logger.h"

ReplayDriver::ReplayDriver(const AppConfig& cfg, const InstrumentSpec& instrument, Logger& logger,
                           bool live)
    : cfg_(cfg), instrument_(instrument), logger_(logger), live_(live)
{
}

void ReplayDriver::resolve_inputs()
{
    if (live_) return;
    trades_file_ = to_abs_path(cfg_.path_or_port);
    depth_file_ = to_abs_path(cfg_.quotes_path);
    // The depth file says which venue it came from, so the format is not a command line argument.
    format_ = market_data_format_of(depth_file_);
    okx_ = format_ == "okx";
}

void ReplayDriver::log_mode_line() const
{
    logger_.log("[Mode: L2 Replay] trades=", trades_file_, " depth=", depth_file_,
                " symbol=", cfg_.symbol, " strategy=", cfg_.strategy_name,
                " queue_model=", queue_model_name(cfg_.queue_model),
                " maker_fee_rate=", instrument_.maker_fee_rate,
                " taker_fee_rate=", instrument_.taker_fee_rate,
                " min_commission_per_order=", instrument_.min_commission_per_order,
                " regulatory_fee_rate=", instrument_.regulatory_fee_rate,
                " clearing_fee_per_share=", instrument_.clearing_fee_per_share,
                " audit_fee_per_share=", instrument_.audit_fee_per_share,
                " maker_rebate_per_share=", instrument_.maker_rebate_per_share,
                " fee_per_share=", instrument_.fee_per_share);
}

std::unique_ptr<IMarketEventReader> ReplayDriver::make_trade_reader() const
{
    return okx_ ? make_okx_trade_reader(trades_file_, instrument_.symbol, instrument_.contract_size,
                                        instrument_.quantity_scale)
                : make_deribit_trade_reader(trades_file_);
}

std::unique_ptr<IMarketEventReader> ReplayDriver::make_depth_reader() const
{
    return okx_ ? make_okx_book_reader(depth_file_, instrument_.symbol, instrument_.contract_size,
                                       instrument_.quantity_scale)
                : make_deribit_depth_reader(depth_file_);
}

ReplayPacing ReplayDriver::pacing() const
{
    return ReplayPacing{.enabled = !live_ && (cfg_.live_pacing || cfg_.delay > 0),
                        .speed = cfg_.live_pacing ? cfg_.live_pacing_speed : 1.0};
}

void ReplayDriver::check_depth_delivered(const MarketDataValidationSummary& validation) const
{
    if (!live_ && validation.depth_snapshots == 0 && validation.incremental_batches == 0)
        throw std::runtime_error("the depth input delivered no depth events: " + depth_file_);
}
