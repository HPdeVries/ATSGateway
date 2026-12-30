#include "ats_state.h"

#define ATS_STATE_GLOBAL_BYTE   1U
#define ATS_STATE_AREA_BYTE     3U
#define ATS_STATE_AREAS_PER_BYTE 4U

#define ATS_AREA_DISARMED  0U
#define ATS_AREA_ARMED     1U
#define ATS_AREA_TRANSITION 2U
#define ATS_AREA_ALARM     3U

static uint8_t two_bit_field(uint8_t packed, size_t index)
{
    return (uint8_t)((packed >> ((index % ATS_STATE_AREAS_PER_BYTE) * 2U))
                     & 0x03U);
}

uint8_t ats_state_global(const uint8_t *payload,
                         ats_global_indicator_t indicator)
{
    if (payload == NULL || (unsigned)indicator >= ATS_STATE_AREAS_PER_BYTE) {
        return 0;
    }
    return two_bit_field(payload[ATS_STATE_GLOBAL_BYTE], (size_t)indicator);
}

bool ats_state_global_alarm(const uint8_t *payload)
{
    return ats_state_global(payload, ATS_GLOBAL_ALARM) != 0U;
}

uint32_t ats_state_pack_areas(const uint8_t *payload)
{
    if (payload == NULL) {
        return 0;
    }
    return (uint32_t)payload[ATS_STATE_AREA_BYTE]
         | ((uint32_t)payload[ATS_STATE_AREA_BYTE + 1U] << 8U)
         | ((uint32_t)payload[ATS_STATE_AREA_BYTE + 2U] << 16U)
         | ((uint32_t)payload[ATS_STATE_AREA_BYTE + 3U] << 24U);
}

uint8_t ats_state_area(uint32_t area_states, size_t area)
{
    if (area >= ATS_STATE_AREA_COUNT) {
        return 0;
    }
    return (uint8_t)((area_states >> (area * 2U)) & 0x03U);
}

uint16_t ats_state_alarm_area_mask(uint32_t area_states)
{
    uint16_t mask = 0;
    for (size_t area = 0; area < ATS_STATE_AREA_COUNT; ++area) {
        if (ats_state_area(area_states, area) == ATS_AREA_ALARM) {
            mask |= (uint16_t)(1U << area);
        }
    }
    return mask;
}

uint16_t ats_state_armed_mask(uint32_t area_states)
{
    uint16_t mask = 0;
    for (size_t area = 0; area < ATS_STATE_AREA_COUNT; ++area) {
        const uint8_t state = ats_state_area(area_states, area);
        if (state == ATS_AREA_ARMED || state == ATS_AREA_ALARM) {
            mask |= (uint16_t)(1U << area);
        }
    }
    return mask;
}

ats_profile_match_t ats_state_profile_match(uint32_t area_states,
                                            uint16_t named_mask,
                                            uint16_t desired_mask,
                                            bool global_alarm)
{
    if (named_mask == 0U) {
        return ATS_PROFILE_NO_MATCH;
    }

    uint16_t armed_mask = 0;
    uint16_t alarm_mask = 0;
    for (size_t area = 0; area < ATS_STATE_AREA_COUNT; ++area) {
        const uint16_t bit = (uint16_t)(1U << area);
        if ((named_mask & bit) == 0U) {
            continue;
        }
        const uint8_t state = ats_state_area(area_states, area);
        if (state == ATS_AREA_TRANSITION) {
            /* Never claim a profile while an area is still changing. */
            return ATS_PROFILE_UNKNOWN;
        }
        if (state == ATS_AREA_ARMED || state == ATS_AREA_ALARM) {
            armed_mask |= bit;
        }
        if (state == ATS_AREA_ALARM) {
            alarm_mask |= bit;
        }
    }

    const uint16_t desired = (uint16_t)(desired_mask & named_mask);
    if (armed_mask != desired) {
        return ATS_PROFILE_NO_MATCH;
    }
    if (global_alarm && (alarm_mask & desired) != 0U) {
        return ATS_PROFILE_ALARM;
    }
    /* An exact match counts as armed_away even for a deliberate all-off
     * profile, so both callers report the profile as active. */
    return desired != 0U ? ATS_PROFILE_ARMED : ATS_PROFILE_DISARMED;
}
