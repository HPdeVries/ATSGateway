#include <string.h>

#include "ats_state.h"
#include "test_util.h"

/* Build a payload from the four confirmed global fields and the sixteen
 * area states, so the tests never hand-pack bits. */
static void build_payload(uint8_t payload[ATS_LED_PAYLOAD_LENGTH],
                          uint8_t global_byte,
                          const uint8_t areas[ATS_STATE_AREA_COUNT])
{
    memset(payload, 0, ATS_LED_PAYLOAD_LENGTH);
    payload[1] = global_byte;
    for (size_t area = 0; area < ATS_STATE_AREA_COUNT; ++area) {
        payload[3U + (area / 4U)] |=
            (uint8_t)((areas[area] & 0x03U) << ((area % 4U) * 2U));
    }
}

static uint32_t pack(const uint8_t areas[ATS_STATE_AREA_COUNT])
{
    uint8_t payload[ATS_LED_PAYLOAD_LENGTH];
    build_payload(payload, 0, areas);
    return ats_state_pack_areas(payload);
}

static void test_global_indicators(void)
{
    /* Bus capture: 00 05 00 keeps NET and STORING on, ALARM off. */
    uint8_t payload[ATS_LED_PAYLOAD_LENGTH] = {0x00, 0x05, 0x00,
                                               0x00, 0x00, 0x00, 0x00};
    EXPECT(ats_state_global(payload, ATS_GLOBAL_MAINS) == 1);
    EXPECT(ats_state_global(payload, ATS_GLOBAL_FAULT) == 1);
    EXPECT(ats_state_global(payload, ATS_GLOBAL_ALARM) == 0);
    EXPECT(ats_state_global(payload, ATS_GLOBAL_ACCESS) == 0);
    EXPECT(!ats_state_global_alarm(payload));

    /* A generated alarm changes that byte to 15 and asserts the third
     * two-bit field. */
    payload[1] = 0x15;
    EXPECT(ats_state_global(payload, ATS_GLOBAL_MAINS) == 1);
    EXPECT(ats_state_global(payload, ATS_GLOBAL_FAULT) == 1);
    EXPECT(ats_state_global(payload, ATS_GLOBAL_ALARM) == 1);
    EXPECT(ats_state_global_alarm(payload));

    EXPECT(ats_state_global(NULL, ATS_GLOBAL_ALARM) == 0);
    EXPECT(!ats_state_global_alarm(NULL));
}

static void test_area_extraction(void)
{
    /* Bus capture: 05 00 00 00 arms the first two areas. */
    const uint8_t payload[ATS_LED_PAYLOAD_LENGTH] = {0x00, 0x00, 0x00,
                                                     0x05, 0x00, 0x00, 0x00};
    const uint32_t states = ats_state_pack_areas(payload);
    EXPECT(ats_state_area(states, 0) == 1);
    EXPECT(ats_state_area(states, 1) == 1);
    EXPECT(ats_state_area(states, 2) == 0);
    EXPECT(ats_state_armed_mask(states) == 0x0003U);

    /* All four values, laid out so every payload byte boundary is crossed. */
    const uint8_t areas[ATS_STATE_AREA_COUNT] = {
        0, 1, 2, 3,   3, 2, 1, 0,   1, 1, 0, 0,   3, 0, 0, 2,
    };
    const uint32_t mixed = pack(areas);
    for (size_t area = 0; area < ATS_STATE_AREA_COUNT; ++area) {
        EXPECT(ats_state_area(mixed, area) == areas[area]);
    }

    /* Out-of-range areas must read as disarmed, never as random bits. */
    EXPECT(ats_state_area(mixed, ATS_STATE_AREA_COUNT) == 0);
    EXPECT(ats_state_area(mixed, 99) == 0);
    EXPECT(ats_state_pack_areas(NULL) == 0);
}

static void test_masks(void)
{
    const uint8_t areas[ATS_STATE_AREA_COUNT] = {
        0, 1, 2, 3,   0, 0, 0, 0,   0, 0, 0, 0,   0, 0, 0, 3,
    };
    const uint32_t states = pack(areas);

    /* Only the blinking alarm state counts as an alarm area. */
    EXPECT(ats_state_alarm_area_mask(states) == (0x0008U | 0x8000U));
    /* Armed covers both the steady and the alarm indication; the unproven
     * transition state is deliberately not armed. */
    EXPECT(ats_state_armed_mask(states) == (0x0002U | 0x0008U | 0x8000U));

    EXPECT(ats_state_alarm_area_mask(0) == 0);
    EXPECT(ats_state_armed_mask(0) == 0);
}

static void test_profile_match(void)
{
    const uint16_t named = 0x0007U;   /* areas 1, 2 and 3 are named */
    const uint16_t desired = 0x0003U; /* the profile arms areas 1 and 2 */

    uint8_t areas[ATS_STATE_AREA_COUNT] = {0};

    /* Exact match, nothing in alarm. */
    areas[0] = 1; areas[1] = 1; areas[2] = 0;
    EXPECT(ats_state_profile_match(pack(areas), named, desired, false)
           == ATS_PROFILE_ARMED);

    /* One area too many armed is not this profile. */
    areas[2] = 1;
    EXPECT(ats_state_profile_match(pack(areas), named, desired, false)
           == ATS_PROFILE_NO_MATCH);

    /* A deliberate all-off profile still matches exactly. */
    areas[0] = 0; areas[1] = 0; areas[2] = 0;
    EXPECT(ats_state_profile_match(pack(areas), named, 0, false)
           == ATS_PROFILE_DISARMED);

    /* An area still changing state blocks any claim, and must stay
     * distinguishable from a genuine mismatch. */
    areas[0] = 2; areas[1] = 1;
    EXPECT(ats_state_profile_match(pack(areas), named, desired, false)
           == ATS_PROFILE_UNKNOWN);

    /* A transition outside the named set is irrelevant. */
    areas[0] = 1; areas[1] = 1; areas[2] = 0; areas[7] = 2;
    EXPECT(ats_state_profile_match(pack(areas), named, desired, false)
           == ATS_PROFILE_ARMED);
    areas[7] = 0;

    /* Area state 3 only means alarm while the panel asserts global ALARM. */
    areas[0] = 3; areas[1] = 1; areas[2] = 0;
    EXPECT(ats_state_profile_match(pack(areas), named, desired, true)
           == ATS_PROFILE_ALARM);
    EXPECT(ats_state_profile_match(pack(areas), named, desired, false)
           == ATS_PROFILE_ARMED);

    /* An alarm outside the profile's own areas does not colour it. */
    areas[0] = 1; areas[1] = 1; areas[2] = 0; areas[15] = 3;
    EXPECT(ats_state_profile_match(pack(areas), named, desired, true)
           == ATS_PROFILE_ARMED);
    areas[15] = 0;

    /* Bits outside the named set are ignored on both sides. */
    areas[0] = 1; areas[1] = 1; areas[2] = 1;
    EXPECT(ats_state_profile_match(pack(areas), named, 0xFFFFU, false)
           == ATS_PROFILE_ARMED);

    /* Without any named area there is nothing to match against. */
    EXPECT(ats_state_profile_match(pack(areas), 0, desired, false)
           == ATS_PROFILE_NO_MATCH);
}

int main(void)
{
    test_global_indicators();
    test_area_extraction();
    test_masks();
    test_profile_match();
    return test_summary("test_ats_state");
}
