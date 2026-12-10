#include <cassert>
#include <cmath>
#include <stdexcept>

#include "orderbook/l2_orderbook.h"

int main()
{
    L2OrderBook book;
    book.apply_snapshot(MarketDepthSnapshot{
        .ts = 100,
        .symbol = "BTC-PERPETUAL",
        .sequence = 1,
        .bids = {{100.0, 10}, {99.0, 20}},
        .asks = {{101.0, 11}, {102.0, 21}},
        .exchange = "deribit",
    });

    const auto top = book.top_of_book();
    assert(std::abs(top.bid_price - 100.0) < 1e-9);
    assert(top.bid_size == 10);
    assert(std::abs(top.ask_price - 101.0) < 1e-9);
    assert(top.ask_size == 11);
    assert(book.depth(Side::Buy) == 2);
    assert(book.depth(Side::Sell) == 2);
    assert(std::abs(book.level(Side::Buy, 1).price - 99.0) < 1e-9);
    const auto view = book.market_view();
    assert(view.bid_depth == 30);
    assert(view.ask_depth == 32);
    // The top-five sums (the v2 depth-depletion ruler): a two-level side sums the same two levels, so on this fixture
    // the top-five figure equals the full depth.
    assert(view.bid_top5_depth == 30);
    assert(view.ask_top5_depth == 32);
    // The ten-level snapshots (the ML toxicity gate's 10-level OFI): best first, and the slots past the side's count
    // repeat the last level's price with size 0, so a missing level's OFI contribution is zero on both sides.
    assert(std::abs(view.bid_levels[0].price - 100.0) < 1e-9 && view.bid_levels[0].size == 10.0);
    assert(std::abs(view.bid_levels[1].price - 99.0) < 1e-9 && view.bid_levels[1].size == 20.0);
    assert(std::abs(view.bid_levels[2].price - 99.0) < 1e-9 && view.bid_levels[2].size == 0.0);
    assert(std::abs(view.ask_levels[0].price - 101.0) < 1e-9 && view.ask_levels[0].size == 11.0);
    assert(std::abs(view.ask_levels[1].price - 102.0) < 1e-9 && view.ask_levels[1].size == 21.0);
    assert(std::abs(view.ask_levels[2].price - 102.0) < 1e-9 && view.ask_levels[2].size == 0.0);
    assert(view.depth_imbalance < 0.0);
    assert(view.micro_price > view.top.bid_price);

    book.apply_snapshot(MarketDepthSnapshot{
        .ts = 200,
        .symbol = "BTC-PERPETUAL",
        .sequence = 2,
        .bids = {{98.0, 30}},
        .asks = {{99.0, 31}},
        .exchange = "deribit",
    });
    assert(book.depth(Side::Buy) == 1);
    assert(book.top_of_book().bid_size == 30);

    book.apply_incremental_batch(IncrementalBookBatch{
        .ts = 300,
        .exchange_ts = 300,
        .local_ts = 301,
        .symbol = "BTC-PERPETUAL",
        .updates = {{.exchange_ts = 300, .local_ts = 301, .is_snapshot = true,
                 .side = Side::Buy, .price = 98.0, .amount = 35},
                {.exchange_ts = 300, .local_ts = 301, .is_snapshot = true,
                 .side = Side::Sell, .price = 99.0, .amount = 31}},
        .exchange = "deribit"});
    assert(std::abs(book.top_of_book().bid_price - 98.0) < 1e-9);
    assert(book.top_of_book().bid_size == 35);
    assert(std::abs(book.top_of_book().ask_price - 99.0) < 1e-9);
    assert(book.top_of_book().ask_size == 31);
    book.apply_incremental_batch(IncrementalBookBatch{
        .ts = 302,
        .exchange_ts = 302,
        .local_ts = 303,
        .symbol = "BTC-PERPETUAL",
        .updates = {{.exchange_ts = 302, .local_ts = 303, .is_snapshot = true,
                 .side = Side::Buy, .price = 97.0, .amount = 20},
                {.exchange_ts = 302, .local_ts = 303, .is_snapshot = true,
                 .side = Side::Sell, .price = 100.0, .amount = 20}},
        .exchange = "deribit"});
    // A snapshot at a new timestamp replaces what the previous one left: the level it does not state is gone rather
    // than carried forward. A stream that sends one snapshot per top-of-book change depends on exactly this, and with
    // the older semantics the superseded ask stood under a risen bid and the book was reported crossed.
    assert(std::abs(book.top_of_book().bid_price - 97.0) < 1e-9);
    assert(std::abs(book.top_of_book().ask_price - 100.0) < 1e-9);
    assert(book.crossed_batches() == 0);

    // The complementing half of one snapshot shares its timestamp, so the side that already arrived survives it: the
    // bid the first piece stated is still the touch and the second piece's ask sits behind the first piece's.
    book.apply_incremental_batch(IncrementalBookBatch{
        .ts = 302,
        .exchange_ts = 302,
        .local_ts = 303,
        .symbol = "BTC-PERPETUAL",
        .updates = {{.exchange_ts = 302, .local_ts = 303, .is_snapshot = true,
                     .side = Side::Sell, .price = 100.5, .amount = 5}},
        .exchange = "deribit"});
    assert(std::abs(book.top_of_book().bid_price - 97.0) < 1e-9);
    assert(std::abs(book.top_of_book().ask_price - 100.0) < 1e-9);
    assert(book.depth(Side::Sell) == 2);

    bool rejected_incremental_time = false;
    try
    {
        book.apply_incremental_batch(IncrementalBookBatch{
            .ts = 299,
            .exchange_ts = 299,
            .local_ts = 300,
            .symbol = "BTC-PERPETUAL",
            .updates = {{.exchange_ts = 299,
                         .local_ts = 300,
                         .side = Side::Buy,
                         .price = 98.0,
                         .amount = 1}},
            .exchange = "deribit"});
    }
    catch (const std::invalid_argument&)
    {
        rejected_incremental_time = true;
    }
    assert(rejected_incremental_time);

    bool rejected_sequence = false;
    try
    {
        book.apply_snapshot(MarketDepthSnapshot{.ts = 200,
                            .symbol = "BTC-PERPETUAL",
                            .sequence = 2,
                            .bids = {{98.0, 30}},
                            .asks = {{99.0, 31}},
                            .exchange = "deribit"});
    }
    catch (const std::invalid_argument&)
    {
        rejected_sequence = true;
    }
    assert(rejected_sequence);
    // The wall-persistence gate's credible depth: a level enlarged inside the window counts 0 (binary) or its age
    // share (smooth), and a snapshot rewrite carries the unchanged levels' ages instead of making the book young.
    {
        L2OrderBook gated;
        gated.apply_snapshot(MarketDepthSnapshot{.ts = 100000,
                                                 .symbol = "BTC-PERPETUAL",
                                                 .sequence = 1000,
                                                 .bids = {{100.0, 10}, {99.0, 20}},
                                                 .asks = {{101.0, 11}, {102.0, 21}},
                                                 .exchange = "deribit"});
        gated.apply_incremental_batch(IncrementalBookBatch{
            .ts = 100500,
            .exchange_ts = 100500,
            .local_ts = 100500,
            .symbol = "BTC-PERPETUAL",
            .updates = {{.exchange_ts = 100500,
                         .local_ts = 100500,
                         .side = Side::Buy,
                         .price = 99.0,
                         .amount = 40}},
            .exchange = "deribit",
        });
        const auto gated_view = gated.market_view(5, 500, true);
        assert(gated_view.bid_depth == 50);
        assert(std::abs(gated_view.bid_depth_credible - 10.0) < 1e-9);
        assert(std::abs(gated_view.ask_depth_credible - 32.0) < 1e-9);
        // The credible-normalised imbalance flips sign under the gate (10 vs 32); the raw-total form only damps it
        // toward zero: (10 - 32) / (50 + 32) = -0.268, never across zero.
        assert(std::abs(gated_view.depth_imbalance_credible - (10.0 / 42.0 * 2.0 - 1.0)) < 1e-9);
        assert(std::abs(gated_view.depth_imbalance_credible_raw - (-22.0 / 82.0)) < 1e-9);
        const auto smooth_view = gated.market_view(5, 1000, false);
        assert(std::abs(smooth_view.bid_depth_credible - 5.0) < 1e-9);
        assert(std::abs(smooth_view.ask_depth_credible - 16.0) < 1e-9);
        assert(std::abs(smooth_view.depth_imbalance_credible_raw - (-11.0 / 82.0)) < 1e-9);
        // A rewrite with the same sizes at a later timestamp keeps the ages: the enlarged 99 level stays young.
        gated.apply_snapshot(MarketDepthSnapshot{.ts = 100600,
                                                 .symbol = "BTC-PERPETUAL",
                                                 .sequence = 1002,
                                                 .bids = {{100.0, 10}, {99.0, 40}},
                                                 .asks = {{101.0, 11}, {102.0, 21}},
                                                 .exchange = "deribit"});
        const auto carried = gated.market_view(5, 500, true);
        assert(std::abs(carried.bid_depth_credible - 10.0) < 1e-9);
        assert(std::abs(carried.ask_depth_credible - 32.0) < 1e-9);
    }

}