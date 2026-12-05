#pragma once

#include <array>
#include <string>
#include <vector>

// The engine's fill-probability calibration: a versioned JSON contract with controlled feature IDs.
//
// The C++ side carries no expression parser and no symbol-specific constants. A calibration file names the four
// features it was fitted on (log1p_queue_usd, log1p_flow_usd, log1p_tau_usd, spread_ticks), the typed parameters
// (flow window, epsilon, mu/sd), the instrument spec (ctVal, tick) and the logistic coefficients; the module refuses
// a file whose schema, feature order, count or units it does not understand. A per-symbol calibration is therefore a
// data change, not a code change.

namespace toyquant::calib
{

struct RawInputs
{
    double queue_contracts{0.0};  // resting size ahead at the quote price, in contracts
    double flow_contracts{0.0};   // traded contracts in the flow window, in contracts
    double bid{0.0};
    double ask{0.0};
    double mid{0.0};
};

struct Features
{
    double queue_usd{0.0};
    double flow_usd{0.0};
    double tau_usd{0.0};
    double spread_ticks{0.0};
    std::array<double, 4> z{0.0, 0.0, 0.0, 0.0};  // standardized, in the configured feature order
};

struct GoldenCase
{
    RawInputs raw;
    double ct_val_base{0.0};
    double tick{0.0};
    Features expected;
    double p{0.0};
};

struct Spec
{
    int schema_version{0};
    std::string symbol;
    double ct_val_base{0.0};
    std::string ct_val_ccy;
    double tick{0.0};
    double flow_s{0.0};
    double horizon_s{0.0};
    double eps{0.0};
    std::vector<std::string> feature_ids;
    std::array<double, 4> mu{0.0, 0.0, 0.0, 0.0};
    std::array<double, 4> sd{0.0, 0.0, 0.0, 0.0};
    double intercept{0.0};
    std::array<double, 4> coef{0.0, 0.0, 0.0, 0.0};
    std::string calibration_start;
    std::string calibration_end;
    std::string data_hash;
    std::vector<GoldenCase> golden;
};

// Throws std::runtime_error naming the field when the file is missing, malformed or off-schema.
Spec load_spec(const std::string& path);

Features features_of(const Spec& spec, const RawInputs& raw);

double probability(const Spec& spec, const RawInputs& raw);

}  // namespace toyquant::calib
