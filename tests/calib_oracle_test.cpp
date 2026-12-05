#include <cassert>
#include <cmath>
#include <filesystem>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <optional>
#include <stdexcept>
#include <sstream>
#include <string>
#include <vector>

#include "calib/calib_oracle.h"
#include "strategy/execution/execution_l2.h"

#ifndef CALIB_CONFIG_PATH
#error "CALIB_CONFIG_PATH must point at config/calib/UP-USDT-SWAP.json"
#endif
#ifndef CALIB_REPLAY_PATH
#error "CALIB_REPLAY_PATH must point at tests/fixtures/calib_replay_sample.csv"
#endif

using namespace toyquant::calib;

namespace
{
bool throws_on_load(const std::string& path, CalibMode mode, const std::string& sha = "sha")
{
    CalibOracle oracle;
    try
    {
        oracle.load(path, mode, sha);
    }
    catch (const std::runtime_error&)
    {
        return true;
    }
    return false;
}

std::string temp_config(const std::string& body)
{
    const auto path = std::filesystem::temp_directory_path() / "calib_oracle_bad.json";
    std::ofstream(path) << body;
    return path.string();
}
}  // namespace

int main()
{
    // off: never load, not enabled, named reason.
    {
        CalibOracle oracle;
        assert(!oracle.load(CALIB_CONFIG_PATH, CalibMode::Off, "sha"));
        assert(!oracle.enabled());
        assert(!oracle.reason().empty());
        assert(!oracle.expected_fill_probability(CalibInput{}).has_value());
    }
    // auto + missing: disabled with a named reason, no throw.
    {
        CalibOracle oracle;
        assert(!oracle.load("/nonexistent/calib.json", CalibMode::Auto, "sha"));
        assert(!oracle.enabled());
        assert(oracle.reason().find("no config") != std::string::npos);
    }
    // require + missing: a hard error.
    assert(throws_on_load("/nonexistent/calib.json", CalibMode::Require));
    // an invalid config is a hard error in every loading mode.
    const std::string bad = temp_config("{ not json");
    assert(throws_on_load(bad, CalibMode::Auto));
    assert(throws_on_load(bad, CalibMode::Require));
    std::filesystem::remove(bad);
    // a manifest hash mismatch is a hard error; a matching hash loads.
    {
        CalibOracle oracle;
        bool threw = false;
        try { oracle.load(CALIB_CONFIG_PATH, CalibMode::Auto, "sha", "deadbeef"); }
        catch (const std::runtime_error&) { threw = true; }
        assert(threw);
    }
    CalibOracle oracle;
    assert(oracle.load(CALIB_CONFIG_PATH, CalibMode::Auto, "sha"));
    assert(oracle.enabled());
    assert(oracle.provenance().symbol == "UP-USDT-SWAP");
    assert(oracle.provenance().window_start == "2026-09-28" && oracle.provenance().window_end == "2026-11-15");
    // The golden chain through the oracle: the same 1e-9 reproduction as the model test.
    assert(oracle.provenance().config_sha256 == "sha");
    const Spec spec = load_spec(CALIB_CONFIG_PATH);
    assert(!spec.golden.empty());
    for (const GoldenCase& g : spec.golden)
    {
        const auto p = oracle.expected_fill_probability(g.raw);
        assert(p.has_value());
        assert(std::abs(*p - g.p) < 1e-9);
        assert(std::abs(*oracle.expected_fill_probability(g.raw) - *p) < 1e-15);  // const, side-effect free
    }

    // The three sampled days (2026-09-28, 2026-10-15 cal; 2026-11-25 val) through the oracle, < 1e-9 per event.
    {
        std::ifstream replay(CALIB_REPLAY_PATH);
        assert(replay && "calib replay fixture must exist");
        std::string line;
        std::getline(replay, line);
        std::size_t rows = 0;
        while (std::getline(replay, line))
        {
            if (line.empty()) continue;
            std::stringstream stream(line);
            std::string cell;
            std::vector<double> values;
            bool first = true;
            while (std::getline(stream, cell, ','))
            {
                if (first) { first = false; continue; }
                values.push_back(std::strtod(cell.c_str(), nullptr));
            }
            assert(values.size() == 6);
            CalibInput input;
            input.queue_contracts = values[0];
            input.flow_contracts = values[1];
            input.bid = values[2];
            input.ask = values[3];
            input.mid = values[4];
            const auto p = oracle.expected_fill_probability(input);
            assert(p.has_value());
            assert(std::abs(*p - values[5]) < 1e-9);
            ++rows;
        }
        assert(rows == 180);
    }

    // The marginal cost of the read-only oracle: 100k calls on a golden input, reported in ns/call.
    {
        const CalibInput& sample = spec.golden.front().raw;
        const auto t0 = std::chrono::steady_clock::now();
        volatile double sink = 0.0;
        for (int i = 0; i < 100000; ++i)
        {
            const auto p = oracle.expected_fill_probability(sample);
            sink = sink + (p ? *p : 0.0);
        }
        const auto t1 = std::chrono::steady_clock::now();
        const double ns = std::chrono::duration<double, std::nano>(t1 - t0).count() / 100000.0;
        std::printf("calib oracle: %.0f ns/call (100k calls)\n", ns);
    }

    // The strategy integration: the oracle is read-only. The orders of a run with it equal the orders without it, and
    // the quote decision is counted.
    ExecutionL2Config cfg;
    cfg.side = Side::Buy;
    cfg.quantity = 10;
    cfg.horizon_us = 60'000'000;
    cfg.algo = ExecutionAlgo::Market;
    cfg.tick_size = 0.01;
    L2MarketView view;
    view.ts = 1'000'000;
    view.top = TopOfBook{100.0, 500, 100.01, 400};
    view.micro_price = 100.005;
    MarketTrade trade;
    trade.ts = 900'000;
    trade.price = 100.0;
    trade.quantity = 120;
    trade.aggressor_side = Side::Sell;

    ExecutionL2Strategy plain(cfg);
    plain.on_market_trade(trade);
    const auto plain_orders = plain.on_l2_market_view(view);
    ExecutionL2Strategy wired(cfg);
    wired.set_calib_oracle(&oracle);
    wired.on_market_trade(trade);
    const auto wired_orders = wired.on_l2_market_view(view);
    assert(wired.calib_decisions() == 1);
    assert(plain.calib_decisions() == 0);
    assert(wired.calib_last_probability().has_value());
    assert(std::isfinite(*wired.calib_last_probability()));
    assert(wired_orders.size() == plain_orders.size());
    for (std::size_t i = 0; i < plain_orders.size(); ++i)
    {
        assert(wired_orders[i].side == plain_orders[i].side);
        assert(std::abs(wired_orders[i].price - plain_orders[i].price) < 1e-12);
        assert(wired_orders[i].quantity == plain_orders[i].quantity);
    }
    return 0;
}
