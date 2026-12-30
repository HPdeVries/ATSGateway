#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Order and timing of the keys that answer the alarm panel's "Geef gebied:"
 * prompt. Some panels act on the area number alone, others only after ENTER,
 * hence the choice. Each area waits for the panel's own confirmation before
 * the next one: without ENTER a next digit could be read as one two-digit
 * number, and an early CLEAR cancels the choice. */

#define ATS_AREA_SEQUENCE_KEYS_MAX   3U
#define ATS_AREA_SEQUENCE_ENTER_KEY  0x3B
#define ATS_AREA_SEQUENCE_CLEAR_KEY  0x3D
/* From confirmation of an area to the next key. */
#define ATS_AREA_SEQUENCE_SETTLE_MS  500U
/* Area 0 (all areas) has no status of its own to wait for. */
#define ATS_AREA_SEQUENCE_ALL_MS     3000U

typedef struct {
    uint16_t remaining;
    uint16_t current;      /* area sent and not finished, one bit */
    bool all_pending;
    bool all_current;
    bool send_enter;       /* right behind every area number */
    bool timing;
    uint64_t since_ms;
} ats_area_sequence_t;

typedef enum {
    ATS_AREA_SEQUENCE_WAIT,
    ATS_AREA_SEQUENCE_SEND,   /* send the returned keys */
    ATS_AREA_SEQUENCE_CLOSE,  /* every area is done: send CLEAR */
} ats_area_sequence_action_t;

void ats_area_sequence_start(ats_area_sequence_t *sequence,
                             uint16_t area_mask, bool all_areas,
                             bool send_enter);

/**
 * Decide the next key. confirmed_mask holds the areas that have the requested
 * state; keys_pending is true while earlier keys still wait for a bus poll.
 * An area that already has the requested state is skipped.
 */
ats_area_sequence_action_t ats_area_sequence_step(
    ats_area_sequence_t *sequence, uint16_t confirmed_mask,
    bool keys_pending, uint64_t now_ms,
    uint8_t keys[ATS_AREA_SEQUENCE_KEYS_MAX], size_t *key_count);
