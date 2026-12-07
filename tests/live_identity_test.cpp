#include <cassert>
#include <cstdlib>
#include <string>

#include "app/live_identity.h"

// Phase 5a: the live identity the unit's environment names. A replay carries neither variable: no seat, the default dir.
int main()
{
    unsetenv("TOYQUANT_SEAT");
    unsetenv("TOYQUANT_STATE_DIR");
    assert(live_seat().empty());
    assert(live_state_dir() == "/var/lib/toyquant");

    setenv("TOYQUANT_SEAT", "nes", 1);
    assert(live_seat() == "nes");
    setenv("TOYQUANT_STATE_DIR", "/run/toyquant", 1);
    assert(live_state_dir() == "/run/toyquant");

    // An empty value is "not named", not "the empty directory".
    setenv("TOYQUANT_SEAT", "", 1);
    assert(live_seat().empty());
    setenv("TOYQUANT_STATE_DIR", "", 1);
    assert(live_state_dir() == "/var/lib/toyquant");
    unsetenv("TOYQUANT_SEAT");
    unsetenv("TOYQUANT_STATE_DIR");
    return 0;
}
