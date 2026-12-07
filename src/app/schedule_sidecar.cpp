#include "app/schedule_sidecar.h"

#include <filesystem>
#include <fstream>
#include <sstream>

bool read_schedule_sidecar(const std::string& path, std::string& serialized, std::string& hash, int& rows,
                           bool& apply_now, std::string& error)
{
    apply_now = false;
    std::ifstream in(path);
    if (!in)
    {
        error = "schedule_sidecar: cannot open " + path;
        return false;
    }
    std::string line;
    bool have_schedule = false;
    while (std::getline(in, line))
    {
        if (line.rfind("schedule=", 0) == 0)
        {
            serialized = line.substr(9);
            have_schedule = true;
        }
        else if (line.rfind("hash=", 0) == 0)
        {
            hash = line.substr(5);
        }
        else if (line.rfind("apply=", 0) == 0)
        {
            apply_now = line.substr(6) == "now";
        }
        else if (line.rfind("rows=", 0) == 0)
        {
            try
            {
                rows = std::stoi(line.substr(5));
            }
            catch (const std::exception&)
            {
                rows = 0;
            }
        }
    }
    if (!have_schedule || serialized.empty())
    {
        error = "schedule_sidecar: " + path + " carries no schedule= line";
        return false;
    }
    return true;
}

bool write_schedule_sidecar(const std::string& path, const std::string& serialized, const std::string& hash, int rows,
                            std::string& error)
{
    const std::filesystem::path target(path);
    std::error_code code;
    std::filesystem::create_directories(target.parent_path(), code);
    const std::filesystem::path staging = target.string() + ".tmp";
    {
        std::ofstream out(staging, std::ios::trunc);
        if (!out)
        {
            error = "schedule_sidecar: cannot open " + staging.string();
            return false;
        }
        out << "# written by live_config.py --write-schedule\n"
            << "hash=" << hash << "\n"
            << "rows=" << rows << "\n"
            << "schedule=" << serialized << "\n";
    }
    std::filesystem::rename(staging, target, code);
    if (code)
    {
        error = "schedule_sidecar: cannot rename " + staging.string() + ": " + code.message();
        return false;
    }
    return true;
}
