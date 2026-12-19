#include "frame.h"

#include <algorithm>
#include <array>
#include <cstdio>

// Independent wire examples from the protocol, frame 42 at 0.0 and 46.7 km/h.
int main()
{
    std::array<uint8_t, 24> frame{
        0x50, 0x47, 0x01, 0x00, 0x00, 0x00, 0x00, 0x2a,
        0x00, 0x00, 0x00, 0x3c, 0xff, 0xe7, 0x01, 0xe0,
        0x0c, 0x1c, 0x03, 0x52, 0x00, 0x01, 0xd0, 0x22};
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
        }
    }
}
