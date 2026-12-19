#include "source_fixture.hpp"

namespace {
using namespace fixture;
using enum EventType;

constexpr TelemetryInput fixed{42, 1, 601, 60, 33, 512, 3000, 700, true};
using Counter = std::uint64_t RejectionCounters::*;

void probe(TelemetryInput invalid, Counter reason)
{
    DirectSource source;
    auto now = InputTime{};
    const RunId run{7};
    TripModel model(1, run, [&] {
        return UtcTime{} + std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch());
    });
    Dispatcher input(source, model, [&] { return now; });
    TripSnapshot expected{1, Connection::live, Alarm::inactive, Alarm::inactive,
                          41, 0ms, 420, 80, -25, 480, 3100, 850, false, 1, {}};
    InputStats stats{InputTime{}};
    std::deque<Event> events{{run, 1, 1, UtcTime{}, 41, connected, FrameFacts{420, 80, false}}};
    const auto check = [&] {
        CHECK(model.snapshot() == expected);
        CHECK(input.stats() == stats && model.lastAccepted() == stats.last_accepted);
        CHECK(model.journal().size() == events.size());
        for (std::size_t i = 0; i < events.size(); ++i)
            checkEvent(model.journal()[i], events[i]);
    };
    const auto send = [&](const TelemetryInput &value) {
        source.queue.emplace_back(value);
        CHECK(input.service(Trigger::ready) == Next::idle && source.queue.empty());
        check();
    };
    send({41, 1, 420, 80, -25, 480, 3100, 850, false});
    now = InputTime{} + 1499ms;
    expected.age = 1499ms;
    ++(expected.rejected.*reason);
    send(invalid);
    now += 1ms;
    RejectionCounters rejected{};
    rejected.*reason = 2;
    expected = {1, Connection::lost, Alarm::inactive, Alarm::inactive,
                41, 1500ms, {}, {}, {}, {}, {}, {}, {}, 1, rejected};
    events.push_front({run, 2, 1, UtcTime{} + 1500ms, 41, lost, LossFacts{1500ms, 1500ms}});
    send(invalid);
    now += 1ms;
    stats.last_accepted = now;
    expected = {1, Connection::live, Alarm::active, Alarm::active,
                42, 0ms, 601, 60, 33, 512, 3000, 700, true, 2, rejected};
    for (const auto type : {restored, doors_on, speed_on})
        events.push_front({run, events.size() + 1, 1, UtcTime{} + 1501ms, 42, type,
                           FrameFacts{601, 60, true}});
    send(fixed);
    input.stop();
    now += 2s;
    source.queue.emplace_back(fixed);
    for (const auto trigger : {Trigger::ready, Trigger::tick, Trigger::continuation}) {
        CHECK(input.service(trigger) == Next::idle && source.queue.size() == 1);
        check();
    }
}

template<class Field>
void missing(Field field)
{
    auto invalid = fixed;
    (invalid.*field).reset();
    probe(invalid, &RejectionCounters::length);
}

template<class Field, class Value>
void outside(Field field, Value value)
{
    auto invalid = fixed;
    invalid.*field = value;
    probe(invalid, &RejectionCounters::range);
}
} // namespace

int main()
{
    using T = TelemetryInput;
    missing(&T::frame_number);
    missing(&T::session);
    missing(&T::speed_tenths_kmh);
    missing(&T::speed_limit_kmh);
    missing(&T::effort_percent);
    missing(&T::pressure_kpa);
    missing(&T::voltage_v);
    missing(&T::distance_m);
    missing(&T::doors_open);
    outside(&T::frame_number, 1ULL << 32);
    outside(&T::session, 0);
    outside(&T::session, 65536);
    outside(&T::speed_tenths_kmh, 1601);
    outside(&T::speed_limit_kmh, 0);
    outside(&T::speed_limit_kmh, 161);
    outside(&T::effort_percent, -101);
    outside(&T::effort_percent, 101);
    outside(&T::pressure_kpa, 1001);
    outside(&T::voltage_v, 5001);
    outside(&T::distance_m, 65536);
    // Narrowing any of these values first would yield a valid field.
    outside(&T::frame_number, (1ULL << 32) + 42);
    outside(&T::session, 65537);
    outside(&T::speed_tenths_kmh, 65536);
    outside(&T::speed_limit_kmh, 65596);
    outside(&T::effort_percent, 65536);
    outside(&T::pressure_kpa, 65536);
    outside(&T::voltage_v, 65536);
    auto both = fixed;
    both.speed_tenths_kmh = 1601;
    both.doors_open.reset();
    probe(both, &RejectionCounters::length);
}
