#pragma once

#include <cstdint>
#include <fstream>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "exchange/execution_report.h"
#include "exchange/order.h"

class BookQueueState;
class ShadowState;
struct ShadowValues;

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

**The book-side queue columns are opt-in and write-only.** With `--log-book-queue` (off by default) five
columns are appended after `queue_ahead`: `queue_ahead_book` (size ahead at our price and side), `queue_share_book`
(our resting size at the level / that size + `queue_ahead_book`, six decimal places), `level_depth_book` (the displayed size at our
price), `sweep_book` (public volume that hit our side at our price since the order was submitted; at a fill row
the fill's own quantity is included even when the venue's trade feed has not delivered it yet) and
`order_age_book` (milliseconds from the submission row's local clock to this row, 0 on the submission). `queue_ahead_book`,
`level_depth_book` and `sweep_book` are in the engine's raw units -- the same units as `qty` and `queue_ahead` on the
same row, one contract being 1e7 units on UP/DNA/NES and 1e8 on OL -- and are not converted to contracts; the share
and the age are a ratio and milliseconds. They are
computed from `BookQueueState`, the engine's own L2 view plus our tracked resting orders, and nothing in the
strategy, the matcher or the accounting reads them. With the flag off the header and every row are byte for byte
what they were before the columns existed, so a replay is unchanged; the reader accepts a recording of either
shape and ignores the extra fields when it replays it. A field the view cannot answer is written empty (no L2
view yet for the symbol, a cancel of an order this recorder never saw, no trade seen for the fill-ms fallback),
never a fabricated zero: the reader reads an empty cell as zero, the same rule `mid` already follows.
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
    // recorder creates its own: a recording is written next to what it describes. A non-null `book_queue`
    // turns on the five book-side queue columns (the `--log-book-queue` switch): the writer then reads that
    // state at every submission, report and cancel, and the header carries the five extra names. Null, the
    // default, writes the legacy shape byte for byte.
    explicit OrderRecorder(std::string prefix, const BookQueueState* book_queue = nullptr,
                           ShadowState* shadow_state = nullptr);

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
    // quantity or the window cannot count it. `remaining` is tracked from the reports so the queue columns know our
    // own resting size at the level; `submitted_local_us` and `sweep_base` are the two baselines the age and sweep
    // are measured from.
    struct Submitted
    {
        std::string symbol;
        exchange::Side side{exchange::Side::Buy};
        double price{0.0};
        uint64_t qty{0};
        std::string owner;
        TimeInForce time_in_force{TimeInForce::Gtc};
        uint64_t clip{1};
        uint64_t remaining{0};
        uint64_t submitted_local_us{0};
        uint64_t sweep_base{0};
    };
    struct LevelKey
    {
        std::string symbol;
        exchange::Side side{exchange::Side::Buy};
        int64_t price{0};
        bool operator==(const LevelKey& other) const
        {
            return side == other.side && price == other.price && symbol == other.symbol;
        }
    };
    struct LevelKeyHash
    {
        std::size_t operator()(const LevelKey& key) const
        {
            std::size_t hash = std::hash<std::string>{}(key.symbol);
            hash ^= std::hash<int>{}(static_cast<int>(key.side)) + 0x9e3779b9u + (hash << 6) + (hash >> 2);
            hash ^= std::hash<int64_t>{}(key.price) + 0x9e3779b9u + (hash << 6) + (hash >> 2);
            return hash;
        }
    };
    // The five optional columns as the writer emits them: empty where the state cannot answer. One helper per row
    // kind so the submission, the report and the cancel agree on the formula; see the header comment above for
    // what each one is.
    struct QueueText
    {
        std::string ahead;
        std::string share;
        std::string depth;
        std::string sweep;
        std::string age;
    };
    // The twelve opt-in V1 shadow columns (`--log-shadow-state`), appended after the five book-side columns:
    // tracker queue/own-share/level/sweep/age, L1 FV/sigma/delta, and the EV/cancel shadow (keep/new/eps/decision).
    // Empty where the state cannot answer.
    struct ShadowText
    {
        std::string ahead;
        std::string share;
        std::string depth;
        std::string sweep;
        std::string age;
        std::string fv;
        std::string sigma;
        std::string delta;
        std::string ev_keep;
        std::string ev_new;
        std::string eps;
        std::string decision;
    };
    ShadowText shadow_text(const ShadowValues& values) const;
    static int64_t price_key(double price);
    QueueText queue_for_submission(const exchange::Order& order, uint64_t now);
    QueueText queue_for_cancel(uint64_t order_id, uint64_t now);
    QueueText queue_for_report(const ExecutionReport& report, uint64_t now);
    uint64_t own_resting_at(const Submitted& submitted) const;
    void remove_own(const Submitted& submitted, uint64_t quantity);

    std::string prefix_;
    std::string path_;
    std::ofstream out_;
    uint64_t sequence_{0};
    uint64_t last_ts_{0};
    // Zero until a two-sided quote has been seen: the column then reads empty, which is a fact and not a price.
    double last_mid_{0.0};
    const BookQueueState* book_queue_{nullptr};
    ShadowState* shadow_state_{nullptr};
    std::unordered_map<uint64_t, Submitted> submitted_;
    std::unordered_map<LevelKey, uint64_t, LevelKeyHash> own_resting_;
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
    // The optional book-side queue columns; zero when the recording is the legacy nineteen-column shape or a
    // row left the cell empty. `book_queue_columns` says which shape the file was.
    bool book_queue_columns{false};
    uint64_t queue_ahead_book{0};
    double queue_share_book{0.0};
    uint64_t level_depth_book{0};
    uint64_t sweep_book{0};
    uint64_t order_age_book{0};
    // The optional V1 shadow columns; `shadow_columns` says which shape the file was. Empty cells read as zero /
    // no decision. `*_tracked` are engine units (same convention as `qty` / `*_book`), the bps columns are bps.
    bool shadow_columns{false};
    double queue_ahead_tracked{0.0};
    double queue_share_tracked{0.0};
    double level_depth_tracked{0.0};
    double sweep_tracked{0.0};
    double order_age_tracked{0.0};
    double fv_shadow_bps{0.0};
    double sigma_short_shadow_bps{0.0};
    double delta_bps_shadow{0.0};
    double ev_keep_shadow_bps{0.0};
    double ev_new_shadow_bps{0.0};
    double eps_shadow_bps{0.0};
    std::string shadow_decision;
};

// Reads a recording. Throws std::runtime_error naming the file and the line for a row that cannot be
// read -- a missing column, a kind that is not one of the three, a sequence number out of order, a token
// that is not in its table -- rather than skipping it.
std::vector<OrderLogRow> read_order_log(const std::string& path);
