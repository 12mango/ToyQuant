#pragma once

#include <fstream>
#include <memory>
#include <string>

#include "app/app_config.h"

class Logger;
class Pipeline;
class IMarketEventReader;
struct InstrumentSpec;
struct MatchingEngineConfig;
struct StrategyFactoryConfig;

namespace toyquant::ml_toxicity
{
class FlatModel;
}

class Application
{
   public:
    explicit Application(const AppConfig& cfg);
    int run() const;

   private:
    struct OutputFiles
    {
        std::ofstream orders;
        std::ofstream trades;
    };

    OutputFiles open_output_files(const std::string& source,
                                 const std::string& source_type = "source_ticks") const;
    // The parsed flags as the engine's own settings, in one place, because two modes build an engine from
    // the same flags and a mode should read as a list of objects rather than a list of numbers in order.
    MatchingEngineConfig engine_config(const InstrumentSpec& instrument) const;
    // The instrument a run trades, from the registry plus the two flags that re-price it. One method because
    // both the single-book path and the two-book one need the same answer for a symbol, and the flags are per
    // run rather than per symbol: a run that names a maker fee rate means it for every book it carries.
    InstrumentSpec instrument_for(const std::string& symbol) const;
    // The explicit effective venue tick (replay-only --venue-tick-size): when named it replaces the compiled
    // InstrumentSpec tick on the one resolved instrument the book, matcher, validators and strategy all share. The
    // parser refuses an unacknowledged mismatch; this repeats that refusal for a programmatic AppConfig.
    void apply_venue_tick(InstrumentSpec& instrument) const;
    // The startup [TICK] line: a WARNING naming both ticks when the supplied venue tick differs from the compiled
    // spec, an INFO line when an explicit override matches it, silent when no override is named (every recorded run).
    void log_venue_tick(Logger& logger, const std::string& symbol) const;
    // The flags every strategy of this run is built from, gathered once: the two-book run builds two strategies
    // from one command line, and the per-symbol part of it is the instrument pointer.
    // `clock_ms`: the replay path's clock is milliseconds and the live path's is microseconds; the one
    // conversion from the configured seconds/deadline lives here so the strategy sees microseconds in both.
    StrategyFactoryConfig strategy_config(const InstrumentSpec& instrument, bool clock_ms = false) const;
    // Every mode opens its log the same way and applies the same four pipeline limits, and neither is worth
    // repeating at four call sites: the prologue is two lines of the same two calls, and the limits are the
    // risk controls a reader wants to find by name rather than infer from four adjacent setters.
    Logger make_logger() const;
    void apply_pipeline_limits(Pipeline& pipeline) const;
    void configure_logger(Logger& logger) const;
    void run_legacy_csv_mode() const;
    void run_replay_mode() const;
    // The L2 delivery path, whose only variable is where its two readers come from: the file replay
    // takes them from the depth and trade files, and the live session takes them from a websocket.
    // Everything after the readers exist -- the book, the strategy, the engine, the recorder, the
    // broker and the summary -- is the same code, which is what makes one strategy drive both.
    int run_l2_session_mode() const;
    // A replay of two instruments into one account. Everything the single-book path builds is built twice --
    // book, decision layer, venue, pipeline -- and the account, the output files and the delivery path are
    // shared, which is what makes the exposure read meaningful rather than arithmetic over one position.
    void run_multi_book_mode() const;
    void run_carry_mode() const;
    void run_legacy_udp_mode() const;

    AppConfig cfg_;
    // The v2 external model, loaded once from `--ml-toxicity-flat-model` when the run names it. Owned by the
    // application so the two-book path builds both strategies on the same loaded bundle.
    std::shared_ptr<const toyquant::ml_toxicity::FlatModel> ml_flat_model_;
};
