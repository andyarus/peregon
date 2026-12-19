#include "frame.h"

bool pg_frame_crc_matches(const uint8_t *data, size_t size)
{
    if (data == NULL || size != PG_FRAME_SIZE) {
        return false;
    }

    /* CRC-16/CCITT-FALSE over all bytes preceding the big-endian checksum. */
    uint16_t crc = 0xffff;
    for (size_t i = 0; i < PG_FRAME_SIZE - 2; ++i) {
        crc ^= (uint16_t)(data[i] << 8);
        for (int bit = 0; bit < 8; ++bit) {
            crc = (uint16_t)((crc << 1) ^ ((crc & 0x8000) ? 0x1021 : 0));
        }
    }
    return data[PG_FRAME_SIZE - 2] == (crc >> 8)
        && data[PG_FRAME_SIZE - 1] == (crc & 0xff);
}
