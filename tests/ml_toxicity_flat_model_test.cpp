// The R3 prerequisite's consistency check: the C++ flat-bundle loader against the Python LightGBM probabilities it was
// exported from. The owner's condition is a max error below 1e-6, which proves the feature order, the <= walk, the leaf
// values, the init raw score, the per-fold tree windows and the per-fold frozen tau_i all survived the export.
//
// The bundle and the fixture are written by
//   python3 research/okx_execution/ml_toxicity_flat_export.py --self-test-fixture
// (deterministic fixed seeds, n_jobs=1, force_col_wise, boost_from_average=False; the same library versions produce
// byte-identical files). The fixture is `tests/fixtures/ml_toxicity_flat_fixture.csv`: ts_ms,symbol,fold,side,f1..f17,
// p_python, tau_bid, tau_ask -- the tau columns are the row's own fold's frozen thresholds for its symbol.
#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "strategy/maker/ml_toxicity_flat_model.h"

namespace
{
constexpr int kFeatures = 17;
constexpr int kColumns = 24;  // ts_ms, symbol, fold, side, 17 features, p_python, tau_bid, tau_ask

std::vector<std::string> split(const std::string& line)
{
    std::vector<std::string> fields;
    std::stringstream stream(line);
    std::string field;
    while (std::getline(stream, field, ',')) fields.push_back(field);
    return fields;
}

std::vector<unsigned char> read_bytes(const std::filesystem::path& path)
{
    std::ifstream in(path, std::ios::binary);
    return std::vector<unsigned char>(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

void write_bytes(const std::filesystem::path& path, const std::vector<unsigned char>& data)
{
    std::ofstream out(path, std::ios::binary);
    out.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
}
}  // namespace

int main()
{
    const auto root = std::filesystem::path(PROJECT_ROOT_DIR);
    const auto bundle = root / "tests/fixtures/ml_toxicity_flat_bundle.bin";
    const auto fixture = root / "tests/fixtures/ml_toxicity_flat_fixture.csv";

    toyquant::ml_toxicity::FlatModel model;
    std::string error;
    if (!model.load(bundle.string(), error))
    {
        std::fprintf(stderr, "ml_toxicity_flat_model_test: %s\n", error.c_str());
        return 1;
    }
    assert(model.loaded());
    assert(model.feature_count() == kFeatures);
    assert(model.fold_count() >= 2);

    std::ifstream in(fixture);
    if (!in)
    {
        std::fprintf(stderr, "ml_toxicity_flat_model_test: cannot open %s\n", fixture.string().c_str());
        return 1;
    }
    std::string line;
    assert(static_cast<bool>(std::getline(in, line)));
    const auto header = split(line);
    assert(static_cast<int>(header.size()) == kColumns);
    assert(header[0] == "ts_ms" && header[1] == "symbol" && header[2] == "fold" && header[3] == "side");
    for (int i = 1; i <= kFeatures; ++i) assert(header[3 + i] == "f" + std::to_string(i));
    assert(header[21] == "p_python" && header[22] == "tau_bid" && header[23] == "tau_ask");

    int rows = 0;
    int bid_rows = 0;
    int ask_rows = 0;
    double max_error = 0.0;
    double sum_error = 0.0;
    std::vector<int> seen_folds(static_cast<std::size_t>(model.fold_count()), 0);
    std::vector<int> fold_side_rows(static_cast<std::size_t>(model.fold_count()) * 2, 0);
    while (std::getline(in, line))
    {
        if (line.empty()) continue;
        const auto fields = split(line);
        assert(static_cast<int>(fields.size()) == kColumns);
        const std::uint64_t ts_ms = std::stoull(fields[0]);
        const std::string& symbol = fields[1];
        const int expected_fold = std::stoi(fields[2]);
        int side = 0;
        if (fields[3] == "bid")
            side = 0;
        else
        {
            assert(fields[3] == "ask");
            side = 1;
        }
        double x[kFeatures];
        for (int i = 0; i < kFeatures; ++i) x[i] = std::stod(fields[4 + i]);
        const double p_python = std::stod(fields[21]);
        const double tau_bid = std::stod(fields[22]);
        const double tau_ask = std::stod(fields[23]);

        // The fold is the half-open window owning the timestamp, and the fixture's fold column is what the exporter
        // scored the row under.
        assert(model.fold_for_ts(ts_ms) == expected_fold);
        assert(expected_fold >= 0 && expected_fold < model.fold_count());
        // The symbol is an exact name match, and the tau is that fold's frozen threshold for that instrument -- not a
        // global per-symbol constant, which the two folds' distinct values would expose.
        const int symbol_index = model.symbol_index(symbol);
        assert(symbol_index >= 0);
        assert(model.tau(expected_fold, symbol_index, side) == (side == 0 ? tau_bid : tau_ask));

        const double got = model.probability(expected_fold, side, x);
        assert(got > 0.0 && got < 1.0);
        const double row_error = std::fabs(got - p_python);
        if (row_error > max_error) max_error = row_error;
        sum_error += row_error;
        ++rows;
        if (side == 0)
            ++bid_rows;
        else
            ++ask_rows;
        ++seen_folds[static_cast<std::size_t>(expected_fold)];
        ++fold_side_rows[static_cast<std::size_t>(expected_fold) * 2 + static_cast<std::size_t>(side)];
    }

    int folds = 0;
    for (const int count : seen_folds) folds += count > 0 ? 1 : 0;
    std::printf("ml_toxicity_flat_model_test: %d rows (bid %d, ask %d), folds %d, max |C++ - Python| = %.3e, mean = %.3e\n",
                rows, bid_rows, ask_rows, folds, max_error, sum_error / rows);

    assert(rows >= 1000);
    assert(bid_rows > 300 && ask_rows > 300);
    assert(folds >= 2);
    for (const int count : fold_side_rows) assert(count > 300);  // each (fold, side) cell is worth scoring
    // The owner's R3 consistency bar.
    assert(max_error < 1e-6);

    // Invalid indices answer -1.0 rather than reading a neighbour's entry.
    double probe[kFeatures] = {0.0};
    assert(model.probability(-1, 0, probe) == -1.0);
    assert(model.probability(model.fold_count(), 0, probe) == -1.0);
    assert(model.probability(0, -1, probe) == -1.0);
    assert(model.probability(0, 2, probe) == -1.0);
    assert(model.tau(-1, 0, 0) == -1.0);
    assert(model.tau(model.fold_count(), 0, 0) == -1.0);
    assert(model.tau(0, -1, 0) == -1.0);
    assert(model.tau(0, 0, -1) == -1.0);
    assert(model.tau(0, 0, 2) == -1.0);
    // A timestamp outside every fold window is not silently clamped into the first or last fold.
    assert(model.fold_for_ts(0) == -1);
    assert(model.fold_for_ts(4102444800000ULL) == -1);  // 2100-01-01, past the fixture's 2026-11..12 windows

    // An unloaded model answers -1 everywhere instead of walking null arrays.
    toyquant::ml_toxicity::FlatModel empty;
    assert(!empty.loaded());
    assert(empty.probability(0, 0, probe) == -1.0);
    assert(empty.tau(0, 0, 0) == -1.0);
    assert(empty.fold_for_ts(0) == -1);
    assert(empty.symbol_index("BTC-PERPETUAL") == -1);

    // The loader rejects a corrupt bundle with an error that names it, and stays unloaded afterwards. /tmp is scratch,
    // so nothing durable is written.
    const auto bytes = read_bytes(bundle);
    assert(bytes.size() > 64);
    const auto scratch = std::filesystem::temp_directory_path() / "tq_ml_toxicity_flat_corrupt.bin";
    {
        auto corrupted = bytes;
        corrupted[0] = 'X';
        write_bytes(scratch, corrupted);
        toyquant::ml_toxicity::FlatModel bad;
        std::string bad_error;
        assert(!bad.load(scratch.string(), bad_error));
        assert(!bad.loaded());
        assert(!bad_error.empty());
    }
    {
        auto corrupted = bytes;
        corrupted[8] = 2;  // the version's low byte, little-endian
        write_bytes(scratch, corrupted);
        toyquant::ml_toxicity::FlatModel bad;
        std::string bad_error;
        assert(!bad.load(scratch.string(), bad_error));
        assert(!bad_error.empty());
    }
    {
        auto truncated = bytes;
        truncated.resize(bytes.size() - 1);
        write_bytes(scratch, truncated);
        toyquant::ml_toxicity::FlatModel bad;
        std::string bad_error;
        assert(!bad.load(scratch.string(), bad_error));
        assert(!bad_error.empty());
    }
    std::filesystem::remove(scratch);
    return 0;
}
