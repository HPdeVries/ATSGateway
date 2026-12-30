#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ats_state.h"

#ifdef __cplusplus
extern "C" {
#endif

#define ATS_PANEL_DISPLAY_TEXT_CAPACITY 197U
#define ATS_PANEL_GLOBAL_INDICATOR_COUNT 4U
#define ATS_PANEL_STATE_SNAPSHOT_MAX_SIZE 259U
#define ATS_PANEL_STATE_DELTA_MAX_SIZE 269U

typedef enum {
    ATS_PANEL_DISPLAY_MODE_UNKNOWN,
    ATS_PANEL_DISPLAY_MODE_NORMAL,
    ATS_PANEL_DISPLAY_MODE_CODE_ENTRY,
    ATS_PANEL_DISPLAY_MODE_MENU,
} ats_panel_display_mode_t;

typedef enum {
    ATS_PANEL_BUZZER_NONE,
    ATS_PANEL_BUZZER_DOUBLE_BEEP,
    ATS_PANEL_BUZZER_REJECTION_FOUR,
    ATS_PANEL_BUZZER_REJECTION_SIX,
    ATS_PANEL_BUZZER_CONTINUOUS_ON,
    ATS_PANEL_BUZZER_CONTINUOUS_OFF,
} ats_panel_buzzer_action_t;

typedef enum {
    ATS_PANEL_RAS_INACTIVE,
    ATS_PANEL_RAS_ANNOUNCE_PENDING,
    ATS_PANEL_RAS_WAITING_FOR_CONFIG,
    ATS_PANEL_RAS_ONLINE,
} ats_panel_ras_status_t;

typedef struct {
    bool valid;
    bool stale;
    uint64_t last_bus_activity_ms;
    char display_text[ATS_PANEL_DISPLAY_TEXT_CAPACITY];
    uint8_t cursor_row;
    uint8_t cursor_column;
    ats_panel_display_mode_t display_mode;
    uint8_t global_indicators[ATS_PANEL_GLOBAL_INDICATOR_COUNT];
    uint32_t area_states;
    uint16_t armed_area_mask;
    uint16_t alarm_area_mask;
    bool global_alarm;
    bool alarm_overlay_active;
    bool alarm_overlay_acknowledged;
    uint64_t alarm_started_ms;
    ats_panel_buzzer_action_t buzzer_action;
    uint32_t buzzer_event_id;
    ats_panel_ras_status_t ras_status;
    uint64_t revision;
    uint64_t config_revision;
} ats_panel_state_t;

void ats_panel_state_init(ats_panel_state_t *state);

bool ats_panel_state_set_bus_status(ats_panel_state_t *state, bool valid,
                                    bool stale, uint64_t last_activity_ms);
bool ats_panel_state_set_display(ats_panel_state_t *state, const char *text,
                                 uint8_t cursor_row, uint8_t cursor_column,
                                 ats_panel_display_mode_t mode);
bool ats_panel_state_set_led_payload(
    ats_panel_state_t *state,
    const uint8_t payload[ATS_LED_PAYLOAD_LENGTH]);
bool ats_panel_state_set_alarm_overlay(ats_panel_state_t *state, bool active,
                                       bool acknowledged,
                                       uint64_t started_ms);
typedef enum {
    ATS_ALARM_TRANSITION_NONE,
    ATS_ALARM_TRANSITION_STARTED,
    ATS_ALARM_TRANSITION_CLEARED,
} ats_alarm_transition_t;

/* Follows state->global_alarm and keeps alarm_overlay_active/acknowledged/
 * alarm_started_ms in step with it. Returns the transition that just
 * happened; an acknowledgement survives until the alarm clears. */
ats_alarm_transition_t ats_panel_state_track_alarm(ats_panel_state_t *state,
                                                   uint64_t now_ms);
/* Marks the active alarm as acknowledged; false if no alarm is active. */
bool ats_panel_state_acknowledge_alarm(ats_panel_state_t *state);
bool ats_panel_state_set_buzzer(ats_panel_state_t *state,
                                ats_panel_buzzer_action_t action,
                                uint32_t event_id);
bool ats_panel_state_set_ras_status(ats_panel_state_t *state,
                                    ats_panel_ras_status_t status);
bool ats_panel_state_set_config_revision(ats_panel_state_t *state,
                                         uint64_t config_revision);

bool ats_panel_state_serialize_snapshot(const ats_panel_state_t *state,
                                        uint8_t *output, size_t capacity,
                                        size_t *output_length);
bool ats_panel_state_deserialize_snapshot(const uint8_t *input, size_t length,
                                          ats_panel_state_t *state);
bool ats_panel_state_serialize_delta(const ats_panel_state_t *base,
                                     const ats_panel_state_t *current,
                                     uint8_t *output, size_t capacity,
                                     size_t *output_length);
bool ats_panel_state_apply_delta(ats_panel_state_t *state,
                                 const uint8_t *input, size_t length);

#ifdef __cplusplus
}
#endif
