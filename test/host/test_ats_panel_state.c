#include <string.h>

#include "ats_panel_state.h"
#include "test_util.h"

static void build_led_payload(uint8_t payload[ATS_LED_PAYLOAD_LENGTH])
{
    const uint8_t areas[ATS_STATE_AREA_COUNT] = {
        0, 1, 2, 3, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 3,
    };
    memset(payload, 0, ATS_LED_PAYLOAD_LENGTH);
    payload[1] = 0x39; /* global values 1, 2, 3, 0 */
    for (size_t area = 0; area < ATS_STATE_AREA_COUNT; ++area) {
        payload[3U + area / 4U] |=
            (uint8_t)(areas[area] << ((area % 4U) * 2U));
    }
}

static void test_revision_and_idempotence(void)
{
    ats_panel_state_t state;
    ats_panel_state_init(&state);
    EXPECT(state.revision == 0);
    EXPECT(!state.valid);
    EXPECT(state.stale);

    EXPECT(ats_panel_state_set_bus_status(&state, true, false, 1234));
    EXPECT(state.revision == 1);
    EXPECT(!ats_panel_state_set_bus_status(&state, true, false, 1234));
    EXPECT(state.revision == 1);

    EXPECT(ats_panel_state_set_display(
        &state, "Test 2001\nCode:", 1, 6, ATS_PANEL_DISPLAY_MODE_CODE_ENTRY));
    EXPECT(state.revision == 2);
    EXPECT(!ats_panel_state_set_display(
        &state, "Test 2001\nCode:", 1, 6, ATS_PANEL_DISPLAY_MODE_CODE_ENTRY));
    EXPECT(state.revision == 2);
    EXPECT(ats_panel_state_set_display(
        &state, "Test 2001\nCode:", 1, 7, ATS_PANEL_DISPLAY_MODE_CODE_ENTRY));
    EXPECT(state.revision == 3);
}

static void test_led_derivations(void)
{
    ats_panel_state_t state;
    ats_panel_state_init(&state);
    uint8_t payload[ATS_LED_PAYLOAD_LENGTH];
    build_led_payload(payload);

    EXPECT(ats_panel_state_set_led_payload(&state, payload));
    EXPECT(state.revision == 1);
    EXPECT(state.global_indicators[ATS_GLOBAL_MAINS] == 1);
    EXPECT(state.global_indicators[ATS_GLOBAL_FAULT] == 2);
    EXPECT(state.global_indicators[ATS_GLOBAL_ALARM] == 3);
    EXPECT(state.global_alarm);
    EXPECT(ats_state_area(state.area_states, 0) == 0);
    EXPECT(ats_state_area(state.area_states, 1) == 1);
    EXPECT(ats_state_area(state.area_states, 2) == 2);
    EXPECT(ats_state_area(state.area_states, 3) == 3);
    EXPECT(state.armed_area_mask == (0x0002U | 0x0008U | 0x8000U));
    EXPECT(state.alarm_area_mask == (0x0008U | 0x8000U));
    EXPECT(!ats_panel_state_set_led_payload(&state, payload));
    EXPECT(state.revision == 1);
}

static void test_remaining_snapshot_fields(void)
{
    ats_panel_state_t state;
    ats_panel_state_init(&state);

    EXPECT(ats_panel_state_set_alarm_overlay(&state, true, false, 4000));
    EXPECT(!ats_panel_state_set_alarm_overlay(&state, true, false, 4000));
    EXPECT(ats_panel_state_set_buzzer(
        &state, ATS_PANEL_BUZZER_DOUBLE_BEEP, 1));
    EXPECT(!ats_panel_state_set_buzzer(
        &state, ATS_PANEL_BUZZER_DOUBLE_BEEP, 1));
    EXPECT(ats_panel_state_set_buzzer(
        &state, ATS_PANEL_BUZZER_DOUBLE_BEEP, 2));
    EXPECT(ats_panel_state_set_ras_status(&state, ATS_PANEL_RAS_ONLINE));
    EXPECT(!ats_panel_state_set_ras_status(&state, ATS_PANEL_RAS_ONLINE));
    EXPECT(ats_panel_state_set_config_revision(&state, 9));
    EXPECT(!ats_panel_state_set_config_revision(&state, 9));
    EXPECT(state.revision == 5);
}

static uint32_t next_random(uint32_t *seed)
{
    uint32_t value = *seed;
    value ^= value << 13;
    value ^= value >> 17;
    value ^= value << 5;
    *seed = value;
    return value;
}

static void populate_state(ats_panel_state_t *state, uint32_t seed)
{
    ats_panel_state_init(state);
    const uint32_t flags = next_random(&seed);
    EXPECT(ats_panel_state_set_bus_status(
        state, (flags & 1U) != 0U, (flags & 2U) != 0U,
        ((uint64_t)next_random(&seed) << 32) | next_random(&seed)));

    char text[ATS_PANEL_DISPLAY_TEXT_CAPACITY];
    const size_t text_length =
        next_random(&seed) % ATS_PANEL_DISPLAY_TEXT_CAPACITY;
    for (size_t i = 0; i < text_length; ++i) {
        text[i] = (char)(' ' + next_random(&seed) % 95U);
    }
    text[text_length] = '\0';
    EXPECT(ats_panel_state_set_display(
        state, text, (uint8_t)(next_random(&seed) % 4U),
        (uint8_t)(next_random(&seed) % 48U),
        (ats_panel_display_mode_t)(next_random(&seed) % 4U)));

    uint8_t led_payload[ATS_LED_PAYLOAD_LENGTH];
    for (size_t i = 0; i < sizeof(led_payload); ++i) {
        led_payload[i] = (uint8_t)next_random(&seed);
    }
    EXPECT(ats_panel_state_set_led_payload(state, led_payload));
    EXPECT(ats_panel_state_set_alarm_overlay(
        state, (next_random(&seed) & 1U) != 0U,
        (next_random(&seed) & 1U) != 0U,
        ((uint64_t)next_random(&seed) << 32) | next_random(&seed)));
    EXPECT(ats_panel_state_set_buzzer(
        state, (ats_panel_buzzer_action_t)(1U + next_random(&seed) % 5U),
        next_random(&seed)));
    EXPECT(ats_panel_state_set_ras_status(
        state, (ats_panel_ras_status_t)(1U + next_random(&seed) % 3U)));
    EXPECT(ats_panel_state_set_config_revision(
        state, ((uint64_t)next_random(&seed) << 32) | next_random(&seed)));
}

static void test_snapshot_roundtrips(void)
{
    for (uint32_t seed = 1; seed <= 128U; ++seed) {
        ats_panel_state_t expected;
        populate_state(&expected, seed);

        uint8_t encoded[ATS_PANEL_STATE_SNAPSHOT_MAX_SIZE];
        size_t encoded_length = 0;
        EXPECT(ats_panel_state_serialize_snapshot(
            &expected, encoded, sizeof(encoded), &encoded_length));
        EXPECT(encoded_length == sizeof(encoded));

        ats_panel_state_t decoded;
        memset(&decoded, 0xA5, sizeof(decoded));
        EXPECT(ats_panel_state_deserialize_snapshot(
            encoded, encoded_length, &decoded));
        EXPECT(memcmp(&decoded, &expected, sizeof(expected)) == 0);
    }
}

static void test_delta_roundtrip_and_revision_guard(void)
{
    ats_panel_state_t base;
    populate_state(&base, 1001U);
    ats_panel_state_t current;
    populate_state(&current, 2002U);
    current.revision += base.revision;

    uint8_t encoded[ATS_PANEL_STATE_DELTA_MAX_SIZE];
    size_t encoded_length = 0;
    EXPECT(ats_panel_state_serialize_delta(
        &base, &current, encoded, sizeof(encoded), &encoded_length));
    EXPECT(encoded_length == sizeof(encoded));

    ats_panel_state_t applied = base;
    EXPECT(ats_panel_state_apply_delta(&applied, encoded, encoded_length));
    EXPECT(memcmp(&applied, &current, sizeof(current)) == 0);

    applied = base;
    encoded[11] ^= 1U;
    EXPECT(!ats_panel_state_apply_delta(&applied, encoded, encoded_length));
    EXPECT(memcmp(&applied, &base, sizeof(base)) == 0);
}

static void test_sparse_and_malformed_delta(void)
{
    ats_panel_state_t base;
    populate_state(&base, 4004U);
    ats_panel_state_t current = base;
    EXPECT(ats_panel_state_set_config_revision(
        &current, current.config_revision ^ 1U));

    uint8_t encoded[ATS_PANEL_STATE_DELTA_MAX_SIZE];
    size_t encoded_length = 0;
    EXPECT(ats_panel_state_serialize_delta(
        &base, &current, encoded, sizeof(encoded), &encoded_length));
    EXPECT(encoded_length == 30U);

    ats_panel_state_t applied = base;
    EXPECT(ats_panel_state_apply_delta(&applied, encoded, encoded_length));
    EXPECT(memcmp(&applied, &current, sizeof(current)) == 0);

    applied = base;
    EXPECT(!ats_panel_state_apply_delta(
        &applied, encoded, encoded_length - 1U));
    EXPECT(memcmp(&applied, &base, sizeof(base)) == 0);

    encoded[21] |= 0x80U;
    EXPECT(!ats_panel_state_apply_delta(&applied, encoded, encoded_length));
    EXPECT(memcmp(&applied, &base, sizeof(base)) == 0);

    encoded_length = 99U;
    EXPECT(!ats_panel_state_serialize_delta(
        &base, &current, encoded, 29U, &encoded_length));
    EXPECT(encoded_length == 0U);

    current = base;
    EXPECT(ats_panel_state_serialize_delta(
        &base, &current, encoded, sizeof(encoded), &encoded_length));
    EXPECT(encoded_length == 22U);
    EXPECT(ats_panel_state_apply_delta(&current, encoded, encoded_length));
    EXPECT(memcmp(&current, &base, sizeof(base)) == 0);
}

static void test_serialization_rejects_invalid_input(void)
{
    ats_panel_state_t state;
    populate_state(&state, 3003U);
    uint8_t encoded[ATS_PANEL_STATE_SNAPSHOT_MAX_SIZE];
    size_t encoded_length = 99U;

    EXPECT(!ats_panel_state_serialize_snapshot(
        &state, encoded, sizeof(encoded) - 1U, &encoded_length));
    EXPECT(encoded_length == 0U);
    EXPECT(ats_panel_state_serialize_snapshot(
        &state, encoded, sizeof(encoded), &encoded_length));
    EXPECT(!ats_panel_state_deserialize_snapshot(
        encoded, encoded_length - 1U, &state));

    encoded[0] ^= 1U;
    EXPECT(!ats_panel_state_deserialize_snapshot(
        encoded, encoded_length, &state));
    encoded[0] ^= 1U;
    encoded[4] = 2U;
    EXPECT(!ats_panel_state_deserialize_snapshot(
        encoded, encoded_length, &state));

    ats_panel_state_init(&state);
    EXPECT(ats_panel_state_set_display(
        &state, "kort", 0, 4, ATS_PANEL_DISPLAY_MODE_NORMAL));
    state.display_text[20] = 'X';
    encoded_length = 99U;
    EXPECT(!ats_panel_state_serialize_snapshot(
        &state, encoded, sizeof(encoded), &encoded_length));
    EXPECT(encoded_length == 0U);
}

static void test_alarm_tracking(void)
{
    ats_panel_state_t state;
    ats_panel_state_init(&state);

    EXPECT(ats_panel_state_track_alarm(&state, 1000) == ATS_ALARM_TRANSITION_NONE);
    EXPECT(!state.alarm_overlay_active);

    state.global_alarm = true;
    EXPECT(ats_panel_state_track_alarm(&state, 5000) == ATS_ALARM_TRANSITION_STARTED);
    EXPECT(state.alarm_overlay_active);
    EXPECT(!state.alarm_overlay_acknowledged);
    EXPECT(state.alarm_started_ms == 5000U);

    EXPECT(ats_panel_state_track_alarm(&state, 6000) == ATS_ALARM_TRANSITION_NONE);
    EXPECT(state.alarm_started_ms == 5000U);

    EXPECT(ats_panel_state_acknowledge_alarm(&state));
    EXPECT(state.alarm_overlay_acknowledged);
    EXPECT(ats_panel_state_track_alarm(&state, 7000) == ATS_ALARM_TRANSITION_NONE);
    EXPECT(state.alarm_overlay_acknowledged);

    state.global_alarm = false;
    EXPECT(ats_panel_state_track_alarm(&state, 8000) == ATS_ALARM_TRANSITION_CLEARED);
    EXPECT(!state.alarm_overlay_active);
    EXPECT(!state.alarm_overlay_acknowledged);
    EXPECT(state.alarm_started_ms == 0U);

    const uint32_t revision = state.revision;
    EXPECT(!ats_panel_state_acknowledge_alarm(&state));
    EXPECT(state.revision == revision);
}

int main(void)
{
    test_revision_and_idempotence();
    test_led_derivations();
    test_remaining_snapshot_fields();
    test_snapshot_roundtrips();
    test_delta_roundtrip_and_revision_guard();
    test_sparse_and_malformed_delta();
    test_alarm_tracking();
    test_serialization_rejects_invalid_input();
    return test_summary("test_ats_panel_state");
}
