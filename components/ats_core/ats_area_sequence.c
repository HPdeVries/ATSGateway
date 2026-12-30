#include "ats_area_sequence.h"

void ats_area_sequence_start(ats_area_sequence_t *sequence,
                             uint16_t area_mask, bool all_areas,
                             bool send_enter)
{
    *sequence = (ats_area_sequence_t) {
        .remaining = all_areas ? 0U : area_mask,
        .all_pending = all_areas,
        .send_enter = send_enter,
    };
}

/* True once the condition has held for duration_ms without interruption. */
static bool held_for(ats_area_sequence_t *sequence, bool condition,
                     uint64_t now_ms, uint32_t duration_ms)
{
    if (!condition) {
        sequence->timing = false;
        return false;
    }
    if (!sequence->timing) {
        sequence->timing = true;
        sequence->since_ms = now_ms;
    }
    return now_ms - sequence->since_ms >= duration_ms;
}

ats_area_sequence_action_t ats_area_sequence_step(
    ats_area_sequence_t *sequence, uint16_t confirmed_mask,
    bool keys_pending, uint64_t now_ms,
    uint8_t keys[ATS_AREA_SEQUENCE_KEYS_MAX], size_t *key_count)
{
    *key_count = 0U;
    if (keys_pending) {
        return ATS_AREA_SEQUENCE_WAIT;
    }
    if (sequence->all_current
            && !held_for(sequence, true, now_ms, ATS_AREA_SEQUENCE_ALL_MS)) {
        return ATS_AREA_SEQUENCE_WAIT;
    }
    if (sequence->current != 0U
            && !held_for(sequence,
                         (confirmed_mask & sequence->current) != 0U,
                         now_ms, ATS_AREA_SEQUENCE_SETTLE_MS)) {
        return ATS_AREA_SEQUENCE_WAIT;
    }
    sequence->all_current = false;
    sequence->current = 0U;
    sequence->timing = false;

    if (sequence->all_pending) {
        sequence->all_pending = false;
        sequence->all_current = true;
        keys[(*key_count)++] = '0';
        if (sequence->send_enter) {
            keys[(*key_count)++] = ATS_AREA_SEQUENCE_ENTER_KEY;
        }
        return ATS_AREA_SEQUENCE_SEND;
    }
    sequence->remaining &= (uint16_t)~confirmed_mask;
    for (unsigned area = 0U; area < 16U; ++area) {
        const uint16_t bit = (uint16_t)(1U << area);
        if ((sequence->remaining & bit) == 0U) {
            continue;
        }
        sequence->remaining &= (uint16_t)~bit;
        sequence->current = bit;
        const unsigned number = area + 1U;
        if (number >= 10U) {
            keys[(*key_count)++] = (uint8_t)('0' + number / 10U);
        }
        keys[(*key_count)++] = (uint8_t)('0' + number % 10U);
        if (sequence->send_enter) {
            keys[(*key_count)++] = ATS_AREA_SEQUENCE_ENTER_KEY;
        }
        return ATS_AREA_SEQUENCE_SEND;
    }
    return ATS_AREA_SEQUENCE_CLOSE;
}
