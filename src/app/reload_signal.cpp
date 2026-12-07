#include "app/reload_signal.h"

#include <atomic>
#include <csignal>

namespace
{
std::atomic<bool> g_reload_requested{false};

extern "C" void on_sighup(int)
{
    g_reload_requested.store(true, std::memory_order_relaxed);
}
}  // namespace

void install_reload_signal()
{
    std::signal(SIGHUP, on_sighup);
}

bool reload_requested()
{
    return g_reload_requested.load(std::memory_order_relaxed);
}

void clear_reload_request()
{
    g_reload_requested.store(false, std::memory_order_relaxed);
}
