#include "dispatcher.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <initializer_list>
#include <optional>
#include <utility>
#include <vector>

namespace {
using namespace peregon;
using namespace std::chrono_literals;
using enum EventType;

#define CHECK(condition) do { if (!(condition)) { \
    std::fprintf(stderr, "dispatcher_test.cpp:%d: %s\n", __LINE__, #condition); \
    std::exit(EXIT_FAILURE); \
} } while (false)

TelemetryInput frame(unsigned number, unsigned speed = 420, bool open = false)
{
    return {number, 1, speed, 60, -25, 480, 3100, 850, open};
}

struct ExpectedEvent {
    EventType type;
    unsigned number;
    std::chrono::milliseconds loss_age{};
};

struct Harness final : InputSource {
    mutable InputTime now{5s};
    std::chrono::milliseconds delay{};
    mutable std::chrono::milliseconds decode_delay{};
    mutable std::deque<Sample> queue;
    mutable std::deque<Sample> arrivals_during_decode;
    std::vector<InputTime> reads;
    mutable std::vector<Connection> before_decode;
    mutable std::chrono::milliseconds last_poll_delay{};
    mutable unsigned slow_empty{};
    std::chrono::milliseconds empty_delay{1500};
    bool arrives_during_poll{};
    mutable std::optional<Sample> current;
    mutable unsigned polls{}, decoded{};
    unsigned takes{};
    bool poll_error{}, fail_empty{};
    ReadStatus status = ReadStatus::taken;
    TripModel model{1, RunId{1}};
    Dispatcher dispatcher{*this, model, [this] { return now; }};
    const InputStats &stats = dispatcher.stats();
    const TripSnapshot &view = model.snapshot();

    InputTime openedAt() const override { return InputTime{5s}; }

    QueueState poll() const override
    {
        ++polls;
        if (poll_error || (fail_empty && queue.empty())) return QueueState::error;
        if (queue.size() == 1) now += std::exchange(last_poll_delay, 0ms);
        if (queue.empty() && slow_empty) {
            --slow_empty;
            now += empty_delay;
            if (arrives_during_poll) queue.push_back(frame(42));
            return QueueState::empty;
        }
        return queue.empty() ? QueueState::empty : QueueState::available;
    }

    ReadStatus take() override
    {
        CHECK(!queue.empty());
        ++takes;
        now += delay;
        reads.push_back(now);
        current.reset();
        if (status == ReadStatus::taken) current = queue.front();
        if (status != ReadStatus::error) queue.pop_front();
        return status;
    }

    Sample decode() const override
    {
        CHECK(current);
        ++decoded;
        before_decode.push_back(view.connection);
        now += std::exchange(decode_delay, 0ms);
        queue.insert(queue.end(), arrivals_during_decode.begin(), arrivals_during_decode.end());
        arrivals_during_decode.clear();
        const auto sample = *current;
        current.reset();
        return sample;
    }

    void accept(unsigned number, unsigned speed = 420, bool open = false)
    {
        queue.push_back(frame(number, speed, open));
        CHECK(dispatcher.service(Trigger::ready) == Next::idle);
        CHECK(view.frame_number == number && stats.last_accepted == now);
        CHECK(model.lastAccepted() == now && view.connection == Connection::live && view.age == 0ms);
        CHECK(view.speed_tenths_kmh == speed && view.doors_open == open);
        CHECK(view.speed_limit_kmh == 60 && view.effort_percent == -25 && view.pressure_kpa == 480);
        CHECK(view.voltage_v == 3100 && view.distance_m == 850);
    }

    void no_measurements() const
    {
        CHECK(!view.speed_tenths_kmh && !view.speed_limit_kmh && !view.effort_percent);
        CHECK(!view.pressure_kpa && !view.voltage_v && !view.distance_m && !view.doors_open);
    }

    void check_waiting() const
    {
        CHECK(view.connection == Connection::waiting && !view.frame_number && !view.age);
        CHECK(!view.accepted_frames && !stats.last_accepted && !model.lastAccepted());
        CHECK(view.doors_alarm == Alarm::inactive && view.speed_alarm == Alarm::inactive);
        CHECK(model.journal().empty());
        no_measurements();
    }

    void check_lost(unsigned number, std::chrono::milliseconds age) const
    {
        CHECK(view.connection == Connection::lost && view.frame_number == number && view.age == age);
        CHECK(stats.last_accepted == now - age && model.lastAccepted() == stats.last_accepted);
        no_measurements();
    }

    // Expectations are chronological, the journal is newest first.
    void events(std::initializer_list<ExpectedEvent> expected) const
    {
        const auto &journal = model.journal();
        CHECK(journal.size() == expected.size());
        unsigned sequence = 0;
        for (const auto &item : expected) {
            ++sequence;
            const auto &event = journal[journal.size() - sequence];
            CHECK(event.run_id == RunId{1} && event.session == 1 && event.sequence == sequence);
            CHECK(event.type == item.type && event.frame_number == item.number);
            if (item.type == lost) {
                const auto *facts = std::get_if<LossFacts>(&event.facts);
                CHECK(facts && facts->age == item.loss_age && facts->threshold == 1500ms);
            } else {
                CHECK(std::holds_alternative<FrameFacts>(event.facts));
            }
        }
    }

    void ticks_to_1490ms()
    {
        const auto start = now;
        for (auto age = 15ms; age <= 1490ms; age += 25ms) {
            now = start + age;
            CHECK(dispatcher.service(Trigger::tick) == Next::idle);
            CHECK(view.connection == Connection::live && view.age == age);
        }
        CHECK(view.age == 1490ms);
    }
};

void pause_boundary(std::chrono::milliseconds gap, bool during_take, Trigger first)
{
    Harness h;
    if (during_take) {
        h.accept(41);
        h.delay = gap;
    } else {
        h.now += gap;
    }
    const auto previous = h.stats.last_accepted;
    h.queue.push_back(frame(42, 0));
    CHECK(h.dispatcher.service(first) == Next::idle);
    CHECK(h.queue.empty());
    if (gap < 1500ms) {
        CHECK(h.view.frame_number == 42 && h.view.speed_tenths_kmh == 0);
        CHECK(h.stats.last_accepted == h.now && h.stats.discarded_pause == 0);
        CHECK(h.view.connection == Connection::live && h.view.age == 0ms);
        h.events({{connected, during_take ? 41u : 42u}});
    } else {
        CHECK(h.stats.discarded_pause == 1 && h.stats.last_accepted == previous);
        CHECK(h.decoded == unsigned(during_take) && h.view.accepted_frames == h.decoded);
        if (during_take) {
            h.check_lost(41, gap);
            h.events({{connected, 41}, {lost, 41, gap}});
        } else {
            h.check_waiting();
        }
    }
    h.delay = 0ms;
    CHECK(h.dispatcher.service(first == Trigger::tick ? Trigger::ready : Trigger::tick) == Next::idle);
    h.accept(43);
}

void fractional_pause()
{
    constexpr auto tick = InputTime::duration{1};
    for (auto offset : {-tick, 0 * tick, tick}) {
        Harness h;
        h.now += 500us;
        h.accept(41);
        const auto start = h.now;
        h.now += 1500ms + offset;
        h.queue.push_back(frame(42, 0));
        CHECK(h.dispatcher.service(Trigger::ready) == Next::idle && h.queue.empty());
        if (offset < 0ms) {
            CHECK(h.stats.discarded_pause == 0 && h.decoded == 2);
            CHECK(h.view.frame_number == 42 && h.view.speed_tenths_kmh == 0);
            CHECK(h.view.connection == Connection::live && h.stats.last_accepted == h.now);
            h.events({{connected, 41}});
        } else {
            CHECK(h.stats.discarded_pause == 1 && h.decoded == 1);
            CHECK(h.view.frame_number == 41 && h.view.age == 1500ms);
            CHECK(h.view.connection == Connection::lost && h.stats.last_accepted == start);
            h.no_measurements();
            h.events({{connected, 41}, {lost, 41, 1500ms}});
        }
        h.now += tick;
        h.accept(43);
    }
}

void paused_delivery(Trigger first, bool initially_live, bool external)
{
    Harness h;
    if (initially_live) h.accept(41);
    h.now += 100ms;
    h.queue.push_back(frame(initially_live ? 42 : 0, 0));
    h.now += 2000ms;
    if (external) h.model.advance(h.now);
    for (auto trigger : {first, first == Trigger::tick ? Trigger::ready : Trigger::tick}) {
        CHECK(h.dispatcher.service(trigger) == Next::idle);
        CHECK(h.stats.discarded_pause == 1 && h.queue.empty() && h.decoded == unsigned(initially_live));
        if (initially_live) {
            h.check_lost(41, 2100ms);
            h.events({{connected, 41}, {lost, 41, 2100ms}});
        } else {
            h.check_waiting();
        }
    }
    if (initially_live) {
        h.accept(43);
        h.events({{connected, 41}, {lost, 41, 2100ms}, {restored, 43}});
    } else {
        h.accept(1, 0);
        h.events({{connected, 1}});
    }
}

void batches(unsigned count, bool bad_crc = false)
{
    Harness h;
    h.accept(41);
    h.now += 250ms;
    for (unsigned i = 1; i <= count; ++i) h.queue.push_back(frame(41 + i, 420, i == count));
    if (bad_crc) h.queue[31] = InputFailure::crc;
    for (unsigned done = 0; done < count;) {
        const auto trigger = done ? Trigger::continuation : Trigger::ready;
        done = std::min(count, done + 32);
        CHECK(h.dispatcher.service(trigger) == (done == count ? Next::idle : Next::more));
        CHECK(h.queue.size() == count - done && h.decoded == done + 1);
        CHECK(h.view.frame_number == 41 + done - (bad_crc && done == 32));
        CHECK(h.view.accepted_frames == done + 1 - bad_crc && h.view.rejected.crc == bad_crc);
        CHECK(h.stats.discarded_pause == 0 && h.stats.discarded_error == 0);
        CHECK(h.view.doors_alarm == (done == count ? Alarm::active : Alarm::inactive));
        if (done < count) h.events({{connected, 41}});
    }
    h.events({{connected, 41}, {doors_on, 41 + count}});
}

void delayed_batch_probe()
{
    Harness h;
    h.accept(41);
    for (unsigned i = 42; i <= 74; ++i) h.queue.push_back(frame(i));
    h.last_poll_delay = 1500ms;
    CHECK(h.dispatcher.service(Trigger::ready) == Next::more);
    CHECK(h.queue.size() == 1 && h.decoded == 33 && h.stats.discarded_pause == 0);
    h.check_lost(73, 1500ms);
    CHECK(h.dispatcher.service(Trigger::continuation) == Next::idle);
    CHECK(h.queue.empty() && h.decoded == 33 && h.stats.discarded_pause == 1);
    h.check_lost(73, 1500ms);
    h.accept(75);
    h.events({{connected, 41}, {lost, 73, 1500ms}, {restored, 75}});
}

void empty_after_pause()
{
    Harness h;
    h.accept(41);
    h.now += 2100ms;
    CHECK(h.dispatcher.service(Trigger::tick) == Next::idle);
    CHECK(h.stats.discarded_pause == 0 && h.polls == 3);
    h.check_lost(41, 2100ms);
    h.accept(42);
    CHECK(h.view.accepted_frames == 2);
    h.events({{connected, 41}, {lost, 41, 2100ms}, {restored, 42}});
}

void delayed_decode(std::chrono::milliseconds gap, bool waiting)
{
    Harness h;
    h.accept(41);
    h.now += 100ms;
    const auto read_at = h.now;
    h.decode_delay = gap;
    h.queue.push_back(frame(42, 0));
    if (waiting && gap < 1500ms) {
        h.arrivals_during_decode.push_back(frame(43));
        CHECK(h.dispatcher.service(Trigger::ready) == Next::idle);
        CHECK(h.stats.discarded_pause == 0 && h.decoded == 3 && h.view.accepted_frames == 3);
        CHECK(h.stats.last_accepted == read_at + gap && h.view.frame_number == 43 && h.view.age == 0ms);
        h.events({{connected, 41}});
        return;
    }
    if (waiting) {
        for (unsigned i = 43; i <= 75; ++i) h.arrivals_during_decode.push_back(frame(i));
        CHECK(h.dispatcher.service(Trigger::ready) == Next::more);
        CHECK(h.stats.discarded_pause == 31 && h.queue.size() == 2);
        h.check_lost(42, gap);
        CHECK(h.dispatcher.service(Trigger::continuation) == Next::idle);
    } else {
        CHECK(h.dispatcher.service(Trigger::ready) == Next::idle);
    }
    CHECK(h.stats.last_accepted == read_at && h.reads.at(1) == read_at && h.now == read_at + gap);
    CHECK(h.view.frame_number == 42 && h.view.age == gap && h.view.accepted_frames == 2);
    CHECK(h.stats.discarded_pause == (waiting ? 33 : 0) && h.decoded == 2 && h.queue.empty());
    if (gap < 1500ms) {
        CHECK(h.view.connection == Connection::live && h.view.speed_tenths_kmh == 0);
        h.events({{connected, 41}});
        h.now += 1ms;
        CHECK(h.dispatcher.service(Trigger::tick) == Next::idle);
    }
    const auto age = std::max(gap, 1500ms);
    h.check_lost(42, age);
    const unsigned next = waiting ? 76 : 43;
    h.accept(next);
    h.events({{connected, 41}, {lost, 42, age}, {restored, next}});
}

void delayed_rejection(std::chrono::milliseconds age)
{
    Harness h;
    h.accept(41);
    h.now += 100ms;
    h.decode_delay = age - 100ms;
    h.queue.push_back(InputFailure::crc);
    CHECK(h.dispatcher.service(Trigger::ready) == Next::idle);
    CHECK(h.view.rejected.crc == 1 && h.view.accepted_frames == 1 && h.view.age == age);
    CHECK(h.stats.last_accepted == h.openedAt() && h.stats.discarded_pause == 0);
    if (age < 1500ms) {
        CHECK(h.view.connection == Connection::live && h.view.speed_tenths_kmh == 420);
        h.events({{connected, 41}});
    } else {
        h.check_lost(41, age);
        h.events({{connected, 41}, {lost, 41, age}});
    }
    h.accept(42, 0);
}

void delayed_alarm_frame(bool first)
{
    Harness h;
    if (!first) {
        h.accept(41);
        for (auto t = 25ms; t < 1500ms; t += 25ms) {
            h.now += 25ms;
            CHECK(h.dispatcher.service(Trigger::tick) == Next::idle);
        }
        h.now += 25ms;
    }
    const auto read_at = h.now;
    h.decode_delay = 1500ms;
    h.queue.push_back(frame(42, 601, true));
    CHECK(h.dispatcher.service(Trigger::ready) == Next::idle);
    CHECK(h.before_decode.size() == (first ? 1 : 2));
    CHECK(h.before_decode.back() == (first ? Connection::waiting : Connection::lost));
    CHECK(h.view.accepted_frames == (first ? 1 : 2) && h.stats.last_accepted == read_at);
    h.check_lost(42, 1500ms);
    CHECK(h.view.speed_alarm == Alarm::unconfirmed && h.view.doors_alarm == Alarm::unconfirmed);
    if (first) {
        h.events({{connected, 42}, {doors_on, 42}, {speed_on, 42}, {lost, 42, 1500ms}});
    } else {
        h.events({{connected, 41}, {lost, 41, 1500ms}, {restored, 42}, {doors_on, 42},
                  {speed_on, 42}, {lost, 42, 1500ms}});
    }
    for (unsigned i = 1; i <= 3; ++i) {
        const auto &facts = std::get<FrameFacts>(h.model.journal()[i].facts);
        CHECK(facts.speed_tenths_kmh == 601 && facts.speed_limit_kmh == 60 && facts.doors_open);
    }
}

void delayed_empty()
{
    for (auto gap : {1499ms, 1500ms, 2100ms}) {
        for (bool arrives : {false, true}) {
            Harness h;
            h.accept(41);
            const auto start = h.now;
            h.slow_empty = 1;
            h.empty_delay = gap;
            h.arrives_during_poll = arrives;
            CHECK(h.dispatcher.service(Trigger::tick) == Next::idle);
            CHECK(h.stats.discarded_pause == (arrives && gap >= 1500ms));
            CHECK(h.decoded == 1 && h.stats.last_accepted == start);
            if (gap >= 1500ms) {
                h.check_lost(41, gap);
                h.events({{connected, 41}, {lost, 41, gap}});
            } else {
                CHECK(h.view.connection == Connection::live && h.view.age == gap);
                h.events({{connected, 41}});
            }
            h.now += 1ms;
            if (arrives && gap < 1500ms) {
                CHECK(h.queue.size() == 1);
                CHECK(h.dispatcher.service(Trigger::ready) == Next::idle);
                CHECK(h.view.frame_number == 42 && h.stats.last_accepted == h.now);
            }
            CHECK(h.queue.empty());
            h.accept(43);
        }
    }
    Harness h;
    h.slow_empty = 2;
    CHECK(h.dispatcher.service(Trigger::tick) == Next::more);
    CHECK(h.polls == 2 && h.slow_empty == 0);
    h.queue.push_back(frame(42));
    CHECK(h.dispatcher.service(Trigger::continuation) == Next::idle);
    CHECK(h.decoded == 0 && h.stats.discarded_pause == 1);
    h.accept(43);
}

void failure_categories()
{
    for (auto reason : {InputFailure::length, InputFailure::signature, InputFailure::version,
                        InputFailure::flags, InputFailure::crc, InputFailure::range}) {
        Harness h;
        h.accept(41);
        const auto start = h.now;
        h.now += 100ms;
        h.queue.push_back(reason);
        CHECK(h.dispatcher.service(Trigger::ready) == Next::idle);
        CHECK(h.view.frame_number == 41 && h.view.accepted_frames == 1);
        CHECK(h.stats.last_accepted == start && !h.stats.fault && !h.stats.failures);
        const auto &r = h.view.rejected;
        CHECK(r.length == (reason == InputFailure::length));
        CHECK(r.signature == (reason == InputFailure::signature));
        CHECK(r.version == (reason == InputFailure::version));
        CHECK(r.flags == (reason == InputFailure::flags));
        CHECK(r.crc == (reason == InputFailure::crc));
        CHECK(r.range == (reason == InputFailure::range));
        CHECK(!r.duplicate && !r.session && !r.old_or_ambiguous);
        h.now += 100ms;
        h.accept(42);
    }
}

void rejected_samples()
{
    Harness h;
    h.accept(41);
    const auto start = h.now;
    auto foreign = frame(42, 0);
    foreign.session = 2;
    auto invalid = frame(42, 0);
    invalid.distance_m.reset();
    for (const auto &input : {frame(40, 0), frame(41u + 0x80000000u, 0),
                              frame(41, 0), foreign, invalid, frame(42, 1601)}) {
        h.now += 100ms;
        h.queue.push_back(input);
        CHECK(h.dispatcher.service(Trigger::ready) == Next::idle);
        CHECK(h.view.accepted_frames == 1 && h.stats.last_accepted == start);
        CHECK(h.view.frame_number == 41 && h.view.speed_tenths_kmh == 420);
    }
    const auto &r = h.view.rejected;
    CHECK(r.old_or_ambiguous == 2 && r.duplicate == 1 && r.session == 1);
    CHECK(r.length == 1 && r.range == 1);
    h.now += 100ms;
    h.accept(42);
}

void mixed_rejections()
{
    Harness h;
    h.accept(41);
    const auto start = h.now;
    h.now += 100ms;
    h.queue = {InputFailure::length, InputFailure::crc, frame(41)};
    CHECK(h.dispatcher.service(Trigger::ready) == Next::idle);
    CHECK(h.view.frame_number == 41 && h.view.speed_tenths_kmh == 420);
    CHECK(h.view.rejected.length == 1 && h.view.rejected.crc == 1 && h.view.rejected.duplicate == 1);
    CHECK(h.stats.last_accepted == start && !h.stats.fault && h.stats.failures == 0);
    h.accept(42, 0);
    h.events({{connected, 41}});
}

void correction(std::chrono::milliseconds second_read)
{
    Harness h;
    h.accept(41);
    const auto start = h.now;
    h.ticks_to_1490ms();
    h.delay = second_read - 1499ms;
    h.now = start + 1499ms - h.delay;
    h.queue = {InputFailure::crc, frame(42, 0)};
    CHECK(h.dispatcher.service(Trigger::ready) == Next::idle);
    CHECK(h.reads.size() == 3 && h.reads[1] == start + 1499ms && h.reads[2] == start + second_read);
    CHECK(h.before_decode.size() == 3 && h.before_decode[1] == Connection::live);
    CHECK(h.before_decode[2] == (second_read < 1500ms ? Connection::live : Connection::lost));
    CHECK(h.view.accepted_frames == 2 && h.view.frame_number == 42);
    CHECK(h.view.speed_tenths_kmh == 0 && h.view.rejected.crc == 1);
    CHECK(h.stats.last_accepted == start + second_read && h.view.age == 0ms);
    CHECK(h.view.connection == Connection::live && h.stats.discarded_pause == 0);
    if (second_read < 1500ms)
        h.events({{connected, 41}});
    else
        h.events({{connected, 41}, {lost, 41, second_read}, {restored, 42}});
    const auto count = h.model.journal().size();
    h.now = start + 1515ms;
    CHECK(h.dispatcher.service(Trigger::tick) == Next::idle);
    CHECK(h.view.age == 1515ms - second_read && h.view.connection == Connection::live);
    CHECK(h.model.journal().size() == count);
}

void between_ticks()
{
    Harness h;
    h.accept(41);
    const auto start = h.now;
    h.ticks_to_1490ms();
    h.now = start + 1505ms;
    h.model.advance(h.now);
    h.check_lost(41, 1505ms);
    h.events({{connected, 41}, {lost, 41, 1505ms}});
    h.now = start + 1515ms;
    CHECK(h.dispatcher.service(Trigger::tick) == Next::idle);
    h.check_lost(41, 1515ms);
    h.events({{connected, 41}, {lost, 41, 1505ms}});
}

void queued_rejections()
{
    Harness h;
    h.accept(UINT32_MAX, 601, true);
    CHECK(h.view.doors_alarm == Alarm::active && h.view.speed_alarm == Alarm::active);
    h.now += 1499ms;
    CHECK(h.dispatcher.service(Trigger::tick) == Next::idle);
    CHECK(h.view.connection == Connection::live && h.view.age == 1499ms);
    h.now += 1ms;
    h.queue.push_back(InputFailure::crc);
    CHECK(h.dispatcher.service(Trigger::ready) == Next::idle);
    h.check_lost(UINT32_MAX, 1500ms);
    CHECK(h.view.rejected.crc == 1);
    h.now += 200ms;
    h.queue = {frame(UINT32_MAX, 0), frame(UINT32_MAX - 1, 0), frame(0x7fffffffu, 0)};
    CHECK(h.dispatcher.service(Trigger::ready) == Next::idle);
    CHECK(h.view.rejected.duplicate == 1 && h.view.rejected.old_or_ambiguous == 2);
    CHECK(h.view.accepted_frames == 1 && h.stats.discarded_pause == 0);
    h.check_lost(UINT32_MAX, 1700ms);
    CHECK(h.view.doors_alarm == Alarm::unconfirmed && h.view.speed_alarm == Alarm::unconfirmed);
    h.accept(0, 590);
    CHECK(h.view.doors_alarm == Alarm::inactive && h.view.speed_alarm == Alarm::inactive);
    h.events({{connected, UINT32_MAX}, {doors_on, UINT32_MAX}, {speed_on, UINT32_MAX},
              {lost, UINT32_MAX, 1500ms}, {restored, 0}, {doors_off, 0}, {speed_off, 0}});
}

void two_frames(unsigned final_speed)
{
    Harness h;
    h.accept(40, 590);
    h.now += 250ms;
    h.queue = {frame(41, 610, true), frame(42, final_speed)};
    CHECK(h.dispatcher.service(Trigger::ready) == Next::idle);
    CHECK(h.view.accepted_frames == 3 && h.view.frame_number == 42);
    CHECK(h.view.doors_alarm == Alarm::inactive && h.view.speed_tenths_kmh == final_speed);
    if (final_speed == 590) {
        CHECK(h.view.speed_alarm == Alarm::inactive);
        h.events({{connected, 40}, {doors_on, 41}, {speed_on, 41}, {doors_off, 42}, {speed_off, 42}});
    } else {
        CHECK(h.view.speed_alarm == Alarm::active);
        h.events({{connected, 40}, {doors_on, 41}, {speed_on, 41}, {doors_off, 42}});
    }
}

void failure(bool paused, ReadStatus status)
{
    Harness h;
    h.accept(41);
    const auto start = h.now;
    h.now += paused ? 1500ms : 100ms;
    for (unsigned n = 42; n <= 74; ++n) h.queue.push_back(frame(n, 0));
    if (paused) {
        CHECK(h.dispatcher.service(Trigger::tick) == Next::more);
        CHECK(h.stats.discarded_pause == 32 && h.queue.size() == 1 && h.decoded == 1);
        h.check_lost(41, 1500ms);
        h.events({{connected, 41}, {lost, 41, 1500ms}});
    }
    h.status = status;
    h.poll_error = status == ReadStatus::taken;
    const bool removed = status == ReadStatus::error_after_take;
    CHECK(h.dispatcher.service(paused ? Trigger::continuation : Trigger::ready) == Next::retry);
    CHECK(h.stats.fault && h.stats.failures == 1 && h.decoded == 1);
    CHECK(h.queue.size() == (paused ? 1u : 33u) - removed);
    CHECK(h.stats.discarded_pause == (paused ? 32u + removed : 0u));
    CHECK(h.stats.discarded_error == (!paused && removed));
    if (!paused) {
        CHECK(h.view.connection == Connection::live && h.view.age == 100ms);
        CHECK(h.view.speed_tenths_kmh == 420);
        h.events({{connected, 41}});
    }
    const auto polls = h.polls, takes = h.takes;
    CHECK(h.dispatcher.service(Trigger::ready) == Next::retry);
    CHECK(h.dispatcher.service(Trigger::continuation) == Next::retry);
    CHECK(h.polls == polls && h.takes == takes && h.stats.failures == 1);
    h.now += 25ms;
    h.poll_error = true;
    CHECK(h.dispatcher.service(Trigger::tick) == Next::retry);
    CHECK(h.stats.failures == 2 && h.stats.fault && h.takes == takes);
    h.now += paused ? 25ms : 1500ms;
    h.poll_error = false;
    h.status = ReadStatus::taken;
    if (!paused && !removed) {
        CHECK(h.dispatcher.service(Trigger::tick) == Next::more);
        CHECK(h.stats.fault && h.stats.discarded_error == 32 && h.queue.size() == 1);
        CHECK(h.dispatcher.service(Trigger::continuation) == Next::idle);
    } else {
        CHECK(h.dispatcher.service(Trigger::tick) == Next::idle);
    }
    CHECK(h.queue.empty() && !h.stats.fault && h.stats.failures == 2);
    CHECK(h.stats.discarded_pause == (paused ? 33 : 0));
    CHECK(h.stats.discarded_error == (paused ? 0 : 33));
    CHECK(h.view.frame_number == 41 && h.view.accepted_frames == 1 && h.decoded == 1);
    CHECK(h.stats.last_accepted == start);
    h.check_lost(41, paused ? 1550ms : 1625ms);
    CHECK(h.view.doors_alarm == Alarm::inactive && h.view.speed_alarm == Alarm::inactive);
    const auto &r = h.view.rejected;
    CHECK(!r.length && !r.signature && !r.version && !r.flags && !r.crc && !r.range);
    CHECK(!r.session && !r.duplicate && !r.old_or_ambiguous);
    h.accept(75);
    CHECK(h.stats.failures == 2 && h.stats.discarded_pause + h.stats.discarded_error == 33);
    h.events({{connected, 41}, {lost, 41, paused ? 1500ms : 1625ms}, {restored, 75}});
}

void sustained_failure(bool initially_live)
{
    Harness h;
    if (initially_live) h.accept(41, 601, true);
    h.poll_error = true;
    h.queue.push_back(frame(42, 0));
    for (unsigned i = 1; i <= 61; ++i) {
        h.now += 25ms;
        CHECK(h.dispatcher.service(Trigger::tick) == Next::retry);
        CHECK(h.dispatcher.service(Trigger::ready) == Next::retry);
        CHECK(h.stats.fault && h.stats.failures == i && h.queue.size() == 1);
        if (!initially_live) {
            h.check_waiting();
        } else if (i < 60) {
            CHECK(h.view.connection == Connection::live && h.view.age == i * 25ms);
            CHECK(h.view.speed_alarm == Alarm::active && h.view.doors_alarm == Alarm::active);
        } else {
            h.check_lost(41, i * 25ms);
            CHECK(h.view.speed_alarm == Alarm::unconfirmed && h.view.doors_alarm == Alarm::unconfirmed);
        }
    }
    h.poll_error = false;
    h.now += 25ms;
    CHECK(h.dispatcher.service(Trigger::tick) == Next::idle);
    CHECK(!h.stats.fault && h.stats.discarded_error == 1 && !h.stats.discarded_pause);
    if (initially_live) {
        h.check_lost(41, 1550ms);
        h.accept(43, 600, true);
        CHECK(h.view.doors_alarm == Alarm::active && h.view.speed_alarm == Alarm::active);
        h.events({{connected, 41}, {doors_on, 41}, {speed_on, 41}, {lost, 41, 1500ms}, {restored, 43}});
    } else {
        h.check_waiting();
        h.accept(43);
        h.events({{connected, 43}});
    }
    h.dispatcher.stop();
    h.now += 2100ms;
    const auto count = h.model.journal().size();
    CHECK(h.dispatcher.service(Trigger::tick) == Next::idle);
    CHECK(h.view.connection == Connection::live && h.view.age == 0ms && h.model.journal().size() == count);
}

void unconfirmed_empty_and_stop()
{
    Harness h;
    h.fail_empty = true;
    CHECK(h.dispatcher.service(Trigger::ready) == Next::retry);
    h.queue.push_back(InputFailure::length);
    h.now += 25ms;
    CHECK(h.dispatcher.service(Trigger::tick) == Next::retry);
    CHECK(h.stats.discarded_error == 1 && h.stats.failures == 2 && h.stats.fault);
    CHECK(h.decoded == 0 && h.view.rejected.length == 0 && !h.stats.last_accepted);
    h.dispatcher.stop();
    const auto polls = h.polls;
    h.fail_empty = false;
    h.queue.push_back(frame(1));
    for (auto trigger : {Trigger::ready, Trigger::continuation, Trigger::tick})
        CHECK(h.dispatcher.service(trigger) == Next::idle);
    CHECK(h.polls == polls && h.queue.size() == 1 && !h.view.frame_number);
    h.check_waiting();
}
} // namespace

int main()
{
    fractional_pause();
    for (auto gap : {1499ms, 1500ms}) {
        pause_boundary(gap, false, Trigger::ready);
        pause_boundary(gap, true, Trigger::ready);
    }
    for (auto gap : {1499ms, 1500ms, 2100ms}) {
        delayed_decode(gap, false);
        delayed_decode(gap, true);
        delayed_rejection(gap);
    }
    for (auto first : {Trigger::ready, Trigger::tick}) {
        paused_delivery(first, false, false);
        paused_delivery(first, true, false);
        paused_delivery(first, true, true);
    }
    delayed_alarm_frame(false);
    delayed_alarm_frame(true);
    pause_boundary(1500ms, false, Trigger::tick);
    for (auto count : {32u, 33u, 65u}) batches(count);
    batches(33, true);
    delayed_batch_probe();
    empty_after_pause();
    delayed_empty();
    failure_categories();
    rejected_samples();
    mixed_rejections();
    for (auto age : {1499ms, 1500ms, 1501ms}) correction(age);
    between_ticks();
    queued_rejections();
    two_frames(590);
    two_frames(600);
    sustained_failure(false);
    sustained_failure(true);
    for (bool paused : {false, true})
        for (auto status : {ReadStatus::taken, ReadStatus::error, ReadStatus::error_after_take})
            failure(paused, status);
    unconfirmed_empty_and_stop();
}
