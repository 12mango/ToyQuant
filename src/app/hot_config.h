#pragma once

#include <cstdint>
#include <string>

// Phase 2 (lane B): the complete hot-config snapshot the v2 SIGHUP sidecar carries and the engine keeps as its
// effective config (V2 §3.2). One struct is both the sidecar's payload and the session's effective state, so the
// canonical hash, the changed-field diff and the runtime-state fields all read one definition.
//
// The hot allowlist is exactly the V2 §3.2 set: N0/K/stop/exposure, inventory_limit (K=0), refresh bps xor ticks,
// the A-S skew keys, and the operator mode (`schedule|active|drain`). Everything else is restart-required and a
// sidecar naming it is refused. The schedule table is part of the snapshot because the reader/engine hash must
// identify the whole hot configuration, not only the scalars.
struct EffectiveHotConfig
{
    // --- hot scalars (V2 §3.2; every one is in the canonical hash) ---
    double target_notional_usd{0.0};
    double usd_cap_k{0.0};
    double usd_cap_stop_mult{1.8604651162790697};
    double usd_cap_exposure_mult{7.720930232558141};
    double kill_switch_loss_usd{0.0};
    double max_exposure_usd{0.0};
    int64_t inventory_limit{0};
    double refresh_price_bps{0.0};
    uint64_t refresh_price_ticks{2};
    double as_skew_bps{0.0};
    int64_t skew_limit{0};
    bool linear_skew_off{false};
    bool as_skew_steady{false};
    double as_skew_vol_scale_ref_bps{0.0};
    bool as_skew_inward_round{false};
    // --- the schedule table and the operator mode (`schedule|active|drain`) ---
    std::string mode{"schedule"};
    std::string schedule;
    int schedule_rows{0};
    std::string schedule_hash;
    std::string config_hash;
    // --- envelope / audit (NOT part of the canonical payload hash) ---
    std::string at;
    int64_t at_ms{0};
    std::string source;
    std::string intent;
    std::string owner_go;
    bool apply_now{true};
};

// A canonical decimal shared by the C++ engine and `tools/live/live_config.py` (`format(value, ".15g")`): the two
// sides hash the same text for the same double, which is what makes the config hash a cross-language identity.
std::string hot_canonical_decimal(double value);

// The payload the config hash covers: the hot keys in a fixed order as `key=value\n`, including schedule/rows/mode,
// never the envelope (`at/source/intent/owner_go/apply/version`) or the hashes themselves.
std::string hot_canonical_payload(const EffectiveHotConfig& config);

// sha256(canonical_payload). `schedule_hash` is sha256(schedule) on its own, the convention live_config has used.
std::string hot_config_hash(const EffectiveHotConfig& config);

// `field:old->new` for every payload field that changed, comma-joined in the canonical order; empty when equal.
// The schedule table is reported by its hash prefix rather than by its text.
std::string hot_config_changed_fields(const EffectiveHotConfig& before, const EffectiveHotConfig& after);

// Whether `after` increases any of the five upsized fields (N0, K, stop, exposure, inventory_limit). An upsize needs
// a non-empty `owner_go` and `source=operator`; a downsize or a quote/mode change does not.
bool hot_config_is_upsize(const EffectiveHotConfig& before, const EffectiveHotConfig& after);

// The session's initial effective hot config from the flags the process started with. Computed identically to the
// reader's snapshot of a yaml that renders those flags, so a no-op `--write-reload` of the running config hashes
// equal and logs `status=nochange` rather than re-applying.
struct AppConfig;
EffectiveHotConfig effective_hot_config_from_app_config(const AppConfig& config);

// The effective number of contracts the strategy's position cap resolves to at a mark, using the one effective-L_max
// rule (V2 §5.4): `usd_cap_k>0` -> L0_ct(P) = max(1, floor(K*N0/(P*ctVal))) contracts; `usd_cap_k==0` -> the schedule
// row's cap when it sets one, else `inventory_limit`, converted to contracts by `upc`. `ct_val` is a contract's
// token value (`contract_size * multiplier`) and `upc` is engine units per contract (`contract_size*quantity_scale`).
// Returns 0 when the cap cannot be priced (no mark, or no cap configured).
int64_t hot_config_l_max_ct(const EffectiveHotConfig& config, int minute_of_day, double mark, double ct_val, double upc);

// The opening clip in USD at a mark for the wall check: the target-notional clip when N0>0, else the schedule row's
// clip (or `fallback_clip_units` for a seat with no rows), rounded to whole contracts. Sets `headroom_usd` to the
// half-contract rounding headroom (0.5*P*ctVal) the check_params wall rule holds beside the clip. Returns 0 when the
// clip cannot be priced.
double hot_config_opening_clip_usd(const EffectiveHotConfig& config, int minute_of_day, double mark, double ct_val,
                                   double upc, uint64_t fallback_clip_units, double& headroom_usd);
