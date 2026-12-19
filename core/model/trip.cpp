#include "trip.hpp"

namespace peregon {

TripSnapshot initial_snapshot()
{
    return {.session = 1,
            .frame_number = std::nullopt,
            .age = std::nullopt,
            .speed_tenths_kmh = std::nullopt};
}

} // namespace peregon
