// Step three of ADR 0005: the order leg written down and read back. The check is the recording's contract --
// what the venue said, written to a file and replayed as an engine, is the same report sequence field for
// field -- plus the refusals that make a recording a record rather than a summary: a field the format cannot
// carry is refused when it is written, and a row that cannot be read is an error naming the file and the line
// rather than a gap nobody notices.

#include <cassert>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "exchange/matching_engine.h"
#include "exchange/book_queue.h"
#include "lines/order_recorder.h"
#include "lines/recorded_venue.h"
#include "support/test_support.h"

namespace
{
// A venue whose answers are scripted, so the recorder is exercised on a session holding every kind of report
// -- a resting acknowledgement, a fill with a rebate, a rejection and a cancel -- rather than on whatever a
// book happened to fill in a window.
class ScriptedVenue : public IMatchingEngine
{
   public:
    void send_order(const exchange::Order& order) override
    {
        if (order.id == 4)
        {
            ExecutionReport rejected;
            rejected.order_id = order.id;
            rejected.symbol = order.symbol;
            rejected.side = order.side;
            rejected.exec_type = ExecType::Rejected;
            rejected.reject_reason = RejectReason::Venue;
            // The venue's own sub-code, which is what the record's reason column carries beside the class.
            rejected.reject_detail = "51006";
            rejected.ts = order.ts;
            emit(rejected);
            return;
        }
        ExecutionReport resting;
        resting.order_id = order.id;
        resting.symbol = order.symbol;
        resting.side = order.side;
        resting.price = order.price;
        resting.quantity = order.qty;
        resting.ts = order.ts;
        resting.exec_type = ExecType::Resting;
        emit(resting);

        ExecutionReport trade;
        trade.order_id = order.id;
        trade.symbol = order.symbol;
        trade.side = order.side;
        trade.price = order.price;
        trade.quantity = order.qty / 2;
        trade.ts = order.ts + 5;
        trade.exec_type = ExecType::Trade;
        trade.liquidity_role = LiquidityRole::Maker;
        // Negative on purpose: an equities rebate is a fee the run receives, and a recording that lost the sign
        // would turn every rebate into a charge when it was replayed.
        trade.fee = -0.04;
        emit(trade);
    }

    void cancel_order(uint64_t order_id) override
    {
        ExecutionReport cancelled;
        cancelled.order_id = order_id;
        cancelled.exec_type = ExecType::Cancelled;
        cancelled.cancel_reason = CancelReason::User;
        // After the fill above and before the next order, so the scripted session's clock moves forward the way a
        // real one does; the replay releases its queue as a prefix, in file order.
        cancelled.ts = 110;
        emit(cancelled);
    }

    // Counted apart, because the interface's `process_l2_top` default answers `process_bbo`: a decorator that
    // forwards only the BBO call hands every L2 update to the venue as a BBO update, and the queue accounting
    // inside the engine's own `process_l2_top` never runs. Measured 2026-11-25, that omission alone moved one
    // eight-hour session from 123 fills to 207 with every queue counter at zero.
    void process_bbo(const BboQuote& quote) override
    {
        (void)quote;
        ++bbo_updates;
    }
    void process_l2_top(const BboQuote& quote) override
    {
        (void)quote;
        ++l2_updates;
    }
    void process_market_trade(const MarketTrade& trade) override { (void)trade; }

    int bbo_updates{0};
    int l2_updates{0};

    void set_report_callback(ReportCallback cb) override { callback_ = std::move(cb); }

    // Distinctive values for the six queries the interface answers with a default, so a decorator that answers from
    // those defaults instead of forwarding is caught rather than blending in with a real empty queue.
    uint64_t queue_ahead_consumed() const override { return 7; }
    uint64_t queue_ahead_consumed(Side side) const override { return side == Side::Buy ? 11 : 13; }
    uint64_t queue_ahead_levels_cleared(Side side) const override { return side == Side::Buy ? 17 : 19; }
    uint64_t queue_ahead_from_quantity_changes(Side side) const override { return side == Side::Buy ? 23 : 29; }
    uint64_t queue_ahead_at(const std::string& symbol, Side side, double price) const override
    {
        (void)symbol;
        (void)side;
        (void)price;
        return 31;
    }
    uint64_t rejected_orders() const override { return 37; }

   private:
    void emit(const ExecutionReport& report)
    {
        if (callback_) callback_(report);
    }

    ReportCallback callback_;
};

exchange::Order make_order(uint64_t id, exchange::Side side, double price, uint64_t quantity, uint64_t ts,
                           std::string symbol = "BTC-PERPETUAL")
{
    exchange::Order order;
    order.id = id;
    order.symbol = std::move(symbol);
    order.side = side;
    order.type = exchange::OrderType::Limit;
    order.price = price;
    order.qty = quantity;
    order.remaining = quantity;
    order.ts = ts;
    order.time_in_force = TimeInForce::Gtc;
    return order;
}

// The same four calls the recording was made over, so a replay and its recording are asked the same questions.
void drive_session(IMatchingEngine& venue)
{
    venue.send_order(make_order(7, exchange::Side::Buy, 6421.5, 10, 100));
    venue.cancel_order(7);
    venue.send_order(make_order(4, exchange::Side::Sell, 6420.0, 5, 200));
    venue.send_order(make_order(9, exchange::Side::Sell, 6419.5, 3, 250));
}

// Every field a report carries, because a replay that reproduced the type and the id but lost the fee would
// pass a weaker comparison and then fail the ledger it was standing in for.
bool same_report(const ExecutionReport& left, const ExecutionReport& right)
{
    return left.order_id == right.order_id && left.symbol == right.symbol && left.side == right.side &&
           left.exec_type == right.exec_type && left.price == right.price &&
           left.quantity == right.quantity && left.ts == right.ts && left.owner == right.owner &&
           left.liquidity_role == right.liquidity_role && left.fee == right.fee &&
           left.reject_reason == right.reject_reason && left.cancel_reason == right.cancel_reason;
}

std::vector<std::string> lines_of(const std::string& path)
{
    std::ifstream input(path);
    std::vector<std::string> lines;
    std::string line;
    while (std::getline(input, line)) lines.push_back(line);
    return lines;
}

// True when `message` names the file and the line, which is the form every refusal in this pair takes.
bool names(const std::string& message, const std::string& path, std::size_t line)
{
    return message.find(path) != std::string::npos &&
           message.find(path + ":" + std::to_string(line) + ":") != std::string::npos;
}

// The first fifteen fields literally, then the two the recorder gained in 2026-11-30 checked by shape: `local_us` is a
// wall clock, so pinning the whole line would be a test that expires, and everything the fifteen-column contract
// promised is still pinned exactly -- a column that moved breaks the prefix.
bool row_is(const std::string& line, const std::string& first_fifteen, const std::string& mid)
{
    const std::string prefix = first_fifteen + ",";
    if (line.rfind(prefix, 0) != 0) return false;
    const std::string tail = line.substr(prefix.size());
    const std::size_t comma = tail.find(',');
    if (comma == std::string::npos) return false;
    const std::string stamp = tail.substr(0, comma);
    // Microseconds since the Unix epoch: sixteen digits today, and a counter would be nine at most.
    if (stamp.size() < 12) return false;
    for (const char digit : stamp)
        if (digit < '0' || digit > '9') return false;
    return tail.substr(comma + 1) == mid;
}
}  // namespace

int main()
{
    test_support::TempDir root("order_recorder_test");
    const std::string prefix = (root / "session").string();
    const std::string log_path = prefix + "_orders.csv";

    // The recording: three submissions, one cancel, and the six reports the scripted venue answered with.
    std::vector<ExecutionReport> recorded;
    {
        ScriptedVenue venue;
        RecordingEngine engine(venue, prefix);
        engine.set_report_callback([&recorded](const ExecutionReport& report) { recorded.push_back(report); });
        drive_session(engine);
        engine.recorder().flush();
        assert(engine.recorder().summary().submissions == 3);
        assert(engine.recorder().summary().cancels == 1);
        assert(engine.recorder().summary().reports == 6);
        assert(engine.recorder().path() == log_path);
    }
    // Every query the interface answers with a default is forwarded, because a decorator that answers zero is not
    // silent: the strategy's queue-consumption refresh and the ledger's queue audit both read through this pointer.
    // Measured 2026-11-25, without these forwards `--record-orders` read 207 fills against 117 without it and the
    // queue profile reported zero orders reaching the front. The same failure as the wrapper that forgot
    // `on_queue_activity`, one layer down, and the reason `PaperBroker` and `OrderGateway` forward all six.
    {
        ScriptedVenue venue;
        RecordingEngine engine(venue, (root / "forward").string());
        assert(engine.queue_ahead_consumed() == 7);
        assert(engine.queue_ahead_consumed(Side::Buy) == 11);
        assert(engine.queue_ahead_consumed(Side::Sell) == 13);
        assert(engine.queue_ahead_levels_cleared(Side::Buy) == 17);
        assert(engine.queue_ahead_levels_cleared(Side::Sell) == 19);
        assert(engine.queue_ahead_from_quantity_changes(Side::Buy) == 23);
        assert(engine.queue_ahead_from_quantity_changes(Side::Sell) == 29);
        assert(engine.queue_ahead_at("BTC-PERPETUAL", Side::Buy, 6421.5) == 31);
        assert(engine.rejected_orders() == 37);
        // The L2 entry point reaches the venue's L2 entry point, not its BBO one: the interface's default
        // answers `process_bbo`, and forwarding only that turned every L2 update into a BBO update.
        BboQuote quote{};
        engine.process_l2_top(quote);
        assert(venue.l2_updates == 1);
        assert(venue.bbo_updates == 0);
        engine.process_bbo(quote);
        assert(venue.bbo_updates == 1);
    }
    assert(recorded.size() == 6);

    // The file says what the summary says: a header, then one row per call and one per report, and nothing else.
    const std::vector<std::string> written = lines_of(log_path);
    assert(written.size() == 11);
    assert(written[0] ==
           "seq,kind,order_id,symbol,side,price,qty,ts,exec_type,cancel_reason,reject_reason,liquidity_role,"
           "fee,owner,tif,local_us,mid,clip,queue_ahead");
    // Pinned rather than described: a column that moved would still parse, and these two lines are what say it
    // did not move. No quote was pushed in this block, so the mid is empty on every row -- a fact, not a zero.
    assert(row_is(written[1], "0,order,7,BTC-PERPETUAL,B,6421.5,10,100,,,,,,,gtc", ",1,"));
    assert(row_is(written[2], "1,report,7,BTC-PERPETUAL,B,6421.5,10,100,resting,none,none,unknown,0,,", ",1,0"));
    assert(row_is(written[3], "2,report,7,BTC-PERPETUAL,B,6421.5,5,105,trade,none,none,maker,-0.04,,", ",1,0"));
    // The cancel carries the submission's own fields and the session clock's last event (the fill at 105): a row an
    // analyst can count inside a window, which the earlier empty-cells shape could not be (measured 2026-11-29).
    assert(row_is(written[4], "3,cancel,7,BTC-PERPETUAL,B,6421.5,10,105,,,,,,,gtc", ",1,"));
    // The refusal keeps its class and gains the venue's own answer: `venue:51006` is the price band, and a record
    // that said only `venue` was the row an operator could not act on. The reader takes the class from the token
    // before the colon, so the replay below still reproduces the report sequence with the detail dropped.
    bool saw_reject_row = false;
    for (const std::string& row : written)
        if (row.find(",rejected,none,venue:51006,") != std::string::npos) saw_reject_row = true;
    assert(saw_reject_row);

    // The mid, which is the column a fill's spread is measured from: the decorator remembers the last two-sided top of
    // book and stamps every row with it, so the report carrying the trade reads the book the trade arrived into. A
    // one-sided quote has no midpoint, so it leaves the last one standing rather than writing half of a new one.
    {
        const std::string mid_prefix = (root / "mid").string();
        ScriptedVenue venue;
        RecordingEngine engine(venue, mid_prefix);
        BboQuote quote{};
        quote.bid_price = 0.2174;
        quote.ask_price = 0.2176;
        engine.process_bbo(quote);
        BboQuote one_sided{};
        one_sided.bid_price = 0.30;
        engine.process_l2_top(one_sided);
        engine.send_order(make_order(7, exchange::Side::Buy, 0.2174, 10, 100));
        engine.recorder().flush();
        assert(venue.bbo_updates == 1 && venue.l2_updates == 1);
        const std::vector<std::string> rows = lines_of(mid_prefix + "_orders.csv");
        assert(rows.size() == 4);
        assert(row_is(rows[1], "0,order,7,BTC-PERPETUAL,B,0.2174,10,100,,,,,,,gtc", "0.2175,1,"));
        assert(row_is(rows[2], "1,report,7,BTC-PERPETUAL,B,0.2174,10,100,resting,none,none,unknown,0,,", "0.2175,1,0"));
        assert(row_is(rows[3], "2,report,7,BTC-PERPETUAL,B,0.2174,5,105,trade,none,none,maker,-0.04,,", "0.2175,1,0"));
        // Read back: the parser carries both new columns, and the local stamp is the one clock two kinds share.
        const std::vector<OrderLogRow> parsed = read_order_log(mid_prefix + "_orders.csv");
        assert(parsed.size() == 3);
        assert(parsed[0].local_us > 0 && parsed[0].mid == 0.2175);
        assert(parsed[2].local_us >= parsed[0].local_us && parsed[2].mid == 0.2175);
    }

    // The replay: the same four calls against the file instead of the venue, and the reports have to be the same
    // sequence field for field -- but on the recorded clock. Every answer is held until the run's own clock is past
    // the timestamp it was recorded with, which is the amendment ADR 0005 records: a pull replay would hand the
    // strategy a fill the live session had not heard yet.
    {
        RecordedVenue replay(log_path);
        std::vector<ExecutionReport> replayed;
        replay.set_report_callback([&replayed](const ExecutionReport& report) { replayed.push_back(report); });
        drive_session(replay);
        // All six are queued and none is due: the recording's first answer is at ts=100 and this run has not declared
        // a clock yet.
        assert(replayed.empty());
        assert(replay.counters().reports == 0);
        assert(replay.counters().reports_pending == 6);

        replay.advance_to(99);
        assert(replayed.empty());
        // The clock passes the acknowledgement's own time; the session booked it during that event, so the first
        // decision that saw it was the next one's.
        replay.advance_to(100);
        assert(replayed.empty());
        replay.advance_to(101);
        assert(replayed.size() == 1 && replayed.front().exec_type == ExecType::Resting);
        replay.advance_to(105);
        assert(replayed.size() == 1);
        replay.advance_to(106);  // its fill, recorded at 105
        assert(replayed.size() == 2 && replayed.back().exec_type == ExecType::Trade);
        // The run ended before the recording did: the rest is released at the end and counted, rather than lost.
        assert(replay.counters().flushed_at_end == 0);
        replay.flush();
        assert(replayed.size() == recorded.size());
        for (std::size_t index = 0; index < replayed.size(); ++index)
            assert(same_report(replayed[index], recorded[index]));
        assert(replay.counters().submissions == 3);
        assert(replay.counters().cancels == 1);
        assert(replay.counters().reports == 6);
        assert(replay.counters().flushed_at_end == 4);
        assert(replay.counters().rows_left == 0);
    }

    // A run whose clock reaches every recorded answer needs no flush, and its counters say so.
    {
        RecordedVenue replay(log_path);
        std::vector<ExecutionReport> replayed;
        replay.set_report_callback([&replayed](const ExecutionReport& report) { replayed.push_back(report); });
        drive_session(replay);
        replay.advance_to(1000);
        assert(replayed.size() == 6);
        assert(replay.counters().flushed_at_end == 0);
        assert(replay.counters().rows_left == 0);
    }

    // A report's timestamp is the order's or the trade's own, not the moment the session booked it, so a recording's
    // report times are not monotone: two live orders interleave. The queue is released as a prefix, in file order, so
    // the sequence the session booked is the sequence a replay books -- a report whose own time has passed does not
    // jump ahead of the row before it.
    {
        const std::string interleaved = (root / "interleaved").string() + "_orders.csv";
        {
            std::ofstream out(interleaved);
            out << "seq,kind,order_id,symbol,side,price,qty,ts,exec_type,cancel_reason,reject_reason,"
                   "liquidity_role,fee,owner,tif,local_us,mid,clip,queue_ahead\n";
            out << "0,order,7,BTC-PERPETUAL,B,6421.5,10,100,,,,,,,gtc,1700000000000001,,1,\n";
            out << "1,report,7,BTC-PERPETUAL,B,6421.5,10,200,resting,none,none,unknown,0,,,1700000000000011,,1,0\n";
            out << "2,report,7,BTC-PERPETUAL,B,6421.5,5,150,trade,none,none,maker,0,,,1700000000000021,,1,0\n";
        }
        RecordedVenue replay(interleaved);
        std::vector<ExecutionReport> replayed;
        replay.set_report_callback([&replayed](const ExecutionReport& report) { replayed.push_back(report); });
        replay.send_order(make_order(7, exchange::Side::Buy, 6421.5, 10, 100));
        // The clock reaches the second report's time but not the first's, and the prefix holds: nothing is delivered
        // out of order.
        replay.advance_to(150);
        assert(replayed.empty());
        replay.advance_to(201);
        assert(replayed.size() == 2);
        assert(replayed[0].exec_type == ExecType::Resting && replayed[1].exec_type == ExecType::Trade);
    }

    // A replay that stops short of the recording's end is visible rather than silently fine: this is the count
    // that tells a reader the two sessions are not the same one.
    {
        RecordedVenue partial(log_path);
        partial.send_order(make_order(7, exchange::Side::Buy, 6421.5, 10, 100));
        // Two rows are held for the clock and seven more are unread, so nine of the file's ten have not reached this
        // run: that is the count which says the recording and the replay are not the same session.
        assert(partial.counters().rows_left == 9);
        assert(partial.counters().reports_pending == 2);
    }

    // A field the format cannot carry is refused when it is written, not escaped or truncated.
    {
        const std::string refused_prefix = (root / "refused").string();
        ScriptedVenue venue;
        RecordingEngine engine(venue, refused_prefix);
        bool refused = false;
        try
        {
            engine.send_order(make_order(1, exchange::Side::Buy, 10.0, 1, 1, "BTC,PERP"));
        }
        catch (const std::invalid_argument& error)
        {
            refused = std::string(error.what()).find("symbol") != std::string::npos;
        }
        assert(refused);
    }

    // A row that cannot be read is an error naming the file and the line, never a skipped row. The kind here is
    // one this protocol does not have, which is what a venue's new field would look like to an old reader.
    {
        const std::string broken = (root / "broken").string() + "_orders.csv";
        {
            std::ofstream out(broken);
            out << "seq,kind,order_id,symbol,side,price,qty,ts,exec_type,cancel_reason,reject_reason,"
                   "liquidity_role,fee,owner,tif,local_us,mid,clip,queue_ahead\n"
                << "0,fill,7,BTC-PERPETUAL,B,6421.5,10,100,,,,,0,,,1700000000000001,,1,0\n";
        }
        bool refused = false;
        try
        {
            read_order_log(broken);
        }
        catch (const std::runtime_error& error)
        {
            refused = names(error.what(), broken, 2);
        }
        assert(refused);
    }

    // A replay asked for something the recording does not hold names where the two parted company, rather than
    // answering from a different order's reports.
    {
        RecordedVenue replay(log_path);
        bool refused = false;
        try
        {
            replay.send_order(make_order(7, exchange::Side::Buy, 6000.0, 10, 100));
        }
        catch (const std::runtime_error& error)
        {
            refused = names(error.what(), log_path, 2);
        }
        assert(refused);
    }

    // A recording that is not there is an error naming the file, not a venue that answered nothing.
    {
        const std::string missing = (root / "missing").string() + "_orders.csv";
        bool refused = false;
        try
        {
            RecordedVenue replay(missing);
            (void)replay;
        }
        catch (const std::runtime_error& error)
        {
            refused = std::string(error.what()).find(missing) != std::string::npos;
        }
        assert(refused);
    }

    // A record is on disk as it is written, not when the session ends. Measured 2026-11-30: the NES seat wrote about
    // three dozen rows in its window, the stop ran past `TimeoutStopSec` and systemd SIGKILLed the process, and the file
    // read back as **0 bytes** -- the header and every row were still in the stream's buffer, so a two-hour window had no
    // record at all and the reader could not even say which refusal code it held. The assertions below are taken while
    // the writer is alive and holding the file open, which is the state a kill leaves behind.
    {
        const std::string alive_path = (root / "alive").string();
        OrderRecorder recorder(alive_path);
        const std::string alive_file = alive_path + "_orders.csv";
        assert(lines_of(alive_file).size() == 1);  // the header alone, before the session has done anything
        recorder.record_submission(make_order(900, exchange::Side::Buy, 100.5, 10, 1234));
        assert(lines_of(alive_file).size() == 2);
        recorder.record_cancel(900);
        assert(lines_of(alive_file).size() == 3);
    }

    // The opt-in book-side queue columns (`--log-book-queue`). The writer is fed a state directly here -- the
    // pipeline's own hook is pinned in `book_queue_test` -- so the arithmetic below is the formula, not a replay's
    // luck: the same five legacy columns, then the five trailing names, empty where the state cannot answer.
    {
        const std::string qprefix = (root / "queue").string();
        const std::string qpath = qprefix + "_orders.csv";
        BookQueueState state;
        const ExternalLevel bids[] = {ExternalLevel{.price = 0.0477, .quantity = 1000},
                                      ExternalLevel{.price = 0.0476, .quantity = 500}};
        const ExternalLevel asks[] = {ExternalLevel{.price = 0.0478, .quantity = 800},
                                      ExternalLevel{.price = 0.0479, .quantity = 300}};
        state.on_l2_depth("UP-USDT-SWAP", bids, 2, asks, 2);
        std::vector<ExecutionReport> queue_reports;
        {
            ScriptedVenue venue;
            RecordingEngine engine(venue, qprefix, &state);
            engine.set_report_callback(
                [&queue_reports](const ExecutionReport& report) { queue_reports.push_back(report); });
            BboQuote quote{};
            quote.bid_price = 0.0477;
            quote.ask_price = 0.0478;
            engine.process_bbo(quote);
            engine.send_order(make_order(7, exchange::Side::Buy, 0.0477, 100, 100, "UP-USDT-SWAP"));
            // The public trade arrives after the fill, and the book the cancel lands against is updated.
            state.on_trade(MarketTrade{105, "UP-USDT-SWAP", 0.0477, 300, Side::Sell, 0, "okx"});
            const ExternalLevel bid2[] = {ExternalLevel{.price = 0.0477, .quantity = 700},
                                          ExternalLevel{.price = 0.0476, .quantity = 500}};
            state.on_l2_depth("UP-USDT-SWAP", bid2, 2, asks, 2);
            engine.cancel_order(7);
            engine.recorder().flush();
        }
        const std::vector<std::string> qrows = lines_of(qpath);
        assert(qrows.size() == 6);
        assert(qrows[0] ==
               "seq,kind,order_id,symbol,side,price,qty,ts,exec_type,cancel_reason,reject_reason,liquidity_role,"
               "fee,owner,tif,local_us,mid,clip,queue_ahead,queue_ahead_book,queue_share_book,level_depth_book,"
               "sweep_book,order_age_book");
        // Submission: displayed 1000 at the 0.0477 bid, no own resting yet; own = 100, ahead = 1000, share = 100/1100.
        assert(qrows[1].rfind("0,order,7,UP-USDT-SWAP,B,0.0477,100,100,,,,,,,gtc,", 0) == 0);
        // The five queue columns are the row's tail: ahead, share, depth, sweep, age.
        assert(qrows[1].ends_with("1000,0.090909,1000,0,0"));
        // Resting ack and trade: own 100 at the level, ahead 900, share 100/1000, depth 1000. The trade's own print was
        // not yet in the trade feed, so the fill row carries the fallback 50 in sweep.
        assert(qrows[2].rfind("1,report,7,UP-USDT-SWAP,B,0.0477,100,100,resting,none,none,unknown,0,,", 0) == 0);
        assert(qrows[3].rfind("2,report,7,UP-USDT-SWAP,B,0.0477,50,105,trade,none,none,maker,-0.04,,", 0) == 0);
        // Cancel request and cancel acknowledgement: own remaining 50, displayed 700, ahead 650, share 50/700,
        // sweep 300 from the public print that hit our side at 0.0477 since the submission.
        assert(qrows[4].rfind("3,cancel,7,UP-USDT-SWAP,B,0.0477,100,105,,,,,,,gtc,", 0) == 0);
        // The scripted cancel acknowledgement carries no symbol of its own; the recorder still knows the order the id
        // names, which is where its queue fields come from.
        assert(qrows[5].rfind("4,report,7,,B,0,0,110,cancelled,user,none,unknown,0,,", 0) == 0);
        // Read back: the five fields carry the numbers above, every row says which shape it is, and the age is a
        // non-negative millisecond count that never decreases.
        const std::vector<OrderLogRow> parsed = read_order_log(qpath);
        assert(parsed.size() == 5);
        for (const OrderLogRow& row : parsed) assert(row.book_queue_columns);
        assert(parsed[0].queue_ahead_book == 1000 && parsed[0].level_depth_book == 1000);
        assert(parsed[0].sweep_book == 0 && parsed[0].order_age_book == 0);
        assert(std::abs(parsed[0].queue_share_book - 100.0 / 1100.0) < 1e-6);
        assert(parsed[1].queue_ahead_book == 900 && parsed[1].level_depth_book == 1000);
        assert(std::abs(parsed[1].queue_share_book - 0.1) < 1e-9 && parsed[1].sweep_book == 0);
        assert(parsed[2].queue_ahead_book == 900 && parsed[2].sweep_book == 50);
        assert(parsed[3].queue_ahead_book == 650 && parsed[3].level_depth_book == 700 && parsed[3].sweep_book == 300);
        assert(std::abs(parsed[3].queue_share_book - 50.0 / 700.0) < 1e-6);
        assert(parsed[4].queue_ahead_book == 650 && parsed[4].sweep_book == 300);
        assert(parsed[1].order_age_book <= parsed[2].order_age_book);
        assert(parsed[2].order_age_book <= parsed[3].order_age_book);
        // The reader replays the extended recording to the same reports, on the recorded clock: the five extra fields
        // are a writer's measurement and the venue's answer is unchanged.
        {
            RecordedVenue replay(qpath);
            std::vector<ExecutionReport> replayed;
            replay.set_report_callback([&replayed](const ExecutionReport& report) { replayed.push_back(report); });
            replay.send_order(make_order(7, exchange::Side::Buy, 0.0477, 100, 100, "UP-USDT-SWAP"));
            replay.advance_to(101);
            assert(replayed.size() == 1 && replayed[0].exec_type == ExecType::Resting);
            replay.advance_to(106);
            assert(replayed.size() == 2 && replayed[1].exec_type == ExecType::Trade);
            replay.cancel_order(7);
            replay.advance_to(111);
            assert(replayed.size() == 3 && replayed[2].exec_type == ExecType::Cancelled);
            assert(replayed.size() == queue_reports.size());
            for (std::size_t index = 0; index < replayed.size(); ++index)
                assert(same_report(replayed[index], queue_reports[index]));
        }
        // The legacy recording of the first block still reads as the legacy shape.
        assert(!read_order_log(log_path).front().book_queue_columns);
        assert(read_order_log(log_path).front().queue_ahead_book == 0);
    }

    // Our own resting orders at the level are subtracted from the displayed depth: a second order at the same price
    // sees the first one in our size, not ahead of us, and its share is our size / level depth.
    {
        const std::string two = (root / "queue_two").string();
        BookQueueState state;
        const ExternalLevel bids[] = {ExternalLevel{.price = 0.0477, .quantity = 1000}};
        const ExternalLevel asks[] = {ExternalLevel{.price = 0.0478, .quantity = 800}};
        state.on_l2_depth("UP-USDT-SWAP", bids, 1, asks, 1);
        OrderRecorder recorder(two, &state);
        recorder.record_submission(make_order(1, exchange::Side::Buy, 0.0477, 100, 100, "UP-USDT-SWAP"));
        recorder.record_submission(make_order(2, exchange::Side::Buy, 0.0477, 200, 101, "UP-USDT-SWAP"));
        recorder.flush();
        const std::vector<OrderLogRow> rows = read_order_log(two + "_orders.csv");
        assert(rows.size() == 2);
        assert(rows[0].queue_ahead_book == 1000 && rows[0].level_depth_book == 1000);
        assert(std::abs(rows[0].queue_share_book - 100.0 / 1100.0) < 1e-6);
        assert(rows[1].queue_ahead_book == 900 && rows[1].level_depth_book == 1000);
        assert(std::abs(rows[1].queue_share_book - 0.25) < 1e-9);
    }

    // No L2 view yet: the five cells are empty, never a fabricated zero, and the row still reads as the extended
    // shape. A cancel of an order this recorder never saw is empty for the same reason (its fields are empty).
    {
        const std::string noview = (root / "queue_noview").string();
        BookQueueState state;
        OrderRecorder recorder(noview, &state);
        recorder.record_submission(make_order(3, exchange::Side::Buy, 0.0477, 10, 100, "UP-USDT-SWAP"));
        recorder.record_cancel(999);
        recorder.flush();
        const std::vector<std::string> rows = lines_of(noview + "_orders.csv");
        assert(rows.size() == 3);
        assert(rows[1].substr(rows[1].size() - 6) == ",,,,,,");
        assert(rows[2].substr(rows[2].size() - 6) == ",,,,,,");
        const std::vector<OrderLogRow> parsed = read_order_log(noview + "_orders.csv");
        assert(parsed.size() == 2 && parsed[0].book_queue_columns && parsed[1].book_queue_columns);
        assert(parsed[0].queue_ahead_book == 0 && parsed[0].level_depth_book == 0 && parsed[0].order_age_book == 0);
        assert(parsed[1].queue_ahead_book == 0 && parsed[1].order_age_book == 0);
    }

    // A malformed extended cell is refused naming the file and the line, like every other refusal in the pair.
    {
        const std::string bad = (root / "queue_bad").string() + "_orders.csv";
        {
            std::ofstream out(bad);
            out << "seq,kind,order_id,symbol,side,price,qty,ts,exec_type,cancel_reason,reject_reason,"
                   "liquidity_role,fee,owner,tif,local_us,mid,clip,queue_ahead,queue_ahead_book,queue_share_book,"
                   "level_depth_book,sweep_book,order_age_book\n"
                << "0,order,7,UP-USDT-SWAP,B,0.0477,100,100,,,,,,,gtc,1700000000000001,0.04775,1,,1000,1.5,"
                   "1000,0,0\n";
        }
        bool refused = false;
        try
        {
            read_order_log(bad);
        }
        catch (const std::runtime_error& error)
        {
            refused = names(error.what(), bad, 2) &&
                      std::string(error.what()).find("between 0 and 1") != std::string::npos;
        }
        assert(refused);
        // A row of the legacy width in an extended file is a missing column, not a row to guess at.
        const std::string short_row = (root / "queue_short").string() + "_orders.csv";
        {
            std::ofstream out(short_row);
            out << "seq,kind,order_id,symbol,side,price,qty,ts,exec_type,cancel_reason,reject_reason,"
                   "liquidity_role,fee,owner,tif,local_us,mid,clip,queue_ahead,queue_ahead_book,queue_share_book,"
                   "level_depth_book,sweep_book,order_age_book\n"
                << "0,order,7,UP-USDT-SWAP,B,0.0477,100,100,,,,,,,gtc,1700000000000001,0.04775,1,,"
                << "1000,0.1,1000,0\n";
        }
        bool short_refused = false;
        try
        {
            read_order_log(short_row);
        }
        catch (const std::runtime_error& error)
        {
            short_refused = names(error.what(), short_row, 2);
        }
        assert(short_refused);
    }


    return 0;
}
