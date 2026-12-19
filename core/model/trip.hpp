#pragma once

#include <chrono>
#include <cstdint>
#include <optional>

namespace peregon {

struct TripSnapshot {
    std::uint16_t session;
    std::optional<std::uint32_t> frame_number;
    std::optional<std::chrono::milliseconds> age;
    std::optional<std::uint16_t> speed_tenths_kmh;
};

[[nodiscard]] TripSnapshot initial_snapshot();

} // namespace peregon
