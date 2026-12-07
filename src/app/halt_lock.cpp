#include "app/halt_lock.h"

#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <sstream>

namespace
{
std::string utc_day(int64_t utc_ms)
{
    const std::time_t seconds = static_cast<std::time_t>(utc_ms / 1000);
    std::tm parted{};
    gmtime_r(&seconds, &parted);
    char buffer[16];
    std::snprintf(buffer, sizeof(buffer), "%04d%02d%02d", parted.tm_year + 1900, parted.tm_mon + 1, parted.tm_mday);
    return buffer;
}
}  // namespace

std::string halted_lock_name(const std::string& seat, int64_t utc_ms)
{
    return "halted-" + seat + "-" + utc_day(utc_ms) + ".lock";
}

std::string halted_lock_path(const std::string& state_dir, const std::string& seat, int64_t utc_ms)
{
    const std::filesystem::path dir(state_dir.empty() ? "/var/lib/toyquant" : state_dir);
    return (dir / halted_lock_name(seat, utc_ms)).string();
}

bool halted_lock_present(const std::string& path)
{
    std::error_code code;
    return std::filesystem::exists(path, code) && !code;
}

bool write_halted_lock(const std::string& path, const std::string& reason, std::string& error)
{
    const std::filesystem::path target(path);
    std::error_code code;
    std::filesystem::create_directories(target.parent_path(), code);
    if (code)
    {
        error = "halt_lock: cannot create " + target.parent_path().string() + ": " + code.message();
        return false;
    }
    const std::filesystem::path staging = target.string() + ".tmp";
    {
        std::ofstream out(staging, std::ios::trunc);
        if (!out)
        {
            error = "halt_lock: cannot open " + staging.string();
            return false;
        }
        out << reason << "\n";
    }
    std::filesystem::rename(staging, target, code);
    if (code)
    {
        error = "halt_lock: cannot rename " + staging.string() + ": " + code.message();
        return false;
    }
    return true;
}

bool clear_halted_lock(const std::string& path, std::string& error)
{
    std::error_code code;
    const bool removed = std::filesystem::remove(path, code);
    if (code)
    {
        error = "halt_lock: cannot remove " + path + ": " + code.message();
        return false;
    }
    (void)removed;  // absent is already clear
    return true;
}
