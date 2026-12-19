#include "frame.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <vector>

namespace {

std::array<uint8_t, PG_FRAME_SIZE> reference_frame()
{
    return {0x50, 0x47, 0x01, 0x00, 0x00, 0x00, 0x00, 0x2a,
            0x00, 0x00, 0x00, 0x3c, 0xff, 0xe7, 0x01, 0xe0,
            0x0c, 0x1c, 0x03, 0x52, 0x00, 0x01, 0xd0, 0x22};
}

void write_crc(std::array<uint8_t, PG_FRAME_SIZE> &frame)
{
    std::uint16_t crc = 0xffff;
    for (std::size_t i = 0; i < PG_FRAME_SIZE - 2; ++i) {
        crc ^= static_cast<std::uint16_t>(frame[i] << 8);
        for (int bit = 0; bit < 8; ++bit) {
            crc = static_cast<std::uint16_t>((crc << 1) ^ ((crc & 0x8000) ? 0x1021 : 0));
        }
    }
    frame[22] = static_cast<std::uint8_t>(crc >> 8);
    frame[23] = static_cast<std::uint8_t>(crc);
}

void write_u16(std::array<uint8_t, PG_FRAME_SIZE> &frame, std::size_t offset,
               std::uint16_t value)
{
    frame[offset] = static_cast<std::uint8_t>(value >> 8);
    frame[offset + 1] = static_cast<std::uint8_t>(value);
}

bool expect_result(std::array<uint8_t, PG_FRAME_SIZE> frame, pg_decode_result expected)
{
    write_crc(frame);
    pg_frame decoded{};
    const auto actual = pg_decode_frame(frame.data(), frame.size(), &decoded);
    if (actual != expected) {
        std::fprintf(stderr, "Expected decode result %d, got %d\n", int(expected), int(actual));
        return false;
    }
    return true;
}

bool same_frame(const pg_frame &left, const pg_frame &right)
{
    return left.frame_number == right.frame_number
        && left.speed_tenths_kmh == right.speed_tenths_kmh
        && left.speed_limit_kmh == right.speed_limit_kmh
        && left.effort_percent == right.effort_percent
        && left.pressure_kpa == right.pressure_kpa
        && left.voltage_v == right.voltage_v
        && left.distance_m == right.distance_m
        && left.session == right.session
        && left.doors_open == right.doors_open;
}

} // namespace

// Independent wire examples from the protocol, frame 42 at 0.0 and 46.7 km/h.
int main()
{
    auto frame = reference_frame();
    if (pg_frame_crc_matches(nullptr, frame.size())) {
        std::fputs("Null frame accepted\n", stderr);
        return 1;
    }
    std::array<uint8_t, 536> buffer{};
    std::copy(frame.begin(), frame.end(), buffer.begin());
    for (size_t size : {0, 1, 23, 25, 280, 536}) {
        if (pg_frame_crc_matches(buffer.data(), size)) {
            std::fprintf(stderr, "Accepted length %zu\n", size);
            return 1;
        }
    }
    for (int example : {0, 1}) {
        if (example == 1) {
            frame[8] = 0x01;
            frame[9] = 0xd3;
            frame[22] = 0x9d;
        }
        if (!pg_frame_crc_matches(frame.data(), frame.size())) {
            std::fprintf(stderr, "Rejected reference frame %d\n", example);
            return 1;
        }
        for (size_t bit = 0; bit < 8 * frame.size(); ++bit) {
            auto corrupted = frame;
            corrupted[bit / 8] ^= static_cast<uint8_t>(1u << (bit % 8));
            if (pg_frame_crc_matches(corrupted.data(), corrupted.size())) {
                std::fprintf(stderr, "Accepted example %d with bit %zu flipped\n", example, bit);
                return 1;
            }
            const auto expected = bit < 16 ? PG_DECODE_SIGNATURE
                : bit < 24           ? PG_DECODE_VERSION
                : bit >= 25 && bit < 32 ? PG_DECODE_FLAGS
                                         : PG_DECODE_CRC;
            pg_frame ignored{};
            const auto actual = pg_decode_frame(corrupted.data(), corrupted.size(), &ignored);
            if (actual != expected) {
                std::fprintf(stderr,
                             "Wrong decode result %d for example %d with bit %zu flipped; expected %d\n",
                             int(actual), example, bit, int(expected));
                return 1;
            }
        }
    }

    std::vector<uint8_t> all_lengths(65507, 0);
    std::copy(frame.begin(), frame.end(), all_lengths.begin());
    pg_frame decoded{};
    for (std::size_t size = 0; size <= all_lengths.size(); ++size) {
        const auto result = pg_decode_frame(all_lengths.data(), size, &decoded);
        const auto expected = size == PG_FRAME_SIZE ? PG_DECODE_OK : PG_DECODE_LENGTH;
        if (result != expected) {
            std::fprintf(stderr, "Unexpected result %d for length %zu\n", int(result), size);
            return 1;
        }
    }

    frame = reference_frame();
    if (pg_decode_frame(frame.data(), frame.size(), &decoded) != PG_DECODE_OK
        || decoded.frame_number != 42 || decoded.session != 1
        || decoded.speed_tenths_kmh != 0 || decoded.speed_limit_kmh != 60
        || decoded.effort_percent != -25 || decoded.pressure_kpa != 480
        || decoded.voltage_v != 3100 || decoded.distance_m != 850
        || decoded.doors_open) {
        std::fputs("Reference frame decoded incorrectly\n", stderr);
        return 1;
    }
    frame[8] = 0x01;
    frame[9] = 0xd3;
    frame[22] = 0x9d;
    if (pg_decode_frame(frame.data(), frame.size(), &decoded) != PG_DECODE_OK
        || decoded.speed_tenths_kmh != 467) {
        std::fputs("Moving reference frame decoded incorrectly\n", stderr);
        return 1;
    }

    frame = reference_frame();
    frame[0] = 'X';
    if (!expect_result(frame, PG_DECODE_SIGNATURE)) return 1;
    frame = reference_frame();
    frame[2] = 2;
    if (!expect_result(frame, PG_DECODE_VERSION)) return 1;
    frame = reference_frame();
    frame[3] = 2;
    if (!expect_result(frame, PG_DECODE_FLAGS)) return 1;
    frame = reference_frame();
    frame[4] ^= 1;
    if (pg_decode_frame(frame.data(), frame.size(), &decoded) != PG_DECODE_CRC) return 1;

    const std::array<std::pair<std::size_t, std::array<uint8_t, 2>>, 9> ranges{{
        {8, {0x06, 0x41}}, {10, {0x00, 0x00}}, {10, {0x00, 0xa1}},
        {12, {0xff, 0x9b}}, {12, {0x00, 0x65}}, {14, {0x03, 0xe9}},
        {16, {0x13, 0x89}}, {20, {0x00, 0x00}}, {8, {0xff, 0xff}},
    }};
    for (const auto &[offset, bytes] : ranges) {
        frame = reference_frame();
        frame[offset] = bytes[0];
        frame[offset + 1] = bytes[1];
        if (!expect_result(frame, PG_DECODE_RANGE)) return 1;
    }

    frame = reference_frame();
    frame[0] = 'X';
    frame[2] = 2;
    frame[3] = 2;
    frame[22] ^= 1;
    if (pg_decode_frame(frame.data(), frame.size(), &decoded) != PG_DECODE_SIGNATURE) {
        std::fputs("Decode priority is wrong\n", stderr);
        return 1;
    }
    if (pg_decode_frame(frame.data(), frame.size() - 1, &decoded) != PG_DECODE_LENGTH) {
        std::fputs("Length did not take priority\n", stderr);
        return 1;
    }
    frame = reference_frame();
    frame[2] = 2;
    frame[3] = 2;
    write_crc(frame);
    if (pg_decode_frame(frame.data(), frame.size(), &decoded) != PG_DECODE_VERSION) {
        std::fputs("Version did not take priority\n", stderr);
        return 1;
    }
    frame = reference_frame();
    frame[3] = 2;
    frame[8] = 0xff;
    frame[9] = 0xff;
    write_crc(frame);
    if (pg_decode_frame(frame.data(), frame.size(), &decoded) != PG_DECODE_FLAGS) {
        std::fputs("Flags did not take priority\n", stderr);
        return 1;
    }
    frame = reference_frame();
    frame[8] = 0xff;
    frame[9] = 0xff;
    if (pg_decode_frame(frame.data(), frame.size(), &decoded) != PG_DECODE_CRC) {
        std::fputs("CRC did not take priority over range\n", stderr);
        return 1;
    }

    frame = reference_frame();
    write_u16(frame, 8, 1600);
    write_u16(frame, 10, 1);
    write_u16(frame, 12, static_cast<std::uint16_t>(-100));
    write_u16(frame, 14, 0);
    write_u16(frame, 16, 0);
    write_u16(frame, 18, 0);
    write_u16(frame, 20, 1);
    write_crc(frame);
    if (pg_decode_frame(frame.data(), frame.size(), &decoded) != PG_DECODE_OK
        || decoded.effort_percent != -100) {
        std::fputs("Minimum boundary frame was rejected\n", stderr);
        return 1;
    }
    frame[3] = 1;
    write_u16(frame, 8, 0);
    write_u16(frame, 10, 160);
    write_u16(frame, 12, 100);
    write_u16(frame, 14, 1000);
    write_u16(frame, 16, 5000);
    write_u16(frame, 18, 65535);
    write_u16(frame, 20, 65535);
    write_crc(frame);
    if (pg_decode_frame(frame.data(), frame.size(), &decoded) != PG_DECODE_OK
        || !decoded.doors_open || decoded.distance_m != 65535 || decoded.session != 65535) {
        std::fputs("Maximum boundary frame was rejected\n", stderr);
        return 1;
    }

    pg_frame sentinel{};
    sentinel.frame_number = 77;
    sentinel.speed_tenths_kmh = 88;
    sentinel.speed_limit_kmh = 99;
    sentinel.effort_percent = -11;
    sentinel.pressure_kpa = 222;
    sentinel.voltage_v = 333;
    sentinel.distance_m = 444;
    sentinel.session = 9;
    sentinel.doors_open = true;
    decoded = sentinel;
    frame[0] = 'X';
    if (pg_decode_frame(frame.data(), frame.size(), &decoded) == PG_DECODE_OK
        || !same_frame(decoded, sentinel)) {
        std::fputs("Rejected frame changed output\n", stderr);
        return 1;
    }
}
