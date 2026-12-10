#include <cassert>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "strategy/maker/ml_toxicity_model.h"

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

int main()
{
    const auto root = std::filesystem::path(PROJECT_ROOT_DIR);
    const auto path = root / "tests/fixtures/ml_toxicity_fixture.csv";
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
        const float expected = std::stof(fields.back());
        double got = 0.0;
        if (fields.front() == "bid")
        {
            got = toyquant::ml_toxicity::bid::probability(x);
            ++bid_rows;
        }
        else
        {
            assert(fields.front() == "ask");
            got = toyquant::ml_toxicity::ask::probability(x);
            ++ask_rows;
        }
        assert(got > 0.0 && got < 1.0);
        const double error = std::fabs(got - static_cast<double>(expected));
        if (error > max_error) max_error = error;
        sum_error += error;
        ++rows;
    }
    assert(rows > 1000);
    assert(bid_rows > 400 && ask_rows > 400);
    std::printf("ml_toxicity_model_test: %d rows (bid %d, ask %d), max |C++ - Python| = %.3e, mean = %.3e\n", rows,
                bid_rows, ask_rows, max_error, sum_error / rows);
    // The owner's M2 gate: the export is exact to well below a float's ulp on this input set.
    assert(max_error < 1e-6);
    // The frozen thresholds are the cal quantiles: the stricter quantile is the higher probability.
    assert(toyquant::ml_toxicity::bid::kTauTop1 > toyquant::ml_toxicity::bid::kTauTop2);
    assert(toyquant::ml_toxicity::bid::kTauTop2 > toyquant::ml_toxicity::bid::kTauTop5);
    assert(toyquant::ml_toxicity::ask::kTauTop1 > toyquant::ml_toxicity::ask::kTauTop2);
    assert(toyquant::ml_toxicity::ask::kTauTop2 > toyquant::ml_toxicity::ask::kTauTop5);
    return 0;
}
