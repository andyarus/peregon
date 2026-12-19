#include "trip.hpp"

#include <cstdio>

int main()
{
    const auto state = peregon::initial_snapshot();
    if (state.session != 1 || state.frame_number || state.age || state.speed_tenths_kmh) {
        std::fputs("Expected session 1 with no frame, age or speed\n", stderr);
        return 1;
    }
}
