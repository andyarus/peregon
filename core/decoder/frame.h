#ifndef PEREGON_FRAME_H
#define PEREGON_FRAME_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum { PG_FRAME_SIZE = 24 };

typedef struct pg_frame {
    uint32_t frame_number;
    uint16_t speed_tenths_kmh;
    uint16_t speed_limit_kmh;
    int16_t effort_percent;
    uint16_t pressure_kpa;
    uint16_t voltage_v;
    uint16_t distance_m;
    uint16_t session;
    bool doors_open;
} pg_frame;

typedef enum pg_decode_result {
    PG_DECODE_OK = 0,
    PG_DECODE_LENGTH,
    PG_DECODE_SIGNATURE,
    PG_DECODE_VERSION,
    PG_DECODE_FLAGS,
    PG_DECODE_CRC,
    PG_DECODE_RANGE
} pg_decode_result;

/* Checks the complete wire format in protocol priority order. */
pg_decode_result pg_decode_frame(const uint8_t *data, size_t size, pg_frame *out);

/* Kept as a small primitive for independent CRC tests. */
bool pg_frame_crc_matches(const uint8_t *data, size_t size);

#ifdef __cplusplus
}
#endif

#endif
