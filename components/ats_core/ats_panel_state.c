#include "ats_panel_state.h"

#include <limits.h>
#include <string.h>

#define STATE_WIRE_MAGIC_0 0x41U
#define STATE_WIRE_MAGIC_1 0x50U
#define STATE_WIRE_VERSION 1U
#define STATE_WIRE_SNAPSHOT 1U
#define STATE_WIRE_DELTA 2U

#define DELTA_BUS      (1U << 0)
#define DELTA_DISPLAY  (1U << 1)
#define DELTA_LEDS     (1U << 2)
#define DELTA_OVERLAY  (1U << 3)
#define DELTA_BUZZER   (1U << 4)
#define DELTA_RAS      (1U << 5)
#define DELTA_CONFIG   (1U << 6)
#define DELTA_ALL      ((1U << 7) - 1U)

typedef struct {
    uint8_t *data;
    size_t capacity;
    size_t position;
} state_writer_t;

typedef struct {
    const uint8_t *data;
    size_t length;
    size_t position;
} state_reader_t;

static bool write_bytes(state_writer_t *writer, const void *data, size_t length)
{
    if (writer == NULL || writer->data == NULL || data == NULL
            || writer->position > writer->capacity
            || length > writer->capacity - writer->position) {
        return false;
    }
    memcpy(writer->data + writer->position, data, length);
    writer->position += length;
    return true;
}

static bool write_u8(state_writer_t *writer, uint8_t value)
{
    return write_bytes(writer, &value, sizeof(value));
}

static bool write_u16(state_writer_t *writer, uint16_t value)
{
    const uint8_t bytes[2] = {
        (uint8_t)(value >> 8), (uint8_t)value,
    };
    return write_bytes(writer, bytes, sizeof(bytes));
}

static bool write_u32(state_writer_t *writer, uint32_t value)
{
    const uint8_t bytes[4] = {
        (uint8_t)(value >> 24), (uint8_t)(value >> 16),
        (uint8_t)(value >> 8), (uint8_t)value,
    };
    return write_bytes(writer, bytes, sizeof(bytes));
}

static bool write_u64(state_writer_t *writer, uint64_t value)
{
    const uint8_t bytes[8] = {
        (uint8_t)(value >> 56), (uint8_t)(value >> 48),
        (uint8_t)(value >> 40), (uint8_t)(value >> 32),
        (uint8_t)(value >> 24), (uint8_t)(value >> 16),
        (uint8_t)(value >> 8), (uint8_t)value,
    };
    return write_bytes(writer, bytes, sizeof(bytes));
}

static bool read_bytes(state_reader_t *reader, void *data, size_t length)
{
    if (reader == NULL || reader->data == NULL || data == NULL
            || reader->position > reader->length
            || length > reader->length - reader->position) {
        return false;
    }
    memcpy(data, reader->data + reader->position, length);
    reader->position += length;
    return true;
}

static bool read_u8(state_reader_t *reader, uint8_t *value)
{
    return read_bytes(reader, value, sizeof(*value));
}

static bool read_u16(state_reader_t *reader, uint16_t *value)
{
    uint8_t bytes[2];
    if (!read_bytes(reader, bytes, sizeof(bytes))) {
        return false;
    }
    *value = ((uint16_t)bytes[0] << 8) | bytes[1];
    return true;
}

static bool read_u32(state_reader_t *reader, uint32_t *value)
{
    uint8_t bytes[4];
    if (!read_bytes(reader, bytes, sizeof(bytes))) {
        return false;
    }
    *value = ((uint32_t)bytes[0] << 24) | ((uint32_t)bytes[1] << 16)
           | ((uint32_t)bytes[2] << 8) | bytes[3];
    return true;
}

static bool read_u64(state_reader_t *reader, uint64_t *value)
{
    uint8_t bytes[8];
    if (!read_bytes(reader, bytes, sizeof(bytes))) {
        return false;
    }
    *value = ((uint64_t)bytes[0] << 56) | ((uint64_t)bytes[1] << 48)
           | ((uint64_t)bytes[2] << 40) | ((uint64_t)bytes[3] << 32)
           | ((uint64_t)bytes[4] << 24) | ((uint64_t)bytes[5] << 16)
           | ((uint64_t)bytes[6] << 8) | bytes[7];
    return true;
}

static bool write_header(state_writer_t *writer, uint8_t type)
{
    return write_u8(writer, STATE_WIRE_MAGIC_0)
        && write_u8(writer, STATE_WIRE_MAGIC_1)
        && write_u8(writer, STATE_WIRE_VERSION)
        && write_u8(writer, type);
}

static bool read_header(state_reader_t *reader, uint8_t expected_type)
{
    uint8_t magic_0;
    uint8_t magic_1;
    uint8_t version;
    uint8_t type;
    return read_u8(reader, &magic_0)
        && read_u8(reader, &magic_1)
        && read_u8(reader, &version)
        && read_u8(reader, &type)
        && magic_0 == STATE_WIRE_MAGIC_0
        && magic_1 == STATE_WIRE_MAGIC_1
        && version == STATE_WIRE_VERSION
        && type == expected_type;
}

static bool panel_state_values_valid(const ats_panel_state_t *state)
{
    if (state == NULL) {
        return false;
    }
    const char *terminator = memchr(state->display_text, '\0',
                                    sizeof(state->display_text));
    if (terminator == NULL
            || state->display_mode > ATS_PANEL_DISPLAY_MODE_MENU
            || state->buzzer_action > ATS_PANEL_BUZZER_CONTINUOUS_OFF
            || state->ras_status > ATS_PANEL_RAS_ONLINE
            || state->armed_area_mask
                != ats_state_armed_mask(state->area_states)
            || state->alarm_area_mask
                != ats_state_alarm_area_mask(state->area_states)
            || state->global_alarm
                != (state->global_indicators[ATS_GLOBAL_ALARM] != 0U)) {
        return false;
    }
    for (const char *cursor = terminator + 1;
         cursor < state->display_text + sizeof(state->display_text);
         ++cursor) {
        if (*cursor != '\0') {
            return false;
        }
    }
    for (size_t i = 0; i < ATS_PANEL_GLOBAL_INDICATOR_COUNT; ++i) {
        if (state->global_indicators[i] > 3U) {
            return false;
        }
    }
    return true;
}

static bool write_groups(state_writer_t *writer,
                         const ats_panel_state_t *state, uint16_t mask)
{
    if ((mask & DELTA_BUS) != 0U
            && !(write_u8(writer, state->valid)
                 && write_u8(writer, state->stale)
                 && write_u64(writer, state->last_bus_activity_ms))) {
        return false;
    }
    if ((mask & DELTA_DISPLAY) != 0U
            && !(write_bytes(writer, state->display_text,
                             sizeof(state->display_text))
                 && write_u8(writer, state->cursor_row)
                 && write_u8(writer, state->cursor_column)
                 && write_u8(writer, state->display_mode))) {
        return false;
    }
    if ((mask & DELTA_LEDS) != 0U
            && !(write_bytes(writer, state->global_indicators,
                             sizeof(state->global_indicators))
                 && write_u32(writer, state->area_states)
                 && write_u16(writer, state->armed_area_mask)
                 && write_u16(writer, state->alarm_area_mask)
                 && write_u8(writer, state->global_alarm))) {
        return false;
    }
    if ((mask & DELTA_OVERLAY) != 0U
            && !(write_u8(writer, state->alarm_overlay_active)
                 && write_u8(writer, state->alarm_overlay_acknowledged)
                 && write_u64(writer, state->alarm_started_ms))) {
        return false;
    }
    if ((mask & DELTA_BUZZER) != 0U
            && !(write_u8(writer, state->buzzer_action)
                 && write_u32(writer, state->buzzer_event_id))) {
        return false;
    }
    if ((mask & DELTA_RAS) != 0U
            && !write_u8(writer, state->ras_status)) {
        return false;
    }
    return (mask & DELTA_CONFIG) == 0U
        || write_u64(writer, state->config_revision);
}

static bool read_bool(state_reader_t *reader, bool *value)
{
    uint8_t encoded;
    if (!read_u8(reader, &encoded) || encoded > 1U) {
        return false;
    }
    *value = encoded != 0U;
    return true;
}

static bool read_groups(state_reader_t *reader, ats_panel_state_t *state,
                        uint16_t mask)
{
    uint8_t encoded;
    if ((mask & DELTA_BUS) != 0U
            && !(read_bool(reader, &state->valid)
                 && read_bool(reader, &state->stale)
                 && read_u64(reader, &state->last_bus_activity_ms))) {
        return false;
    }
    if ((mask & DELTA_DISPLAY) != 0U) {
        if (!(read_bytes(reader, state->display_text,
                         sizeof(state->display_text))
              && read_u8(reader, &state->cursor_row)
              && read_u8(reader, &state->cursor_column)
              && read_u8(reader, &encoded))) {
            return false;
        }
        state->display_mode = (ats_panel_display_mode_t)encoded;
    }
    if ((mask & DELTA_LEDS) != 0U
            && !(read_bytes(reader, state->global_indicators,
                            sizeof(state->global_indicators))
                 && read_u32(reader, &state->area_states)
                 && read_u16(reader, &state->armed_area_mask)
                 && read_u16(reader, &state->alarm_area_mask)
                 && read_bool(reader, &state->global_alarm))) {
        return false;
    }
    if ((mask & DELTA_OVERLAY) != 0U
            && !(read_bool(reader, &state->alarm_overlay_active)
                 && read_bool(reader, &state->alarm_overlay_acknowledged)
                 && read_u64(reader, &state->alarm_started_ms))) {
        return false;
    }
    if ((mask & DELTA_BUZZER) != 0U) {
        if (!(read_u8(reader, &encoded)
              && read_u32(reader, &state->buzzer_event_id))) {
            return false;
        }
        state->buzzer_action = (ats_panel_buzzer_action_t)encoded;
    }
    if ((mask & DELTA_RAS) != 0U) {
        if (!read_u8(reader, &encoded)) {
            return false;
        }
        state->ras_status = (ats_panel_ras_status_t)encoded;
    }
    return (mask & DELTA_CONFIG) == 0U
        || read_u64(reader, &state->config_revision);
}

static uint16_t changed_groups(const ats_panel_state_t *base,
                               const ats_panel_state_t *current)
{
    uint16_t mask = 0;
    if (base->valid != current->valid || base->stale != current->stale
            || base->last_bus_activity_ms != current->last_bus_activity_ms) {
        mask |= DELTA_BUS;
    }
    if (memcmp(base->display_text, current->display_text,
               sizeof(base->display_text)) != 0
            || base->cursor_row != current->cursor_row
            || base->cursor_column != current->cursor_column
            || base->display_mode != current->display_mode) {
        mask |= DELTA_DISPLAY;
    }
    if (memcmp(base->global_indicators, current->global_indicators,
               sizeof(base->global_indicators)) != 0
            || base->area_states != current->area_states
            || base->armed_area_mask != current->armed_area_mask
            || base->alarm_area_mask != current->alarm_area_mask
            || base->global_alarm != current->global_alarm) {
        mask |= DELTA_LEDS;
    }
    if (base->alarm_overlay_active != current->alarm_overlay_active
            || base->alarm_overlay_acknowledged
                != current->alarm_overlay_acknowledged
            || base->alarm_started_ms != current->alarm_started_ms) {
        mask |= DELTA_OVERLAY;
    }
    if (base->buzzer_action != current->buzzer_action
            || base->buzzer_event_id != current->buzzer_event_id) {
        mask |= DELTA_BUZZER;
    }
    if (base->ras_status != current->ras_status) {
        mask |= DELTA_RAS;
    }
    if (base->config_revision != current->config_revision) {
        mask |= DELTA_CONFIG;
    }
    return mask;
}

static void bump_revision(ats_panel_state_t *state)
{
    if (state->revision < UINT64_MAX) {
        ++state->revision;
    }
}

static bool finish_change(ats_panel_state_t *state, bool changed)
{
    if (changed) {
        bump_revision(state);
    }
    return changed;
}

void ats_panel_state_init(ats_panel_state_t *state)
{
    if (state == NULL) {
        return;
    }
    memset(state, 0, sizeof(*state));
    state->stale = true;
}

bool ats_panel_state_set_bus_status(ats_panel_state_t *state, bool valid,
                                    bool stale, uint64_t last_activity_ms)
{
    if (state == NULL) {
        return false;
    }
    const bool changed = state->valid != valid || state->stale != stale
                      || state->last_bus_activity_ms != last_activity_ms;
    state->valid = valid;
    state->stale = stale;
    state->last_bus_activity_ms = last_activity_ms;
    return finish_change(state, changed);
}

bool ats_panel_state_set_display(ats_panel_state_t *state, const char *text,
                                 uint8_t cursor_row, uint8_t cursor_column,
                                 ats_panel_display_mode_t mode)
{
    if (state == NULL || text == NULL) {
        return false;
    }
    char bounded[ATS_PANEL_DISPLAY_TEXT_CAPACITY];
    size_t length = 0;
    while (length + 1U < sizeof(bounded) && text[length] != '\0') {
        bounded[length] = text[length];
        ++length;
    }
    bounded[length] = '\0';

    const bool changed = strcmp(state->display_text, bounded) != 0
                      || state->cursor_row != cursor_row
                      || state->cursor_column != cursor_column
                      || state->display_mode != mode;
    memset(state->display_text, 0, sizeof(state->display_text));
    memcpy(state->display_text, bounded, length + 1U);
    state->cursor_row = cursor_row;
    state->cursor_column = cursor_column;
    state->display_mode = mode;
    return finish_change(state, changed);
}

bool ats_panel_state_set_led_payload(
    ats_panel_state_t *state,
    const uint8_t payload[ATS_LED_PAYLOAD_LENGTH])
{
    if (state == NULL || payload == NULL) {
        return false;
    }

    uint8_t globals[ATS_PANEL_GLOBAL_INDICATOR_COUNT];
    for (size_t i = 0; i < ATS_PANEL_GLOBAL_INDICATOR_COUNT; ++i) {
        globals[i] = ats_state_global(payload, (ats_global_indicator_t)i);
    }
    const uint32_t areas = ats_state_pack_areas(payload);
    const uint16_t armed = ats_state_armed_mask(areas);
    const uint16_t alarms = ats_state_alarm_area_mask(areas);
    const bool global_alarm = ats_state_global_alarm(payload);
    const bool changed =
        memcmp(state->global_indicators, globals, sizeof(globals)) != 0
        || state->area_states != areas
        || state->armed_area_mask != armed
        || state->alarm_area_mask != alarms
        || state->global_alarm != global_alarm;

    memcpy(state->global_indicators, globals, sizeof(globals));
    state->area_states = areas;
    state->armed_area_mask = armed;
    state->alarm_area_mask = alarms;
    state->global_alarm = global_alarm;
    return finish_change(state, changed);
}

bool ats_panel_state_set_alarm_overlay(ats_panel_state_t *state, bool active,
                                       bool acknowledged,
                                       uint64_t started_ms)
{
    if (state == NULL) {
        return false;
    }
    const bool changed = state->alarm_overlay_active != active
                      || state->alarm_overlay_acknowledged != acknowledged
                      || state->alarm_started_ms != started_ms;
    state->alarm_overlay_active = active;
    state->alarm_overlay_acknowledged = acknowledged;
    state->alarm_started_ms = started_ms;
    return finish_change(state, changed);
}

ats_alarm_transition_t ats_panel_state_track_alarm(ats_panel_state_t *state,
                                                   uint64_t now_ms)
{
    if (state == NULL) {
        return ATS_ALARM_TRANSITION_NONE;
    }
    if (state->global_alarm && !state->alarm_overlay_active) {
        ats_panel_state_set_alarm_overlay(state, true, false, now_ms);
        return ATS_ALARM_TRANSITION_STARTED;
    }
    if (!state->global_alarm && state->alarm_overlay_active) {
        ats_panel_state_set_alarm_overlay(state, false, false, 0);
        return ATS_ALARM_TRANSITION_CLEARED;
    }
    return ATS_ALARM_TRANSITION_NONE;
}

bool ats_panel_state_acknowledge_alarm(ats_panel_state_t *state)
{
    if (state == NULL || !state->alarm_overlay_active) {
        return false;
    }
    ats_panel_state_set_alarm_overlay(state, true, true,
                                      state->alarm_started_ms);
    return true;
}

bool ats_panel_state_set_buzzer(ats_panel_state_t *state,
                                ats_panel_buzzer_action_t action,
                                uint32_t event_id)
{
    if (state == NULL) {
        return false;
    }
    const bool changed = state->buzzer_action != action
                      || state->buzzer_event_id != event_id;
    state->buzzer_action = action;
    state->buzzer_event_id = event_id;
    return finish_change(state, changed);
}

bool ats_panel_state_set_ras_status(ats_panel_state_t *state,
                                    ats_panel_ras_status_t status)
{
    if (state == NULL || state->ras_status == status) {
        return false;
    }
    state->ras_status = status;
    bump_revision(state);
    return true;
}

bool ats_panel_state_set_config_revision(ats_panel_state_t *state,
                                         uint64_t config_revision)
{
    if (state == NULL || state->config_revision == config_revision) {
        return false;
    }
    state->config_revision = config_revision;
    bump_revision(state);
    return true;
}

bool ats_panel_state_serialize_snapshot(const ats_panel_state_t *state,
                                        uint8_t *output, size_t capacity,
                                        size_t *output_length)
{
    if (output_length != NULL) {
        *output_length = 0;
    }
    if (!panel_state_values_valid(state) || output == NULL
            || output_length == NULL) {
        return false;
    }

    state_writer_t writer = {
        .data = output,
        .capacity = capacity,
    };
    if (!(write_header(&writer, STATE_WIRE_SNAPSHOT)
          && write_groups(&writer, state, DELTA_ALL)
          && write_u64(&writer, state->revision))
            || writer.position != ATS_PANEL_STATE_SNAPSHOT_MAX_SIZE) {
        return false;
    }
    *output_length = writer.position;
    return true;
}

bool ats_panel_state_deserialize_snapshot(const uint8_t *input, size_t length,
                                          ats_panel_state_t *state)
{
    if (input == NULL || state == NULL
            || length != ATS_PANEL_STATE_SNAPSHOT_MAX_SIZE) {
        return false;
    }

    state_reader_t reader = {
        .data = input,
        .length = length,
    };
    ats_panel_state_t candidate;
    ats_panel_state_init(&candidate);
    if (!(read_header(&reader, STATE_WIRE_SNAPSHOT)
          && read_groups(&reader, &candidate, DELTA_ALL)
          && read_u64(&reader, &candidate.revision))
            || reader.position != reader.length
            || !panel_state_values_valid(&candidate)) {
        return false;
    }
    *state = candidate;
    return true;
}

bool ats_panel_state_serialize_delta(const ats_panel_state_t *base,
                                     const ats_panel_state_t *current,
                                     uint8_t *output, size_t capacity,
                                     size_t *output_length)
{
    if (output_length != NULL) {
        *output_length = 0;
    }
    if (!panel_state_values_valid(base)
            || !panel_state_values_valid(current)
            || current->revision < base->revision || output == NULL
            || output_length == NULL) {
        return false;
    }

    const uint16_t mask = changed_groups(base, current);
    if (mask != 0U && current->revision == base->revision) {
        return false;
    }
    state_writer_t writer = {
        .data = output,
        .capacity = capacity,
    };
    if (!(write_header(&writer, STATE_WIRE_DELTA)
          && write_u64(&writer, base->revision)
          && write_u64(&writer, current->revision)
          && write_u16(&writer, mask)
          && write_groups(&writer, current, mask))) {
        return false;
    }
    *output_length = writer.position;
    return true;
}

bool ats_panel_state_apply_delta(ats_panel_state_t *state,
                                 const uint8_t *input, size_t length)
{
    if (!panel_state_values_valid(state) || input == NULL) {
        return false;
    }

    state_reader_t reader = {
        .data = input,
        .length = length,
    };
    uint64_t base_revision;
    uint64_t target_revision;
    uint16_t mask;
    ats_panel_state_t candidate = *state;
    if (!(read_header(&reader, STATE_WIRE_DELTA)
          && read_u64(&reader, &base_revision)
          && read_u64(&reader, &target_revision)
          && read_u16(&reader, &mask))
            || base_revision != state->revision
            || target_revision < base_revision
            || (mask & ~DELTA_ALL) != 0U
            || (mask != 0U && target_revision == base_revision)
            || !read_groups(&reader, &candidate, mask)
            || reader.position != reader.length) {
        return false;
    }
    candidate.revision = target_revision;
    if (!panel_state_values_valid(&candidate)) {
        return false;
    }
    *state = candidate;
    return true;
}
