cmake_minimum_required(VERSION 3.16)
project(toy_quant LANGUAGES CXX)

# ==================== Compiler Options ====================
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

if(MSVC)
    add_compile_options(/W4 /O2)
else()
    # Threads::Threads below supplies -pthread; do not add it redundantly here.
    #
    # `-march=native` is right for a benchmark on the machine that runs it and wrong for an artifact that is built on one
    # host and run on another: the compiler is free to emit whatever the *builder's* CPU supports, and a binary built on a
    # runner with AVX-512 dies with SIGILL (systemd reports `code=dumped, status=4/ILL`) on a cloud vCPU that has only
    # AVX2 -- measured 2026-11-26, the first deploy to a Tokyo GCP host crash-looped 35 times before anybody read the
    # journal. It is also a reproducibility defect in the other direction: the same commit built on two machines can
    # disagree in the last bits, and this repository's numbers are meant to be re-derivable.
    #
    # So the shipped artifact names its instruction set instead of inheriting one. `x86-64-v2` (SSE4.2, POPCNT) is the
    # baseline every x86-64 cloud VM is guaranteed to have; a build that wants the builder's own ISA can still ask for it.
    option(TOYQUANT_PORTABLE_BINARY
           "Build for the x86-64-v2 baseline instead of the build host's own instruction set (do this when shipping)" OFF)
    if(TOYQUANT_PORTABLE_BINARY)
        add_compile_options(-Wall -Wextra -O2 -march=x86-64-v2 -mtune=generic)
    else()
        add_compile_options(-Wall -Wextra -O2 -march=native)
    endif()
endif()

# ==================== Project Paths and Definitions ====================
# Inject the absolute project root into the C++ code for stable relative paths.
add_compile_definitions(PROJECT_ROOT_DIR="${CMAKE_CURRENT_SOURCE_DIR}")

# Create the logs directory during configuration.
file(MAKE_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/logs")

# ==================== Include Paths and Shared Sources ====================
set(COMMON_INCLUDE_DIRS
    src
    src/concurrency
    src/app
    src/market
    src/orderbook
    src/strategy
    src/exchange
    src/backtest
    src/utils
)

# Sources shared by application targets.
# The market data readers: one file per feed family, plus the router that picks between them. A new venue is
# a new file and a line here rather than another thousand line file, and every target that parses market data
# takes the whole set.
set(MARKET_READER_SOURCES
    src/market/market_data_adapter.cpp
    src/market/binance_readers.cpp
    src/market/deribit_readers.cpp
    src/market/okx_readers.cpp)

# The layer boundary, stated as two lists and checked by tools/gate/check_layering.py on every gate run.
# `CORE_SOURCES` is what a reader learns the engine from: it carries no venue, no legacy header and no carry ledger,
# so `common <- orderbook/strategy/exchange/accounting <- app` stays readable in that direction only.
# `LINE_SOURCES` is everything that belongs to one feed family or to a closed line. It stays in the build because the
# frozen tag and the checked documents need it re-derivable, and it is listed separately so that the boundary is a
# fact a tool can read rather than a convention a reader has to trust.
set(CORE_SOURCES
    src/accounting/portfolio.cpp
    src/backtest/performance.cpp
    src/calib/calib_model.cpp
    src/calib/calib_oracle.cpp
    src/common/symbol.cpp
    src/exchange/book_queue.cpp
    src/exchange/matching_engine.cpp
    src/exchange/shadow_state.cpp
    src/market/l2_replay_feed.cpp
    src/market/line_reader.cpp
    src/market/market_data_validator.cpp
    src/market/market_event_recorder.cpp
    src/market/merged_event_reader.cpp
    src/market/replay_feed.cpp
    src/market/threaded_l2_replay.cpp
    src/orderbook/l2_orderbook.cpp
    src/orderbook/tick_ladder.cpp
    src/utils/logger.cpp
    src/utils/stage_profiler.cpp)

set(LINE_SOURCES
    src/lines/reconciliation.cpp
    src/lines/carry_ledger.cpp
    src/lines/paper_broker.cpp
    src/lines/order_gateway.cpp
    src/lines/live_venue.cpp
    src/lines/tcp_venue_transport.cpp
    src/lines/order_recorder.cpp
    src/lines/recorded_venue.cpp
    src/lines/venue_auth.cpp
    src/lines/venue_order_translator.cpp
    src/lines/venue_order_session.cpp
    src/lines/legacy/tick_csv_parser.cpp
    src/lines/legacy/order_book.cpp
    src/lines/legacy/csv_feed.cpp
    src/lines/legacy/udp_feed.cpp
    src/market/ws_feed.cpp
    src/market/funding_rate.cpp
    ${MARKET_READER_SOURCES})

# The application layer's own files, listed here for the same reason as the two above: a target takes the
# layer rather than repeating what is in it.
set(APP_SOURCES
    src/app/app_config.cpp
    src/app/regime_schedule.cpp
    src/app/runtime_state.cpp
    src/app/halt_lock.cpp
    src/app/live_identity.cpp
    src/app/schedule_sidecar.cpp
    src/app/hot_config.cpp
    src/app/reload_signal.cpp
    src/app/close_out_controller.cpp
    src/app/fill_accounting.cpp
    src/app/l2_session.cpp
    src/app/live_venue_driver.cpp
    src/app/multi_book.cpp
    src/app/order_ledger.cpp
    src/app/pipeline.cpp
    src/app/replay_driver.cpp
    src/app/risk_pipeline.cpp
    src/app/run_accounting.cpp
    src/app/session_state.cpp
    src/app/strategy_benchmark.cpp
    src/app/strategy_factory.cpp
    src/app/tick_recorder.cpp)

# The 50 live keys' C++ parse table, range checks and `--help` paragraphs are generated from
# `config/params_schema.yaml` at build time, so the schema is the only declaration and the header is never
# committed. `tools/gate/params_schema_gen.py --cpp` writes it; `src/app/app_config.cpp` includes it from the
# build directory, and the custom target is a dependency of every target that compiles that file.
find_package(Python3 COMPONENTS Interpreter REQUIRED)
set(APP_CONFIG_GEN_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated")
set(APP_CONFIG_GEN_HEADER "${APP_CONFIG_GEN_DIR}/app_config_gen.h")
add_custom_command(
    OUTPUT "${APP_CONFIG_GEN_HEADER}"
    COMMAND "${CMAKE_COMMAND}" -E make_directory "${APP_CONFIG_GEN_DIR}"
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tools/gate/params_schema_gen.py"
            --cpp "${APP_CONFIG_GEN_HEADER}"
    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/config/params_schema.yaml"
            "${CMAKE_CURRENT_SOURCE_DIR}/tools/gate/params_schema_gen.py"
    COMMENT "Generating the live config parse table from config/params_schema.yaml"
    VERBATIM)
add_custom_target(app_config_gen DEPENDS "${APP_CONFIG_GEN_HEADER}")

# Cross-platform threading library.
find_package(Threads REQUIRED)
find_package(ZLIB REQUIRED)

# ==================== Layer Libraries ====================
# Each list above is compiled once, into one library, and a target takes the layers it needs. The
# duplication this removes was real but not the part that mattered: `src/market/line_reader.cpp` was
# written out in eight targets, and a source missing from one of them is a link error at the end of a build
# rather than a compile error at the file, which is exactly how the legacy book's move failed the first
# time. A clean build went from two hundred and forty-one translation units to the number of distinct files
# the targets actually use.
#
# Static rather than object libraries, because a static archive is pulled object by object: a test of the
# ladder links the ladder and not the engine, while naming all three layers is a statement about which
# layers a target may reach into rather than about what ends up in its binary. The edges between the layers
# are declared so the link order is a consequence of the graph rather than of the order they are named in.

add_library(toy_core STATIC ${CORE_SOURCES})
add_library(toy_lines STATIC ${LINE_SOURCES})
add_library(toy_app STATIC ${APP_SOURCES})
target_include_directories(toy_core PUBLIC ${COMMON_INCLUDE_DIRS})
target_include_directories(toy_lines PUBLIC ${COMMON_INCLUDE_DIRS})
target_include_directories(toy_app PUBLIC ${COMMON_INCLUDE_DIRS})
target_include_directories(toy_app PRIVATE "${APP_CONFIG_GEN_DIR}")
add_dependencies(toy_app app_config_gen)
if(BUILD_LEGACY_L1)
    # PUBLIC because the factory lives in toy_app and the tests link it: the define has to travel with the code.
    target_compile_definitions(toy_app PUBLIC TOYQUANT_LEGACY_L1=1)
endif()
target_link_libraries(toy_core PUBLIC Threads::Threads ZLIB::ZLIB)
target_link_libraries(toy_lines PUBLIC toy_core Threads::Threads ZLIB::ZLIB)
target_link_libraries(toy_app PUBLIC toy_core toy_lines Threads::Threads ZLIB::ZLIB)

# A precompiled header for the standard library. Measured 2026-12-08 on this host: one app TU's compile is 9.7 s of a
# 16 s incremental build, while the relink of all 49 executables is 1.8 s -- the gate loop is **compile-bound, not
# link-bound**, so the cheap win is the header parse, not the linker. The list is the standard library only: a project
# header here would turn every header edit into a full library rebuild, and the PCH's job is exactly the headers that
# never change. One PCH per library rather than per test, because CMake compiles it once per target and 49 target PCHs
# would cost more than they save.
set(TOYQUANT_PCH_HEADERS
    <algorithm> <array> <atomic> <chrono> <cmath> <cstdint> <cstring> <deque> <fstream> <functional>
    <limits> <map> <memory> <mutex> <optional> <queue> <set> <sstream> <string> <string_view>
    <thread> <unordered_map> <unordered_set> <utility> <variant> <vector>)
target_precompile_headers(toy_core PRIVATE ${TOYQUANT_PCH_HEADERS})
target_precompile_headers(toy_lines PRIVATE ${TOYQUANT_PCH_HEADERS})
target_precompile_headers(toy_app PRIVATE ${TOYQUANT_PCH_HEADERS})

# The profiling build cannot take those objects, which is worth writing down where the objects are defined:
# `-pg` has to be on the file that is profiled, so linking the shared objects would instrument `main.cpp`
# and nothing else, producing a profile of an empty program. It takes the same three variables instead,
# which keeps the lists in one place even for the target that cannot share the results.
set(STACK_SOURCES ${CORE_SOURCES} ${LINE_SOURCES} ${APP_SOURCES})

# ==================== toy_quant Executable ====================
# The entry point and the two files only it uses. Everything else arrives through the three layers.
add_executable(toy_quant src/main.cpp src/app/application.cpp)
target_link_libraries(toy_quant PRIVATE toy_core toy_lines toy_app)
set_target_properties(toy_quant PROPERTIES VS_DEBUGGER_WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}")

if(NOT MSVC)
    add_executable(toy_quant_profile EXCLUDE_FROM_ALL src/main.cpp src/app/app_config.cpp
        src/app/application.cpp)
    target_sources(toy_quant_profile PRIVATE ${STACK_SOURCES})
    target_include_directories(toy_quant_profile PRIVATE ${COMMON_INCLUDE_DIRS} "${APP_CONFIG_GEN_DIR}")
    add_dependencies(toy_quant_profile app_config_gen)
    target_link_libraries(toy_quant_profile PRIVATE Threads::Threads ZLIB::ZLIB)
    target_compile_options(toy_quant_profile PRIVATE -pg)
    target_link_options(toy_quant_profile PRIVATE -pg)
    set_target_properties(toy_quant_profile PROPERTIES
        VS_DEBUGGER_WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}")
endif()

# ==================== backtest_main Executable ====================
add_executable(backtest_main src/backtest/backtest_main.cpp src/backtest/backtest_driver.cpp)
target_link_libraries(backtest_main PRIVATE toy_core toy_lines toy_app)
set_target_properties(backtest_main PROPERTIES VS_DEBUGGER_WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}")

# ==================== Strategy benchmark ====================
add_executable(strategy_benchmark src/app/strategy_benchmark_main.cpp)
target_link_libraries(strategy_benchmark PRIVATE toy_core toy_lines toy_app)
set_target_properties(strategy_benchmark PROPERTIES VS_DEBUGGER_WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}")

# ==================== Ring hand-off benchmark ====================
# What one message through the ring costs, against the two alternatives a reader would otherwise reach
# for. Built by the normal presets so it cannot rot, and deliberately not registered with ctest: a timing
# number is not an assertion. The gate reads its deterministic `messages` and `checksum` fields instead.
add_executable(ring_bench src/bench/ring_bench_main.cpp)
target_include_directories(ring_bench PRIVATE ${COMMON_INCLUDE_DIRS})
target_link_libraries(ring_bench PRIVATE Threads::Threads)
set_target_properties(ring_bench PROPERTIES VS_DEBUGGER_WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}")

# ==================== Venue relay ====================
# The C++ twin of tools/live/venue_relay.py. TLS is optional on purpose: a `wss://` venue is spoken directly
# only when OpenSSL's headers are present, and without them the relay speaks plaintext `ws://` and the
# Python relay is kept as the TLS terminator. ws_feed.cpp is compiled in rather than linked so the
# target needs no layer library; the relay uses one thing from it, the accept-key helper. The order leg's
# three files are compiled in for a reason of their own: `TOYQUANT_HAVE_OPENSSL` is a definition of this
# target, and a `venue_ws.h` Stream with and without TLS members must not meet in one link.
find_package(OpenSSL QUIET)
add_executable(venue_relay
    src/lines/venue_relay.cpp
    src/lines/venue_relay_main.cpp
    src/lines/venue_market_decoder.cpp
    src/lines/venue_order_wire.cpp
    src/lines/venue_order_session.cpp
    src/lines/venue_order_translator.cpp
    src/lines/venue_auth.cpp
    src/market/ws_feed.cpp)
target_include_directories(venue_relay PRIVATE ${COMMON_INCLUDE_DIRS})
target_link_libraries(venue_relay PRIVATE Threads::Threads)
if(OpenSSL_FOUND)
    target_link_libraries(venue_relay PRIVATE OpenSSL::SSL OpenSSL::Crypto)
    target_compile_definitions(venue_relay PRIVATE TOYQUANT_HAVE_OPENSSL)
endif()
set_target_properties(venue_relay PROPERTIES VS_DEBUGGER_WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}")

# ==================== Tests ====================
# A build that only needs the program can leave the tests out (38 by default; the two L1 tests need BUILD_LEGACY_L1): `cmake --preset linux-deploy` is the
# shipped binary and its layers, which is far fewer build edges than the gate's build -- measured 2026-11-27 with
# `ninja -n` on the same tree. It is an option rather than a second source list, because a target that exists in one
# build and not another is how a test stops being compiled by the gate.
option(TOYQUANT_BUILD_TESTS "Build the test executables and register them with ctest" ON)
# The frozen L1 line (its classes and the five strategy names). Off by default: the line exists so recorded L1 rows can
# be reproduced, and a reader of the tree should meet the evidence path first. The shipped binary is built with this
# OFF; a reproduction configures -DBUILD_LEGACY_L1=ON and names the strategy it wants.
option(BUILD_LEGACY_L1 "Build the frozen L1 strategy line (off: the default build carries the L2 evidence path only)" OFF)

if(TOYQUANT_BUILD_TESTS)
enable_testing()

# Every test makes the same three decisions -- one file, the whole stack, and checked in every build -- so
# they are made once here instead of twenty-one times, and the second one is the reason the function exists.
# `assert` is the test: `linux-relwithdebinfo` defines NDEBUG, and a test compiled with NDEBUG is a program
# that exits zero while checking nothing, which is why twenty-one files used to carry their own `#undef`.
# A flag cannot be forgotten when a test is added; a boilerplate header can. `-UNDEBUG` is spelled `/U NDEBUG`
# with a space for MSVC, which would otherwise read it as `/U NTDEBUG`.
function(add_toy_test name)
    add_executable(${name} tests/${name}.cpp)
    target_link_libraries(${name} PRIVATE toy_core toy_lines toy_app)
    if(MSVC)
        target_compile_options(${name} PRIVATE "/U NDEBUG")
    else()
        target_compile_options(${name} PRIVATE -UNDEBUG)
    endif()
    add_test(NAME ${name} COMMAND ${name})
endfunction()

# The frozen L1 line's two tests travel with the line: the strategies they exercise are not built by default, so a
# default build registers 54 of the 56 and a -DBUILD_LEGACY_L1=ON build all 56.
if(BUILD_LEGACY_L1)
    add_toy_test(strategy_state_test)
endif()
add_toy_test(orderbook_state_test)
add_toy_test(tick_ladder_test)
add_toy_test(l2_orderbook_test)
add_toy_test(l2_strategy_test)
add_toy_test(ml_toxicity_model_test)
add_toy_test(ml_toxicity_flat_model_test)
add_toy_test(schedule_test)
add_toy_test(regime_schedule_test)
add_toy_test(runtime_state_test)
add_toy_test(halt_lock_test)
add_toy_test(live_identity_test)
add_toy_test(schedule_sidecar_test)
add_toy_test(l2_replay_test)
add_toy_test(market_event_recorder_test)
add_toy_test(spsc_ring_test)
add_toy_test(symbol_name_test)
add_toy_test(threaded_replay_test)

add_toy_test(trend_l2_test)
add_toy_test(execution_l2_test)
add_toy_test(risk_pipeline_test)
add_toy_test(order_state_test)
add_toy_test(paper_broker_test)
add_toy_test(order_gateway_test)
add_toy_test(live_venue_test)
# Phase 3 (stateless Exchange-SSOT start): the adopted-start sequence, bound arithmetic, ledger/strategy seeding and
# the adopted-drain clamp, against a scripted in-process venue (no socket, no market data).
add_toy_test(adopt_start_test)
add_toy_test(tcp_venue_transport_test)
add_toy_test(relay_order_channel_test)
add_toy_test(order_recorder_test)
add_toy_test(book_queue_test)
add_toy_test(shadow_state_test)
add_toy_test(iteration_policy_test)
add_toy_test(decouple_layers_test)
add_toy_test(venue_auth_test)
add_toy_test(venue_order_translator_test)
add_toy_test(venue_order_session_test)
add_toy_test(venue_ws_test)
# The session's transport is compiled into its own test rather than into a layer library, for the reason the relay's
# target states above: TLS is a compile definition a target carries, and the test needs no TLS at all -- its venue is a
# loopback socket -- so linking OpenSSL in to prove that would make the dependency universal for no measurement.
target_sources(venue_order_session_test PRIVATE src/lines/venue_order_wire.cpp)
add_toy_test(matching_engine_test)
add_toy_test(tick_csv_parser_test)
add_toy_test(line_reader_test)
add_toy_test(malformed_input_test)
add_toy_test(stage_profiler_test)
add_toy_test(market_data_adapter_test)
add_toy_test(ws_feed_test)
add_toy_test(performance_test)
add_toy_test(portfolio_test)

add_toy_test(carry_ledger_test)
add_toy_test(funding_rate_test)
add_toy_test(pipeline_accounting_test)
add_toy_test(multi_book_test)
add_toy_test(calib_model_test)
add_toy_test(calib_oracle_test)
target_compile_definitions(calib_oracle_test PRIVATE
    CALIB_CONFIG_PATH="${CMAKE_SOURCE_DIR}/config/calib/UP-USDT-SWAP.json"
    CALIB_REPLAY_PATH="${CMAKE_SOURCE_DIR}/tests/fixtures/calib_replay_sample.csv")
target_compile_definitions(calib_model_test PRIVATE
    CALIB_CONFIG_PATH="${CMAKE_SOURCE_DIR}/config/calib/UP-USDT-SWAP.json"
    CALIB_REPLAY_PATH="${CMAKE_SOURCE_DIR}/tests/fixtures/calib_replay_sample.csv")
add_toy_test(session_state_test)
add_toy_test(session_shutdown_test)
# A1: the pure stale-data guard state machine (ws-only, default 15000 ms); its parser surface is pinned in
# l2_replay_test and its live [STALE_DATA] trigger/recovery lines are in L2Session::heartbeat_tick.
add_toy_test(stale_data_guard_test)
if(BUILD_LEGACY_L1)
    add_toy_test(strategy_benchmark_test)
endif()
endif()  # TOYQUANT_BUILD_TESTS