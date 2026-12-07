#include "app/live_identity.h"

#include <cstdlib>

std::string live_seat()
{
    const char* seat = std::getenv("TOYQUANT_SEAT");
    return seat != nullptr ? std::string(seat) : std::string();
}

std::string live_state_dir()
{
    const char* dir = std::getenv("TOYQUANT_STATE_DIR");
    return dir != nullptr && *dir != '\0' ? std::string(dir) : std::string("/var/lib/toyquant");
}
