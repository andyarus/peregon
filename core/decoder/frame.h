#ifndef PEREGON_FRAME_H
#define PEREGON_FRAME_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum { PG_FRAME_SIZE = 24 };

/* Checks only length and CRC. A matching checksum does not validate fields. */
bool pg_frame_crc_matches(const uint8_t *data, size_t size);

#ifdef __cplusplus
}
#endif

#endif
