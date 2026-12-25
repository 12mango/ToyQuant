#include <cassert>
#include <fstream>
#include <string>
#include <vector>

#include "app/app_config.h"
#include "app/regime_schedule.h"

// Phase 5a: the regime table resolved to the state in force, the single place the replay and the live session read.
int main()
{
    const std::string text =
        "00:00-06:00,standby,0,0,3,0;06:00-09:00,active,10000000,190000000,3,0;"
        "09:00-18:00,standby,0,0,3,0;18:00-21:00,active,10000000,190000000,3,0;"
        "21:00-24:00,standby,0,0,3,0";
    std::vector<ScheduleRow> rows;
    std::string error;
    assert(parse_schedule(text, rows, error));
    const RegimeSchedule schedule(rows);
    assert(!schedule.empty());
    assert(schedule.at(0).mode == RegimeMode::Standby);
    assert(schedule.at(5 * 60 + 59).mode == RegimeMode::Standby);
    assert(schedule.at(6 * 60).mode == RegimeMode::Active);
    assert(schedule.at(6 * 60).order_size == 10000000);
    assert(schedule.at(8 * 60 + 59).mode == RegimeMode::Active);
    assert(schedule.at(9 * 60).mode == RegimeMode::Standby);
    assert(schedule.at(18 * 60 + 30).mode == RegimeMode::Active);
    assert(schedule.at(21 * 60).mode == RegimeMode::Standby);
    assert(schedule.at(23 * 60 + 59).mode == RegimeMode::Standby);
    // The next boundary: 06:00 from midnight, 09:00 inside the first active window, -1 after the last row starts.
    assert(schedule.next_boundary_after(0) == 6 * 60);
    assert(schedule.next_boundary_after(7 * 60) == 9 * 60);
    assert(schedule.next_boundary_after(22 * 60) == -1);
    // The reduce-only's own mode parses to its state with the row's parameters.
    std::vector<ScheduleRow> reduce;
    assert(parse_schedule("00:00-12:00,reduce_only,1,1,2,5;12:00-24:00,wind_down,2,2,2,0", reduce, error));
    const RegimeSchedule second(reduce);
    assert(second.at(60).mode == RegimeMode::ReduceOnly && second.at(60).skew_bps == 5.0);
    assert(second.at(12 * 60 + 1).mode == RegimeMode::WindDown);
    // An empty table is a run without a schedule: no row to read and no boundary to switch on.
    const RegimeSchedule none;
    assert(none.empty());
    assert(none.next_boundary_after(0) == -1);

    // Phase 5a: what a regime boundary does -- the recorded window run (default) against `--continuous-replay`.
    // Default off: every initial application and every standby<->active boundary resets the strategy's view state,
    // and entering standby closes out. Continuous: the run start and the first active window (the session start) are
    // still cold, later boundaries carry the state, and entering standby is a pause that does not close out.
    {
        // Initial application: cold in both modes, and no close-out (a run starts flat).
        assert(regime_boundary_action(false, true, false, false, false).reset_view);
        assert(!regime_boundary_action(false, true, false, false, false).close_out);
        assert(regime_boundary_action(true, true, false, true, false).reset_view);
        assert(!regime_boundary_action(true, true, false, true, false).close_out);
        // Default off: entering standby resets and closes out; entering active resets.
        const auto off_standby = regime_boundary_action(false, false, true, false, true);
        assert(off_standby.reset_view && off_standby.close_out);
        const auto off_active = regime_boundary_action(false, false, false, true, true);
        assert(off_active.reset_view && !off_active.close_out);
        // Continuous: an internal standby gap is a pause (no reset, no close-out), and a later active window resumes.
        const auto carry_standby = regime_boundary_action(true, false, true, false, true);
        assert(!carry_standby.reset_view && !carry_standby.close_out);
        const auto carry_active = regime_boundary_action(true, false, false, true, true);
        assert(!carry_active.reset_view && !carry_active.close_out);
        // The FIRST active window is the session start: cold (reset) even in continuous mode.
        const auto first_active = regime_boundary_action(true, false, false, true, false);
        assert(first_active.reset_view && !first_active.close_out);
        // Active <-> reduce_only/wind_down: the recorded behaviour in both modes (neither reset nor close-out).
        const auto down = regime_boundary_action(true, false, false, false, true);
        assert(!down.reset_view && !down.close_out);
    }

    // The two new switches parse as bare names or =1 / =0 (arms files); `--continuous-replay` is replay-only and
    // needs a schedule; `--log-fair-ref` is log-only and default off.
    {
        const std::string trades = "/tmp/tq_regime_trades.csv";
        const std::string depth = "/tmp/tq_regime_depth.jsonl";
        std::ofstream(trades) << "created_time,price,size,side\n";
        std::ofstream(depth) << "{}\n";
        const std::vector<std::string> base{"toy_quant", "l2_replay", trades, depth, "UP-USDT-SWAP", "0", "active_l2",
                                            "1", "prorata"};
        // A fresh AppConfig per parse: a reused one keeps the previous parse's schedule, which would hide the
        // "needs --schedule" refusal.
        auto parse = [&](std::vector<std::string> extra, AppConfig& cfg, std::string& err) {
            std::vector<std::string> all = base;
            all.insert(all.end(), extra.begin(), extra.end());
            std::vector<char*> argv;
            argv.reserve(all.size());
            for (auto& a : all) argv.push_back(a.data());
            return parse_config(static_cast<int>(argv.size()), argv.data(), cfg, err);
        };
        const std::string sched =
            "00:00-00:05,active,100000000,500000000,3,0;00:05-00:07,standby,0,0,3,0;"
            "00:07-24:00,active,100000000,500000000,3,0";
        {
            AppConfig cfg;
            std::string err;
            assert(parse({}, cfg, err));
            assert(!cfg.log_fair_ref && !cfg.continuous_replay);
        }
        {
            AppConfig cfg;
            std::string err;
            assert(parse({"--log-fair-ref"}, cfg, err) && cfg.log_fair_ref);
        }
        {
            AppConfig cfg;
            std::string err;
            assert(parse({"--log-fair-ref=0"}, cfg, err) && !cfg.log_fair_ref);
        }
        {
            AppConfig cfg;
            std::string err;
            assert(!parse({"--log-fair-ref=maybe"}, cfg, err));
        }
        {
            AppConfig cfg;
            std::string err;
            assert(parse({"--continuous-replay", "--schedule=" + sched}, cfg, err) && cfg.continuous_replay);
        }
        {
            AppConfig cfg;
            std::string err;
            assert(parse({"--continuous-replay=1", "--schedule=" + sched}, cfg, err) && cfg.continuous_replay);
        }
        {
            AppConfig cfg;
            std::string err;
            assert(parse({"--continuous-replay=0", "--schedule=" + sched}, cfg, err) && !cfg.continuous_replay);
        }
        {
            AppConfig cfg;
            std::string err;
            assert(!parse({"--continuous-replay=maybe", "--schedule=" + sched}, cfg, err));
        }
        {
            // Without a schedule the flag has no internal boundary to carry across: refused by name, not a no-op.
            AppConfig cfg;
            std::string err;
            assert(!parse({"--continuous-replay"}, cfg, err));
            assert(err.find("needs --schedule") != std::string::npos);
        }
        {
            // A live venue refuses the segmented-session carry by name: it is an l2_replay research mode.
            std::vector<std::string> ws{"toy_quant", "ws", "127.0.0.1:1", "UP-USDT-SWAP", "active_l2", "1", "prorata",
                                        "--inventory-limit=500000000", "--continuous-replay", "--schedule=" + sched};
            std::vector<char*> argv;
            for (auto& a : ws) argv.push_back(a.data());
            AppConfig cfg;
            std::string err;
            assert(!parse_config(static_cast<int>(argv.size()), argv.data(), cfg, err));
            assert(err.find("replay-only") != std::string::npos);
        }
    }
    return 0;
}
