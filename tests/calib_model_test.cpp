#include <cassert>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "calib/calib_model.h"

#ifndef CALIB_CONFIG_PATH
#error "CALIB_CONFIG_PATH must point at config/calib/UP-USDT-SWAP.json"
#endif
#ifndef CALIB_REPLAY_PATH
#error "CALIB_REPLAY_PATH must point at tests/fixtures/calib_replay_sample.csv"
#endif

using namespace toyquant::calib;

namespace
{
struct ReplayRow
{
    RawInputs raw;
    double expected{0.0};
};

std::vector<ReplayRow> load_replay(const std::string& path)
{
    std::ifstream input(path);
    assert(input && "calib replay fixture must exist");
    std::vector<ReplayRow> rows;
    std::string line;
    std::getline(input, line);  // header
    while (std::getline(input, line))
    {
        if (line.empty()) continue;
        std::stringstream stream(line);
        std::string cell;
        std::vector<double> values;
        bool first = true;
        while (std::getline(stream, cell, ','))
        {
            if (first)
            {
                first = false;  // side column, ignored (the model is side-pooled)
                continue;
            }
            values.push_back(std::strtod(cell.c_str(), nullptr));
        }
        assert(values.size() == 6);
        ReplayRow row;
        row.raw.queue_contracts = values[0];
        row.raw.flow_contracts = values[1];
        row.raw.bid = values[2];
        row.raw.ask = values[3];
        row.raw.mid = values[4];
        row.expected = values[5];
        rows.push_back(row);
    }
    return rows;
}
}  // namespace

int main()
{
    const Spec spec = load_spec(CALIB_CONFIG_PATH);
    assert(spec.schema_version == 1);
    assert(spec.symbol == "UP-USDT-SWAP");
    assert(spec.ct_val_base == 10.0);
    assert(std::abs(spec.tick - 0.0001) < 1e-12);
    assert(spec.feature_ids.size() == 4);

    // the golden cases pin the whole chain: raw book inputs -> features -> probability
    assert(!spec.golden.empty());
    for (const GoldenCase& g : spec.golden)
    {
        assert(std::abs(g.ct_val_base - spec.ct_val_base) < 1e-12);
        assert(std::abs(g.tick - spec.tick) < 1e-12);
        const Features f = features_of(spec, g.raw);
        assert(std::abs(f.queue_usd - g.expected.queue_usd) < 1e-9);
        assert(std::abs(f.flow_usd - g.expected.flow_usd) < 1e-9);
        assert(std::abs(f.tau_usd - g.expected.tau_usd) < 1e-9);
        assert(std::abs(f.spread_ticks - g.expected.spread_ticks) < 1e-9);
        for (int i = 0; i < 4; ++i)
            assert(std::abs(f.z[i] - g.expected.z[i]) < 1e-9);
        assert(std::abs(probability(spec, g.raw) - g.p) < 1e-9);
    }

    // sampled-day replay: the Python-exported per-event probabilities, recomputed in C++
    const std::vector<ReplayRow> rows = load_replay(CALIB_REPLAY_PATH);
    assert(!rows.empty());
    for (const ReplayRow& row : rows)
        assert(std::abs(probability(spec, row.raw) - row.expected) < 1e-9);

    std::printf("calib_model_test: %zu golden cases and %zu replay rows reproduce to 1e-9\n",
                spec.golden.size(), rows.size());
    return 0;
}
