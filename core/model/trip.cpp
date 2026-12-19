#include "trip.hpp"

#include <stdexcept>

namespace peregon {

TripSnapshot initial_snapshot()
{
    return {.session = 1,
            .frame_number = std::nullopt,
            .age = std::nullopt,
            .speed_tenths_kmh = std::nullopt,
            .speed_limit_kmh = std::nullopt,
            .effort_percent = std::nullopt,
            .pressure_kpa = std::nullopt,
            .voltage_v = std::nullopt,
            .distance_m = std::nullopt,
            .doors_open = std::nullopt,
            .accepted_frames = 0,
            .rejected = {}};
}

TripModel::TripModel(std::uint16_t expected_session)
    : snapshot_(initial_snapshot())
{
    if (expected_session == 0) {
        throw std::invalid_argument("session must be from 1 to 65535");
    }
    snapshot_.session = expected_session;
}

IngestResult TripModel::ingest(const TelemetryInput &input)
{
    if (!input.frame_number || !input.session || !input.speed_tenths_kmh
        || !input.speed_limit_kmh || !input.effort_percent || !input.pressure_kpa
        || !input.voltage_v || !input.distance_m || !input.doors_open) {
        ++snapshot_.rejected.length;
        return IngestResult::length;
    }
    if (*input.frame_number > UINT32_MAX || *input.session < 1 || *input.session > UINT16_MAX
        || *input.speed_tenths_kmh > 1600 || *input.speed_limit_kmh < 1
        || *input.speed_limit_kmh > 160 || *input.effort_percent < -100
        || *input.effort_percent > 100 || *input.pressure_kpa > 1000
        || *input.voltage_v > 5000 || *input.distance_m > UINT16_MAX) {
        ++snapshot_.rejected.range;
        return IngestResult::range;
    }
    const auto frame_number = static_cast<std::uint32_t>(*input.frame_number);
    if (*input.session != snapshot_.session) {
        ++snapshot_.rejected.session;
        return IngestResult::session;
    }
    if (snapshot_.frame_number) {
        const auto difference = frame_number - *snapshot_.frame_number;
        if (difference == 0) {
            ++snapshot_.rejected.duplicate;
            return IngestResult::duplicate;
        }
        if (difference >= (std::uint32_t{1} << 31)) {
            ++snapshot_.rejected.old_or_ambiguous;
            return IngestResult::old_or_ambiguous;
        }
    }

    snapshot_.frame_number = frame_number;
    snapshot_.speed_tenths_kmh = static_cast<std::uint16_t>(*input.speed_tenths_kmh);
    snapshot_.speed_limit_kmh = static_cast<std::uint16_t>(*input.speed_limit_kmh);
    snapshot_.effort_percent = static_cast<std::int16_t>(*input.effort_percent);
    snapshot_.pressure_kpa = static_cast<std::uint16_t>(*input.pressure_kpa);
    snapshot_.voltage_v = static_cast<std::uint16_t>(*input.voltage_v);
    snapshot_.distance_m = static_cast<std::uint16_t>(*input.distance_m);
    snapshot_.doors_open = *input.doors_open;
    ++snapshot_.accepted_frames;
    return IngestResult::accepted;
}

IngestResult TripModel::reject(InputFailure failure)
{
    switch (failure) {
    case InputFailure::length:
        ++snapshot_.rejected.length;
        return IngestResult::length;
    case InputFailure::signature:
        ++snapshot_.rejected.signature;
        return IngestResult::signature;
    case InputFailure::version:
        ++snapshot_.rejected.version;
        return IngestResult::version;
    case InputFailure::flags:
        ++snapshot_.rejected.flags;
        return IngestResult::flags;
    case InputFailure::crc:
        ++snapshot_.rejected.crc;
        return IngestResult::crc;
    case InputFailure::range:
        ++snapshot_.rejected.range;
        return IngestResult::range;
    }
    return IngestResult::range;
}

const TripSnapshot &TripModel::snapshot() const noexcept
{
    return snapshot_;
}

} // namespace peregon
