#pragma once

#include <cstdint>
#include <string>

#include "app/hot_config.h"

// Phase 5a (S6): the SIGHUP sidecar. The engine has no YAML reader -- `tools/live/live_config.py` is the one that reads
// the seat's yaml -- so a hot reload is a small file the reader writes and the engine parses:
//
//   # written by live_config.py --write-schedule
//   hash=<sha256 of the schedule= line's value>
//   rows=<n>
//   schedule=<start-stop,mode,clip,cap,spread,skew;...>
//   apply=now            (optional; absent means the next boundary, which is the operator path)
//
// That v1 format is the patrol's and the legacy operator path's, and is accepted exactly as it was (last `schedule=`
// wins, unknown lines ignored, no hash verification).
//
// Phase 2 (lane B, V2 §3.2) adds the v2 **complete hot snapshot**: `live_config.py --write-reload` writes one
// versioned, hash-verified file carrying every hot key and the schedule table. A file with `version=` or any
// v2-only key must be a complete valid v2 snapshot; anything else is refused rather than falling back to v1, so a
// typo in `version=` can never silently become a schedule-only reload.

// The parsed reload sidecar. `version == 1` is the legacy schedule-only file; `version == 2` carries the complete
// hot snapshot in `hot`. Both carry `serialized` (the `schedule=` value), `hash` (`hash=` for v1, `schedule_hash=`
// for v2), `rows` and `apply_now`.
struct ReloadSidecar
{
    int version{1};
    std::string serialized;
    std::string hash;
    int rows{0};
    bool apply_now{false};
    EffectiveHotConfig hot;
};

[[nodiscard]] bool read_schedule_sidecar(const std::string& path, std::string& serialized, std::string& hash, int& rows,
                                         bool& apply_now, std::string& error);
bool write_schedule_sidecar(const std::string& path, const std::string& serialized, const std::string& hash, int rows,
                            std::string& error);

// The reader's v1/v2 dispatcher. `read_reload_sidecar` reads the whole file once (bounded), dispatches on the
// presence of `version=`/v2-only keys, and validates the v2 snapshot completely (structure, envelope, hashes,
// schedule tiling, rows, refresh exclusivity, USD-cap linkage). v1 files keep the legacy parser's behaviour.
[[nodiscard]] bool read_reload_sidecar(const std::string& path, ReloadSidecar& out, std::string& error);
[[nodiscard]] bool parse_reload_sidecar(const std::string& text, const std::string& origin, ReloadSidecar& out,
                                        std::string& error);

// The sidecar-only half of validation (no current config needed): field ranges, refresh bps xor ticks, the USD-cap
// linked envelope, and the K / inventory_limit consistency (including the K==0 effective-L_max rule).
[[nodiscard]] bool validate_hot_sidecar(const ReloadSidecar& sidecar, std::string& error);

// Everything the engine can check only against its current effective config: `at` monotonicity, the upsized fields
// needing `owner_go` + `source=operator`, cannot-disable-armed-limits, and the opening clip against the adapter wall
// (exact at a known mark; the conservative target-notional bound when the mark is unknown).
struct ReloadTransitionContext
{
    EffectiveHotConfig current;
    bool has_last_reload{false};
    int64_t last_reload_at_ms{0};
    double mark{0.0};
    double ct_val{0.0};
    double upc{0.0};
    double wall_usd{0.0};
    uint64_t fallback_clip_units{0};
    int minute_of_day{0};
};
[[nodiscard]] bool validate_hot_transition(const ReloadSidecar& sidecar, const ReloadTransitionContext& context,
                                           std::string& error);

// The upsize authorization rule on its own: true when no upsized field increased, or `owner_go` is non-empty and
// `source == operator`. `error` names the fields and the missing authority.
[[nodiscard]] bool upsize_authorized(const ReloadSidecar& sidecar, const EffectiveHotConfig& current,
                                     std::string& error);

// A UTC ISO-8601 `YYYY-MM-DDTHH:MM:SSZ` to epoch milliseconds; false when malformed.
[[nodiscard]] bool parse_utc_iso_ms(const std::string& text, int64_t& ms);

// Serialise a v2 sidecar (header comment + envelope + canonical payload); used by tests and by any engine-side
// fixture. The operator's writer is `live_config.py --write-reload`.
[[nodiscard]] std::string serialize_reload_sidecar(const EffectiveHotConfig& hot);
bool write_reload_sidecar(const std::string& path, const EffectiveHotConfig& hot, std::string& error);
