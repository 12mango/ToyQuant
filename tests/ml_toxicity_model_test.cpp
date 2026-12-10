#include <cassert>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "strategy/maker/ml_toxicity_model.h"
#include "strategy/maker/ml_toxicity_model_s2.h"

namespace
{
// The frozen model's C++ walk against the Python LightGBM probabilities it was exported from: the owner's 2026-12-10
// M2 condition is a max error below 1e-6, which is what proves the feature order, the <= walk, the leaf values, the
// init score and the float arithmetic all survived the export. The fixture is `tests/fixtures/ml_toxicity_fixture.csv`,
// written by `research/okx_execution/ml_toxicity_freeze.py` (the cal 17 days' feature rows + the Python p).
constexpr int kFeatures = 17;

std::vector<std::string> split(const std::string& line)
{
    std::vector<std::string> fields;
    std::stringstream stream(line);
    std::string field;
    while (std::getline(stream, field, ','))
        fields.push_back(field);
    return fields;
}

}  // namespace

// One frozen model's export against its own fixture (the M2 GBDT-B and the S2 cost-weighted refit share the format
// and the four static thresholds; the walk and the node encoding are one implementation, so each exports identically).
namespace
{
struct Model
{
    double (*probe_bid)(const double*) = nullptr;
    double (*probe_ask)(const double*) = nullptr;
    double tau_bid[3] = {0.0, 0.0, 0.0};
    double tau_ask[3] = {0.0, 0.0, 0.0};
};
}  // namespace

int check(const std::filesystem::path& path, const Model& model)
{
    std::ifstream in(path);
    if (!in)
    {
        std::fprintf(stderr, "ml_toxicity_model_test: cannot open %s\n", path.string().c_str());
        return 1;
    }
    std::string line;
    assert(std::getline(in, line));  // the header: side, 17 feature names, p_python
    const auto header = split(line);
    assert(static_cast<int>(header.size()) == kFeatures + 2);
    assert(header.front() == "side" && header.back() == "p_python");
    int rows = 0;
    int bid_rows = 0;
    int ask_rows = 0;
    double max_error = 0.0;
    double sum_error = 0.0;
    while (std::getline(in, line))
    {
        if (line.empty()) continue;
        const auto fields = split(line);
        assert(static_cast<int>(fields.size()) == kFeatures + 2);
        double x[kFeatures];
        for (int i = 0; i < kFeatures; ++i)
            x[i] = std::stod(fields[1 + i]);
        const double expected = std::stod(fields.back());
        double got = 0.0;
        if (fields.front() == "bid")
        {
            got = model.probe_bid(x);
            ++bid_rows;
        }
        else
        {
            assert(fields.front() == "ask");
            got = model.probe_ask(x);
            ++ask_rows;
        }
        assert(got > 0.0 && got < 1.0);
        const double error = std::fabs(got - expected);
        if (error > max_error) max_error = error;
        sum_error += error;
        ++rows;
    }
    assert(rows > 1000);
    assert(bid_rows > 400 && ask_rows > 400);
    std::printf("ml_toxicity_model_test: %s: %d rows (bid %d, ask %d), max |C++ - Python| = %.3e, mean = %.3e\n",
                path.filename().string().c_str(), rows, bid_rows, ask_rows, max_error, sum_error / rows);
    // The owner's M2 gate: the export is exact to well below a float's ulp on this input set.
    assert(max_error < 1e-6);
    // The frozen thresholds are the cal quantiles: the stricter quantile is the higher probability.
    assert(model.tau_bid[0] > model.tau_bid[1]);
    assert(model.tau_bid[1] > model.tau_bid[2]);
    assert(model.tau_ask[0] > model.tau_ask[1]);
    assert(model.tau_ask[1] > model.tau_ask[2]);
    return 0;
}

int main()
{
    const auto root = std::filesystem::path(PROJECT_ROOT_DIR);
    namespace m2 = toyquant::ml_toxicity;
    namespace s2 = toyquant::ml_toxicity;
    const Model model_m2{.probe_bid = &m2::bid::probability,
                         .probe_ask = &m2::ask::probability,
                         .tau_bid = {m2::bid::kTauTop1, m2::bid::kTauTop2, m2::bid::kTauTop5},
                         .tau_ask = {m2::ask::kTauTop1, m2::ask::kTauTop2, m2::ask::kTauTop5}};
    const Model model_s2{.probe_bid = &s2::bid_s2::probability,
                         .probe_ask = &s2::ask_s2::probability,
                         .tau_bid = {s2::bid_s2::kTauTop1, s2::bid_s2::kTauTop2, s2::bid_s2::kTauTop5},
                         .tau_ask = {s2::ask_s2::kTauTop1, s2::ask_s2::kTauTop2, s2::ask_s2::kTauTop5}};
    assert(check(root / "tests/fixtures/ml_toxicity_fixture.csv", model_m2) == 0);
    assert(check(root / "tests/fixtures/ml_toxicity_fixture_s2.csv", model_s2) == 0);
    return 0;
}
