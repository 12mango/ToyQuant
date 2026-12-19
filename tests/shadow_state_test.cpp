// The V1 observation/shadow layer behind `--log-shadow-state`: the tracker's queue arithmetic on a synthetic
// level, the L1 state (microprice, OFI, dual-scale sigma, FV, delta), the EV/cancel decision and the re-place
// comparison, the flag's refusals and the record's 19/24/36-column shapes with the 19- and 24-column bytes
// unchanged when the flag is off.  Log-only: nothing here reads a strategy, matcher or accounting value.

#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstdlib>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

#include "app/app_config.h"
#include "exchange/book_queue.h"
#include "exchange/shadow_state.h"
#include "lines/order_recorder.h"
#include "support/test_support.h"

namespace
{
constexpr double kContract = 1e7;  // UP/DNA/NES: 1 contract = ctVal 10 * quantity_scale 1e6 engine units

ExternalLevel lvl(double price, double contracts)
{
    return ExternalLevel{price, static_cast<uint64_t>(std::llround(contracts * kContract))};
}
MarketTrade trd(uint64_t ts, double price, double contracts, Side aggressor)
{
    return MarketTrade{ts, "UP-USDT-SWAP", price, static_cast<uint64_t>(std::llround(contracts * kContract)),
                       aggressor, 0, "okx"};
}
exchange::Order make_order(uint64_t id, double price, double contracts, uint64_t ts)
{
    exchange::Order order;
    order.id = id;
    order.symbol = "UP-USDT-SWAP";
    order.side = exchange::Side::Buy;
    order.type = exchange::OrderType::Limit;
    order.price = price;
    order.qty = static_cast<uint64_t>(std::llround(contracts * kContract));
    order.remaining = order.qty;
    order.ts = ts;
    order.owner = "MarketMaker";
    return order;
}
ExecutionReport report_of(const exchange::Order& order, ExecType type, uint64_t qty, uint64_t ts)
{
    ExecutionReport r;
    r.order_id = order.id;
    r.symbol = order.symbol;
    r.side = order.side;
    r.price = order.price;
    r.quantity = qty;
    r.ts = ts;
    r.exec_type = type;
    r.owner = order.owner;
    return r;
}
// A two-sided ten-level-ish ladder with a stable top five and a touch at 0.0477 / 0.0478.
void feed_book(ShadowState& state, uint64_t ts, double bid_ct = 20.0, double ask_ct = 15.0, double bid_px = 0.0477,
               double ask_px = 0.0478)
{
    ExternalLevel bids[] = {lvl(bid_px, bid_ct), lvl(bid_px - 0.0001, 30), lvl(bid_px - 0.0002, 40),
                            lvl(bid_px - 0.0003, 50), lvl(bid_px - 0.0004, 60)};
    ExternalLevel asks[] = {lvl(ask_px, ask_ct), lvl(ask_px + 0.0001, 20), lvl(ask_px + 0.0002, 25),
                            lvl(ask_px + 0.0003, 30), lvl(ask_px + 0.0004, 35)};
    state.on_l2_depth("UP-USDT-SWAP", bids, 5, asks, 5, ts);
}
// Warm the dual-scale sigma: >= 30 one-second mid returns.
void warm_sigma(ShadowState& state, uint64_t start_ms)
{
    for (int i = 0; i <= 34; ++i)
    {
        const double bid = (i % 2 == 0) ? 0.0477 : 0.0476;
        const uint64_t ts = start_ms + static_cast<uint64_t>(i) * 1000;
        ExternalLevel bids[] = {lvl(bid, 20), lvl(bid - 0.0001, 30), lvl(bid - 0.0002, 40), lvl(bid - 0.0003, 50),
                                lvl(bid - 0.0004, 60)};
        ExternalLevel asks[] = {lvl(bid + 0.0001, 15), lvl(bid + 0.0002, 20), lvl(bid + 0.0003, 25),
                                lvl(bid + 0.0004, 30), lvl(bid + 0.0005, 35)};
        state.on_l2_depth("UP-USDT-SWAP", bids, 5, asks, 5, ts);
    }
}
}  // namespace

int main()
{
    // -------------------------------------------------------------------------------------------------
    // 1. Queue tracker: entry external queue at ACK, trade consumption, unexplained decrease pro-rata, own
    //    share, sweep, fill (with the same-millisecond fallback) and age.
    // -------------------------------------------------------------------------------------------------
    {
        ShadowState state(true, 0.0001, kContract, ShadowState::Allocation::ProRata);
        warm_sigma(state, 1000000);
        const uint64_t base = 1040000;
        feed_book(state, base, 20.0, 15.0);
        const auto order = make_order(1, 0.0477, 10.0, base);
        const ShadowValues sub = state.on_submission(order, 5000000);
        assert(sub.has_queue);
        assert(std::abs(sub.queue_ahead - 20.0 * kContract) < 1.0);  // external displayed at our price, no own yet
        assert(std::abs(sub.level_depth - 20.0 * kContract) < 1.0);
        assert(std::abs(sub.queue_share - 10.0 / 30.0) < 1e-9);  // (own before + new) / (that + external)
        assert(sub.has_fv);                                        // the L1 state is warm
        assert(sub.has_sigma);
        assert(sub.has_delta);
        assert(sub.decision.empty());  // no previous cancel to compare against
        assert(!sub.has_ev);

        // ACK: our 10 contracts are now ours at the level; the external queue is unchanged.
        const ExecutionReport resting = report_of(order, ExecType::Resting, order.qty, base + 100);
        const ShadowValues ack = state.on_report(resting, 5000100);
        assert(ack.has_queue);
        assert(std::abs(ack.queue_ahead - 20.0 * kContract) < 1.0);
        assert(std::abs(ack.queue_share - 10.0 / 30.0) < 1e-9);
        assert(ack.age_ms >= 0.0);

        // The live feed publishes our resting 10 contracts a moment after the ACK: displayed 20 -> 30 (external 20
        // + ours 10); external is unchanged, so the queue ahead stays 20.
        feed_book(state, base + 150, 30.0, 15.0);
        // A 5-contract sell print at our price consumes 5 from the front; sweep 5.
        state.on_trade(trd(base + 200, 0.0477, 5.0, Side::Sell));
        // The book then shows 15 contracts at 0.0477 (20 - 5 traded - 10 cancelled): own 10, external 5.
        // External was 20, so r = 15; cancels = 15 - 5 = 10; pro-rata q = 15 - 15 * 10 / 20 = 7.5.
        feed_book(state, base + 300, 15.0, 15.0);

        // Fill report for 10 contracts at the fill's ms: q at the start of the ms was 7.5; sweep = public 5 + the
        // fill's 10 not yet seen in the public feed at this ms (its public print lags) = 15.
        const ExecutionReport fill = report_of(order, ExecType::Trade, order.qty, base + 400);
        const ShadowValues fv_row = state.on_report(fill, 5000500);
        assert(fv_row.has_queue);
        assert(std::abs(fv_row.queue_ahead - 7.5 * kContract) < 1.0);
        assert(std::abs(fv_row.queue_share - 10.0 / 17.5) < 1e-9);
        assert(std::abs(fv_row.level_depth - 15.0 * kContract) < 1.0);
        assert(std::abs(fv_row.sweep - 15.0 * kContract) < 1.0);
        assert(std::abs(fv_row.ev_keep_bps) == 0.0 && fv_row.decision.empty());
        state.on_report(report_of(order, ExecType::Filled, order.qty, base + 400), 5000501);
    }

    // -------------------------------------------------------------------------------------------------
    // 2. Conservative allocation: an unexplained decrease removes nothing from the queue ahead.
    // -------------------------------------------------------------------------------------------------
    {
        ShadowState state(true, 0.0001, kContract, ShadowState::Allocation::Conservative);
        warm_sigma(state, 2000000);
        const uint64_t base = 2040000;
        feed_book(state, base, 20.0, 15.0);
        const auto order = make_order(2, 0.0477, 10.0, base);
        state.on_submission(order, 6000000);
        state.on_report(report_of(order, ExecType::Resting, order.qty, base + 100), 6000100);
        feed_book(state, base + 150, 30.0, 15.0);                   // the feed publishes our order (20 -> 30)
        state.on_trade(trd(base + 200, 0.0477, 5.0, Side::Sell));  // q 20 -> 15
        feed_book(state, base + 300, 15.0, 15.0);                   // cancels 10; conservative keeps q
        const ShadowValues fill = state.on_report(report_of(order, ExecType::Trade, order.qty, base + 400), 6000500);
        assert(std::abs(fill.queue_ahead - 15.0 * kContract) < 1.0);  // 15, not the pro-rata 7.5
        assert(std::abs(fill.queue_share - 10.0 / 25.0) < 1e-9);
    }

    // -------------------------------------------------------------------------------------------------
    // 3. Replay feed (feed_includes_own = false): the public ladder carries none of our orders, so own size is
    //    not subtracted from the displayed depth; the entry queue is the displayed depth itself.
    // -------------------------------------------------------------------------------------------------
    {
        ShadowState state(false, 0.0001, kContract);
        feed_book(state, 3000000, 20.0, 15.0);
        const auto order = make_order(3, 0.0477, 10.0, 3000000);
        const ShadowValues sub = state.on_submission(order, 7000000);
        assert(std::abs(sub.queue_ahead - 20.0 * kContract) < 1.0);
        state.on_report(report_of(order, ExecType::Resting, order.qty, 3000100), 7000100);
        // A displayed decrease to 15 with no public trade prints: external 20 -> 15, pro-rata q 20 -> 15.
        feed_book(state, 3000200, 15.0, 15.0);
        const ShadowValues fill = state.on_report(report_of(order, ExecType::Trade, order.qty, 3000300), 7000300);
        assert(std::abs(fill.queue_ahead - 15.0 * kContract) < 1.0);
    }

    // -------------------------------------------------------------------------------------------------
    // 4. EV/cancel shadow: a shallow quote (edge < all-in AS + fee) has EV_keep < 0 -> CANCEL; a deep quote has
    //    EV_keep > 0 and its tail is worse -> KEEP; a re-place of a deep order by a shallow one on the same side
    //    is KEEP (the hurdle would have kept the deep queue).
    // -------------------------------------------------------------------------------------------------
    {
        ShadowState state(true, 0.0001, kContract);
        warm_sigma(state, 4000000);
        const uint64_t base = 4040000;
        // Shallow: one tick behind the mid (edge ~10.5 bps) against an all-in AS of 2.4 ticks (~52 bps) + 2 bps.
        feed_book(state, base, 20.0, 15.0);
        auto shallow = make_order(10, 0.0477, 10.0, base);
        state.on_submission(shallow, 8000000);
        state.on_report(report_of(shallow, ExecType::Resting, shallow.qty, base + 100), 8000100);
        const ShadowValues cancel_shallow = state.on_cancel_request(10, 8000200);
        assert(cancel_shallow.has_ev);
        assert(cancel_shallow.ev_keep_bps < 0.0);
        assert(cancel_shallow.decision == "CANCEL");
        state.on_report(report_of(shallow, ExecType::Cancelled, shallow.qty, base + 200), 8000300);

        // Deep: 4.5 ticks behind the mid (edge ~94 bps); the queue ahead is the displayed 60 contracts.
        auto deep = make_order(11, 0.0473, 10.0, base + 300);
        const ShadowValues deep_sub = state.on_submission(deep, 8000400);
        // Re-placing a negative-EV old quote (the shallow one just cancelled) is REPLACE: the hurdle would not keep it.
        assert(deep_sub.has_ev);
        assert(deep_sub.ev_keep_bps < 0.0);
        assert(deep_sub.decision == "REPLACE");
        state.on_report(report_of(deep, ExecType::Resting, deep.qty, base + 400), 8000500);
        const ShadowValues cancel_deep = state.on_cancel_request(11, 8000600);
        assert(cancel_deep.has_ev);
        assert(cancel_deep.ev_keep_bps > 0.0);
        assert(cancel_deep.ev_new_bps <= cancel_deep.ev_keep_bps);  // rejoining at the same price is worse
        assert(cancel_deep.eps_bps >= 0.0);
        assert(cancel_deep.decision == "KEEP");
        state.on_report(report_of(deep, ExecType::Cancelled, deep.qty, base + 500), 8000700);

        // Re-place the deep order with a shallow one on the same side: ev_new (shallow, negative) < ev_keep (deep),
        // so the hurdle would have KEPT the old order; the old engine replaced it.
        auto shallow2 = make_order(12, 0.0477, 10.0, base + 600);
        const ShadowValues repl = state.on_submission(shallow2, 8000800);
        assert(repl.has_ev);
        assert(repl.decision == "KEEP");
        assert(repl.ev_keep_bps > 0.0);
        assert(repl.ev_new_bps < repl.ev_keep_bps);
        state.on_report(report_of(shallow2, ExecType::Resting, shallow2.qty, base + 700), 8000900);

        // A re-place of a negative-EV old quote logs REPLACE even when the new quote is worse: the hurdle's rule is
        // "act if EV_keep < 0 or EV_new - EV_keep > eps", so a negative old EV is never KEEP.  The replacement here
        // is a (crossing) buy at 0.0478 with a lower edge and almost no queue, so ev_new < ev_keep < 0: the old
        // formula would have logged KEEP (ev_new - ev_keep <= eps), the fixed one logs REPLACE.
        const ShadowValues cancel_shallow2 = state.on_cancel_request(12, 8001000);
        assert(cancel_shallow2.has_ev);
        assert(cancel_shallow2.ev_keep_bps < 0.0);
        assert(cancel_shallow2.decision == "CANCEL");
        state.on_report(report_of(shallow2, ExecType::Cancelled, shallow2.qty, base + 800), 8001100);
        auto worse = make_order(13, 0.0478, 10.0, base + 900);
        const ShadowValues worse_sub = state.on_submission(worse, 8001200);
        assert(worse_sub.has_ev);
        assert(worse_sub.ev_keep_bps < 0.0);
        assert(worse_sub.ev_new_bps < worse_sub.ev_keep_bps);
        assert(worse_sub.decision == "REPLACE");
        state.on_report(report_of(worse, ExecType::Resting, worse.qty, base + 1000), 8001300);
    }

    // -------------------------------------------------------------------------------------------------
    // 5. Flag refusals: --log-shadow-state needs --record-orders and --log-book-queue; the switch is off by
    //    default; both flags on parse.
    // -------------------------------------------------------------------------------------------------
    {
        std::string last_error;
        auto parse = [&last_error](std::vector<std::string> args) {
            AppConfig cfg;
            std::string error;
            std::vector<char*> argv;
            argv.reserve(args.size());
            for (auto& a : args) argv.push_back(a.data());
            const int argc = static_cast<int>(argv.size());
            last_error.clear();
            const bool ok = parse_config(argc, argv.data(), cfg, error);
            if (!ok) last_error = error;
            return ok ? std::make_pair(true, cfg) : std::make_pair(false, cfg);
        };
        // parse_config checks the positional input files exist; the flag contract is what is being pinned here.
        {
            std::ofstream("/tmp/tq_shadow_trades.csv") << "created_time,price,size,side\n";
            std::ofstream("/tmp/tq_shadow_depth.jsonl") << "{}\n";
        }
        // The l2_replay family needs its positional inputs before any flag: mode, trades, depth, symbol, a
        // settlement seed, strategy, a clip and a queue model.
        const std::vector<std::string> base{"toy_quant", "l2_replay", "/tmp/tq_shadow_trades.csv",
                                            "/tmp/tq_shadow_depth.jsonl", "UP-USDT-SWAP", "0", "active_l2", "1",
                                            "prorata"};
        auto with = [&](std::vector<std::string> extra) {
            std::vector<std::string> all = base;
            all.insert(all.end(), extra.begin(), extra.end());
            return parse(all);
        };
        const auto defaults = with({"--record-orders=/tmp/shadow_default"});
        if (!defaults.first) std::fprintf(stderr, "defaults refused: %s\n", last_error.c_str());
        assert(defaults.first && !defaults.second.log_shadow_state);
        const auto missing_book = with({"--record-orders=/tmp/shadow_a", "--log-shadow-state"});
        assert(!missing_book.first);
        const auto missing_record = with({"--log-book-queue", "--log-shadow-state"});
        assert(!missing_record.first);
        const auto ok = with({"--record-orders=/tmp/shadow_ok", "--log-book-queue", "--log-shadow-state"});
        assert(ok.first && ok.second.log_shadow_state && ok.second.log_queue_book);
    }

    // -------------------------------------------------------------------------------------------------
    // 6. Record schema: the header is 19 columns with neither switch, 24 with the book queue only, 36 with both;
    //    the 19- and 24-column bytes are unchanged by this flag; the reader accepts all three shapes and reads the
    //    shadow cells back (empty cells read as zero / no decision), and refuses a bad decision token.
    // -------------------------------------------------------------------------------------------------
    {
        const std::string dir = "/tmp/tq_shadow_state_test";
        std::system(("rm -rf " + dir + " && mkdir -p " + dir).c_str());
        auto run = [&](const std::string& prefix, BookQueueState* book, ShadowState* shadow) {
            OrderRecorder rec(prefix, book, shadow);
            auto order = make_order(40, 0.0477, 10.0, 5000000);
            rec.record_submission(order);
            rec.record_report(report_of(order, ExecType::Resting, order.qty, 5000100));
            rec.record_cancel(order.id);
            rec.record_report(report_of(order, ExecType::Cancelled, order.qty, 5000200));
            rec.flush();
            return prefix + "_orders.csv";
        };
        BookQueueState book;
        ShadowState shadow(true, 0.0001, kContract);
        const std::string p19 = run(dir + "/n", nullptr, nullptr);
        const std::string p24 = run(dir + "/b", &book, nullptr);
        const std::string p36 = run(dir + "/s", &book, &shadow);
        auto first_line = [](const std::string& path) {
            std::ifstream in(path);
            std::string line;
            std::getline(in, line);
            return line;
        };
        auto count_commas = [](const std::string& line) {
            return 1 + static_cast<int>(std::count(line.begin(), line.end(), ','));
        };
        assert(count_commas(first_line(p19)) == 19);
        assert(count_commas(first_line(p24)) == 24);
        assert(count_commas(first_line(p36)) == 36);
        assert(first_line(p36).find("shadow_decision") != std::string::npos);
        assert(first_line(p19).find("shadow") == std::string::npos);
        assert(first_line(p24).find("shadow") == std::string::npos);
        const auto rows19 = read_order_log(p19);
        const auto rows24 = read_order_log(p24);
        const auto rows36 = read_order_log(p36);
        assert(rows19.size() == 4 && rows24.size() == 4 && rows36.size() == 4);
        assert(!rows19[0].shadow_columns && !rows24[0].shadow_columns && rows36[0].shadow_columns);
        assert(rows36[0].kind == OrderLogKind::Submission);
        // No L2 view was fed: the shadow cells are empty and read as zero / no decision, not as invented values.
        assert(rows36[0].queue_ahead_tracked == 0.0 && rows36[0].shadow_decision.empty());
        assert(rows36[2].kind == OrderLogKind::Cancel);
        // A malformed decision token is refused by the reader.
        {
            std::ifstream in(p36);
            std::string hdr;
            std::string row;
            std::getline(in, hdr);
            std::getline(in, row);
            row = row.substr(0, row.rfind(',') + 1) + "MAYBE";
            std::ofstream bad(dir + "/bad_orders.csv");
            bad << hdr << "\n" << row << "\n";
        }
        bool refused = false;
        try
        {
            read_order_log(dir + "/bad_orders.csv");
        }
        catch (const std::runtime_error& e)
        {
            refused = std::string(e.what()).find("shadow decision") != std::string::npos;
        }
        assert(refused);
    }

    std::puts("shadow_state_test OK");
    return 0;
}
