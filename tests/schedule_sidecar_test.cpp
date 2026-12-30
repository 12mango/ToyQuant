#include <cassert>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <utility>
#include <vector>

#include "app/app_config.h"
#include "app/regime_schedule.h"
#include "app/schedule_sidecar.h"
#include "lines/venue_auth.h"

// Phase 5a (S6): the SIGHUP sidecar the reader writes and the engine parses.
int main()
{
    const auto dir = std::filesystem::temp_directory_path() / "tq_schedule_sidecar_test";

    // The patrol's line: `apply=now` must be read, and the absent line must stay the boundary default.
    std::filesystem::create_directories(dir);
    const auto apply_path = dir / "apply_now.txt";
    {
        std::ofstream out(apply_path, std::ios::trunc);
        out << "# written by the gate patrol\nhash=abc123\nrows=3\napply=now\n"
            << "schedule=00:00-06:00,standby,0,0,3,0;06:00-24:00,active,1,1,3,0\n";
    }
    std::string a_text;
    std::string a_hash;
    int a_rows = 0;
    bool a_apply = false;
    std::string a_error;
    assert(read_schedule_sidecar(apply_path, a_text, a_hash, a_rows, a_apply, a_error));
    assert(a_apply);

    std::filesystem::remove_all(dir);
    const std::string path = (dir / "schedule-nes.txt").string();
    const std::string serialized =
        "00:00-06:00,standby,0,0,3,0;06:00-09:00,active,10000000,190000000,3,0;"
        "09:00-18:00,standby,0,0,3,0;18:00-21:00,active,10000000,190000000,3,0;"
        "21:00-24:00,standby,0,0,3,0";
    std::string error;
    assert(write_schedule_sidecar(path, serialized, "abc123", 5, error));
    assert(!std::filesystem::exists(path + ".tmp"));
    std::string read_back;
    std::string hash;
    int rows = 0;
    bool apply_now = true;
    assert(read_schedule_sidecar(path, read_back, hash, rows, apply_now, error));
    assert(!apply_now);  // the operator's sidecar carries no `apply=` line: the boundary semantics are the default
    assert(read_back == serialized);
    assert(hash == "abc123");
    assert(rows == 5);

    // A file with no schedule= line is refused by name.
    const std::string bad = (dir / "empty.txt").string();
    { std::ofstream out(bad); out << "hash=x\nrows=0\n"; }
    std::string s2, h2;
    int r2 = 0;
    bool bad_apply_now = false;
    assert(!read_schedule_sidecar(bad, s2, h2, r2, bad_apply_now, error));
    assert(!error.empty());

    // S8-2, the mid-regime swap: the reload reads the sidecar, validates it and replaces the table, so the row in force
    // and the next boundary both come from the new table. The refused sidecar is the other half -- a bad reload keeps the
    // table the process already had, because a reload that can exit the session is a kill wearing a reload's name.
    const std::string serialized_a = "00:00-06:00,standby,0,0,3,0;06:00-12:00,active,1,2,3,0;12:00-24:00,standby,0,0,3,0";
    const std::string serialized_b = "00:00-09:00,standby,0,0,3,0;09:00-12:00,active,1,2,3,0;12:00-24:00,standby,0,0,3,0";
    std::vector<ScheduleRow> rows_a, rows_b;
    assert(parse_schedule(serialized_a, rows_a, error));
    assert(parse_schedule(serialized_b, rows_b, error));
    RegimeSchedule table(rows_a);
    assert(table.at(7 * 60).mode == RegimeMode::Active);
    assert(table.next_boundary_after(7 * 60) == 12 * 60);
    const std::string reload_path = (dir / "schedule-nes-reload.txt").string();
    assert(write_schedule_sidecar(reload_path, serialized_b, "def456", 3, error));
    std::string reloaded_text, reloaded_hash, reloaded_error;
    int reloaded_rows = 0;
    bool reload_apply_now = false;
    assert(read_schedule_sidecar(reload_path, reloaded_text, reloaded_hash, reloaded_rows, reload_apply_now,
                                 reloaded_error));
    assert(reloaded_text == serialized_b && reloaded_hash == "def456" && reloaded_rows == 3);
    std::vector<ScheduleRow> reloaded;
    assert(parse_schedule(reloaded_text, reloaded, reloaded_error));
    table = RegimeSchedule(std::move(reloaded));
    assert(table.at(7 * 60).mode == RegimeMode::Standby);
    assert(table.next_boundary_after(7 * 60) == 9 * 60);
    std::vector<ScheduleRow> refused;
    std::string refused_error;
    assert(!parse_schedule("00:00-06:00,standby,0,0,3,0;08:00-24:00,standby,0,0,3,0", refused, refused_error));
    assert(!refused_error.empty());
    assert(table.at(7 * 60).mode == RegimeMode::Standby);
    assert(table.next_boundary_after(7 * 60) == 9 * 60);

    // ---------------------------------------------------------------------------------------------------------
    // Phase 2 (lane B): the v2 complete hot snapshot, its whole-file validation and the transition gates.
    // ---------------------------------------------------------------------------------------------------------
    {
        // The v1 dispatcher path: the legacy patrol/operator file is read as version 1 with apply=now intact, and a
        // legacy file's ignored lines stay ignored (a v1 file has no v2 markers).
        std::filesystem::create_directories(dir);
        const std::string legacy_path = (dir / "schedule-legacy.txt").string();
        {
            std::ofstream out(legacy_path, std::ios::trunc);
            out << "# written by the gate patrol\nhash=abc123\nrows=3\napply=now\n"
                << "schedule=00:00-06:00,standby,0,0,3,0;06:00-24:00,active,1,1,3,0\n";
        }
        ReloadSidecar legacy;
        assert(read_reload_sidecar(legacy_path, legacy, error));
        assert(legacy.version == 1 && legacy.apply_now && legacy.rows == 3);
        assert(!legacy.serialized.empty());
        const std::string legacy_text = "hash=x\nrows=2\ngarbage line\napply=now\nschedule=00:00-24:00,standby,0,0,3,0\n";
        ReloadSidecar legacy2;
        assert(parse_reload_sidecar(legacy_text, "v1", legacy2, error));
        assert(legacy2.version == 1 && legacy2.apply_now && legacy2.rows == 2);

        // A v2 snapshot of the UP-like config: every hot key, the schedule table, both hashes, the envelope.
        auto make_hot = []()
        {
            EffectiveHotConfig hot;
            hot.at = "2026-12-31T01:05:00Z";
            assert(parse_utc_iso_ms(hot.at, hot.at_ms));
            hot.source = "operator";
            hot.intent = "resize";
            hot.owner_go = "";
            hot.apply_now = true;
            hot.mode = "schedule";
            hot.schedule = "00:00-00:01,standby,0,0,3,0;00:01-24:00,active,100000000,500000000,3,10";
            hot.schedule_rows = 2;
            hot.schedule_hash = venue_auth::sha256_hex(hot.schedule);
            hot.target_notional_usd = 10.75;
            hot.usd_cap_k = 12.0;
            hot.usd_cap_stop_mult = 0.1827907;
            hot.usd_cap_exposure_mult = 1.5;
            hot.kill_switch_loss_usd = 23.58;
            hot.max_exposure_usd = 193.5;
            hot.inventory_limit = 0;
            hot.refresh_price_bps = 7.0;
            hot.refresh_price_ticks = 0;
            hot.as_skew_bps = 0.0;
            hot.skew_limit = 0;
            hot.linear_skew_off = true;
            hot.as_skew_steady = true;
            hot.as_skew_vol_scale_ref_bps = 32.0;
            hot.as_skew_inward_round = false;
            hot.config_hash = hot_config_hash(hot);
            return hot;
        };
        auto reseal = [](EffectiveHotConfig hot)
        {
            if (!hot.schedule.empty()) hot.schedule_hash = venue_auth::sha256_hex(hot.schedule);
            hot.config_hash = hot_config_hash(hot);
            return hot;
        };

        int64_t at_ms = 0;
        assert(parse_utc_iso_ms("2026-12-31T01:05:00Z", at_ms) && at_ms == 1798679100000LL);
        assert(!parse_utc_iso_ms("2026-12-31 01:05:00", at_ms));
        assert(!parse_utc_iso_ms("2026-02-30T00:00:00Z", at_ms));

        const EffectiveHotConfig hot = make_hot();
        const std::string v2_path = (dir / "schedule-up.txt").string();
        assert(write_reload_sidecar(v2_path, hot, error));
        assert(!std::filesystem::exists(v2_path + ".tmp"));
        ReloadSidecar read_v2;
        assert(read_reload_sidecar(v2_path, read_v2, error));
        assert(read_v2.version == 2);
        assert(read_v2.hot.config_hash == hot.config_hash);
        assert(read_v2.hot.schedule_hash == hot.schedule_hash);
        assert(read_v2.hot.schedule_rows == 2 && read_v2.hot.mode == "schedule");
        assert(read_v2.hot.at_ms == 1798679100000LL);
        assert(read_v2.apply_now);
        assert(std::abs(read_v2.hot.target_notional_usd - 10.75) < 1e-12);
        assert(read_v2.hot.refresh_price_bps == 7.0 && read_v2.hot.refresh_price_ticks == 0);
        assert(read_v2.hot.linear_skew_off && read_v2.hot.as_skew_steady && !read_v2.hot.as_skew_inward_round);
        const std::string v2_text = serialize_reload_sidecar(hot);

        auto parse_refused = [&](const std::string& text, const char* needle)
        {
            ReloadSidecar parsed;
            std::string parse_error;
            const bool ok = parse_reload_sidecar(text, "test", parsed, parse_error);
            assert(!ok);
            if (parse_error.find(needle) == std::string::npos)
                std::fprintf(stderr, "sidecar needle=%s error=%s\n", needle, parse_error.c_str());
            assert(parse_error.find(needle) != std::string::npos);
        };
        auto replace_once = [](std::string text, const std::string& from, const std::string& to)
        {
            const auto at = text.find(from);
            assert(at != std::string::npos);
            text.replace(at, from.size(), to);
            return text;
        };
        auto remove_line = [](std::string text, const std::string& line)
        {
            const std::string with_newline = line + "\n";
            const auto at = text.find(with_newline);
            assert(at != std::string::npos);
            text.erase(at, with_newline.size());
            return text;
        };
        // Structural refusals: every one names the defect.
        parse_refused(remove_line(v2_text, "usd_cap_k=12"), "missing-key:usd_cap_k");
        parse_refused(v2_text + "mode=schedule\n", "duplicate-key:mode");
        parse_refused(v2_text + "mystery_key=1\n", "unknown-key:mystery_key");
        parse_refused(replace_once(v2_text, "version=2\n", "version=3\n"), "bad-version:3");
        parse_refused(remove_line(v2_text, "version=2"), "v2-key-without-version:");
        parse_refused(v2_text + "not a key value line\n", "malformed-line:");
        parse_refused(replace_once(v2_text, "apply=now\n", "apply=later\n"), "bad-apply:later");
        parse_refused(replace_once(v2_text, "source=operator\n", "source=bot\n"), "bad-source:bot");
        parse_refused(replace_once(v2_text, "intent=resize\n", "intent=whatever\n"), "bad-intent:whatever");
        parse_refused(replace_once(v2_text, "mode=schedule\n", "mode=standby\n"),
                      "standby-not-hot-use-drain-or-boundary");
        parse_refused(replace_once(v2_text, "linear_skew_off=true\n", "linear_skew_off=yes\n"),
                      "bad-boolean:linear_skew_off");
        parse_refused(replace_once(v2_text, "target_notional_usd=10.75\n", "target_notional_usd=abc\n"),
                      "bad-number:target_notional_usd");
        parse_refused(replace_once(v2_text, "at=2026-12-31T01:05:00Z\n", "at=2026-12-31 01:05:00\n"), "bad-at:");
        parse_refused(replace_once(v2_text, "rows=2\n", "rows=3\n"), "rows-mismatch:declared=3 parsed=2");
        parse_refused(replace_once(v2_text, "schedule_hash=" + hot.schedule_hash, "schedule_hash=" + std::string(64, '0')),
                      "schedule-hash-mismatch");
        parse_refused(replace_once(v2_text, "config_hash=" + hot.config_hash, "config_hash=" + std::string(64, '0')),
                      "config-hash-mismatch");
        {
            // Oversized file and NUL byte: refused before any value is interpreted.
            const std::string big_path = (dir / "oversized.txt").string();
            {
                std::ofstream out(big_path);
                out << "# " << std::string(70'000, 'x') << "\n";
            }
            ReloadSidecar parsed;
            std::string parse_error;
            assert(!read_reload_sidecar(big_path, parsed, parse_error));
            assert(parse_error.find("oversized-sidecar") != std::string::npos);
            std::string nul_text = "version=2\n";
            nul_text.push_back('\0');
            nul_text += "hidden\n";
            parse_refused(nul_text, "nul-byte-in-sidecar");
        }
        // Sidecar-only semantic gates: the seed is a valid hash over the broken payload, so each refusal is the rule
        // and not a hash mismatch.
        {
            ReloadSidecar parsed;
            std::string parse_error;
            auto refuse_semantic = [&](const EffectiveHotConfig& candidate, const char* needle)
            {
                const std::string text = serialize_reload_sidecar(reseal(candidate));
                parsed = ReloadSidecar{};
                parse_error.clear();
                assert(!parse_reload_sidecar(text, "test", parsed, parse_error));
                assert(parse_error.find(needle) != std::string::npos);
            };
            EffectiveHotConfig bad = hot;
            bad.refresh_price_ticks = 1;  // both rulers positive
            refuse_semantic(bad, "refresh-bps-and-ticks-are-one-ruler");
            bad = hot;
            bad.refresh_price_bps = 0.0;
            bad.refresh_price_ticks = 0;  // no ruler at all
            refuse_semantic(bad, "refresh-ruler-missing");
            bad = hot;
            bad.kill_switch_loss_usd = 24.0;
            refuse_semantic(bad, "kill-switch-loss-usd-disagrees-with-envelope");
            bad = hot;
            bad.max_exposure_usd = 200.0;
            refuse_semantic(bad, "max-exposure-usd-disagrees-with-envelope");
            bad = hot;
            bad.inventory_limit = 100;
            refuse_semantic(bad, "inventory-limit-under-usd-cap");
            bad = hot;
            bad.target_notional_usd = 0.0;
            bad.kill_switch_loss_usd = 0.0;
            bad.max_exposure_usd = 0.0;
            refuse_semantic(bad, "usd-cap-needs-target-notional");
            // K=0 with no cap anywhere: refuse before the engine can quote an unlimited order.
            bad = hot;
            bad.usd_cap_k = 0.0;
            bad.inventory_limit = 0;
            bad.kill_switch_loss_usd = 0.0;
            bad.max_exposure_usd = 0.0;
            bad.schedule = "00:00-24:00,active,10,0,3,0";
            bad.schedule_rows = 1;
            bad.config_hash = hot_config_hash(bad);  // placeholders; reseal recomputes both
            refuse_semantic(bad, "no-position-cap");
            bad = hot;
            bad.usd_cap_k = 0.0;
            bad.inventory_limit = 1000;
            bad.kill_switch_loss_usd = 0.0;
            bad.max_exposure_usd = 0.0;
            bad.schedule = "00:00-24:00,active,10,1000,3,0";
            bad.schedule_rows = 1;
            const std::string text = serialize_reload_sidecar(reseal(bad));
            ReloadSidecar ok_k0;
            assert(parse_reload_sidecar(text, "test", ok_k0, parse_error));
            assert(ok_k0.version == 2 && ok_k0.hot.usd_cap_k == 0.0);
        }

        // The transition gates: staleness, upsized fields needing owner_go + operator, cannot-disable-armed-limits,
        // and the wall.
        auto transition_refused = [&](const EffectiveHotConfig& next, const ReloadTransitionContext& context,
                                      const char* needle)
        {
            const ReloadSidecar sidecar{2, next.schedule, next.schedule_hash, next.schedule_rows, next.apply_now, next};
            std::string transition_error;
            const bool ok = validate_hot_transition(sidecar, context, transition_error);
            assert(!ok);
            assert(transition_error.find(needle) != std::string::npos);
        };
        ReloadTransitionContext ctx;
        ctx.current = hot;
        ctx.has_last_reload = true;
        ctx.last_reload_at_ms = hot.at_ms;
        ctx.mark = 0.02468;
        ctx.ct_val = 10.0;
        ctx.upc = 1e7;
        ctx.wall_usd = 50.0;
        ctx.fallback_clip_units = 100000000;
        ctx.minute_of_day = 12 * 60;
        std::string transition_error;
        {
            ReloadSidecar current_sidecar{2, hot.schedule, hot.schedule_hash, hot.schedule_rows, hot.apply_now, hot};
            // The same config at the same at is stale; at a newer clock it is accepted (the session turns it into
            // status=nochange; the transition gate has no change rule of its own).
            assert(!validate_hot_transition(current_sidecar, ctx, transition_error));
            assert(transition_error.find("stale-sidecar") != std::string::npos);
        }
        EffectiveHotConfig next = hot;
        next.at = "2026-12-31T01:06:00Z";
        assert(parse_utc_iso_ms(next.at, next.at_ms));
        next.target_notional_usd = 34.4;
        next.kill_switch_loss_usd = 0.1827907 * 12.0 * 34.4;
        next.max_exposure_usd = 1.5 * 12.0 * 34.4;
        next.config_hash = hot_config_hash(next);
        {
            // Upsize without owner_go, and with a non-operator source.
            ReloadTransitionContext fresh = ctx;
            fresh.has_last_reload = false;
            transition_refused(next, fresh, "upsize-needs-owner-go:target_notional_usd,kill_switch_loss_usd,"
                                             "max_exposure_usd");
            EffectiveHotConfig patrol = next;
            patrol.source = "patrol";
            patrol.owner_go = "TOK";
            transition_refused(patrol, fresh, "upsize-needs-operator-source");
            EffectiveHotConfig authorized = next;
            authorized.owner_go = "TOK";
            const ReloadSidecar sidecar{2, authorized.schedule, authorized.schedule_hash, authorized.schedule_rows,
                                        authorized.apply_now, authorized};
            assert(validate_hot_transition(sidecar, fresh, transition_error));
        }
        {
            // Downsize: no owner-go needed.
            EffectiveHotConfig down = hot;
            down.at = "2026-12-31T01:07:00Z";
            assert(parse_utc_iso_ms(down.at, down.at_ms));
            down.config_hash = hot_config_hash(down);
            down.owner_go = "";
            const ReloadSidecar sidecar{2, down.schedule, down.schedule_hash, down.schedule_rows, down.apply_now, down};
            ReloadTransitionContext fresh = ctx;
            fresh.current = next;
            fresh.has_last_reload = false;
            assert(validate_hot_transition(sidecar, fresh, transition_error));
        }
        {
            // Cannot disable an armed kill switch or exposure cap (a K=0 seat carries them independently), and cannot
            // switch the USD cap off.
            EffectiveHotConfig k0 = hot;
            k0.at = "2026-12-31T01:06:00Z";
            assert(parse_utc_iso_ms(k0.at, k0.at_ms));
            k0.usd_cap_k = 0.0;
            k0.inventory_limit = 100000000;
            k0.kill_switch_loss_usd = 20.0;
            k0.max_exposure_usd = 100.0;
            k0.schedule = "00:00-24:00,active,100000000,100000000,3,0";
            k0.schedule_rows = 1;
            k0.schedule_hash = venue_auth::sha256_hex(k0.schedule);
            k0.config_hash = hot_config_hash(k0);
            ReloadTransitionContext base;
            base.current = k0;
            base.has_last_reload = false;
            EffectiveHotConfig off = k0;
            off.kill_switch_loss_usd = 0.0;
            off.max_exposure_usd = 0.0;
            off.config_hash = hot_config_hash(off);
            {
                const ReloadSidecar sidecar{2, off.schedule, off.schedule_hash, off.schedule_rows, off.apply_now, off};
                assert(!validate_hot_transition(sidecar, base, transition_error));
                assert(transition_error.find("cannot-disable-kill-switch") != std::string::npos);
            }
            EffectiveHotConfig cap_off = k0;
            cap_off.usd_cap_k = 0.0;
            cap_off.config_hash = hot_config_hash(cap_off);
            {
                ReloadTransitionContext cap_ctx;
                cap_ctx.current = hot;  // current is the USD-cap config
                cap_ctx.has_last_reload = false;
                cap_ctx.wall_usd = 50.0;
                cap_ctx.mark = 0.02468;
                cap_ctx.ct_val = 10.0;
                cap_ctx.upc = 1e7;
                const ReloadSidecar sidecar{2, cap_off.schedule, cap_off.schedule_hash, cap_off.schedule_rows,
                                            cap_off.apply_now, cap_off};
                assert(!validate_hot_transition(sidecar, cap_ctx, transition_error));
                assert(transition_error.find("cannot-disable-usd-cap") != std::string::npos);
            }
        }
        {
            // Wall: the target-notional floor when no mark exists, and the exact clip + headroom rule at a mark.
            EffectiveHotConfig big = hot;
            big.at = "2026-12-31T01:06:00Z";
            assert(parse_utc_iso_ms(big.at, big.at_ms));
            big.owner_go = "TOK";
            big.target_notional_usd = 60.0;
            big.kill_switch_loss_usd = 0.1827907 * 12.0 * 60.0;
            big.max_exposure_usd = 1.5 * 12.0 * 60.0;
            big.config_hash = hot_config_hash(big);
            ReloadTransitionContext no_mark = ctx;
            no_mark.has_last_reload = false;
            no_mark.mark = 0.0;
            transition_refused(big, no_mark, "clip-over-wall:target_notional_usd=60");
            ReloadTransitionContext at_mark = ctx;
            at_mark.has_last_reload = false;
            at_mark.mark = 0.02468;
            transition_refused(big, at_mark, "clip-over-wall:clip_usd=");
            // The N1075 config at its mark is inside the $50 wall: 44 contracts * 0.02468 * 10 = 10.86 + headroom.
            EffectiveHotConfig inside = hot;
            inside.at = "2026-12-31T01:06:00Z";
            assert(parse_utc_iso_ms(inside.at, inside.at_ms));
            inside.owner_go = "TOK";
            inside.config_hash = hot_config_hash(inside);
            const ReloadSidecar inside_sidecar{2, inside.schedule, inside.schedule_hash, inside.schedule_rows,
                                               inside.apply_now, inside};
            ReloadTransitionContext inside_ctx = ctx;
            inside_ctx.has_last_reload = false;
            inside_ctx.mark = 0.02468;
            assert(validate_hot_transition(inside_sidecar, inside_ctx, transition_error));
        }
        // The shared arithmetic: L_max_ct and the opening clip.
        {
            // L_max_ct = floor(K*N0/(P*ctVal)): 12*10.75/(0.02468*10) = 522.69 -> 522 contracts (the N1075 seat's
            // position cap); the 8x target N0=34.4 is 1672 contracts.
            assert(hot_config_l_max_ct(hot, 12 * 60, 0.02468, 10.0, 1e7) == 522);
            EffectiveHotConfig big = hot;
            big.target_notional_usd = 34.4;
            assert(hot_config_l_max_ct(big, 12 * 60, 0.02468, 10.0, 1e7) == 1672);
            EffectiveHotConfig k0 = hot;
            k0.usd_cap_k = 0.0;
            k0.inventory_limit = 0;
            k0.schedule = "00:00-24:00,active,100000000,500000000,3,0";
            k0.schedule_rows = 1;
            assert(hot_config_l_max_ct(k0, 12 * 60, 0.02468, 10.0, 1e7) == 50);  // the row's cap, 50 contracts
            double headroom = 0.0;
            const double clip = hot_config_opening_clip_usd(big, 12 * 60, 0.02468, 10.0, 1e7, 0, headroom);
            assert(std::abs(clip - 139.0 * 0.02468 * 10.0) < 1e-9);
            assert(std::abs(headroom - 0.5 * 0.02468 * 10.0) < 1e-9);
            // The full-vs-half cap arithmetic from the envelope: K=12, N0=34.4 -> L_max,USD=412.8.
            assert(std::abs(hot_config_is_upsize(hot, big) ? 1.0 : 0.0) == 1.0);
            assert(!hot_config_is_upsize(big, hot));
            assert(hot_config_changed_fields(hot, big).find("target_notional_usd:10.75->34.4") != std::string::npos);
        }
        // The engine's initial effective config from flags equals the reader's snapshot of the same values: one hash.
        {
            // parse_config checks that replay inputs exist; two files are enough for a parse-only fixture.
            std::ofstream("/tmp/tq_hot_trades.csv") << "x\n";
            std::ofstream("/tmp/tq_hot_depth.jsonl") << "{}\n";
            auto parse_flags = [](const std::vector<std::string>& arguments, AppConfig& cfg, std::string& err)
            {
                std::vector<std::string> all = {"toy_quant", "l2_replay", "/tmp/tq_hot_trades.csv",
                                                "/tmp/tq_hot_depth.jsonl", "UP-USDT-SWAP", "0", "active_l2", "1",
                                                "prorata"};
                all.insert(all.end(), arguments.begin(), arguments.end());
                std::vector<char*> argv;
                argv.reserve(all.size());
                for (auto& arg : all) argv.push_back(arg.data());
                return parse_config(static_cast<int>(argv.size()), argv.data(), cfg, err);
            };
            AppConfig cfg;
            std::string parse_error;
            const std::string sched = "00:00-00:01,standby,0,0,3,0;00:01-24:00,active,100000000,500000000,3,10";
            const bool parsed = parse_flags({"--target-notional-usd=10.75", "--usd-cap-k=12",
                                             "--usd-cap-stop-mult=0.1827907", "--usd-cap-exposure-mult=1.5",
                                             "--kill-switch-loss-usd=23.58", "--max-exposure-usd=193.5",
                                             "--refresh-price-bps=7", "--linear-skew-off", "--as-skew-steady",
                                             "--as-skew-vol-scale-ref-bps=32", "--schedule=" + sched},
                                            cfg, parse_error);
            if (!parsed) std::fprintf(stderr, "parse_flags error: %s\n", parse_error.c_str());
            assert(parsed);
            const EffectiveHotConfig engine = effective_hot_config_from_app_config(cfg);
            assert(engine.config_hash == hot.config_hash);
            assert(engine.schedule_hash == hot.schedule_hash);
            // Neither refresh ruler named: the factory's tick default (2), never 0/0.
            AppConfig plain;
            const bool plain_ok = parse_flags({"--inventory-limit=100000000", "--as-skew-steady",
                                               "--schedule=" + sched}, plain, parse_error);
            if (!plain_ok) std::fprintf(stderr, "plain parse error: %s\n", parse_error.c_str());
            assert(plain_ok);
            const EffectiveHotConfig plain_hot = effective_hot_config_from_app_config(plain);
            assert(plain_hot.refresh_price_bps == 0.0 && plain_hot.refresh_price_ticks == 2);
            // K=0: the declared contract cap travels in inventory_limit; under K>0 the hot value is 0.
            assert(plain_hot.inventory_limit == 100000000);
            assert(engine.inventory_limit == 0);
            // A canonical payload is stable text: two calls agree and the hash is sha256 of it.
            assert(hot_canonical_payload(hot) == hot_canonical_payload(hot));
            assert(venue_auth::sha256_hex(hot_canonical_payload(hot)) == hot.config_hash);
        }
    }

    std::filesystem::remove_all(dir);
    return 0;
}
