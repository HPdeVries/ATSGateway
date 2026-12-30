#pragma once

/* Confirmed interpretation of the ATS LED/control payload. This is the one
 * source of truth for both the local UI and the MQTT bridge, and it is
 * deliberately free of ESP-IDF dependencies so it can be covered by host
 * tests against captured payloads. */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Payload of the confirmed control frame 5E 1x 11 07 <seven bytes> <xor>. */
#define ATS_LED_PAYLOAD_LENGTH  7U
#define ATS_STATE_AREA_COUNT   16U

/*
 * Byte 1 holds four two-bit global indicators. The capture confirms the
 * order NET, STORING, ALARM; the fourth field is still provisional, so it
 * keeps its working name.
 */
typedef enum {
    ATS_GLOBAL_MAINS  = 0,
    ATS_GLOBAL_FAULT  = 1,
    ATS_GLOBAL_ALARM  = 2,
    ATS_GLOBAL_ACCESS = 3,
} ats_global_indicator_t;

/** Two-bit value of one global indicator, 0..3. */
uint8_t ats_state_global(const uint8_t *payload,
                         ats_global_indicator_t indicator);

/** True when the confirmed global ALARM field is asserted. */
bool ats_state_global_alarm(const uint8_t *payload);

/**
 * Pack payload bytes 3..6 into sixteen two-bit area states, area 1 in bits
 * 1..0. This packed value is the transport-independent area state used by
 * every function below.
 */
uint32_t ats_state_pack_areas(const uint8_t *payload);

/*
 * Confirmed area meanings:
 *   0 disarmed, 1 armed, 2 transition (unproven), 3 alarm/blinking.
 * State 2 is never translated into a claim; callers keep their last
 * confirmed value instead.
 */
uint8_t  ats_state_area(uint32_t area_states, size_t area);
uint16_t ats_state_alarm_area_mask(uint32_t area_states);
uint16_t ats_state_armed_mask(uint32_t area_states);

typedef enum {
    ATS_PROFILE_UNKNOWN,   /* a named area sits in the unproven state 2 */
    ATS_PROFILE_NO_MATCH,
    ATS_PROFILE_DISARMED,  /* exact match, nothing armed */
    ATS_PROFILE_ARMED,     /* exact match, at least one area armed */
    ATS_PROFILE_ALARM,     /* exact match and one of its areas is in alarm */
} ats_profile_match_t;

/**
 * Compare the confirmed area states against one profile.
 *
 * named_mask selects the areas that count; desired_mask are the areas the
 * profile wants armed. An empty named_mask yields ATS_PROFILE_NO_MATCH.
 *
 * ATS_PROFILE_ALARM requires global_alarm: area state 3 is only meaningful
 * as an alarm while the panel also asserts the global ALARM field.
 * ATS_PROFILE_UNKNOWN must be distinguished from ATS_PROFILE_NO_MATCH by
 * callers that publish retained state - an unproven transition has to keep
 * the previous value rather than claim a mismatch.
 */
ats_profile_match_t ats_state_profile_match(uint32_t area_states,
                                            uint16_t named_mask,
                                            uint16_t desired_mask,
                                            bool global_alarm);

#ifdef __cplusplus
}
#endif
