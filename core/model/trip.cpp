#include "trip.hpp"

#include <stdexcept>
#include <utility>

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

TripModel::TripModel(std::uint16_t expected_session, RunId run_id, std::function<UtcTime()> utc)
    : snapshot_(initial_snapshot()), run_id_(run_id), utc_(std::move(utc))
{
    if (expected_session == 0) {
        throw std::invalid_argument("session must be from 1 to 65535");
    }
    snapshot_.session = expected_session;
    if (!utc_)
        throw std::invalid_argument("UTC clock is required");
}

void TripModel::record(EventType type)
{
    Event event{run_id_, ++sequence_, snapshot_.session, utc_(), *snapshot_.frame_number, type, {}};
    if (type == EventType::lost)
        event.facts = LossFacts{*snapshot_.age, freshness_limit};
    else
        event.facts = FrameFacts{*snapshot_.speed_tenths_kmh, *snapshot_.speed_limit_kmh,
                                 *snapshot_.doors_open};
    journal_.push_front(event);
    if (journal_.size() > 200)
        journal_.pop_back();
    if (sink_)
        sink_(journal_.front());
}

void TripModel::advance(InputTime time)
{
    if (!last_accepted_)
        return;
    snapshot_.age = std::chrono::duration_cast<std::chrono::milliseconds>(time - *last_accepted_);
    if (snapshot_.connection != Connection::live || *snapshot_.age < freshness_limit)
        return;

    ++quality_.outages;
    quality_.last_lost_frame = snapshot_.frame_number;
    snapshot_.connection = Connection::lost;
    if (snapshot_.doors_alarm == Alarm::active) snapshot_.doors_alarm = Alarm::unconfirmed;
    if (snapshot_.speed_alarm == Alarm::active) snapshot_.speed_alarm = Alarm::unconfirmed;
    snapshot_.speed_tenths_kmh.reset();
    snapshot_.speed_limit_kmh.reset();
    snapshot_.effort_percent.reset();
    snapshot_.pressure_kpa.reset();
    snapshot_.voltage_v.reset();
    snapshot_.distance_m.reset();
    snapshot_.doors_open.reset();
    record(EventType::lost);
}

void TripModel::updateAlarm(Alarm &state, bool enabled, EventType on, EventType off)
{
    const bool was_enabled = state != Alarm::inactive;
    state = enabled ? Alarm::active : Alarm::inactive;
    if (enabled != was_enabled)
        record(enabled ? on : off);
}

IngestResult TripModel::ingest(const TelemetryInput &input, InputTime read_at)
{
    advance(read_at);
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

        // advance() measured the previous frame's age before admission.
        quality_.addGaps(difference - 1u);
        quality_.addInterval(snapshot_.age->count());
        if (snapshot_.connection == Connection::lost) {
            ++quality_.recoveries;
            quality_.last_outage_ms = snapshot_.age->count() - freshness_limit.count();
            quality_.last_restored_frame = frame_number;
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
    last_accepted_ = read_at;
    snapshot_.age = std::chrono::milliseconds::zero();
    const auto previous = std::exchange(snapshot_.connection, Connection::live);
    if (previous != Connection::live)
        record(previous == Connection::waiting ? EventType::connected : EventType::restored);

    const int speed = *snapshot_.speed_tenths_kmh;
    const int limit = *snapshot_.speed_limit_kmh * 10;
    updateAlarm(snapshot_.doors_alarm, *snapshot_.doors_open && speed > 0,
                EventType::doors_on, EventType::doors_off);
    const int threshold = snapshot_.speed_alarm == Alarm::inactive ? limit : limit - 10;
    updateAlarm(snapshot_.speed_alarm, speed > threshold, EventType::speed_on, EventType::speed_off);
    if (accepted_)
        accepted_(frame_number, read_at);
    return IngestResult::accepted;
}

IngestResult TripModel::reject(InputFailure failure, InputTime read_at)
{
    advance(read_at);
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
