#include "trip.hpp"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <initializer_list>
#include <variant>
#include <vector>

namespace {
using namespace peregon;
using namespace std::chrono_literals;
using std::chrono::milliseconds;
using enum Alarm;
using enum EventType;

#define CHECK(condition) do { if (!(condition)) { \
    std::fprintf(stderr, "trip_events_test.cpp:%d: %s\n", __LINE__, #condition); \
    std::exit(EXIT_FAILURE); \
} } while (false)

constexpr RunId run{1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
constexpr InputTime start{5s};

TelemetryInput frame(std::uint32_t number, unsigned speed, unsigned limit, bool open)
{
    return {number, 65535, speed, limit, -25, 480, 3100, 850, open};
}

void no_readings(const TripSnapshot &view)
{
    CHECK(!view.speed_tenths_kmh && !view.speed_limit_kmh && !view.doors_open);
    CHECK(!view.effort_percent && !view.pressure_kpa && !view.voltage_v && !view.distance_m);
}

// Each scenario supplies the expected transitions in chronological order.
// Retain the complete reference history, including entries evicted by the model.
struct Expected {
    EventType type;
    UtcTime utc;
    std::uint64_t number;
    std::uint64_t speed;
    std::uint64_t limit;
    bool open;
    milliseconds loss_age{};
};

struct Scenario {
    UtcTime utc{48h};
    TripModel model{65535, run, [this] { return utc; }};
    const TripSnapshot &view = model.snapshot();
    std::vector<Expected> history;
    std::uint64_t accepted{};
    InputTime last{};

    void check_journal() const
    {
        const auto &journal = model.journal();
        CHECK(journal.size() == std::min<std::size_t>(200, history.size()));
        for (std::size_t i = 0; i < journal.size(); ++i) {
            const auto sequence = history.size() - i;
            const auto &expected = history[sequence - 1];
            const auto &event = journal[i];
            CHECK(event.run_id == run && event.sequence == sequence && event.session == 65535);
            CHECK(event.utc == expected.utc && event.frame_number == expected.number);
            CHECK(event.type == expected.type);
            if (expected.type == lost) {
                const auto *facts = std::get_if<LossFacts>(&event.facts);
                CHECK(facts && facts->age == expected.loss_age && facts->threshold == 1500ms);
            } else {
                const auto *facts = std::get_if<FrameFacts>(&event.facts);
                CHECK(facts && facts->speed_tenths_kmh == expected.speed);
                CHECK(facts->speed_limit_kmh == expected.limit);
                CHECK(facts->doors_open == expected.open);
            }
        }
    }

    void accept(InputTime::duration at, const TelemetryInput &input, Alarm doors, Alarm speed,
                const std::vector<EventType> &events)
    {
        CHECK(model.ingest(input, start + at) == IngestResult::accepted);
        ++accepted;
        last = start + at;
        CHECK(model.lastAccepted() == last);
        CHECK(view.connection == Connection::live && view.age == 0ms);
        CHECK(view.accepted_frames == accepted && view.frame_number == input.frame_number);
        CHECK(view.session == 65535 && view.speed_tenths_kmh == input.speed_tenths_kmh);
        CHECK(view.speed_limit_kmh == input.speed_limit_kmh && view.doors_open == input.doors_open);
        CHECK(view.effort_percent == -25 && view.pressure_kpa == 480);
        CHECK(view.voltage_v == 3100 && view.distance_m == 850);
        CHECK(view.doors_alarm == doors && view.speed_alarm == speed);
        for (const auto type : events) {
            history.push_back({type, utc, *input.frame_number, *input.speed_tenths_kmh,
                               *input.speed_limit_kmh, *input.doors_open});
        }
        check_journal();
    }

    void expect_loss(unsigned number, milliseconds age)
    {
        history.push_back({lost, utc, number, 0, 0, false, age});
    }

    void check_lost(unsigned number, milliseconds age, Alarm doors, Alarm speed) const
    {
        CHECK(model.lastAccepted() == last);
        CHECK(view.connection == Connection::lost && view.age == age);
        CHECK(view.frame_number == number && view.accepted_frames == accepted);
        CHECK(view.doors_alarm == doors && view.speed_alarm == speed);
        no_readings(view);
        check_journal();
    }
};

void first_connection()
{
    Scenario s;
    s.model.advance(start);
    auto foreign = frame(41, 601, 60, true);
    foreign.session = 1;
    CHECK(s.model.ingest(foreign, start + 2s) == IngestResult::session);
    CHECK(s.model.reject(InputFailure::crc, start + 4s) == IngestResult::crc);
    CHECK(s.view.connection == Connection::waiting && !s.view.age && !s.view.frame_number);
    CHECK(!s.model.lastAccepted());
    CHECK(s.view.doors_alarm == inactive && s.view.speed_alarm == inactive);
    CHECK(s.view.accepted_frames == 0 && s.view.rejected.session == 1 && s.view.rejected.crc == 1);
    no_readings(s.view);
    s.check_journal();
    s.accept(5s, frame(41, 601, 60, true), active, active, {connected, doors_on, speed_on});
    s.accept(5100ms, frame(42, 600, 60, false), inactive, active, {doors_off});
}

void speed_thresholds()
{
    Scenario s;
    s.accept(0ms, frame(40, 600, 60, false), inactive, inactive, {connected});
    s.accept(10ms, frame(41, 601, 60, false), inactive, active, {speed_on});
    s.accept(20ms, frame(42, 600, 60, false), inactive, active, {});
    s.accept(30ms, frame(43, 590, 60, false), inactive, inactive, {speed_off});
    s.accept(40ms, frame(44, 601, 60, false), inactive, active, {speed_on});
    s.accept(50ms, frame(45, 601, 61, false), inactive, active, {});
    s.accept(60ms, frame(46, 600, 61, false), inactive, inactive, {speed_off});
    s.accept(70ms, frame(47, 600, 59, false), inactive, active, {speed_on});
    s.accept(80ms, frame(48, 600, 61, false), inactive, inactive, {speed_off});
    s.accept(90ms, frame(49, 11, 1, false), inactive, active, {speed_on});
    s.accept(100ms, frame(50, 1, 1, false), inactive, active, {});
    s.accept(110ms, frame(51, 0, 1, false), inactive, inactive, {speed_off});
    s.accept(120ms, frame(52, 1600, 160, false), inactive, inactive, {});
}

void doors_in_motion()
{
    Scenario s;
    s.accept(0ms, frame(40, 0, 60, true), inactive, inactive, {connected});
    s.accept(10ms, frame(41, 1, 60, true), active, inactive, {doors_on});
    s.accept(20ms, frame(42, 0, 60, true), inactive, inactive, {doors_off});
    s.accept(30ms, frame(43, 1, 60, true), active, inactive, {doors_on});
    s.accept(40ms, frame(44, 0, 60, false), inactive, inactive, {doors_off});
    s.accept(50ms, frame(45, 610, 60, false), inactive, active, {speed_on});
    s.accept(60ms, frame(46, 610, 60, true), active, active, {doors_on});
    s.accept(70ms, frame(47, 610, 60, false), inactive, active, {doors_off});
    s.accept(80ms, frame(48, 610, 60, false), inactive, active, {});
}

// T-02, T-07: independent truth table for a limit of 60 km/h.
void alarm_boundaries()
{
    struct Boundary {
        unsigned speed;
        Alarm open_doors;
        Alarm from_normal;
        Alarm from_overspeed;
    };
    constexpr Boundary cases[]{
        {0, inactive, inactive, inactive}, {1, active, inactive, inactive},
        {589, active, inactive, inactive}, {590, active, inactive, inactive},
        {591, active, inactive, active},   {599, active, inactive, active},
        {600, active, inactive, active},   {601, active, active, active},
    };
    struct Previous {
        unsigned speed;
        Alarm doors;
        Alarm overspeed;
        std::vector<EventType> events;
    };
    const Previous previous[]{
        {590, inactive, inactive, {connected}},
        {590, active, inactive, {connected, doors_on}},
        {620, inactive, active, {connected, speed_on}},
        {620, active, active, {connected, doors_on, speed_on}},
    };
    for (const auto &row : cases) {
        for (const bool open : {false, true}) {
            const auto input = frame(42, row.speed, 60, open);
            const auto doors = open ? row.open_doors : inactive;
            Scenario first;
            std::vector<EventType> initial{connected};
            if (doors == active) initial.push_back(doors_on);
            if (row.from_normal == active) initial.push_back(speed_on);
            first.accept(0ms, input, doors, row.from_normal, initial);

            for (const auto &old : previous) {
                const auto speed = old.overspeed == active ? row.from_overspeed : row.from_normal;
                for (const bool outage : {false, true}) {
                    Scenario s;
                    s.accept(0ms, frame(41, old.speed, 61, old.doors == active),
                             old.doors, old.overspeed, old.events);
                    std::vector<EventType> events;
                    if (outage) {
                        s.model.advance(start + 1500ms);
                        s.expect_loss(41, 1500ms);
                        s.check_lost(41, 1500ms, old.doors == active ? unconfirmed : inactive,
                                     old.overspeed == active ? unconfirmed : inactive);
                        events.push_back(restored);
                    }
                    if (doors != old.doors)
                        events.push_back(doors == active ? doors_on : doors_off);
                    if (speed != old.overspeed)
                        events.push_back(speed == active ? speed_on : speed_off);
                    s.accept(outage ? 1600ms : 100ms, input, doors, speed, events);
                }
            }
        }
    }
}

void consecutive_frames(bool clear_speed)
{
    Scenario s;
    s.accept(0ms, frame(40, 590, 60, false), inactive, inactive, {connected});
    s.accept(250ms, frame(41, 610, 60, true), active, active, {doors_on, speed_on});
    if (clear_speed) {
        s.accept(250ms, frame(42, 590, 60, false), inactive, inactive, {doors_off, speed_off});
    } else {
        s.accept(250ms, frame(42, 600, 60, false), inactive, active, {doors_off});
    }
}

// T-03, T-05: number filtering and speed hysteresis survive the same outage.
void silence(bool overspeed)
{
    Scenario s;
    s.accept(0ms, frame(40, 590, 60, false), inactive, inactive, {connected});
    if (overspeed) {
        s.accept(100ms, frame(41, 601, 60, false), inactive, active, {speed_on});
    } else {
        s.accept(100ms, frame(41, 600, 60, false), inactive, inactive, {});
    }
    const auto last = start + 100ms;
    for (auto age = 25ms; age < 1500ms; age += 25ms) {
        s.model.advance(last + age);
        CHECK(s.view.age == age && s.view.connection == Connection::live);
    }
    s.model.advance(last + 1499999us);
    CHECK(s.view.age == 1499ms && s.view.connection == Connection::live);
    CHECK(s.view.speed_tenths_kmh == (overspeed ? 601 : 600));
    s.check_journal();
    const auto stale = overspeed ? unconfirmed : inactive;
    s.model.advance(last + 1500ms);
    s.expect_loss(41, 1500ms);
    s.check_lost(41, 1500ms, inactive, stale);
    CHECK(s.model.ingest(frame(41, 0, 60, false), last + 1600ms) == IngestResult::duplicate);
    CHECK(s.view.rejected.duplicate == 1);
    s.check_lost(41, 1600ms, inactive, stale);
    CHECK(s.model.ingest(frame(40, 610, 60, true), last + 1700ms)
          == IngestResult::old_or_ambiguous);
    CHECK(s.view.rejected.old_or_ambiguous == 1);
    s.check_lost(41, 1700ms, inactive, stale);
    s.accept(1900ms, frame(42, 600, 60, false), inactive,
             overspeed ? active : inactive, {restored});
    if (overspeed) {
        s.accept(2000ms, frame(43, 590, 60, false), inactive, inactive, {speed_off});
    } else {
        s.accept(2000ms, frame(43, 590, 60, false), inactive, inactive, {});
    }
}

void changed_conditions_on_recovery()
{
    Scenario s;
    s.accept(0ms, frame(41, 601, 60, false), inactive, active, {connected, speed_on});
    s.model.advance(start + 1500ms);
    s.expect_loss(41, 1500ms);
    s.check_lost(41, 1500ms, inactive, unconfirmed);
    s.accept(1600ms, frame(42, 601, 61, false), inactive, active, {restored});
    s.accept(1700ms, frame(43, 610, 60, true), active, active, {doors_on});
    s.model.advance(start + 3200ms);
    s.expect_loss(43, 1500ms);
    s.check_lost(43, 1500ms, unconfirmed, unconfirmed);
    s.accept(3300ms, frame(44, 610, 60, false), inactive, active, {restored, doors_off});
    s.accept(3400ms, frame(45, 590, 60, true), active, inactive, {doors_on, speed_off});
    s.model.advance(start + 4900ms);
    s.expect_loss(45, 1500ms);
    s.check_lost(45, 1500ms, unconfirmed, inactive);
    s.accept(5000ms, frame(46, 600, 60, true), active, inactive, {restored});
}

void failure_at_timeout()
{
    Scenario s;
    s.accept(0ms, frame(UINT32_MAX, 601, 60, true), active, active,
             {connected, doors_on, speed_on});
    CHECK(s.model.reject(InputFailure::crc, start + 1500ms) == IngestResult::crc);
    CHECK(s.view.rejected.crc == 1);
    s.expect_loss(UINT32_MAX, 1500ms);
    s.check_lost(UINT32_MAX, 1500ms, unconfirmed, unconfirmed);
    CHECK(s.model.ingest(frame(0x7fffffffu, 0, 60, false), start + 1501ms)
          == IngestResult::old_or_ambiguous);
    s.check_lost(UINT32_MAX, 1501ms, unconfirmed, unconfirmed);
    s.accept(1510ms, frame(0, 590, 60, false), inactive, inactive,
             {restored, doors_off, speed_off});
}

void rejected_frames(milliseconds at)
{
    struct Rejected {
        TelemetryInput input;
        IngestResult result;
        std::uint64_t RejectionCounters::*counter;
    };
    auto foreign = frame(42, 0, 60, false);
    foreign.session = 1;
    auto incomplete = frame(42, 0, 60, false);
    incomplete.pressure_kpa.reset();
    const Rejected cases[]{
        {incomplete, IngestResult::length, &RejectionCounters::length},
        {frame(42, 0, 0, false), IngestResult::range, &RejectionCounters::range},
        {foreign, IngestResult::session, &RejectionCounters::session},
        {frame(41, 0, 60, false), IngestResult::duplicate, &RejectionCounters::duplicate},
        {frame(40, 0, 60, false), IngestResult::old_or_ambiguous,
         &RejectionCounters::old_or_ambiguous},
    };
    for (const auto &test : cases) {
        Scenario s;
        s.accept(0ms, frame(41, 601, 60, true), active, active, {connected, doors_on, speed_on});
        CHECK(s.model.ingest(test.input, start + at) == test.result);
        CHECK(s.view.rejected.*test.counter == 1 && s.model.lastAccepted() == start);
        if (at == 1499ms) {
            CHECK(s.view.connection == Connection::live && s.view.age == at);
            CHECK(s.view.frame_number == 41 && s.view.speed_tenths_kmh == 601);
            CHECK(s.view.doors_alarm == active && s.view.speed_alarm == active);
            s.check_journal();
            s.accept(at, frame(42, 0, 60, false), inactive, inactive, {doors_off, speed_off});
        } else {
            s.expect_loss(41, at);
            s.check_lost(41, at, unconfirmed, unconfirmed);
            s.accept(at, frame(42, 0, 60, false), inactive, inactive,
                     {restored, doors_off, speed_off});
        }
    }
}

void timeout_before_frame(milliseconds at)
{
    Scenario s;
    s.accept(0ms, frame(41, 420, 60, false), inactive, inactive, {connected});
    CHECK(s.model.reject(InputFailure::crc, start + 1499ms) == IngestResult::crc);
    CHECK(s.view.rejected.crc == 1 && s.view.age == 1499ms && s.view.speed_tenths_kmh == 420);
    s.check_journal();
    if (at == 1499ms) {
        s.accept(at, frame(42, 0, 60, false), inactive, inactive, {});
    } else {
        s.expect_loss(41, at);
        s.accept(at, frame(42, 0, 60, false), inactive, inactive, {restored});
    }
    s.model.advance(start + 1515ms);
    CHECK(s.view.connection == Connection::live && s.view.age == 1515ms - at);
    s.check_journal();
}

void two_losses()
{
    Scenario s;
    s.accept(0ms, frame(41, 420, 60, false), inactive, inactive, {connected});
    s.expect_loss(41, 1500ms);
    s.accept(1500ms, frame(42, 601, 60, true), active, active, {restored, doors_on, speed_on});
    s.model.advance(start + 3000ms);
    s.expect_loss(42, 1500ms);
    s.check_lost(42, 1500ms, unconfirmed, unconfirmed);
}

// T-12: the first check after expiry fixes the age in the loss event.
void between_ticks()
{
    Scenario s;
    s.accept(0ms, frame(41, 420, 60, false), inactive, inactive, {connected});
    s.model.advance(start + 1490ms);
    CHECK(s.view.connection == Connection::live && s.view.age == 1490ms);
    s.check_journal();
    s.utc += 24h;
    s.model.advance(start + 1505ms);
    s.expect_loss(41, 1505ms);
    s.check_lost(41, 1505ms, inactive, inactive);
    s.model.advance(start + 1515ms);
    s.check_lost(41, 1515ms, inactive, inactive);
    s.accept(1520ms, frame(42, 601, 60, true), active, active, {restored, doors_on, speed_on});
}

void fractional_deadline()
{
    // Truncating the two timestamps separately would round the age up.
    const auto base = start + 500us;
    constexpr auto tick = InputTime::duration{1};
    for (auto offset : {-tick, 0 * tick, tick}) {
        Scenario s;
        s.accept(500us, frame(41, 601, 60, true), active, active, {connected, doors_on, speed_on});
        const auto at = base + 1500ms + offset;
        s.model.advance(at);
        CHECK(s.model.lastAccepted() == base);
        if (offset < 0ms) {
            CHECK(s.view.connection == Connection::live && s.view.age == 1499ms);
            CHECK(s.view.doors_alarm == active && s.view.speed_alarm == active);
            s.check_journal();
        } else {
            s.expect_loss(41, 1500ms);
            s.check_lost(41, 1500ms, unconfirmed, unconfirmed);
        }
        const auto next = frame(42, 590, 60, false);
        if (offset < 0ms)
            s.accept(at - start, next, inactive, inactive, {doors_off, speed_off});
        else
            s.accept(at - start, next, inactive, inactive, {restored, doors_off, speed_off});
    }
}

void wall_clock()
{
    Scenario s;
    s.accept(0ms, frame(40, 420, 60, false), inactive, inactive, {connected});
    s.utc -= 24h;
    s.accept(100ms, frame(41, 420, 60, true), active, inactive, {doors_on});
    s.accept(200ms, frame(42, 610, 60, false), inactive, active, {doors_off, speed_on});
    s.utc += 72h;
    s.model.advance(start + 1699ms);
    CHECK(s.view.connection == Connection::live && s.view.age == 1499ms);
    s.model.advance(start + 1700ms);
    s.expect_loss(42, 1500ms);
    s.check_lost(42, 1500ms, inactive, unconfirmed);

    UtcTime utc{10s};
    TripModel other(65535, RunId{2}, [&] { return utc += 1ms; });
    CHECK(other.ingest(frame(41, 601, 60, true), start) == IngestResult::accepted);
    CHECK(other.journal().size() == 3);
    for (unsigned i = 0; i < 3; ++i) {
        const auto &event = other.journal()[i];
        CHECK(event.run_id == RunId{2} && event.sequence == 3 - i);
        CHECK(event.utc == UtcTime{10s} + milliseconds{3 - i});
    }
}

void repeated_violation_and_eviction()
{
    Scenario s;
    s.accept(0ms, frame(1, 650, 60, false), inactive, active, {connected, speed_on});
    for (unsigned i = 2; i <= 30; ++i) {
        s.accept(i * 100ms, frame(i, 650, 60, false), inactive, active, {});
    }
    // Reach 200 and 201 one event at a time. Check all rows after each eviction.
    for (unsigned i = 31; i <= 630; ++i) {
        s.utc -= 1ms;
        if (i % 2) {
            s.accept(i * 100ms, frame(i, 650, 60, true), active, active, {doors_on});
        } else {
            s.accept(i * 100ms, frame(i, 650, 60, false), inactive, active, {doors_off});
        }
    }
    s.expect_loss(630, 1500ms);
    s.accept(64500ms, frame(631, 590, 60, true), active, inactive, {restored, doors_on, speed_off});
}
} // namespace

int main()
{
    first_connection();
    speed_thresholds();
    doors_in_motion();
    alarm_boundaries();
    consecutive_frames(false);
    consecutive_frames(true);
    silence(false);
    silence(true);
    changed_conditions_on_recovery();
    failure_at_timeout();
    for (const auto at : {1499ms, 1500ms, 1501ms}) {
        timeout_before_frame(at);
        rejected_frames(at);
    }
    two_losses();
    between_ticks();
    fractional_deadline();
    wall_clock();
    repeated_violation_and_eviction();
}
