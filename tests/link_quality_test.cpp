#include "frame.h"
#include "trip.hpp"
#include <array>
#include <chrono>
#include <gtest/gtest.h>
#include <limits>

namespace {
using namespace peregon;
using namespace std::chrono_literals;

class Packet : public testing::TestWithParam<int> {
  protected:
    std::array<uint8_t, 25> bytes{0x50, 0x47, 1,    0,  0,  0, 0,  42, 0, 0,    0,    60, 0xff,
                                  0xe7, 1,    0xe0, 12, 28, 3, 82, 0,  1, 0xd0, 0x22, 0};
    pg_frame out{};
};
TEST_P(Packet, RequiresWholeDatagram) {
    int size = GetParam();
    EXPECT_EQ(pg_decode_frame(bytes.data(), size, &out),
              size == 24 ? PG_DECODE_OK : PG_DECODE_LENGTH);
    if (size == 24) {
        EXPECT_EQ(out.frame_number, 42u);
        EXPECT_EQ(out.session, 1);
        EXPECT_EQ(out.effort_percent, -25);
        bytes[8] ^= 1;
        EXPECT_EQ(pg_decode_frame(bytes.data(), 24, &out), PG_DECODE_CRC);
    }
}
INSTANTIATE_TEST_SUITE_P(Wire, Packet, testing::Values(0, 1, 22, 23, 24, 25));

class Trip : public testing::Test {
  protected:
    TripModel model{1, RunId{}};
    const LinkQuality &q = model.quality();
    IngestResult send(uint32_t n, std::chrono::milliseconds at, uint16_t session = 1) {
        return model.ingest({n, session, 400, 60, 0, 480, 3100, 100, false}, InputTime{} + at);
    }
};
TEST_F(Trip, OnlyAcceptedPairsAdvanceTheBaseline) {
    EXPECT_EQ(q, LinkQuality{});
    ASSERT_EQ(send(0xfffffffe, 0ms), IngestResult::accepted);
    EXPECT_EQ(q, LinkQuality{});
    EXPECT_EQ(send(0xfffffffe, 5ms), IngestResult::duplicate);
    EXPECT_EQ(send(0xfffffffd, 7ms), IngestResult::old_or_ambiguous);
    EXPECT_EQ(send(0x7ffffffe, 8ms), IngestResult::old_or_ambiguous);
    EXPECT_EQ(send(0, 9ms, 2), IngestResult::session);
    EXPECT_EQ(model.reject(InputFailure::crc, InputTime{} + 50ms), IngestResult::crc);
    EXPECT_EQ(q, LinkQuality{});
    ASSERT_EQ(send(1, 75ms), IngestResult::accepted);
    EXPECT_EQ(q.gaps, 2);
    EXPECT_EQ(q.intervals, 1u);
    EXPECT_EQ(q.last_ms, 75);
    TripModel restarted{2, RunId{1}};
    ASSERT_EQ(restarted.ingest({0, 2, 0, 60, 0, 480, 3100, 100, false}, InputTime{}),
              IngestResult::accepted);
    EXPECT_EQ(restarted.quality(), LinkQuality{});
}
TEST_F(Trip, WrapHasNoGapAndZeroIsAnInterval) {
    ASSERT_EQ(send(UINT32_MAX, 0ms), IngestResult::accepted);
    ASSERT_EQ(send(0, 0ms), IngestResult::accepted);
    EXPECT_EQ(q.gaps, 0);
    EXPECT_EQ(q.min_ms, 0);
    EXPECT_EQ(q.max_ms, 0);
    EXPECT_EQ(q.last_ms, 0);
    EXPECT_EQ(q.recent_ms, std::vector<int64_t>{0});
}
TEST_F(Trip, WideTotalsAndSaturation) {
    for (uint32_t n : {0u, 0x7fffffffu, 0xfffffffeu, 0x7ffffffdu})
        ASSERT_EQ(send(n, 0ms), IngestResult::accepted);
    EXPECT_EQ(q.gaps, 6442450938LL);
    EXPECT_FALSE(q.gaps_saturated);
    LinkQuality limit;
    limit.gaps = INT64_MAX - 2;
    limit.addGaps(2);
    EXPECT_EQ(limit.gaps, INT64_MAX);
    EXPECT_FALSE(limit.gaps_saturated);
    limit.addGaps(1);
    limit.addGaps(0);
    EXPECT_TRUE(limit.gaps_saturated);
    EXPECT_EQ(limit.gaps, INT64_MAX);
}
TEST_F(Trip, WindowEvictionPreservesRunExtrema) {
    ASSERT_EQ(send(0, 0ms), IngestResult::accepted);
    auto time = 99ms;
    ASSERT_EQ(send(1, time), IngestResult::accepted);
    std::vector<int64_t> expected;
    for (int i = 1; i <= 32; ++i) {
        time += std::chrono::milliseconds{i};
        ASSERT_EQ(send(i + 1, time), IngestResult::accepted);
        expected.push_back(i);
    }
    EXPECT_EQ(q.intervals, 33u);
    EXPECT_EQ(q.min_ms, 1);
    EXPECT_EQ(q.max_ms, 99);
    EXPECT_EQ(q.last_ms, 32);
    EXPECT_EQ(q.recent_ms, expected);
}
TEST_F(Trip, RejectedPacketMayTriggerTimeoutButCannotRecover) {
    ASSERT_EQ(send(41, 0ms), IngestResult::accepted);
    EXPECT_EQ(model.reject(InputFailure::crc, InputTime{} + 1500ms), IngestResult::crc);
    EXPECT_EQ(q.outages, 1u);
    EXPECT_EQ(q.last_lost_frame, 41u);
    EXPECT_FALSE(q.last_outage_ms);
    const auto &events = model.journal();
    ASSERT_EQ(events.size(), 2u);
    EXPECT_EQ(events[0].type, EventType::lost);
    EXPECT_EQ(events[0].frame_number, 41u);
    EXPECT_EQ(events[1].type, EventType::connected);
    EXPECT_EQ(events[1].frame_number, 41u);
    model.advance(InputTime{} + 1600ms);
    ASSERT_EQ(events.size(), 2u);
    EXPECT_EQ(events.front().sequence, 2u);
    ASSERT_EQ(send(42, 1800ms), IngestResult::accepted);
    EXPECT_EQ(q.outages, 1u);
    EXPECT_EQ(q.recoveries, 1u);
    EXPECT_EQ(q.last_outage_ms, 300);
    EXPECT_EQ(q.last_restored_frame, 42u);
    ASSERT_EQ(events.size(), 3u);
    EXPECT_EQ(events[0].type, EventType::restored);
    EXPECT_EQ(events[0].frame_number, 42u);
    model.advance(InputTime{} + 3300ms);
    ASSERT_EQ(events.size(), 4u);
    EXPECT_EQ(events[0].type, EventType::lost);
    EXPECT_EQ(events[0].frame_number, 42u);
    model.advance(InputTime{} + 3400ms);
    ASSERT_EQ(events.size(), 4u);
    EXPECT_EQ(events.front().sequence, 4u);
    EXPECT_EQ(q.last_restored_frame, 42u);
    EXPECT_EQ(q.outages, 2u);
    EXPECT_EQ(q.recoveries, 1u);
    EXPECT_EQ(q.last_outage_ms, 300);
    EXPECT_EQ(q.last_lost_frame, 42u);
}
class Deadline : public Trip, public testing::WithParamInterface<int> {};
TEST_P(Deadline, TimeoutPrecedesAdmission) {
    auto ms = GetParam();
    ASSERT_EQ(send(5, 0ms), IngestResult::accepted);
    ASSERT_EQ(send(7, std::chrono::milliseconds{ms}), IngestResult::accepted);
    EXPECT_EQ(q.outages, ms >= 1500 ? 1u : 0u);
    EXPECT_EQ(q.recoveries, q.outages);
    EXPECT_EQ(q.gaps, 1);
    EXPECT_EQ(q.max_ms, ms);
    if (ms >= 1500) {
        ASSERT_EQ(model.journal().size(), 3u);
        EXPECT_EQ(model.journal()[0].type, EventType::restored);
        EXPECT_EQ(model.journal()[1].type, EventType::lost);
        EXPECT_EQ(q.last_outage_ms, ms - 1500);
        EXPECT_EQ(q.last_lost_frame, 5u);
        EXPECT_EQ(q.last_restored_frame, 7u);
    } else {
        EXPECT_EQ(model.journal().size(), 1u);
        EXPECT_FALSE(q.last_outage_ms);
    }
}
INSTANTIATE_TEST_SUITE_P(Edge, Deadline, testing::Values(1499, 1500, 1501));
} // namespace
