#include "calib/calib_model.h"

#include <cmath>
#include <fstream>
#include <sstream>
#include <stdexcept>

#include "lines/venue_json.h"

namespace toyquant::calib
{
namespace
{
const Json& field(const Json& object, const char* key)
{
    const Json* value = object.find(key);
    if (value == nullptr)
        throw std::runtime_error(std::string("calib: missing field '") + key + "'");
    return *value;
}

double number(const Json& object, const char* key)
{
    const Json& value = field(object, key);
    if (!value.is_number() && !value.is_string())
        throw std::runtime_error(std::string("calib: field '") + key + "' is not a number");
    return value.as_double();
}

std::string text(const Json& object, const char* key)
{
    const Json& value = field(object, key);
    if (!value.is_string())
        throw std::runtime_error(std::string("calib: field '") + key + "' is not a string");
    return value.text;
}

const Json& array(const Json& object, const char* key)
{
    const Json& value = field(object, key);
    if (!value.is_array())
        throw std::runtime_error(std::string("calib: field '") + key + "' is not an array");
    return value;
}

double sigmoid(double x)
{
    return 1.0 / (1.0 + std::exp(-x));
}
}  // namespace

Spec load_spec(const std::string& path)
{
    std::ifstream input(path);
    if (!input)
        throw std::runtime_error("calib: cannot open '" + path + "'");
    std::ostringstream buffer;
    buffer << input.rdbuf();
    const std::string text_body = buffer.str();

    Json root;
    std::string error;
    JsonParser parser(text_body);
    if (!parser.parse(root, error))
        throw std::runtime_error("calib: '" + path + "': " + error);

    Spec spec;
    spec.schema_version = static_cast<int>(number(root, "schema_version"));
    if (spec.schema_version != 1)
        throw std::runtime_error("calib: unsupported schema_version");
    spec.symbol = text(root, "symbol");

    const Json& instrument = field(root, "instrument");
    spec.ct_val_base = number(instrument, "ct_val_base");
    spec.ct_val_ccy = text(instrument, "ct_val_ccy");
    spec.tick = number(instrument, "tick");
    if (!(spec.ct_val_base > 0.0) || !(spec.tick > 0.0))
        throw std::runtime_error("calib: instrument ct_val_base and tick must be positive");

    const Json& windows = field(root, "windows");
    spec.flow_s = number(windows, "flow_s");
    spec.horizon_s = number(windows, "horizon_s");
    spec.eps = number(windows, "eps");
    if (!(spec.flow_s > 0.0) || !(spec.eps > 0.0))
        throw std::runtime_error("calib: windows flow_s and eps must be positive");

    static const std::array<const char*, 4> expected_ids = {
        "log1p_queue_usd", "log1p_flow_usd", "log1p_tau_usd", "spread_ticks"};
    const Json& features = field(root, "features");
    if (features.type != Json::Type::Array || features.items.size() != 4)
        throw std::runtime_error("calib: features must be an array of 4 typed entries");
    for (std::size_t i = 0; i < features.items.size(); ++i)
    {
        const Json& feature = features.items[i];
        const std::string id = text(feature, "id");
        if (id != expected_ids[i])
            throw std::runtime_error("calib: feature order/ID mismatch at " + std::to_string(i) + ": " + id);
        spec.feature_ids.push_back(id);
        spec.mu[i] = number(feature, "mu");
        spec.sd[i] = number(feature, "sd");
        if (!(spec.sd[i] > 0.0))
            throw std::runtime_error("calib: feature sd must be positive: " + id);
    }

    const Json& model = field(root, "model");
    if (text(model, "type") != "logistic")
        throw std::runtime_error("calib: model type must be 'logistic'");
    spec.intercept = number(model, "intercept");
    const Json& coef = field(model, "coef");
    if (!coef.is_array() || coef.items.size() != 4)
        throw std::runtime_error("calib: model coef must have 4 entries");
    for (std::size_t i = 0; i < coef.items.size(); ++i)
        spec.coef[i] = coef.items[i].as_double();

    if (const Json* calibration = root.find("calibration"))
    {
        const Json& window = field(*calibration, "window");
        if (!window.is_array() || window.items.size() != 2)
            throw std::runtime_error("calib: calibration.window must be [start, end]");
        spec.calibration_start = window.items[0].as_text();
        spec.calibration_end = window.items[1].as_text();
        spec.data_hash = text(*calibration, "data_hash");
    }

    const Json& golden = array(root, "golden");
    for (const Json& entry : golden.items)
    {
        GoldenCase c;
        const Json& raw = field(entry, "raw");
        c.raw.queue_contracts = number(raw, "queue_contracts");
        c.raw.flow_contracts = number(raw, "flow_contracts");
        c.raw.bid = number(raw, "bid");
        c.raw.ask = number(raw, "ask");
        c.raw.mid = number(raw, "mid");
        c.ct_val_base = number(raw, "ct_val_base");
        c.tick = number(raw, "tick");
        const Json& feature_values = field(entry, "features");
        c.expected.queue_usd = number(feature_values, "queue_usd");
        c.expected.flow_usd = number(feature_values, "flow_usd");
        c.expected.tau_usd = number(feature_values, "tau_usd");
        c.expected.spread_ticks = number(feature_values, "spread_ticks");
        const Json& z = field(feature_values, "z");
        if (!z.is_array() || z.items.size() != 4)
            throw std::runtime_error("calib: golden features.z must have 4 entries");
        for (std::size_t i = 0; i < z.items.size(); ++i)
            c.expected.z[i] = z.items[i].as_double();
        c.p = number(entry, "p");
        spec.golden.push_back(c);
    }
    return spec;
}

Features features_of(const Spec& spec, const RawInputs& raw)
{
    Features features;
    features.queue_usd = raw.queue_contracts * spec.ct_val_base * raw.mid;
    features.flow_usd = raw.flow_contracts * spec.ct_val_base * raw.mid;
    features.tau_usd = features.queue_usd / (features.flow_usd / spec.flow_s + spec.eps);
    features.spread_ticks = (raw.ask - raw.bid) / spec.tick;
    features.z[0] = (std::log1p(features.queue_usd) - spec.mu[0]) / spec.sd[0];
    features.z[1] = (std::log1p(features.flow_usd) - spec.mu[1]) / spec.sd[1];
    features.z[2] = (std::log1p(features.tau_usd) - spec.mu[2]) / spec.sd[2];
    features.z[3] = (features.spread_ticks - spec.mu[3]) / spec.sd[3];
    return features;
}

double probability(const Spec& spec, const RawInputs& raw)
{
    const Features features = features_of(spec, raw);
    double score = spec.intercept;
    for (std::size_t i = 0; i < 4; ++i)
        score += spec.coef[i] * features.z[i];
    return sigmoid(score);
}

}  // namespace toyquant::calib
