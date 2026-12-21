#include <cassert>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <utility>
#include <vector>

#include "app/app_config.h"
#include "market/l2_replay_feed.h"
#include "support/test_support.h"

int main()
{
    test_support::TempFile trades_file("l2_replay_trades.csv");
    test_support::TempFile depth_file("l2_replay_depth.csv");
    const auto& trades_path = trades_file.path();
    const auto& depth_path = depth_file.path();
    {
        std::ofstream trades(trades_path);
        trades << "exchange,symbol,timestamp,local_timestamp,id,side,price,amount\n"
               << "deribit,BTC-PERPETUAL,100,101,10,buy,100.5,2\n"
               << "deribit,BTC-PERPETUAL,300,301,11,sell,100.0,3\n";
        std::ofstream depth(depth_path);
        depth << "exchange,symbol,timestamp,asks[0].price,asks[0].amount,bids[0].price,bids[0].amount\n"
              << "deribit,BTC-PERPETUAL,50,101.0,5,100.0,6\n"
              << "deribit,BTC-PERPETUAL,200,101.5,7,100.5,8\n";
    }

    std::vector<uint64_t> timestamps;
    L2ReplayFeed feed(
        make_deribit_trade_reader(trades_path.string()),
        make_deribit_book_snapshot_reader(depth_path.string()),
        [&timestamps](const MarketEvent& event)
        { timestamps.push_back(std::visit([](const auto& value) { return value.ts; }, event)); });
    feed.run();

    assert((timestamps == std::vector<uint64_t>{50, 100, 200, 300}));
    assert(feed.validation_summary().events == 4);
    assert(feed.validation_summary().trades == 2);
    assert(feed.validation_summary().depth_snapshots == 2);
    assert(feed.pacing_summary().events == 0);

    // Pacing delivers each event at its place in a schedule derived from the file's own timestamps, and reports
    // how late it ran. Both the clock and the sleep are injectable, so the schedule is asserted exactly instead
    // of waited for: the two files below interleave into eight events five milliseconds apart.
    test_support::TempFile pace_trades_file("l2_replay_pace_trades.csv");
    test_support::TempFile pace_depth_file("l2_replay_pace_depth.csv");
    const auto& pace_trades = pace_trades_file.path();
    const auto& pace_depth = pace_depth_file.path();
    {
        std::ofstream trades(pace_trades);
        trades << "exchange,symbol,timestamp,local_timestamp,id,side,price,amount\n";
        std::ofstream depth(pace_depth);
        depth << "exchange,symbol,timestamp,asks[0].price,asks[0].amount,bids[0].price,bids[0].amount\n";
        for (int index = 0; index < 4; ++index)
        {
            const auto trade_ts = 1'000'000'000ULL + static_cast<uint64_t>(index) * 10'000'000ULL;
            const auto depth_ts = trade_ts + 5'000'000ULL;
            trades << "deribit,BTC-PERPETUAL," << trade_ts << "," << trade_ts << "," << (10 + index)
                   << ",buy,100.5,2\n";
            depth << "deribit,BTC-PERPETUAL," << depth_ts << ",101.0,5,100.0,6\n";
        }
    }
    {
        int64_t now = 0;
        std::vector<int64_t> waits;
        L2ReplayFeed paced(make_deribit_trade_reader(pace_trades.string()),
                           make_deribit_book_snapshot_reader(pace_depth.string()),
                           [](const MarketEvent&) {}, ReplayPacing{.enabled = true, .speed = 1.0});
        paced.set_clock([&now] { return now; });
        paced.set_sleeper(
            [&](int64_t ns)
            {
                waits.push_back(ns);
                now += ns;
            });
        paced.run();
        assert(waits.size() == 7);
        for (const int64_t wait : waits) assert(wait == 5'000'000);
        assert(paced.pacing_summary().events == 8);
        assert(paced.pacing_summary().late_events == 0);
        assert(paced.pacing_summary().market_window_ns == 35'000'000);
        assert(paced.pacing_summary().wall_ns == 35'000'000);
    }
    {
        // A speed of two delivers the same window in half the wall time, which is how an afternoon checks a day.
        int64_t now = 0;
        std::vector<int64_t> waits;
        L2ReplayFeed fast(make_deribit_trade_reader(pace_trades.string()),
                          make_deribit_book_snapshot_reader(pace_depth.string()),
                          [](const MarketEvent&) {}, ReplayPacing{.enabled = true, .speed = 2.0});
        fast.set_clock([&now] { return now; });
        fast.set_sleeper(
            [&](int64_t ns)
            {
                waits.push_back(ns);
                now += ns;
            });
        fast.run();
        for (const int64_t wait : waits) assert(wait == 2'500'000);
        assert(fast.pacing_summary().wall_ns == 17'500'000);
        assert(fast.pacing_summary().speed == 2.0);
    }
    {
        // A stall longer than the gap is absorbed rather than accumulated, because the schedule is absolute
        // instead of a series of per-event delays: the callback takes twelve milliseconds once, two deliveries
        // are late against it, and the run still finishes on the schedule.
        int64_t now = 0;
        int calls = 0;
        L2ReplayFeed stalled(make_deribit_trade_reader(pace_trades.string()),
                             make_deribit_book_snapshot_reader(pace_depth.string()),
                             [&](const MarketEvent&)
                             {
                                 ++calls;
                                 if (calls == 1) now += 12'000'000;
                             },
                             ReplayPacing{.enabled = true, .speed = 1.0});
        stalled.set_clock([&now] { return now; });
        stalled.set_sleeper([&](int64_t ns) { now += ns; });
        stalled.run();
        const auto& summary = stalled.pacing_summary();
        assert(summary.events == 8);
        assert(summary.late_events == 2);
        assert(summary.lateness_max_ns == 7'000'000);
        assert(summary.lateness_mean_ns == 4'500'000);
        // The percentile is the upper edge of its power-of-two bucket, which is 2048 microseconds for the
        // two millisecond sample that is the smaller of the two.
        assert(summary.lateness_p50_ns == 2'048'000);
        assert(summary.lateness_p99_ns == 2'048'000);
        assert(summary.wall_ns == 35'000'000);
    }
    {
        // One real-time case, so the default sleep is proven wired rather than assumed. The window is 35 ms and
        // the assertion is a floor rather than a measurement: this checks that the feed waits at all.
        const auto started = std::chrono::steady_clock::now();
        L2ReplayFeed real(make_deribit_trade_reader(pace_trades.string()),
                          make_deribit_book_snapshot_reader(pace_depth.string()),
                          [](const MarketEvent&) {}, ReplayPacing{.enabled = true, .speed = 1.0});
        real.run();
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                                 std::chrono::steady_clock::now() - started)
                                 .count();
        assert(elapsed >= 20);
        assert(real.pacing_summary().events == 8);
    }

    // The registry: a symbol the replay path can take is a claim that its numbers are re-derivable, and the
    // second Deribit perpetual differs from the first in exactly the two fields a cost measurement depends on
    // -- the tick it is quoted in and the face value one contract carries.
    {
        InstrumentSpec btc;
        InstrumentSpec eth;
        assert(instrument_spec_of("BTC-PERPETUAL", btc));
        assert(instrument_spec_of("ETH-PERPETUAL", eth));
        assert(std::abs(btc.tick_size - 0.5) < 1e-12);
        assert(std::abs(btc.unit_notional_usd - 10.0) < 1e-12);
        assert(std::abs(eth.tick_size - 0.05) < 1e-12);
        assert(std::abs(eth.unit_notional_usd - 1.0) < 1e-12);
        assert(std::abs(eth.taker_fee_rate - btc.taker_fee_rate) < 1e-12);
        // A symbol nobody registered stays unknown rather than taking a default.
        InstrumentSpec unknown;
        assert(!instrument_spec_of("ETH-NOT-REGISTERED", unknown));
    }

    // The binary outcome shares of the Phase A Polymarket/Kalshi cut (2026-12-15): one share of a YES contract
    // pays $1 at resolution, so a unit is worth its traded probability -- no multiplier, no funding and no
    // liquidation. The two Polymarket series differ only in tick; Kalshi's tapered deci-cent series quotes a
    // thousandth in the tails and its standard grid a cent, both with a one-contract minimum. The zero linear
    // maker/taker rates are deliberate: the probability-dependent taker fee is
    // post-processed in research (`binary_settled.py`) and is not faked as a rate proportional to notional.
    {
        InstrumentSpec poly_fine;
        InstrumentSpec poly_coarse;
        InstrumentSpec kalshi;
        InstrumentSpec kalshi_fine;
        assert(instrument_spec_of("POLY-BIN-001", poly_fine));
        assert(instrument_spec_of("POLY-BIN-01", poly_coarse));
        assert(instrument_spec_of("KALSHI-BIN-01", kalshi));
        assert(instrument_spec_of("KALSHI-BIN-001", kalshi_fine));

        // Symbol retrieval returns the name looked up, and the exchange is the venue the cut comes from.
        assert(poly_fine.symbol == "POLY-BIN-001");
        assert(poly_coarse.symbol == "POLY-BIN-01");
        assert(kalshi.symbol == "KALSHI-BIN-01");
        assert(kalshi_fine.symbol == "KALSHI-BIN-001");
        assert(poly_fine.exchange == "polymarket");
        assert(poly_coarse.exchange == "polymarket");
        assert(kalshi.exchange == "kalshi");
        assert(kalshi_fine.exchange == "kalshi");

        // The ticks: the finer Polymarket series and Kalshi's tapered fine series are a thousandth of a dollar;
        // the coarser Polymarket series and Kalshi's standard grid are a cent.
        assert(std::abs(poly_fine.tick_size - 0.001) < 1e-12);
        assert(std::abs(poly_coarse.tick_size - 0.01) < 1e-12);
        assert(std::abs(kalshi.tick_size - 0.01) < 1e-12);
        assert(std::abs(kalshi_fine.tick_size - 0.001) < 1e-12);

        // One share pays $1 at resolution and is worth its probability now: a millionth-share engine unit, a
        // contract size of one share, a unit multiplier of one, and no fixed USD face value.
        const InstrumentSpec* binary_specs[] = {&poly_fine, &poly_coarse, &kalshi, &kalshi_fine};
        for (const InstrumentSpec* spec : binary_specs)
        {
            assert(spec->quantity_scale == 1000000);
            assert(std::abs(spec->contract_size - 1.0) < 1e-12);
            assert(std::abs(spec->multiplier - 1.0) < 1e-12);
            assert(std::abs(spec->unit_notional_usd - 0.0) < 1e-12);
            assert(spec->lot_size == 1);
            assert(std::abs(spec->maker_fee_rate - 0.0) < 1e-12);
            assert(std::abs(spec->taker_fee_rate - 0.0) < 1e-12);
            assert(std::abs(spec->fee_per_share - 0.0) < 1e-12);
        }

        // The venue minima in engine units: five shares on Polymarket and one contract on Kalshi. The same rule
        // as the OKX specs -- the minimum is the venue's own order floor times the scale, not a copied figure.
        assert(poly_fine.min_order_quantity == 5000000);
        assert(poly_coarse.min_order_quantity == 5000000);
        assert(kalshi.min_order_quantity == 1000000);
        assert(kalshi_fine.min_order_quantity == 1000000);

        // Binary outcome instruments are recognised by exchange, which is what selects the probability-space
        // print-deviation ruler; an unregistered symbol still stays unknown.
        assert(binary_outcome_exchange("polymarket"));
        assert(binary_outcome_exchange("kalshi"));
        assert(!binary_outcome_exchange("okx"));
        assert(!binary_outcome_exchange("deribit"));
        InstrumentSpec unknown_binary;
        assert(!instrument_spec_of("POLY-BIN-UNKNOWN", unknown_binary));
    }

    // The tick curve is drawn on one venue whose symbols differ by a factor of ten thousand in tick, so the two
    // symbols added for it are pinned here: the price-quoted unit, the venue's fee schedule, and a scale that is
    // the reciprocal of that symbol's lot step rather than a shared million.
    {
        InstrumentSpec btc;
        InstrumentSpec xrp;
        InstrumentSpec doge;
        assert(instrument_spec_of("BTCUSDT", btc));
        assert(instrument_spec_of("XRPUSDT", xrp));
        assert(instrument_spec_of("DOGEUSDT", doge));
        assert(std::abs(btc.tick_size - 0.10) < 1e-12);
        assert(std::abs(xrp.tick_size - 0.0001) < 1e-12);
        assert(std::abs(doge.tick_size - 0.00001) < 1e-12);
        assert(xrp.quantity_scale == 10);
        assert(doge.quantity_scale == 1);
        assert(btc.quantity_scale == 1000000);
        // One schedule on the venue: reading, resting and crossing are priced the same on all three.
        assert(std::abs(xrp.taker_fee_rate - btc.taker_fee_rate) < 1e-12);
        assert(std::abs(doge.maker_fee_rate - btc.maker_fee_rate) < 1e-12);
        // A fractional unit of a coin whose lot is a fraction of a coin, and a whole coin whose lot is one.
        assert(std::abs(xrp.unit_notional_usd) < 1e-12);
        assert(std::abs(doge.unit_notional_usd) < 1e-12);
    }

    // The venue's own BTC/ETH pair, which the maker comparison needs on the same fee schedule: the contracts carry
    // different amounts and the ticks differ, and those two facts are what makes one of them cheaper to quote.
    {
        InstrumentSpec btc_swap;
        InstrumentSpec eth_swap;
        assert(instrument_spec_of("BTC-USDT-SWAP", btc_swap));
        assert(instrument_spec_of("ETH-USDT-SWAP", eth_swap));
        assert(std::abs(btc_swap.contract_size - 0.01) < 1e-12);
        assert(std::abs(eth_swap.contract_size - 0.1) < 1e-12);
        // The minimum order is one contract, so it is the contract value times the scale: 10000 units for BTC's
        // hundredth of a coin and 100000 for ETH's tenth. The first version copied BTC's figure onto ETH and was
        // ten times too small, which no run noticed because the parents used here are far above it.
        assert(btc_swap.min_order_quantity == 10000);
        assert(eth_swap.min_order_quantity == 100000);
        assert(std::abs(btc_swap.tick_size - 0.1) < 1e-12);
        assert(std::abs(eth_swap.tick_size - 0.01) < 1e-12);
        assert(std::abs(eth_swap.maker_fee_rate - btc_swap.maker_fee_rate) < 1e-12);
        assert(std::abs(eth_swap.taker_fee_rate - btc_swap.taker_fee_rate) < 1e-12);
        assert(eth_swap.exchange == btc_swap.exchange);
    }

    // The swap the screen passed after them: a tenth of a cent tick, ten units a contract, and the same venue schedule.
    // Its minimum is one contract, which is ten times the scale rather than a hundredth of a coin.
    {
        InstrumentSpec up_swap;
        assert(instrument_spec_of("UP-USDT-SWAP", up_swap));
        assert(std::abs(up_swap.tick_size - 0.0001) < 1e-12);
        assert(std::abs(up_swap.contract_size - 10.0) < 1e-12);
        assert(up_swap.min_order_quantity == 10000000);
        assert(std::abs(up_swap.maker_fee_rate - 0.0002) < 1e-12);
        assert(std::abs(up_swap.taker_fee_rate - 0.0005) < 1e-12);
    }

    // The broker's monthly volume tier is a commission a share, and it is the one schedule term whose zero
    // means "the venue's own rate" rather than "free". Naming it has to replace the instrument's figure, and
    // naming any other key has to leave it alone, because a run that asks for a floor and nothing else still
    // pays the venue's commission. This is the plumbing the tier measurements ride on.
    {
        std::vector<std::string> tokens{"toy_quant", "l2_replay", trades_path.string(), depth_path.string(),
                                        "AAPL", "0", "active_l2", "1", "prorata",
                                        "--fee-schedule=min=0.35,commission=0.0020"};
        std::vector<char*> argv;
        for (auto& token : tokens)
            argv.push_back(token.data());
        AppConfig cfg;
        std::string error;
        assert(parse_config(static_cast<int>(argv.size()), argv.data(), cfg, error));
        assert(cfg.has_fee_schedule);
        assert(cfg.fee_schedule.has_commission_per_share);
        assert(std::abs(cfg.fee_schedule.commission_per_share - 0.0020) < 1e-12);
        assert(std::abs(cfg.fee_schedule.min_commission_per_order - 0.35) < 1e-12);

        std::vector<std::string> floor_only{"toy_quant", "l2_replay", trades_path.string(),
                                            depth_path.string(), "AAPL", "0", "active_l2", "1", "prorata",
                                            "--fee-schedule=min=0.35"};
        std::vector<char*> floor_argv;
        for (auto& token : floor_only)
            floor_argv.push_back(token.data());
        AppConfig plain;
        assert(parse_config(static_cast<int>(floor_argv.size()), floor_argv.data(), plain, error));
        assert(plain.has_fee_schedule);
        assert(!plain.fee_schedule.has_commission_per_share);

        // A key nobody defined is still refused rather than ignored, which is what keeps a typo from pricing a
        // run at zero.
        std::vector<std::string> typo{"toy_quant", "l2_replay", trades_path.string(), depth_path.string(),
                                      "AAPL", "0", "active_l2", "1", "prorata",
                                      "--fee-schedule=comission=0.0020"};
        std::vector<char*> typo_argv;
        for (auto& token : typo)
            typo_argv.push_back(token.data());
        AppConfig rejected;
        assert(!parse_config(static_cast<int>(typo_argv.size()), typo_argv.data(), rejected, error));
    }

    // The v2 external model is replay-only: the flag parses on `l2_replay` (its loader runs at startup, not here), and
    // the same command with `--live-orders` is refused by name rather than silently ignored -- a live seat keeps the
    // compile-time model it was sized on until the owner promotes a v2 cell.
    {
        std::vector<std::string> replay{"toy_quant", "l2_replay", trades_path.string(), depth_path.string(),
                                        "BTC-PERPETUAL", "0", "active_l2", "1", "prorata",
                                        "--ml-toxicity-flat-model=/tmp/tq_flat_parser_probe.bin"};
        std::vector<char*> replay_argv;
        for (auto& token : replay)
            replay_argv.push_back(token.data());
        AppConfig parsed;
        std::string flat_error;
        assert(parse_config(static_cast<int>(replay_argv.size()), replay_argv.data(), parsed, flat_error));
        assert(parsed.ml_flat_model_path == "/tmp/tq_flat_parser_probe.bin");

        std::vector<std::string> live{"toy_quant", "l2_replay", trades_path.string(), depth_path.string(),
                                      "BTC-PERPETUAL", "0", "active_l2", "1", "prorata",
                                      "--ml-toxicity-flat-model=/tmp/tq_flat_parser_probe.bin", "--live-orders",
                                      "--venue-endpoint=127.0.0.1:8768", "--venue-max-orders=100"};
        std::vector<char*> live_argv;
        for (auto& token : live)
            live_argv.push_back(token.data());
        AppConfig refused;
        std::string live_error;
        assert(!parse_config(static_cast<int>(live_argv.size()), live_argv.data(), refused, live_error));
        assert(live_error.find("replay-only") != std::string::npos);
    }

    // The high-price short-inventory cap is one price:frac pair on the l2_replay/ws family: a good pair parses into
    // both fields, a malformed pair or a non-binary price is refused by name, and a mode that is not the L2 maker
    // refuses the flag rather than silently ignoring it.
    {
        std::vector<std::string> tokens{"toy_quant", "l2_replay", trades_path.string(), depth_path.string(),
                                        "AAPL", "0", "active_l2", "1", "prorata",
                                        "--high-price-short-cap=0.55:0.25"};
        std::vector<char*> argv;
        for (auto& token : tokens)
            argv.push_back(token.data());
        AppConfig cfg;
        std::string error;
        assert(parse_config(static_cast<int>(argv.size()), argv.data(), cfg, error));
        assert(std::abs(cfg.high_price_short_cap_price - 0.55) < 1e-12);
        assert(std::abs(cfg.high_price_short_cap_frac - 0.25) < 1e-12);

        for (const char* bad : {"--high-price-short-cap=0.55", "--high-price-short-cap=0.55:0",
                                "--high-price-short-cap=1.0:0.25", "--high-price-short-cap=0.55:1.5",
                                "--high-price-short-cap=0.55:0.25:1"})
        {
            std::vector<std::string> bad_tokens{"toy_quant", "l2_replay", trades_path.string(), depth_path.string(),
                                                "AAPL", "0", "active_l2", "1", "prorata", bad};
            std::vector<char*> bad_argv;
            for (auto& token : bad_tokens)
                bad_argv.push_back(token.data());
            AppConfig refused;
            std::string bad_error;
            assert(!parse_config(static_cast<int>(bad_argv.size()), bad_argv.data(), refused, bad_error));
            assert(bad_error.find("--high-price-short-cap") != std::string::npos);
        }

        std::vector<std::string> legacy{"toy_quant", "replay", trades_path.string(), depth_path.string(),
                                        "AAPL", "0", "optimized", "1000000", "prorata",
                                        "--high-price-short-cap=0.55:0.25"};
        std::vector<char*> legacy_argv;
        for (auto& token : legacy)
            legacy_argv.push_back(token.data());
        AppConfig legacy_cfg;
        std::string legacy_error;
        assert(!parse_config(static_cast<int>(legacy_argv.size()), legacy_argv.data(), legacy_cfg,
                             legacy_error));
        assert(legacy_error.find("--high-price-short-cap") != std::string::npos);
    }

    // The B2 dwell flag pairs with --high-price-short-cap: a non-negative integer number of milliseconds (0 = the
    // instantaneous rule), refused by name when malformed, when it has no cap to gate, or on a non-L2 mode.
    {
        const auto parse_with = [&](std::initializer_list<const char*> extra, AppConfig& cfg, std::string& error) {
            std::vector<std::string> tokens{"toy_quant", "l2_replay", trades_path.string(), depth_path.string(),
                                            "AAPL", "0", "active_l2", "1", "prorata"};
            for (const char* token : extra) tokens.emplace_back(token);
            std::vector<char*> argv;
            for (auto& token : tokens) argv.push_back(token.data());
            return parse_config(static_cast<int>(argv.size()), argv.data(), cfg, error);
        };
        AppConfig cfg;
        std::string error;
        assert(parse_with({"--high-price-short-cap=0.55:0.25", "--high-price-short-cap-dwell-ms=180000"}, cfg, error));
        assert(cfg.high_price_short_cap_dwell_ms == 180000);
        AppConfig zero;
        std::string zero_error;
        assert(parse_with({"--high-price-short-cap=0.55:0.25", "--high-price-short-cap-dwell-ms=0"}, zero, zero_error));
        assert(zero.high_price_short_cap_dwell_ms == 0);

        for (const char* bad : {"--high-price-short-cap-dwell-ms=-1", "--high-price-short-cap-dwell-ms=abc",
                                "--high-price-short-cap-dwell-ms=180000.5", "--high-price-short-cap-dwell-ms=",
                                "--high-price-short-cap-dwell-ms=86400001"})
        {
            AppConfig refused;
            std::string bad_error;
            assert(!parse_with({"--high-price-short-cap=0.55:0.25", bad}, refused, bad_error));
            assert(bad_error.find("--high-price-short-cap-dwell-ms") != std::string::npos);
        }
        {
            AppConfig refused;
            std::string bad_error;
            assert(!parse_with({"--high-price-short-cap-dwell-ms=180000"}, refused, bad_error));
            assert(bad_error.find("--high-price-short-cap-dwell-ms") != std::string::npos);
        }
        {
            std::vector<std::string> legacy{"toy_quant", "replay", trades_path.string(), depth_path.string(),
                                            "AAPL", "0", "optimized", "1000000", "prorata",
                                            "--high-price-short-cap=0.55:0.25",
                                            "--high-price-short-cap-dwell-ms=180000"};
            std::vector<char*> legacy_argv;
            for (auto& token : legacy) legacy_argv.push_back(token.data());
            AppConfig refused;
            std::string bad_error;
            assert(!parse_config(static_cast<int>(legacy_argv.size()), legacy_argv.data(), refused, bad_error));
            assert(bad_error.find("--high-price-short-cap") != std::string::npos);
        }
    }

    // The B5 top-1 imbalance guard (--obi-cancel-threshold=X) is one replay-only magnitude on active_l2's quote
    // path: 0 = off, (0, 1] is the at-risk threshold; a malformed/out-of-range value, a non-active strategy, a legacy
    // mode, a ws live-rehearsal run and a --live-orders leg are each refused by name, because the live-key schema
    // does not carry the flag. The parser accepts a zero threshold as off, so a run can name the arm's off state.
    {
        const auto parse_with = [&](std::vector<std::string> tokens, AppConfig& cfg, std::string& error) {
            std::vector<char*> argv;
            for (auto& token : tokens) argv.push_back(token.data());
            return parse_config(static_cast<int>(argv.size()), argv.data(), cfg, error);
        };
        const std::vector<std::string> base_tokens{"toy_quant", "l2_replay", trades_path.string(),
                                                   depth_path.string(), "BTC-PERPETUAL", "0", "active_l2", "1",
                                                   "prorata"};
        const auto l2_with = [&](const std::string& flag, AppConfig& cfg, std::string& error) {
            std::vector<std::string> tokens = base_tokens;
            tokens.push_back(flag);
            return parse_with(std::move(tokens), cfg, error);
        };
        {
            AppConfig cfg;
            std::string error;
            assert(l2_with("--obi-cancel-threshold=0.70", cfg, error));
            assert(std::abs(cfg.obi_cancel_threshold - 0.70) < 1e-12);
            AppConfig off;
            std::string off_error;
            assert(l2_with("--obi-cancel-threshold=0", off, off_error));
            assert(off.obi_cancel_threshold == 0.0);
            AppConfig one;
            std::string one_error;
            assert(l2_with("--obi-cancel-threshold=1", one, one_error));
            assert(std::abs(one.obi_cancel_threshold - 1.0) < 1e-12);
        }
        for (const char* bad : {"--obi-cancel-threshold=-0.1", "--obi-cancel-threshold=1.5",
                                "--obi-cancel-threshold=abc", "--obi-cancel-threshold=nan",
                                "--obi-cancel-threshold=0.70x", "--obi-cancel-threshold="})
        {
            AppConfig refused;
            std::string bad_error;
            assert(!l2_with(bad, refused, bad_error));
            assert(bad_error.find("--obi-cancel-threshold") != std::string::npos);
        }
        {
            // A strategy whose quote path does not carry the guard is refused rather than silently ignoring it.
            std::vector<std::string> tokens{"toy_quant", "l2_replay", trades_path.string(), depth_path.string(),
                                            "BTC-PERPETUAL", "0", "inventory_aware_l2", "1", "prorata",
                                            "--obi-cancel-threshold=0.70"};
            AppConfig refused;
            std::string error;
            assert(!parse_with(std::move(tokens), refused, error));
            assert(error.find("--obi-cancel-threshold") != std::string::npos);
            assert(error.find("active_l2") != std::string::npos);
        }
        {
            // Replay-only: the legacy L1 replay and a ws run (live rehearsal) both refuse it by name.
            std::vector<std::string> legacy{"toy_quant", "replay", trades_path.string(), depth_path.string(),
                                            "AAPL", "0", "optimized", "1000000", "prorata",
                                            "--obi-cancel-threshold=0.70"};
            AppConfig refused;
            std::string error;
            assert(!parse_with(std::move(legacy), refused, error));
            assert(error.find("--obi-cancel-threshold") != std::string::npos);
            std::vector<std::string> ws{"toy_quant", "ws", "127.0.0.1:1", "BTC-PERPETUAL", "active_l2", "1",
                                        "prorata", "--obi-cancel-threshold=0.70"};
            AppConfig ws_refused;
            std::string ws_error;
            assert(!parse_with(std::move(ws), ws_refused, ws_error));
            assert(ws_error.find("replay-only") != std::string::npos);
        }
        {
            // The live order leg is refused as well: a live seat has no B5 cell until the owner promotes one.
            std::vector<std::string> live = base_tokens;
            live.insert(live.end(), {"--obi-cancel-threshold=0.70", "--live-orders",
                                     "--venue-endpoint=127.0.0.1:8768", "--venue-max-orders=100"});
            AppConfig refused;
            std::string error;
            assert(!parse_with(std::move(live), refused, error));
            assert(error.find("replay-only") != std::string::npos);
            assert(error.find("--obi-cancel-threshold") != std::string::npos);
        }
    }

    // The P1-1 arms (--close-give-* and --cancel-adds-*, replay-only, default off): the two |position| hysteresis
    // pairs in contracts plus the closing-side distance in ticks parse on l2_replay; zero on-threshold is the off
    // state, zero off-threshold means no hysteresis band, and the malformed/out-of-range/order-broken forms, a ws
    // rehearsal, a legacy mode and a --live-orders leg are each refused by name.
    {
        const auto parse_with = [&](std::vector<std::string> tokens, AppConfig& cfg, std::string& error) {
            std::vector<char*> argv;
            for (auto& token : tokens) argv.push_back(token.data());
            return parse_config(static_cast<int>(argv.size()), argv.data(), cfg, error);
        };
        const std::vector<std::string> base_tokens{"toy_quant", "l2_replay", trades_path.string(),
                                                   depth_path.string(), "BTC-PERPETUAL", "0", "active_l2", "1",
                                                   "prorata"};
        const auto l2_with = [&](std::initializer_list<const char*> extra, AppConfig& cfg, std::string& error) {
            std::vector<std::string> tokens = base_tokens;
            for (const char* flag : extra) tokens.emplace_back(flag);
            return parse_with(std::move(tokens), cfg, error);
        };
        {
            // Default off: the flags are absent and leave every field at its off value.
            AppConfig cfg;
            std::string error;
            assert(l2_with({}, cfg, error));
            assert(cfg.close_give_ct_on == 0);
            assert(cfg.close_give_ct_off == 0);
            assert(cfg.close_give_ticks == 1.0);
            assert(cfg.cancel_adds_ct_on == 0);
            assert(cfg.cancel_adds_ct_off == 0);
        }
        {
            // The 1a and 1b arm argv from the P1-1 prereg parses exactly: on 30, off 27, one tick behind touch.
            AppConfig cfg;
            std::string error;
            assert(l2_with({"--close-give-ct-on=30", "--close-give-ct-off=27", "--close-give-ticks=1",
                            "--cancel-adds-ct-on=30", "--cancel-adds-ct-off=27"},
                           cfg, error));
            assert(cfg.close_give_ct_on == 30);
            assert(cfg.close_give_ct_off == 27);
            assert(cfg.close_give_ticks == 1.0);
            assert(cfg.cancel_adds_ct_on == 30);
            assert(cfg.cancel_adds_ct_off == 27);
            // The off state is a zero on-threshold; ticks=0 joins the closing-side touch.
            AppConfig off;
            std::string off_error;
            assert(l2_with({"--close-give-ct-on=0", "--cancel-adds-ct-on=0"}, off, off_error));
            assert(off.close_give_ct_on == 0);
            assert(off.cancel_adds_ct_on == 0);
            AppConfig join;
            std::string join_error;
            assert(l2_with({"--close-give-ct-on=30", "--close-give-ticks=0"}, join, join_error));
            assert(join.close_give_ticks == 0.0);
            // A zero off-threshold is no hysteresis: the latch releases below the on-threshold.
            AppConfig no_band;
            std::string no_band_error;
            assert(l2_with({"--close-give-ct-on=30", "--close-give-ct-off=0", "--cancel-adds-ct-on=30",
                            "--cancel-adds-ct-off=0"},
                           no_band, no_band_error));
            assert(no_band.close_give_ct_off == 0);
            assert(no_band.cancel_adds_ct_off == 0);
        }
        for (const char* bad : {"--close-give-ct-on=-1", "--close-give-ct-on=abc", "--close-give-ct-on=",
                                "--close-give-ct-on=30x", "--close-give-ct-on=1000000001",
                                "--close-give-ct-off=-1", "--close-give-ct-off=abc",
                                "--close-give-ticks=-0.5", "--close-give-ticks=abc",
                                "--close-give-ticks=nan", "--close-give-ticks=1x",
                                "--cancel-adds-ct-on=-1", "--cancel-adds-ct-on=abc",
                                "--cancel-adds-ct-on=30x", "--cancel-adds-ct-off=-1",
                                "--cancel-adds-ct-off=abc"})
        {
            AppConfig refused;
            std::string bad_error;
            assert(!l2_with({bad}, refused, bad_error));
            assert(bad_error.find("--close-give") != std::string::npos ||
                   bad_error.find("--cancel-adds") != std::string::npos);
        }
        {
            // A secondary flag cannot stand alone, and the release threshold cannot exceed the entry threshold.
            // Each rejected call starts from a fresh AppConfig: a failed parse leaves its partially parsed fields
            // behind, as the parser always has, so reusing it would test the previous call's state.
            const auto rejects = [&](std::initializer_list<const char*> extra, const char* needle) {
                AppConfig refused;
                std::string error;
                assert(!l2_with(extra, refused, error));
                assert(error.find(needle) != std::string::npos);
            };
            rejects({"--close-give-ct-off=27"}, "--close-give-ct-off");
            rejects({"--close-give-ticks=0"}, "--close-give-ticks");
            rejects({"--close-give-ct-on=27", "--close-give-ct-off=30"}, "--close-give-ct-off");
            rejects({"--cancel-adds-ct-off=27"}, "--cancel-adds-ct-off");
            rejects({"--cancel-adds-ct-on=27", "--cancel-adds-ct-off=30"}, "--cancel-adds-ct-off");
        }
        {
            // Replay-only: ws rehearsal and legacy modes refuse the flags by name.
            std::vector<std::string> ws{"toy_quant", "ws", "127.0.0.1:1", "BTC-PERPETUAL", "active_l2", "1",
                                        "prorata", "--close-give-ct-on=30", "--close-give-ct-off=27"};
            AppConfig ws_refused;
            std::string ws_error;
            assert(!parse_with(std::move(ws), ws_refused, ws_error));
            assert(ws_error.find("replay-only") != std::string::npos);
            assert(ws_error.find("--close-give") != std::string::npos);
            std::vector<std::string> ws_adds{"toy_quant", "ws", "127.0.0.1:1", "BTC-PERPETUAL", "active_l2", "1",
                                             "prorata", "--cancel-adds-ct-on=30", "--cancel-adds-ct-off=27"};
            AppConfig ws_adds_refused;
            std::string ws_adds_error;
            assert(!parse_with(std::move(ws_adds), ws_adds_refused, ws_adds_error));
            assert(ws_adds_error.find("replay-only") != std::string::npos);
            assert(ws_adds_error.find("--cancel-adds") != std::string::npos);
            std::vector<std::string> legacy{"toy_quant", "replay", trades_path.string(), depth_path.string(),
                                            "AAPL", "0", "optimized", "1000000", "prorata",
                                            "--cancel-adds-ct-on=30"};
            AppConfig legacy_refused;
            std::string legacy_error;
            assert(!parse_with(std::move(legacy), legacy_refused, legacy_error));
            assert(legacy_error.find("replay-only") != std::string::npos);
        }
        {
            // The live order leg is refused as well: a live seat does not carry the P1-1 arms.
            std::vector<std::string> live = base_tokens;
            live.insert(live.end(), {"--close-give-ct-on=30", "--close-give-ct-off=27", "--close-give-ticks=1",
                                     "--cancel-adds-ct-on=30", "--cancel-adds-ct-off=27", "--live-orders",
                                     "--venue-endpoint=127.0.0.1:8768", "--venue-max-orders=100"});
            AppConfig refused;
            std::string error;
            assert(!parse_with(std::move(live), refused, error));
            assert(error.find("replay-only") != std::string::npos);
        }
    }

    // The tick-scaled jump ruler (--jump-bps-per-tick=K, K>0): a live key on the active L2 maker, so it parses on
    // l2_replay, on ws and beside --live-orders. A zero, negative or malformed K is refused, and it is mutually
    // exclusive with the fixed --jump-bps and --jump-ticks rulers in either order -- one trigger names one ruler.
    {
        const auto parse_with = [&](std::vector<std::string> tokens, AppConfig& cfg, std::string& error) {
            std::vector<char*> argv;
            for (auto& token : tokens) argv.push_back(token.data());
            return parse_config(static_cast<int>(argv.size()), argv.data(), cfg, error);
        };
        const std::vector<std::string> base_tokens{"toy_quant", "l2_replay", trades_path.string(),
                                                   depth_path.string(), "BTC-PERPETUAL", "0", "active_l2", "1",
                                                   "prorata"};
        const auto l2_with = [&](std::initializer_list<const char*> extra, AppConfig& cfg, std::string& error) {
            std::vector<std::string> tokens = base_tokens;
            for (const char* flag : extra) tokens.emplace_back(flag);
            return parse_with(std::move(tokens), cfg, error);
        };
        {
            AppConfig cfg;
            std::string error;
            assert(l2_with({}, cfg, error));
            assert(cfg.jump_bps_per_tick == 0.0);  // off by default: the fixed rulers stand
        }
        {
            AppConfig cfg;
            std::string error;
            assert(l2_with({"--jump-bps-per-tick=1.5"}, cfg, error));
            assert(std::abs(cfg.jump_bps_per_tick - 1.5) < 1e-12);
            // The formula pairs with the window and cooldown the UP profile carries, and with the live order leg.
            AppConfig live;
            std::string live_error;
            assert(l2_with({"--jump-window-ms=1000", "--jump-bps-per-tick=1.5", "--jump-cooldown-ms=5000",
                            "--live-orders", "--venue-endpoint=127.0.0.1:8766", "--venue-max-orders=100",
                            "--venue-max-notional=50"},
                           live, live_error));
            assert(std::abs(live.jump_bps_per_tick - 1.5) < 1e-12);
            assert(std::abs(live.venue_max_notional_usd - 50.0) < 1e-12);
        }
        {
            // The ws rehearsal path takes the same key: it is a live key rather than a replay arm.
            std::vector<std::string> ws{"toy_quant", "ws", "127.0.0.1:1", "BTC-PERPETUAL", "active_l2", "1",
                                        "prorata", "--jump-bps-per-tick=1.5"};
            AppConfig cfg;
            std::string error;
            assert(parse_with(std::move(ws), cfg, error));
            assert(std::abs(cfg.jump_bps_per_tick - 1.5) < 1e-12);
        }
        for (const char* bad : {"--jump-bps-per-tick=0", "--jump-bps-per-tick=-1.5", "--jump-bps-per-tick=abc",
                                "--jump-bps-per-tick="})
        {
            AppConfig refused;
            std::string bad_error;
            assert(!l2_with({bad}, refused, bad_error));
            assert(bad_error.find("--jump-bps-per-tick") != std::string::npos);
        }
        for (const auto& combo : {std::pair<const char*, const char*>{"--jump-bps-per-tick=1.5", "--jump-bps=12"},
                                  {"--jump-bps=12", "--jump-bps-per-tick=1.5"},
                                  {"--jump-bps-per-tick=1.5", "--jump-ticks=2"},
                                  {"--jump-ticks=2", "--jump-bps-per-tick=1.5"}})
        {
            AppConfig refused;
            std::string bad_error;
            assert(!l2_with({combo.first, combo.second}, refused, bad_error));
            assert(bad_error.find("--jump-bps-per-tick") != std::string::npos);
        }
    }

    // The cross-price speed halt (--pause-bps-per-second, a live key on ActiveL2): the bps form parses on l2_replay and
    // ws, the two rulers are one halt and are refused together in either order, the tick default is the engine's own 9.0
    // (aligned with the schema, D4), a bps-only run is not read as naming both rulers, and a zero on the unused ruler is
    // the engine's off sentinel rather than a second ruler.
    {
        const auto parse_with = [&](std::vector<std::string> tokens, AppConfig& cfg, std::string& error) {
            std::vector<char*> argv;
            for (auto& token : tokens) argv.push_back(token.data());
            return parse_config(static_cast<int>(argv.size()), argv.data(), cfg, error);
        };
        const std::vector<std::string> base_tokens{"toy_quant", "l2_replay", trades_path.string(),
                                                   depth_path.string(), "BTC-PERPETUAL", "0", "active_l2", "1",
                                                   "prorata"};
        const auto l2_with = [&](std::initializer_list<const char*> extra, AppConfig& cfg, std::string& error) {
            std::vector<std::string> tokens = base_tokens;
            for (const char* flag : extra) tokens.emplace_back(flag);
            return parse_with(std::move(tokens), cfg, error);
        };
        {
            AppConfig cfg;
            std::string error;
            assert(l2_with({}, cfg, error));
            assert(cfg.pause_ticks_per_second == 9.0);  // the engine's own default, aligned with the schema (D4)
            assert(!cfg.pause_ticks_per_second_set);
            assert(cfg.pause_bps_per_second == 0.0);
        }
        {
            AppConfig ticks;
            std::string error;
            assert(l2_with({"--pause-ticks-per-second=6"}, ticks, error));
            assert(ticks.pause_ticks_per_second == 6.0 && ticks.pause_ticks_per_second_set);
            assert(ticks.pause_bps_per_second == 0.0);
            // bps alone keeps the default 9.0 ticks but is not a second *named* ruler: the bps branch takes precedence.
            AppConfig bps;
            std::string bps_error;
            assert(l2_with({"--pause-bps-per-second=60"}, bps, bps_error));
            assert(bps.pause_bps_per_second == 60.0);
            assert(bps.pause_ticks_per_second == 9.0 && !bps.pause_ticks_per_second_set);
            // The registered arm form names tick 0 beside the bps ruler: 0 is not a second ruler, so it is accepted.
            AppConfig arm;
            std::string arm_error;
            assert(l2_with({"--pause-bps-per-second=60", "--pause-ticks-per-second=0"}, arm, arm_error));
            assert(arm.pause_bps_per_second == 60.0 && arm.pause_ticks_per_second == 0.0);
            assert(arm.pause_ticks_per_second_set);
            AppConfig zero;
            std::string zero_error;
            assert(l2_with({"--pause-bps-per-second=0", "--pause-ticks-per-second=0"}, zero, zero_error));
            assert(zero.pause_bps_per_second == 0.0 && zero.pause_ticks_per_second == 0.0);
        }
        for (const auto& combo : {std::pair<const char*, const char*>{"--pause-ticks-per-second=6",
                                                                     "--pause-bps-per-second=60"},
                                  {"--pause-bps-per-second=60", "--pause-ticks-per-second=6"},
                                  {"--pause-ticks-per-second=9", "--pause-bps-per-second=60"},
                                  {"--pause-bps-per-second=60", "--pause-ticks-per-second=9"}})
        {
            AppConfig refused;
            std::string error;
            assert(!l2_with({combo.first, combo.second}, refused, error));
            assert(error.find("one halt in two units") != std::string::npos);
        }
        {
            // It is a live key, so the ws rehearsal path takes the bps form and refuses both rulers too.
            std::vector<std::string> ws{"toy_quant", "ws", "127.0.0.1:1", "BTC-PERPETUAL", "active_l2", "1",
                                        "prorata", "--pause-bps-per-second=100"};
            AppConfig cfg;
            std::string error;
            assert(parse_with(std::move(ws), cfg, error));
            assert(cfg.pause_bps_per_second == 100.0 && cfg.pause_ticks_per_second == 9.0);
            std::vector<std::string> ws_both{"toy_quant", "ws", "127.0.0.1:1", "BTC-PERPETUAL", "active_l2", "1",
                                             "prorata", "--pause-ticks-per-second=6",
                                             "--pause-bps-per-second=100"};
            AppConfig refused;
            std::string both_error;
            assert(!parse_with(std::move(ws_both), refused, both_error));
            assert(both_error.find("one halt in two units") != std::string::npos);
        }
    }

    // The A-S finite-session clock: the default session start is the -1 unset sentinel (not 0, so 00:00 can be a real
    // midnight start); 00:00 parses to 0.0 and the finite form is accepted; 24:00 is refused for both clocks; and the
    // last --session-start wins, which is why a trailing base --session-start=00:00 overrides an arm's 00:01.
    {
        const auto parse_with = [&](std::vector<std::string> tokens, AppConfig& cfg, std::string& error) {
            std::vector<char*> argv;
            for (auto& token : tokens) argv.push_back(token.data());
            return parse_config(static_cast<int>(argv.size()), argv.data(), cfg, error);
        };
        const std::vector<std::string> base_tokens{"toy_quant", "l2_replay", trades_path.string(),
                                                   depth_path.string(), "BTC-PERPETUAL", "0", "active_l2", "1",
                                                   "prorata"};
        const auto l2_with = [&](std::initializer_list<const char*> extra, AppConfig& cfg, std::string& error) {
            std::vector<std::string> tokens = base_tokens;
            for (const char* flag : extra) tokens.emplace_back(flag);
            return parse_with(std::move(tokens), cfg, error);
        };
        {
            AppConfig cfg;
            std::string error;
            assert(l2_with({}, cfg, error));
            assert(cfg.session_start_minute == -1.0);
            assert(cfg.wind_down_end_minute == 0.0);
            assert(cfg.as_skew_bps == 0.0 && !cfg.as_skew_steady);
        }
        {
            AppConfig midnight;
            std::string error;
            assert(l2_with({"--as-skew-bps=10", "--session-start=00:00", "--wind-down-end=23:59"},
                           midnight, error));
            assert(midnight.as_skew_bps == 10.0);
            assert(midnight.session_start_minute == 0.0);
            assert(midnight.wind_down_end_minute == 23.0 * 60.0 + 59.0);
            AppConfig steady;
            std::string steady_error;
            assert(l2_with({"--as-skew-bps=10", "--as-skew-steady"}, steady, steady_error));
            assert(steady.as_skew_steady && steady.session_start_minute == -1.0);
            AppConfig duplicate;
            std::string duplicate_error;
            assert(l2_with({"--as-skew-bps=10", "--session-start=00:01", "--wind-down-end=23:59",
                            "--session-start=00:00"},
                           duplicate, duplicate_error));
            assert(duplicate.session_start_minute == 0.0);  // last occurrence wins
        }
        for (const char* bad : {"--session-start=24:00", "--session-start=00:60", "--session-start=abc",
                                "--wind-down-end=24:00", "--wind-down-end=aa:bb"})
        {
            AppConfig refused;
            std::string bad_error;
            assert(!l2_with({bad}, refused, bad_error));
            assert(!bad_error.empty());
        }
    }

    // D1–D5 defect guards (2026-12-21): D1 NES-equivalent reduce_only_exit without a wind-down clock is accepted with a
    // visible warning (never a refusal, never activated); D2 a clockless A-S bps or schedule-row skew is refused by
    // name; D3 --inventory-shift-ticks is refused on active_l2; D4 the pause tick default is the engine's 9.0 with an
    // explicit flag mark; D5 the depth-ladder default is the engine's 4 rungs and only an explicit flag needs a cap.
    {
        const auto parse_with = [&](std::vector<std::string> tokens, AppConfig& cfg, std::string& error) {
            std::vector<char*> argv;
            for (auto& token : tokens) argv.push_back(token.data());
            return parse_config(static_cast<int>(argv.size()), argv.data(), cfg, error);
        };
        const std::vector<std::string> base_tokens{"toy_quant", "l2_replay", trades_path.string(),
                                                   depth_path.string(), "BTC-PERPETUAL", "0", "active_l2", "1",
                                                   "prorata"};
        const auto l2_with = [&](std::initializer_list<const char*> extra, AppConfig& cfg, std::string& error) {
            std::vector<std::string> tokens = base_tokens;
            for (const char* flag : extra) tokens.emplace_back(flag);
            return parse_with(std::move(tokens), cfg, error);
        };
        // D1: NES's current shape (reduce_only_exit true, no wind_down keys) parses, warns, and does not refuse.
        {
            AppConfig cfg;
            std::string error;
            assert(l2_with({}, cfg, error));
            assert(!cfg.reduce_only_exit && cfg.warnings.empty());
            AppConfig inert;
            std::string inert_error;
            assert(l2_with({"--reduce-only-exit"}, inert, inert_error));
            assert(inert.reduce_only_exit);
            assert(inert.warnings.size() == 1u);
            assert(inert.warnings[0].find("reduce-only-exit") != std::string::npos);
            assert(inert.warnings[0].find("inert") != std::string::npos);
            AppConfig active;
            std::string active_error;
            assert(l2_with({"--reduce-only-exit", "--wind-down-end=23:59", "--wind-down-skew-minutes=1"},
                           active, active_error));
            assert(active.reduce_only_exit && active.warnings.empty());
        }
        {
            const auto rejects = [&](std::initializer_list<const char*> extra, const char* needle) {
                AppConfig refused;
                std::string error;
                assert(!l2_with(extra, refused, error));
                assert(error.find(needle) != std::string::npos);
            };
            // Partial wind-down configurations are refused by name; only the complete clock activates reduce_only_exit.
            rejects({"--reduce-only-exit", "--wind-down-end=23:59"}, "wind-down-skew-minutes");
            rejects({"--reduce-only-exit", "--wind-down-skew-minutes=1"}, "wind-down-end");
            // D2: bps or a schedule-row skew without a clock is no longer a silent no-op.
            rejects({"--as-skew-bps=10"}, "as-skew-bps");
            rejects({"--as-skew-bps=10", "--session-start=00:01"}, "as-skew-bps");
            rejects({"--as-skew-bps=10", "--wind-down-end=23:59"}, "as-skew-bps");
            rejects({"--as-skew-bps=10", "--session-start=12:00", "--wind-down-end=12:00"}, "as-skew-bps");
            rejects({"--schedule=00:00-24:00,active,100000000,500000000,3,10"}, "schedule row skew");
            rejects({"--inventory-shift-ticks=2"}, "--inventory-shift-ticks");
        }
        {
            AppConfig off;
            std::string error;
            assert(l2_with({"--as-skew-bps=0"}, off, error));
            assert(off.as_skew_bps == 0.0);
            AppConfig sched_steady;
            std::string sched_steady_error;
            assert(l2_with({"--schedule=00:00-24:00,active,100000000,500000000,3,10", "--as-skew-steady"},
                           sched_steady, sched_steady_error));
            assert(sched_steady.as_skew_steady);
            AppConfig sched_clock;
            std::string sched_clock_error;
            assert(l2_with({"--schedule=00:00-24:00,active,100000000,500000000,3,10", "--session-start=00:00",
                            "--wind-down-end=23:59"},
                           sched_clock, sched_clock_error));
            assert(sched_clock.session_start_minute == 0.0);
            // D3: the legacy shift is accepted on the strategy that owns it.
            std::vector<std::string> legacy{"toy_quant", "l2_replay", trades_path.string(), depth_path.string(),
                                            "BTC-PERPETUAL", "0", "inventory_aware_l2", "1", "prorata",
                                            "--inventory-shift-ticks=2"};
            AppConfig legacy_cfg;
            std::string legacy_error;
            assert(parse_with(std::move(legacy), legacy_cfg, legacy_error));
            assert(legacy_cfg.inventory_shift_ticks == 2.0);
        }
        // D5: the rung count defaults to the engine's 4; an explicit rung count still needs a depth cap.
        {
            AppConfig cfg;
            std::string error;
            assert(l2_with({}, cfg, error));
            assert(cfg.depth_ladder_max == 4 && !cfg.depth_ladder_max_set);
            AppConfig cap;
            std::string cap_error;
            assert(l2_with({"--max-depth-ratio=0.1"}, cap, cap_error));
            assert(cap.depth_ladder_max == 4 && !cap.depth_ladder_max_set);
            AppConfig explicit_rungs;
            std::string explicit_error;
            assert(l2_with({"--max-depth-ratio=0.1", "--depth-ladder-max=2"}, explicit_rungs, explicit_error));
            assert(explicit_rungs.depth_ladder_max == 2 && explicit_rungs.depth_ladder_max_set);
            AppConfig refused;
            std::string refused_error;
            assert(!l2_with({"--depth-ladder-max=2"}, refused, refused_error));
            assert(refused_error.find("--depth-ladder-max") != std::string::npos);
        }
    }

    // --linear-skew-off (full-stack archetype glue, live key engine.linear_skew_off since 2026-12-21, default off):
    // a bare switch that zeroes only the proportional inventory shift; =1/=0 accepted for arms files; malformed
    // suffixes are refused, and the ws/live surface accepts the bare switch.
    {
        const auto parse_with = [&](std::vector<std::string> tokens, AppConfig& cfg, std::string& error) {
            std::vector<char*> argv;
            for (auto& token : tokens) argv.push_back(token.data());
            return parse_config(static_cast<int>(argv.size()), argv.data(), cfg, error);
        };
        const std::vector<std::string> base_tokens{"toy_quant", "l2_replay", trades_path.string(),
                                                   depth_path.string(), "BTC-PERPETUAL", "0", "active_l2", "1",
                                                   "prorata"};
        const auto l2_with = [&](std::initializer_list<const char*> extra, AppConfig& cfg, std::string& error) {
            std::vector<std::string> tokens = base_tokens;
            for (const char* flag : extra) tokens.emplace_back(flag);
            return parse_with(std::move(tokens), cfg, error);
        };
        {
            AppConfig cfg;
            std::string error;
            assert(l2_with({}, cfg, error));
            assert(!cfg.linear_skew_off);
            AppConfig bare;
            std::string bare_error;
            assert(l2_with({"--linear-skew-off"}, bare, bare_error));
            assert(bare.linear_skew_off);
            AppConfig one;
            std::string one_error;
            assert(l2_with({"--linear-skew-off=1"}, one, one_error));
            assert(one.linear_skew_off);
            AppConfig zero;
            std::string zero_error;
            assert(l2_with({"--linear-skew-off=0"}, zero, zero_error));
            assert(!zero.linear_skew_off);
        }
        for (const char* bad : {"--linear-skew-off=yes", "--linear-skew-off=true", "--linear-skew-off=",
                                "--linear-skew-off=2", "--linear-skew-offx"})
        {
            AppConfig refused;
            std::string bad_error;
            assert(!l2_with({bad}, refused, bad_error));
            assert(bad_error.find("--linear-skew-off") != std::string::npos);
        }
        {
            // Live key since the 2026-12-21 C1_as10 directive (engine.linear_skew_off, 87 keys): the ws/live surface
            // accepts the bare switch; the replay-only refusal is gone.
            std::vector<std::string> ws{"toy_quant", "ws", "127.0.0.1:1", "BTC-PERPETUAL", "active_l2", "1",
                                        "prorata", "--linear-skew-off"};
            AppConfig ws_cfg;
            std::string ws_error;
            assert(parse_with(std::move(ws), ws_cfg, ws_error));
            assert(ws_cfg.linear_skew_off);
        }
    }

    // Phase-2 aging-clock prereg flags (owner 2026-12-21 22:22 HKT; replay-only, default off). Defaults are off and
    // the historical fields are untouched; Arm 4 (static threshold + adverse-PnL conjunction), Arm 5/6 (diffusion k
    // with canonical clamps and p1-replay's longer aliases), frozen kappas 13.52/27.05, and the named refusals.
    {
        const auto parse_with = [&](std::vector<std::string> tokens, AppConfig& cfg, std::string& error) {
            std::vector<char*> argv;
            for (auto& token : tokens) argv.push_back(token.data());
            return parse_config(static_cast<int>(argv.size()), argv.data(), cfg, error);
        };
        const std::vector<std::string> base_tokens{"toy_quant", "l2_replay", trades_path.string(),
                                                   depth_path.string(), "BTC-PERPETUAL", "0", "active_l2", "1",
                                                   "prorata"};
        const auto l2_with = [&](std::initializer_list<const char*> extra, AppConfig& cfg, std::string& error) {
            std::vector<std::string> tokens = base_tokens;
            for (const char* flag : extra) tokens.emplace_back(flag);
            return parse_with(std::move(tokens), cfg, error);
        };
        AppConfig defaults;
        std::string defaults_error;
        assert(l2_with({}, defaults, defaults_error));
        assert(defaults.aging_add_stop_min_adverse_bps == 0.0 && defaults.aging_add_stop_diffusion_k == 0.0);
        assert(defaults.aging_add_stop_min_s == 60.0 && defaults.aging_add_stop_max_s == 1800.0);
        // Arm 4: static 300 s plus the adverse-PnL conjunction B=10 bps.
        {
            AppConfig arm4;
            std::string error;
            assert(l2_with({"--aging-add-stop-s=300", "--aging-add-stop-min-adverse-bps=10"}, arm4, error));
            assert(arm4.aging_add_stop_s == 300.0 && arm4.aging_add_stop_min_adverse_bps == 10.0);
            assert(arm4.aging_add_stop_diffusion_k == 0.0);
        }
        // Arm 5/6: diffusion k with quote_distance (d_eff's source) and canonical clamps; frozen kappas parse.
        for (const char* kappa : {"--aging-add-stop-diffusion-k=13.52", "--aging-add-stop-diffusion-k=27.05"})
        {
            AppConfig arm;
            std::string error;
            assert(l2_with({kappa, "--quote-distance-bps=15", "--aging-add-stop-min-s=60",
                            "--aging-add-stop-max-s=1800"},
                           arm, error));
            assert(arm.aging_add_stop_diffusion_k == (std::string(kappa).find("13.52") != std::string::npos ? 13.52 : 27.05));
            assert(arm.aging_add_stop_min_s == 60.0 && arm.aging_add_stop_max_s == 1800.0);
            assert(arm.base_spread_bps == 15.0);
        }
        // p1-replay's longer alias names set the same clamp fields.
        {
            AppConfig alias;
            std::string error;
            assert(l2_with({"--aging-add-stop-diffusion-k=27.05", "--quote-distance-bps=15",
                            "--aging-add-stop-diffusion-k-min-s=30", "--aging-add-stop-diffusion-k-max-s=900"},
                           alias, error));
            assert(alias.aging_add_stop_min_s == 30.0 && alias.aging_add_stop_max_s == 900.0);
            assert(alias.aging_add_stop_diffusion_k == 27.05);
        }
        // K=0 is off and accepted; a static threshold + K is accepted (K replaces the static threshold; static is retained
        // as a parsed field); B>0 with K>0 is accepted (the conjunction qualifies the diffusion threshold too).
        {
            AppConfig off;
            std::string error;
            assert(l2_with({"--aging-add-stop-diffusion-k=0"}, off, error) && off.aging_add_stop_diffusion_k == 0.0);
            AppConfig both;
            std::string both_error;
            assert(l2_with({"--aging-add-stop-s=300", "--aging-add-stop-diffusion-k=13.52", "--quote-distance-bps=15"},
                           both, both_error));
            assert(both.aging_add_stop_s == 300.0 && both.aging_add_stop_diffusion_k == 13.52);
            AppConfig conjunction;
            std::string conjunction_error;
            assert(l2_with({"--aging-add-stop-diffusion-k=13.52", "--quote-distance-bps=15",
                            "--aging-add-stop-min-adverse-bps=10"},
                           conjunction, conjunction_error));
            assert(conjunction.aging_add_stop_min_adverse_bps == 10.0);
        }
        // Refusals by name: B without a threshold; diffusion without a bps quote distance; bad clamps; negative/non-numeric.
        for (const auto& [extra, needle] : {std::pair<const char*, const char*>{"--aging-add-stop-min-adverse-bps=10",
                                                                              "aging-add-stop-min-adverse-bps"}})
        {
            AppConfig refused;
            std::string error;
            assert(!l2_with({extra}, refused, error));
            assert(error.find(needle) != std::string::npos);
        }
        for (const auto& [extra, needle] : {std::pair<const char*, const char*>{"--aging-add-stop-diffusion-k=13.52",
                                                                              "quote-distance-bps"}})
        {
            AppConfig refused;
            std::string error;
            assert(!l2_with({extra}, refused, error));
            assert(error.find("aging-add-stop-diffusion-k") != std::string::npos);
            assert(error.find(needle) != std::string::npos);
        }
        {
            AppConfig refused;
            std::string error;
            assert(!l2_with({"--aging-add-stop-diffusion-k=13.52", "--base-spread-ticks=3"}, refused, error));
            assert(error.find("quote-distance-bps") != std::string::npos);
        }
        for (const char* bad : {"--aging-add-stop-min-adverse-bps=-1", "--aging-add-stop-min-adverse-bps=abc",
                                "--aging-add-stop-diffusion-k=-1", "--aging-add-stop-diffusion-k=abc",
                                "--aging-add-stop-min-s=0", "--aging-add-stop-min-s=abc",
                                "--aging-add-stop-max-s=0", "--aging-add-stop-max-s=abc",
                                "--aging-add-stop-diffusion-k-min-s=0", "--aging-add-stop-diffusion-k-max-s=abc"})
        {
            AppConfig refused;
            std::string error;
            assert(!l2_with({bad}, refused, error));
            assert(!error.empty());
        }
        for (const auto& pair : {std::pair<const char*, const char*>{"--aging-add-stop-min-s=1800",
                                                                     "--aging-add-stop-max-s=60"},
                                 {"--aging-add-stop-min-s=100", "--aging-add-stop-max-s=100"}})
        {
            AppConfig refused;
            std::string error;
            assert(!l2_with({pair.first, pair.second}, refused, error));
            assert(error.find("aging-add-stop-min-s") != std::string::npos);
            assert(error.find("aging-add-stop-max-s") != std::string::npos);
        }
    }

    // Task-57 distance-scaled aging window: --aging-add-stop-tick-scale=linear|sqrt (replay-only, default off),
    // frozen arms R1 (s=300,max=750,linear), R2 (max=900), R3 (max=900,sqrt); named refusals for missing tau0/d_target,
    // bad mode, two clocks, cap below tau0, and the existing clamp order.
    {
        const auto parse_with = [&](std::vector<std::string> tokens, AppConfig& cfg, std::string& error) {
            std::vector<char*> argv;
            for (auto& token : tokens) argv.push_back(token.data());
            return parse_config(static_cast<int>(argv.size()), argv.data(), cfg, error);
        };
        const std::vector<std::string> base_tokens{"toy_quant", "l2_replay", trades_path.string(),
                                                   depth_path.string(), "BTC-PERPETUAL", "0", "active_l2", "1",
                                                   "prorata"};
        const auto l2_with = [&](std::initializer_list<const char*> extra, AppConfig& cfg, std::string& error) {
            std::vector<std::string> tokens = base_tokens;
            for (const char* flag : extra) tokens.emplace_back(flag);
            return parse_with(std::move(tokens), cfg, error);
        };
        AppConfig off;
        std::string off_error;
        assert(l2_with({}, off, off_error) && off.aging_add_stop_tick_scale.empty());
        {
            AppConfig r1;
            std::string error;
            assert(l2_with({"--aging-add-stop-s=300", "--aging-add-stop-max-s=750", "--aging-add-stop-tick-scale=linear",
                            "--quote-distance-bps=15"},
                           r1, error));
            assert(r1.aging_add_stop_s == 300.0 && r1.aging_add_stop_max_s == 750.0);
            assert(r1.aging_add_stop_tick_scale == "linear" && r1.base_spread_bps == 15.0);
            assert(r1.aging_add_stop_min_s == 60.0);  // ignored by tick-scale; the floor is tau0
            AppConfig r3;
            std::string r3_error;
            assert(l2_with({"--aging-add-stop-s=300", "--aging-add-stop-max-s=900", "--aging-add-stop-tick-scale=sqrt",
                            "--quote-distance-bps=15"},
                           r3, r3_error));
            assert(r3.aging_add_stop_tick_scale == "sqrt" && r3.aging_add_stop_max_s == 900.0);
            // The adverse-PnL conjunction composes with the distance-scaled threshold.
            AppConfig with_b;
            std::string with_b_error;
            assert(l2_with({"--aging-add-stop-s=300", "--aging-add-stop-min-adverse-bps=10",
                            "--aging-add-stop-tick-scale=linear", "--quote-distance-bps=15"},
                           with_b, with_b_error));
            assert(with_b.aging_add_stop_min_adverse_bps == 10.0 && with_b.aging_add_stop_tick_scale == "linear");
        }
        // Missing tau0 (--aging-add-stop-s) and missing d_target (--quote-distance-bps) are refused by name.
        {
            AppConfig refused;
            std::string error;
            assert(!l2_with({"--aging-add-stop-tick-scale=linear", "--quote-distance-bps=15"}, refused, error));
            assert(error.find("aging-add-stop-tick-scale") != std::string::npos);
            assert(error.find("aging-add-stop-s") != std::string::npos);
        }
        {
            AppConfig refused;
            std::string error;
            assert(!l2_with({"--aging-add-stop-s=300", "--aging-add-stop-tick-scale=linear"}, refused, error));
            assert(error.find("aging-add-stop-tick-scale") != std::string::npos);
            assert(error.find("quote-distance-bps") != std::string::npos);
        }
        {
            AppConfig refused;
            std::string error;
            assert(!l2_with({"--aging-add-stop-s=300", "--aging-add-stop-tick-scale=linear", "--base-spread-ticks=3"},
                            refused, error));
            assert(error.find("quote-distance-bps") != std::string::npos);
        }
        // Bad mode; two threshold clocks; cap below tau0.
        {
            AppConfig refused;
            std::string error;
            assert(!l2_with({"--aging-add-stop-s=300", "--aging-add-stop-tick-scale=quadratic", "--quote-distance-bps=15"},
                            refused, error));
            assert(error.find("linear") != std::string::npos && error.find("sqrt") != std::string::npos);
        }
        {
            AppConfig refused;
            std::string error;
            assert(!l2_with({"--aging-add-stop-s=300", "--aging-add-stop-diffusion-k=13.52",
                            "--aging-add-stop-tick-scale=linear", "--quote-distance-bps=15"},
                           refused, error));
            assert(error.find("aging-add-stop-tick-scale") != std::string::npos);
            assert(error.find("aging-add-stop-diffusion-k") != std::string::npos);
        }
        {
            AppConfig refused;
            std::string error;
            assert(!l2_with({"--aging-add-stop-s=300", "--aging-add-stop-max-s=200",
                            "--aging-add-stop-tick-scale=linear", "--quote-distance-bps=15"},
                           refused, error));
            assert(error.find("aging-add-stop-max-s") != std::string::npos);
            assert(error.find("aging-add-stop-s") != std::string::npos);
        }
        // Existing min<max validation still applies (min_s is ignored by tick-scale but not silently inverted).
        {
            AppConfig refused;
            std::string error;
            assert(!l2_with({"--aging-add-stop-s=300", "--aging-add-stop-min-s=900", "--aging-add-stop-max-s=750",
                            "--aging-add-stop-tick-scale=linear", "--quote-distance-bps=15"},
                           refused, error));
        }
    }
}
