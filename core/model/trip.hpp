#pragma once

#include "quality.hpp"
#include <array>
#include <chrono>
#include <cstdint>
#include <deque>
#include <functional>
#include <optional>
#include <utility>
#include <variant>

namespace peregon {

using InputTime = std::chrono::steady_clock::time_point;
using UtcTime = std::chrono::system_clock::time_point;
using RunId = std::array<std::uint8_t, 16>;
inline constexpr auto freshness_limit = std::chrono::milliseconds{1500};

enum class Connection { waiting, live, lost };
enum class Alarm { inactive, active, unconfirmed };
enum class EventType { connected, lost, restored, doors_on, doors_off, speed_on, speed_off };

struct FrameFacts {
    std::uint16_t speed_tenths_kmh;
    std::uint16_t speed_limit_kmh;
    bool doors_open;
};

struct LossFacts {
    std::chrono::milliseconds age;
    std::chrono::milliseconds threshold;
};

struct Event {
    RunId run_id;
    std::uint64_t sequence;
    std::uint16_t session;
    UtcTime utc;
    std::uint32_t frame_number;
    EventType type;
    std::variant<FrameFacts, LossFacts> facts;
};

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

    bool operator==(const RejectionCounters &) const = default;
};

struct TripSnapshot {
    std::uint16_t session;
    Connection connection{Connection::waiting};
    Alarm doors_alarm{Alarm::inactive};
    Alarm speed_alarm{Alarm::inactive};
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

    bool operator==(const TripSnapshot &) const = default;
};

[[nodiscard]] TripSnapshot initial_snapshot();

class TripModel {
public:
    // The owner supplies a new run ID for each launch, independently of UTC.
    TripModel(std::uint16_t expected_session, RunId run_id,
              std::function<UtcTime()> utc = std::chrono::system_clock::now);
    TripModel(const TripModel &) = delete;
    TripModel &operator=(const TripModel &) = delete;

    // All timestamps come from the same monotonic clock, in processing order.
    // Invoked after each insertion, including multiple transitions in a single frame.
    void onEvent(std::function<void(const Event &)> sink) { sink_ = std::move(sink); }
    void onAccepted(std::function<void(std::uint32_t, InputTime)> observer)
    {
        accepted_ = std::move(observer);
    }
    void advance(InputTime time);
    [[nodiscard]] IngestResult ingest(const TelemetryInput &input, InputTime read_at);
    [[nodiscard]] IngestResult reject(InputFailure failure, InputTime read_at);
    // Working state on the model thread. Observers must take copies.
    [[nodiscard]] const TripSnapshot &snapshot() const noexcept;
    [[nodiscard]] const LinkQuality &quality() const noexcept { return quality_; }
    [[nodiscard]] const std::deque<Event> &journal() const noexcept { return journal_; }
    [[nodiscard]] std::optional<InputTime> lastAccepted() const noexcept { return last_accepted_; }

private:
    void record(EventType type);
    void updateAlarm(Alarm &state, bool enabled, EventType on, EventType off);

    TripSnapshot snapshot_;
    LinkQuality quality_;
    RunId run_id_;
    std::function<UtcTime()> utc_;
    std::optional<InputTime> last_accepted_;
    std::uint64_t sequence_{};
    std::deque<Event> journal_;
    std::function<void(const Event &)> sink_;
    std::function<void(std::uint32_t, InputTime)> accepted_;
};

} // namespace peregon
