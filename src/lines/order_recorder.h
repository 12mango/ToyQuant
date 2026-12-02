#pragma once

#include <cstdint>
#include <fstream>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "exchange/execution_report.h"
#include "exchange/order.h"

/*
-------------------------------------------
 OrderRecorder
-------------------------------------------

Writes the order leg of a session -- what went out and what came back -- to `<prefix>_orders.csv`, so a
live session can be replayed and compared instead of believed. This is step three of ADR 0005 and the
second recorder in the tree: `MarketEventRecorder` writes market data in the shapes the replay already
reads, and this writes the venue's side in a shape of its own, because an execution report has no column
in the replay formats and inventing one there would put a venue's field into a format a second reader
has to keep in step with.

    seq,kind,order_id,symbol,side,price,qty,ts,exec_type,cancel_reason,reject_reason,liquidity_role,fee,owner,tif,local_us,mid

`kind` is `order` (a submission), `cancel` or `report`. A submission records what the strategy asked for
and a report records what the venue answered, field for field, which is what makes the reader's claim
possible: `RecordedVenue` replays this file as an engine and has to produce the same reports rather than
similar ones. Only a report fills the report columns -- `exec_type`, the two reasons, `liquidity_role`,
`fee` -- so a submission leaves them empty. A cancel carries the id **and the submission's own fields**
(symbol, side, price, quantity, owner, time in force) plus the session clock's last event time, because a
window's question is "what was cancelled, where and when" and a row holding only an id cannot be counted
inside one: measured 2026-11-29, 679 cancel rows sat in a record with no symbol and no time, so the
post-only question could not be read per window at all. Its `ts` is the last event the recorder saw rather
than a wall clock, so two replays of one file still agree.

What the file carries as time is the session's own clock -- the event a submission was decided at and the
timestamp a report arrived with -- because that is what a replay has to agree with. A wall-clock time
would make two runs of the same recording differ.

**`local_us` is a second clock on purpose, and it is the only column read as one.** It is the writing
process's own wall clock in **microseconds since the Unix epoch**, taken when the row is written, and it is
on every kind, so `report.local_us - order.local_us` for one id is that order's round trip measured on one
clock. It cannot be the session clock: a submission carries the engine's event time and a report carries
the venue frame's *market* time, and measured 2026-11-30 that made 359 of 738 first reports on the
2026-11-29 window predate their own submission -- a p50 over the half that lined up would have been a
number about the clocks. `ts` is never to be subtracted across kinds; `local_us` always may be, within one
file. The two columns sit at the end so a reader that only knows the first fifteen still parses them.

**`mid` is the midpoint of the last top of book this writer saw**, written on every row: at a submission it
is the book the decision was made against, at a report it is the book the answer arrived into, which is the
one a fill's spread is measured from. Empty means no quote had been seen yet, and a reader reads that as
zero rather than inventing a mid. It is a *last seen* value, not a reconstruction: a desk wants the mid at
the fill instant, and the last event the process had is the closest thing it can honestly claim.

A value the format cannot carry is refused rather than written approximately: a symbol or an owner holding
the comma the file splits on, a price that does not round-trip through the shortest decimal, or a report
whose type is not one of the six. The reader refuses the same things from the other side, naming the file
and the line, because a recording with a hole in it replays to a session that never happened.
*/

// One line per row, so `wc -l` and this line have to agree: submissions + cancels + reports rows after the
// header, and nothing else in the file.
struct OrderLogSummary
{
    uint64_t submissions{0};
    uint64_t cancels{0};
    uint64_t reports{0};

    std::string to_log_string() const;
};

class OrderRecorder
{
   public:
    // The recording is `<prefix>_orders.csv`. An empty prefix is an error rather than a file called
    // `_orders.csv`, and the directory is created if it is missing, for the same reason the market
    // recorder creates its own: a recording is written next to what it describes.
    explicit OrderRecorder(std::string prefix);

    // The three things a venue leg contains. Each is one row, and the order they are called in is the
    // order the file keeps, so a replay reads the session the way it happened.
    void record_submission(const exchange::Order& order);
    void record_cancel(uint64_t order_id);
    void record_report(const ExecutionReport& report);

    // The book every following row is stamped against. A mid needs both sides -- a one-sided quote, or a zero
    // price, leaves the previous one standing rather than writing half a mid -- because the column's job is to
    // say what the book was, and a mid invented from one side is not that.
    void note_book(double bid_price, double ask_price);

    void flush();

    const OrderLogSummary& summary() const { return summary_; }
    const std::string& path() const { return path_; }

   private:
    void write_row(std::string row);
    void require_writable(std::string_view value, const char* what) const;

    // What a submission said, kept by id so a cancel can name what it cancelled. The map is the recorder's, not the
    // venue's: a cancel arrives with an id only, and the row a window is read from has to say symbol, side, price and
    // quantity or the window cannot count it.
    struct Submitted
    {
        std::string symbol;
        exchange::Side side{exchange::Side::Buy};
        double price{0.0};
        uint64_t qty{0};
        std::string owner;
        TimeInForce time_in_force{TimeInForce::Gtc};
        uint64_t clip{1};
    };

    std::string prefix_;
    std::string path_;
    std::ofstream out_;
    uint64_t sequence_{0};
    uint64_t last_ts_{0};
    // Zero until a two-sided quote has been seen: the column then reads empty, which is a fact and not a price.
    double last_mid_{0.0};
    std::unordered_map<uint64_t, Submitted> submitted_;
    OrderLogSummary summary_;
};

enum class OrderLogKind : uint8_t
{
    Submission = 0,
    Cancel,
    Report
};

// One row of a recording, read back. `line` is the line it came from, so a disagreement between a
// replay and its recording can name where in the file the two parted company.
struct OrderLogRow
{
    OrderLogKind kind{OrderLogKind::Report};
    uint64_t line{0};
    uint64_t order_id{0};
    std::string symbol;
    exchange::Side side{exchange::Side::Buy};
    double price{0.0};
    uint64_t quantity{0};
    uint64_t ts{0};
    ExecType exec_type{ExecType::Resting};
    CancelReason cancel_reason{CancelReason::None};
    RejectReason reject_reason{RejectReason::None};
    LiquidityRole liquidity_role{LiquidityRole::Unknown};
    double fee{0.0};
    std::string owner;
    TimeInForce time_in_force{TimeInForce::Gtc};
    // The writer's own clock in microseconds since the epoch, and the mid it last saw (0 when the row carried
    // none). Different units on purpose: `ts` is the session's clock, this one is the file's.
    uint64_t local_us{0};
    double mid{0.0};
};

// Reads a recording. Throws std::runtime_error naming the file and the line for a row that cannot be
// read -- a missing column, a kind that is not one of the three, a sequence number out of order, a token
// that is not in its table -- rather than skipping it.
std::vector<OrderLogRow> read_order_log(const std::string& path);
