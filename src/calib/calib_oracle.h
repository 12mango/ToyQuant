#pragma once

#include <optional>
#include <string>

#include "calib/calib_model.h"

// The calibration oracle: a read-only expected fill probability for a quote decision.
//
// The L2 real-depth matching is the fill fact; this oracle is a diagnostic/expectation input only. It never samples
// a fill and never reaches the matching, queue or fill price. The model is the committed per-symbol contract
// (`config/calib/<symbol>.json`); a missing config disables the oracle with a named reason, while a malformed one is
// a hard error.

namespace toyquant::calib
{

using CalibInput = RawInputs;

enum class CalibMode
{
    Auto,     // load if present; a missing config disables with a named reason
    Off,      // never load
    Require,  // a missing config is a hard error
};

struct CalibProvenance
{
    std::string symbol;
    std::string window_start;
    std::string window_end;
    std::string config_sha256;
};

class CalibOracle
{
   public:
    // Returns true when enabled. Throws on an invalid config (Auto/Require) or a missing one under Require, and on a
    // manifest hash mismatch when `expected_sha256` is non-empty.
    bool load(const std::string& path, CalibMode mode, const std::string& config_sha256,
              const std::string& expected_sha256 = {});

    bool enabled() const { return enabled_; }
    const CalibProvenance& provenance() const { return provenance_; }
    const std::string& reason() const { return reason_; }

    // std::nullopt when disabled. Const and side-effect free: the caller may log it, never use it to fill.
    std::optional<double> expected_fill_probability(const CalibInput& input) const;

   private:
    bool enabled_{false};
    Spec spec_;
    CalibProvenance provenance_;
    std::string reason_;
};

}  // namespace toyquant::calib
