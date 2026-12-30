#include "ats_bus_capture_ring.h"

#include <string.h>

void ats_bus_capture_ring_init(ats_bus_capture_ring_t *ring, uint8_t *memory,
                               size_t capacity)
{
    ring->buffer = memory;
    ring->capacity = memory != NULL ? capacity : 0U;
    ats_bus_capture_ring_clear(ring);
}

void ats_bus_capture_ring_clear(ats_bus_capture_ring_t *ring)
{
    ring->tail = 0U;
    ring->used = 0U;
    ring->records = 0U;
    ring->evicted = 0U;
}

static uint8_t byte_at(const ats_bus_capture_ring_t *ring, size_t offset)
{
    return ring->buffer[(ring->tail + offset) % ring->capacity];
}

static void put(ats_bus_capture_ring_t *ring, const uint8_t *data, size_t n)
{
    size_t at = (ring->tail + ring->used) % ring->capacity;
    while (n > 0U) {
        size_t chunk = ring->capacity - at;
        if (chunk > n) {
            chunk = n;
        }
        memcpy(&ring->buffer[at], data, chunk);
        data += chunk;
        n -= chunk;
        ring->used += chunk;
        at = 0U;
    }
}

bool ats_bus_capture_ring_append(ats_bus_capture_ring_t *ring, uint64_t t_us,
                                 uint8_t type, uint8_t code,
                                 const uint8_t *payload, uint16_t length)
{
    const size_t total = ATS_BUS_CAPTURE_RECORD_HEADER + (size_t)length;
    if (ring->capacity == 0U || total > ring->capacity
        || (length > 0U && payload == NULL)) {
        return false;
    }
    while (ring->capacity - ring->used < total) {
        const size_t old = ATS_BUS_CAPTURE_RECORD_HEADER
            + ((size_t)byte_at(ring, 10U)
               | (size_t)byte_at(ring, 11U) << 8);
        ring->tail = (ring->tail + old) % ring->capacity;
        ring->used -= old;
        --ring->records;
        ++ring->evicted;
    }
    uint8_t header[ATS_BUS_CAPTURE_RECORD_HEADER];
    for (size_t i = 0; i < 8U; ++i) {
        header[i] = (uint8_t)(t_us >> (8U * i));
    }
    header[8] = type;
    header[9] = code;
    header[10] = (uint8_t)length;
    header[11] = (uint8_t)(length >> 8);
    put(ring, header, sizeof(header));
    if (length > 0U) {
        put(ring, payload, length);
    }
    ++ring->records;
    return true;
}

size_t ats_bus_capture_ring_read(const ats_bus_capture_ring_t *ring,
                                 size_t offset, uint8_t *out, size_t capacity)
{
    if (offset >= ring->used) {
        return 0U;
    }
    size_t n = ring->used - offset;
    if (n > capacity) {
        n = capacity;
    }
    for (size_t i = 0; i < n; ++i) {
        out[i] = byte_at(ring, offset + i);
    }
    return n;
}
