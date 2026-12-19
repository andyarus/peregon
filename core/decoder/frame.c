#include "frame.h"

static uint16_t read_u16(const uint8_t *data)
{
    return (uint16_t)(((uint16_t)data[0] << 8) | data[1]);
}

static uint32_t read_u32(const uint8_t *data)
{
    return ((uint32_t)data[0] << 24) | ((uint32_t)data[1] << 16)
        | ((uint32_t)data[2] << 8) | data[3];
}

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

pg_decode_result pg_decode_frame(const uint8_t *data, size_t size, pg_frame *out)
{
    if (data == NULL || out == NULL || size != PG_FRAME_SIZE) {
        return PG_DECODE_LENGTH;
    }
    if (data[0] != 'P' || data[1] != 'G') {
        return PG_DECODE_SIGNATURE;
    }
    if (data[2] != 1) {
        return PG_DECODE_VERSION;
    }
    if (data[3] > 1) {
        return PG_DECODE_FLAGS;
    }
    if (!pg_frame_crc_matches(data, size)) {
        return PG_DECODE_CRC;
    }

    const uint16_t speed = read_u16(data + 8);
    const uint16_t limit = read_u16(data + 10);
    const uint16_t effort_bits = read_u16(data + 12);
    const int32_t effort = effort_bits <= INT16_MAX
        ? effort_bits
        : -(int32_t)(UINT16_MAX - effort_bits + 1u);
    const uint16_t pressure = read_u16(data + 14);
    const uint16_t voltage = read_u16(data + 16);
    const uint16_t session = read_u16(data + 20);
    if (speed > 1600 || limit < 1 || limit > 160 || effort < -100 || effort > 100
        || pressure > 1000 || voltage > 5000 || session < 1) {
        return PG_DECODE_RANGE;
    }

    const pg_frame decoded = {
        .frame_number = read_u32(data + 4),
        .speed_tenths_kmh = speed,
        .speed_limit_kmh = limit,
        .effort_percent = (int16_t)effort,
        .pressure_kpa = pressure,
        .voltage_v = voltage,
        .distance_m = read_u16(data + 18),
        .session = session,
        .doors_open = data[3] == 1,
    };
    *out = decoded;
    return PG_DECODE_OK;
}
