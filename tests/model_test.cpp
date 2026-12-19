#include "trip.hpp"

#include <array>
#include <cstdio>
#include <stdexcept>

namespace {

peregon::TelemetryInput frame(std::uint64_t number, std::uint64_t session = 1)
{
    return {.frame_number = number,
            .session = session,
            .speed_tenths_kmh = number % 1601,
            .speed_limit_kmh = 60,
            .effort_percent = -25,
            .pressure_kpa = 480,
            .voltage_v = 3100,
            .distance_m = 850,
            .doors_open = true};
}

} // namespace

int main()
{
    const auto state = peregon::initial_snapshot();
    if (state.session != 1 || state.frame_number || state.age || state.speed_tenths_kmh
        || state.speed_limit_kmh || state.effort_percent || state.pressure_kpa
        || state.voltage_v || state.distance_m || state.doors_open
        || state.accepted_frames != 0) {
        std::fputs("Expected session 1 with no telemetry\n", stderr);
        return 1;
    }

    peregon::TripModel model(1, peregon::RunId{1});
    const std::array<std::pair<std::uint32_t, peregon::IngestResult>, 5> sequence{{
        {0xfffffffeu, peregon::IngestResult::accepted},
        {0u, peregon::IngestResult::accepted},
        {0u, peregon::IngestResult::duplicate},
        {0xffffffffu, peregon::IngestResult::old_or_ambiguous},
        {1u, peregon::IngestResult::accepted},
    }};
    for (const auto &[number, expected] : sequence) {
        if (model.ingest(frame(number), peregon::InputTime{}) != expected) {
            std::fprintf(stderr, "Unexpected result for frame %u\n", number);
            return 1;
        }
    }
    if (model.ingest(frame(2, 2), peregon::InputTime{}) != peregon::IngestResult::session) {
        std::fputs("Accepted another session\n", stderr);
        return 1;
    }
    auto invalid = frame(2);
    invalid.speed_tenths_kmh = 1601;
    if (model.ingest(invalid, peregon::InputTime{}) != peregon::IngestResult::range
        || model.snapshot().frame_number != 1) {
        std::fputs("Direct source bypassed range validation\n", stderr);
        return 1;
    }
    invalid = frame(2, 0);
    invalid.speed_limit_kmh = 0;
    if (model.ingest(invalid, peregon::InputTime{}) != peregon::IngestResult::range) {
        std::fputs("Range did not take priority over session\n", stderr);
        return 1;
    }
    invalid = frame(2);
    invalid.speed_tenths_kmh = 65536;
    if (model.ingest(invalid, peregon::InputTime{}) != peregon::IngestResult::range) {
        std::fputs("Wide direct-source value was narrowed before validation\n", stderr);
        return 1;
    }
    invalid = frame(2);
    invalid.pressure_kpa = std::nullopt;
    if (model.ingest(invalid, peregon::InputTime{}) != peregon::IngestResult::length) {
        std::fputs("Missing direct-source field was not rejected as length\n", stderr);
        return 1;
    }
    const auto before_reject = model.snapshot();
    for (const auto failure : {peregon::InputFailure::length, peregon::InputFailure::signature,
             peregon::InputFailure::version, peregon::InputFailure::flags,
             peregon::InputFailure::crc, peregon::InputFailure::range}) {
        if (model.reject(failure, peregon::InputTime{}) == peregon::IngestResult::accepted) {
            std::fputs("Input failure was accepted\n", stderr);
            return 1;
        }
    }
    const auto &final = model.snapshot();
    if (final.frame_number != 1 || final.accepted_frames != 3
        || final.speed_tenths_kmh != frame(1).speed_tenths_kmh
        || final.speed_limit_kmh != 60 || final.effort_percent != -25
        || final.pressure_kpa != 480 || final.voltage_v != 3100
        || final.distance_m != 850 || final.doors_open != true
        || final.rejected.length != 2 || final.rejected.signature != 1
        || final.rejected.version != 1 || final.rejected.flags != 1
        || final.rejected.crc != 1 || final.rejected.range != 4
        || final.rejected.session != 1 || final.rejected.duplicate != 1
        || final.rejected.old_or_ambiguous != 1
        || before_reject.frame_number != final.frame_number) {
        std::fputs("Model counters or snapshot are inconsistent\n", stderr);
        return 1;
    }

    peregon::TripModel arbitrary_start(7, peregon::RunId{1});
    if (arbitrary_start.ingest(frame(123456789u, 7), peregon::InputTime{}) != peregon::IngestResult::accepted) {
        std::fputs("First arbitrary frame was rejected\n", stderr);
        return 1;
    }
    for (const auto &[candidate, expected] : std::array{
             std::pair{0x7ffffffdu, peregon::IngestResult::accepted},
             std::pair{0x7ffffffeu, peregon::IngestResult::old_or_ambiguous},
             std::pair{0x7fffffffu, peregon::IngestResult::old_or_ambiguous}}) {
        peregon::TripModel boundary(1, peregon::RunId{1});
        if (boundary.ingest(frame(0xfffffffeu), peregon::InputTime{}) != peregon::IngestResult::accepted
            || boundary.ingest(frame(candidate), peregon::InputTime{}) != expected) {
            std::fprintf(stderr, "Wrong modular-order result for 0x%08x\n", candidate);
            return 1;
        }
    }
    try {
        const peregon::TripModel invalid_session(0, peregon::RunId{1});
        (void)invalid_session;
        std::fputs("Accepted session zero at startup\n", stderr);
        return 1;
    } catch (const std::invalid_argument &) {
    }
}
