#include "calib/calib_oracle.h"

#include <fstream>
#include <stdexcept>

namespace toyquant::calib
{

bool CalibOracle::load(const std::string& path, CalibMode mode, const std::string& config_sha256,
                       const std::string& expected_sha256)
{
    enabled_ = false;
    spec_ = Spec{};
    provenance_ = CalibProvenance{};
    reason_.clear();
    if (mode == CalibMode::Off)
    {
        reason_ = "calib: disabled by --calib=off";
        return false;
    }
    if (!expected_sha256.empty() && expected_sha256 != config_sha256)
        throw std::runtime_error("calib: config sha256 does not match the deploy manifest: got " +
                                 config_sha256 + ", expected " + expected_sha256);
    std::ifstream input(path, std::ios::binary);
    if (!input)
    {
        if (mode == CalibMode::Require)
            throw std::runtime_error("calib: --calib=require and no config at '" + path + "'");
        reason_ = "calib: no config for '" + path + "'; oracle disabled";
        return false;
    }
    input.close();
    // An invalid config is a hard error in every mode that loads one: Auto tolerates a missing file, never a broken one.
    spec_ = load_spec(path);
    if (!expected_sha256.empty() && config_sha256.empty())
        throw std::runtime_error("calib: the manifest hash is given but the config sha256 is empty");
    enabled_ = true;
    provenance_ = CalibProvenance{spec_.symbol, spec_.calibration_start, spec_.calibration_end, config_sha256};
    reason_.clear();
    return true;
}

std::optional<double> CalibOracle::expected_fill_probability(const CalibInput& input) const
{
    if (!enabled_)
        return std::nullopt;
    return probability(spec_, input);
}

}  // namespace toyquant::calib
