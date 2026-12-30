#pragma once

/* Byte ring of variable-length records for the bus capture. Pure C, no
 * locking: ats_bus_capture.c wraps it. Every record starts with a
 * ATS_BUS_CAPTURE_RECORD_HEADER-byte header whose last two bytes are the
 * little-endian payload length; when the ring is full the oldest whole
 * records are dropped. */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define ATS_BUS_CAPTURE_RECORD_HEADER 12U

typedef struct {
    uint8_t *buffer;
    size_t capacity;
    size_t tail;       /* offset of the oldest record */
    size_t used;
    uint32_t records;  /* records held */
    uint32_t evicted;  /* records dropped to make room */
} ats_bus_capture_ring_t;

void ats_bus_capture_ring_init(ats_bus_capture_ring_t *ring, uint8_t *memory,
                               size_t capacity);
void ats_bus_capture_ring_clear(ats_bus_capture_ring_t *ring);

/* Append header (t_us, type, code, length) plus payload. False when the
 * record alone is larger than the ring. */
bool ats_bus_capture_ring_append(ats_bus_capture_ring_t *ring, uint64_t t_us,
                                 uint8_t type, uint8_t code,
                                 const uint8_t *payload, uint16_t length);

/* Copy up to `capacity` bytes starting `offset` bytes after the oldest
 * record; returns the count (0 at the end). */
size_t ats_bus_capture_ring_read(const ats_bus_capture_ring_t *ring,
                                 size_t offset, uint8_t *out, size_t capacity);
