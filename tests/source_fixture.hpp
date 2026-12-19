#pragma once

#include "dispatcher.hpp"

#include <cstdio>
#include <cstdlib>
#include <deque>
#include <optional>

#define CHECK(condition) do { if (!(condition)) { \
    std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #condition); \
    std::exit(EXIT_FAILURE); \
} } while (false)

namespace fixture {
using namespace peregon;
using namespace std::chrono_literals;

struct DirectSource final : InputSource {
    std::deque<Sample> queue;
    std::optional<Sample> current;
    InputTime openedAt() const override { return {}; }
    QueueState poll() const override
    {
        return queue.empty() ? QueueState::empty : QueueState::available;
    }
    ReadStatus take() override
    {
        CHECK(!queue.empty());
        current = queue.front();
        queue.pop_front();
        return ReadStatus::taken;
    }
    Sample decode() const override { return current.value(); }
};

inline void checkEvent(const Event &actual, const Event &expected)
{
    CHECK(actual.type == expected.type && actual.sequence == expected.sequence);
    CHECK(actual.session == expected.session && actual.run_id == expected.run_id);
    CHECK(actual.frame_number == expected.frame_number && actual.utc == expected.utc);
    if (const auto *loss = std::get_if<LossFacts>(&expected.facts)) {
        const auto *got = std::get_if<LossFacts>(&actual.facts);
        CHECK(got && got->age == loss->age && got->threshold == loss->threshold);
    } else {
        const auto &frame = std::get<FrameFacts>(expected.facts);
        const auto *got = std::get_if<FrameFacts>(&actual.facts);
        CHECK(got && got->speed_tenths_kmh == frame.speed_tenths_kmh);
        CHECK(got->speed_limit_kmh == frame.speed_limit_kmh && got->doors_open == frame.doors_open);
    }
}

} // namespace fixture
