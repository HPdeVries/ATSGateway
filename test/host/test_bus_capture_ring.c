#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "ats_bus_capture_ring.h"

static uint16_t length_at(const uint8_t *record)
{
    return (uint16_t)(record[10] | record[11] << 8);
}

int main(void)
{
    uint8_t memory[64];
    ats_bus_capture_ring_t ring;
    ats_bus_capture_ring_init(&ring, memory, sizeof(memory));

    const uint8_t a[4] = {1, 2, 3, 4};
    assert(ats_bus_capture_ring_append(&ring, 0x0102030405060708ULL, 1, 0, a, 4));
    assert(ring.used == 16 && ring.records == 1);

    uint8_t out[64];
    assert(ats_bus_capture_ring_read(&ring, 0, out, sizeof(out)) == 16);
    assert(out[0] == 0x08 && out[7] == 0x01 && out[8] == 1 && length_at(out) == 4);
    assert(memcmp(&out[12], a, 4) == 0);

    /* Three more 16-byte records fill 64 bytes exactly. */
    for (int i = 0; i < 3; ++i) {
        assert(ats_bus_capture_ring_append(&ring, (uint64_t)i + 2, 1, 0, a, 4));
    }
    assert(ring.used == 64 && ring.records == 4 && ring.evicted == 0);

    /* A 20-byte record evicts the two oldest and wraps. */
    const uint8_t b[8] = {9, 9, 9, 9, 9, 9, 9, 9};
    assert(ats_bus_capture_ring_append(&ring, 99, 2, 7, b, 8));
    assert(ring.records == 3 && ring.evicted == 2 && ring.used == 52);
    assert(ats_bus_capture_ring_read(&ring, 0, out, sizeof(out)) == 52);
    assert(out[0] == 3);                     /* oldest now t=3 */
    assert(out[32] == 99 && out[40] == 2 && out[41] == 7 && length_at(&out[32]) == 8);
    assert(memcmp(&out[44], b, 8) == 0);

    /* Partial reads walk the same bytes. */
    uint8_t part[52];
    size_t got = 0, n;
    while ((n = ats_bus_capture_ring_read(&ring, got, part + got, 5)) > 0) {
        got += n;
    }
    assert(got == 52 && memcmp(part, out, 52) == 0);

    /* Too large, NULL payload, empty record. */
    uint8_t big[64] = {0};
    assert(!ats_bus_capture_ring_append(&ring, 1, 1, 0, big, 53));
    assert(!ats_bus_capture_ring_append(&ring, 1, 1, 0, NULL, 3));
    assert(ats_bus_capture_ring_append(&ring, 1, 3, 5, NULL, 0));

    ats_bus_capture_ring_clear(&ring);
    assert(ring.used == 0 && ring.records == 0);
    assert(ats_bus_capture_ring_read(&ring, 0, out, sizeof(out)) == 0);

    ats_bus_capture_ring_t none;
    ats_bus_capture_ring_init(&none, NULL, 100);
    assert(!ats_bus_capture_ring_append(&none, 1, 1, 0, a, 4));

    puts("test_bus_capture_ring: PASS");
    return 0;
}
