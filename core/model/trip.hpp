#pragma once

#include <chrono>
#include <cstdint>
#include <optional>

namespace peregon {

struct TelemetryInput {
    std::optional<std::uint64_t> frame_number;
    std::optional<std::uint64_t> session;
    std::optional<std::uint64_t> speed_tenths_kmh;
    std::optional<std::uint64_t> speed_limit_kmh;
    std::optional<std::int64_t> effort_percent;
    std::optional<std::uint64_t> pressure_kpa;
    std::optional<std::uint64_t> voltage_v;
    std::optional<std::uint64_t> distance_m;
    std::optional<bool> doors_open;
};

enum class InputFailure {
    length,
    signature,
    version,
    flags,
    crc,
    range,
};

enum class IngestResult {
    accepted,
    length,
    signature,
    version,
    flags,
    crc,
    range,
    session,
    duplicate,
    old_or_ambiguous,
};

struct RejectionCounters {
    std::uint64_t length{};
    std::uint64_t signature{};
    std::uint64_t version{};
    std::uint64_t flags{};
    std::uint64_t crc{};
    std::uint64_t range{};
    std::uint64_t session{};
    std::uint64_t duplicate{};
    std::uint64_t old_or_ambiguous{};
};

struct TripSnapshot {
    std::uint16_t session;
    std::optional<std::uint32_t> frame_number;
    std::optional<std::chrono::milliseconds> age;
    std::optional<std::uint16_t> speed_tenths_kmh;
    std::optional<std::uint16_t> speed_limit_kmh;
    std::optional<std::int16_t> effort_percent;
    std::optional<std::uint16_t> pressure_kpa;
    std::optional<std::uint16_t> voltage_v;
    std::optional<std::uint16_t> distance_m;
    std::optional<bool> doors_open;
    std::uint64_t accepted_frames{};
    RejectionCounters rejected;
};

[[nodiscard]] TripSnapshot initial_snapshot();

class TripModel {
public:
    explicit TripModel(std::uint16_t expected_session);

    [[nodiscard]] IngestResult ingest(const TelemetryInput &input);
    [[nodiscard]] IngestResult reject(InputFailure failure);
    [[nodiscard]] const TripSnapshot &snapshot() const noexcept;

private:
    TripSnapshot snapshot_;
};

} // namespace peregon
