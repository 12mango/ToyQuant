#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <string>
#include <utility>
#include <vector>

#include "exchange/execution_report.h"
#include "exchange/matching_engine.h"
#include "exchange/order.h"
#include "lines/order_recorder.h"

class BookQueueState;
class ShadowState;

// The two halves of the order leg's recording, and the pair is the whole reason it exists: a session that
// cannot be replayed cannot be checked, and every other claim in this repository is checked by re-running
// something (ADR 0005, decision 5).
//
// `RecordingEngine` is the writer. It is a decorator with the same shape as `PaperBroker` and `OrderGateway`:
// the pipeline, the strategy and the ledger do not know it is there, and with no prefix it is not constructed
// at all. What it adds to the venue below it is one file -- what went out and what came back, in the order it
// happened.
//
// `RecordedVenue` is the reader. It is an `IMatchingEngine` whose answers come from a file instead of from a
// venue: a submission is matched against the recording's own row and the reports recorded for it are emitted
// through the callback. It is what makes "the session's recording replays to the same [PNL] and [EXECUTION]"
// a comparison rather than a hope -- the second run's ledger is fed the first run's reports, field for field.
// It has no book, so the queue queries answer zero, which is also a live venue's answer: that is why the round
// trip is exact for the live sessions this pair was built for, and not for a recording of a simulated one whose
// strategy reads the queue -- measured 2026-11-25, such a replay refused at order 5 (`docs/L2_FLAGS.md`).
class RecordingEngine : public IMatchingEngine
{
   public:
    // The recording is `<prefix>_orders.csv`. A prefix that cannot be opened throws, because a run that
    // believed it was recording and was not is the failure this class exists to prevent. A non-null `book_queue`
    // turns on the five book-side queue columns (`--log-book-queue`); a non-null `shadow_state` adds the twelve
    // V1 shadow columns (`--log-shadow-state`), which needs the book shape; both null writes the legacy shape.
    RecordingEngine(IMatchingEngine& venue, std::string prefix, const BookQueueState* book_queue = nullptr,
                    ShadowState* shadow_state = nullptr);

    void send_order(const exchange::Order& order) override;
    void cancel_order(uint64_t order_id) override;

    // Forwarded rather than swallowed: this decorator can sit around the in-process engine, which is a market
    // as well as a venue, so a replay that records its own fills still fills from the book. `LiveVenue` is the
    // one engine where these two are no-ops, and that is its own decision, not this class's.
    //
    // `process_l2_top` is not the same call as `process_bbo`, and the interface's default is the difference:
    // it answers `process_bbo`, so a decorator that forwarded only that one handed every L2 update to the
    // engine as a BBO update and the queue accounting inside `MatchingEngine::process_l2_top` never ran.
    // Measured 2026-11-25 on one day and one eight-hour window of `UP-USDT-SWAP`: 123 fills with the queue
    // counters populated and 207 with every one of them zero, from this one omission. `PaperBroker` and
    // `OrderGateway` both forward it; this class did not.
    void process_bbo(const BboQuote& quote) override
    {
        // Remembered before it is forwarded, because the row the answer is written on is stamped with it: a fill's
        // `mid` is the book the fill arrived into and nothing else in the tree has that value at that instant.
        recorder_.note_book(quote.bid_price, quote.ask_price);
        venue_.process_bbo(quote);
    }
    void process_l2_top(const BboQuote& quote) override
    {
        recorder_.note_book(quote.bid_price, quote.ask_price);
        venue_.process_l2_top(quote);
    }
    // The ladder travels with the quote for the same reason `process_l2_top` is forwarded rather than left to the
    // interface default: the decorator sits around the in-process matcher, and an aggressive fill it hid the ladder
    // from would pay the touch price for every unit instead of walking the depth.
    void process_l2_depth(const BboQuote& quote, const ExternalLevel* bids, std::size_t bid_count,
                          const ExternalLevel* asks, std::size_t ask_count) override
    {
        recorder_.note_book(quote.bid_price, quote.ask_price);
        venue_.process_l2_depth(quote, bids, bid_count, asks, ask_count);
    }
    void process_market_trade(const MarketTrade& trade) override { venue_.process_market_trade(trade); }

    void set_report_callback(ReportCallback cb) override;

    // Forwarded for the same reason the two market calls are: this decorator can sit around a live venue, and a
    // recovery that asked a recording instead of the venue would find no order and leave every inherited one alive.
    OrderQuery query_order(uint64_t order_id) const override { return venue_.query_order(order_id); }
    void settle_queries() override { venue_.settle_queries(); }

    // The six questions the interface answers with a default, forwarded for the same reason -- because a decorator
    // that answers zero is not silent. Measured 2026-11-25 on one day and window of `UP-USDT-SWAP`: with these
    // missing, `--record-orders` read 207 fills against 117 without it and the queue profile reported zero orders
    // reaching the front, because the strategy's queue-consumption refresh and the ledger's queue audit both read
    // through this pointer. `PaperBroker` and `OrderGateway` forward all six; this class did not.
    uint64_t queue_ahead_consumed() const override { return venue_.queue_ahead_consumed(); }
    uint64_t queue_ahead_consumed(Side side) const override { return venue_.queue_ahead_consumed(side); }
    uint64_t queue_ahead_levels_cleared(Side side) const override
    {
        return venue_.queue_ahead_levels_cleared(side);
    }
    uint64_t queue_ahead_from_quantity_changes(Side side) const override
    {
        return venue_.queue_ahead_from_quantity_changes(side);
    }
    uint64_t queue_ahead_at(const std::string& symbol, Side side, double price) const override
    {
        return venue_.queue_ahead_at(symbol, side, price);
    }
    // The pipeline reads this one to notice a refusal at all, so a decorator that answered zero would also hide
    // every rejected order from the audit.
    uint64_t rejected_orders() const override { return venue_.rejected_orders(); }

    // Forwarded for the same reason: this decorator is the outer layer on a live profile that records its order leg,
    // and a latch it hid would let the pipeline keep building quotes into the exhausted cap.
    bool session_cap_reached() const override { return venue_.session_cap_reached(); }

    // Forwarded, because every recorded cell goes through this decorator: `--record-orders` wraps the engine in it,
    // and a call the decorator does not forward answers the interface's default. The end-of-feed close-out delivers
    // its reduce-only market order through this call, so without the forward the delivery was a no-op in every run
    // that recorded its orders and the residual settled at the end-of-day bid again (measured 2026-12-24). The
    // report the venue emits while delivering comes back through this recorder's callback like any other fill.
    bool deliver_pending_order(uint64_t order_id) override { return venue_.deliver_pending_order(order_id); }

    OrderRecorder& recorder() { return recorder_; }

   private:
    IMatchingEngine& venue_;
    OrderRecorder recorder_;
    ReportCallback callback_;
};

// Counters of a replayed session. `rows_left` is the one a check reads: a recording whose rows were not all
// replayed describes a session that ran longer than the run replaying it, and the two are then not the same
// session however equal the summaries look.
struct RecordedVenueCounters
{
    uint64_t submissions{0};
    uint64_t cancels{0};
    uint64_t reports{0};
    // Rows the run has not replayed yet: the unread ones plus the reports still held for the clock.
    uint64_t rows_left{0};
    // Held for the recorded clock: a venue answered at a time, and a replay that released every answer on
    // submission would act on a fill the live run had not heard of yet. This is the queue's current depth.
    uint64_t reports_pending{0};
    // Released by `flush` because the market data ended before the session did. Not an error -- a replay can be
    // shorter than the session -- but the number a reader needs to know the two were not the same length.
    uint64_t flushed_at_end{0};

    std::string to_log_string() const;
};

class RecordedVenue : public IMatchingEngine
{
   public:
    explicit RecordedVenue(std::string path);

    void send_order(const exchange::Order& order) override;
    void cancel_order(uint64_t order_id) override;

    // A recorded venue matches its own orders, exactly like a live one, so the two calls a simulation needs do
    // nothing here. Same smell as `LiveVenue`: the interface mixes "be a market" with "be a venue".
    void process_bbo(const BboQuote& quote) override { (void)quote; }
    void process_market_trade(const MarketTrade& trade) override { (void)trade; }

    void set_report_callback(ReportCallback cb) override { callback_ = std::move(cb); }

    const RecordedVenueCounters& counters() const { return counters_; }
    const std::string& path() const { return path_; }

    // The recorded clock. A report is released once the replay's own clock is past the timestamp it was recorded
    // with, so an answer arrives when the live session heard it rather than when the replay asked: without this a
    // replay that runs the book faster than the venue runs the strategy on fills it would not have had.
    void advance_to(uint64_t now_us);
    // Whatever is still held, released at the end of the run: the market data was shorter than the session. Counted
    // in `flushed_at_end`, because a replay shorter than its recording is a fact about the two inputs.
    void flush();

   private:
    // Queues the report rows recorded after `index`, which are the venue's answer to the call at that row, and
    // advances the cursor past them. They wait in `pending_` for the clock.
    void queue_reports_after(std::size_t index);
    void emit(const ExecutionReport& report);
    // Names the file and the line when a replay asks for something the recording does not contain. An error
    // rather than a count, because a recording and the run replaying it are supposed to be the same session.
    [[noreturn]] void mismatch(const OrderLogRow& row, const std::string& asked) const;


    std::string path_;
    std::vector<OrderLogRow> rows_;
    std::size_t cursor_{0};
    std::deque<std::pair<uint64_t, ExecutionReport>> pending_;
    RecordedVenueCounters counters_;
    ReportCallback callback_;
};
