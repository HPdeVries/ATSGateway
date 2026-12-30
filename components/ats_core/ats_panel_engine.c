#include "ats_panel_engine.h"

#include <inttypes.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "ats_lcd_emulator.h"
#include "ats_mqtt.h"
#include "ats_protocol.h"
#include "ats_wireless_master.h"
#include "ats_wireless_protocol.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

/* The longest observed payload is the 20-byte startup text frame; LED
 * frames are seven. A length byte can still announce up to 255, so an
 * over-long frame is dropped rather than truncated. */
#define ATS_PANEL_ENGINE_MAX_PAYLOAD     64
#define ATS_PANEL_ENGINE_QUEUE_LENGTH    8
#define ATS_PANEL_ENGINE_TASK_STACK      4096
/* Below the bus task (10) on the same scale, on core 0 with Wi-Fi. */
#define ATS_PANEL_ENGINE_TASK_PRIORITY   5
#define ATS_PANEL_ENGINE_TASK_CORE       0

/* The captured buzzer controls all arrive as a single-byte text payload. */
#define ATS_SINGLE_CONTROL_LENGTH        0x01
#define ATS_BUZZER_DOUBLE_BEEP           0x16
#define ATS_BUZZER_CONTINUOUS_ON         0x19
#define ATS_BUZZER_CONTINUOUS_OFF        0x1A

static const char *TAG = "ats_engine";

typedef enum {
    ENGINE_EVENT_TEXT,
    ENGINE_EVENT_LEDS,
    /* The model changed outside the bus (acknowledgement, settings): only
     * publish and notify. */
    ENGINE_EVENT_REFRESH,
} engine_event_type_t;

typedef struct {
    engine_event_type_t type;
    uint8_t length;
    uint8_t payload[ATS_PANEL_ENGINE_MAX_PAYLOAD];
} engine_event_t;

static QueueHandle_t s_queue;
static SemaphoreHandle_t s_lock;
/* s_state and s_lcd are written on the engine task and read elsewhere, both
 * only under s_lock. */
static ats_panel_state_t s_state;
static ats_lcd_emulator_t s_lcd;
static uint32_t s_buzzer_event_id;
/* Volatile so the context is stored before the observer that uses it. */
static ats_panel_engine_observer_t volatile s_observer;
static void *volatile s_observer_context;
static atomic_bool s_settings_dirty;
static _Atomic uint32_t s_text_frames;
static _Atomic uint32_t s_led_frames;
static _Atomic uint32_t s_dropped_frames;
static bool s_ready;

static void engine_lock(void)
{
    (void)xSemaphoreTake(s_lock, portMAX_DELAY);
}

static void engine_unlock(void)
{
    (void)xSemaphoreGive(s_lock);
}

static bool decode_buzzer_control(const uint8_t *payload, size_t length,
                                  ats_panel_buzzer_action_t *action)
{
    if (length != ATS_SINGLE_CONTROL_LENGTH) {
        return false;
    }
    switch (payload[0]) {
    case ATS_BUZZER_DOUBLE_BEEP:
        *action = ATS_PANEL_BUZZER_DOUBLE_BEEP;
        return true;
    case ATS_BUZZER_CONTINUOUS_ON:
        *action = ATS_PANEL_BUZZER_CONTINUOUS_ON;
        return true;
    case ATS_BUZZER_CONTINUOUS_OFF:
        *action = ATS_PANEL_BUZZER_CONTINUOUS_OFF;
        return true;
    default:
        return false;
    }
}

/* Caller holds s_lock. Every action gets a fresh non-zero event id, so an
 * observer (and every snapshot a secondary receives) can tell a new beep
 * from a repeated report of the last one. */
static void record_buzzer_action(ats_panel_buzzer_action_t action)
{
    if (action == ATS_PANEL_BUZZER_NONE) {
        return;
    }
    ++s_buzzer_event_id;
    if (s_buzzer_event_id == 0) {
        ++s_buzzer_event_id;
    }
    ats_panel_state_set_buzzer(&s_state, action, s_buzzer_event_id);
}

/* The area-name revision travels in the mirrored panel state, so a wireless
 * panel can tell "the master changed a name" from "we already agree" without
 * pulling anything. Reads the settings before taking s_lock, so the MQTT
 * settings lock is never held inside the engine's. When that lock is busy the
 * revision is left alone and the dirty flag set again, so the next event
 * retries; a revision computed from defaults would announce a change that
 * never happened. */
static void refresh_config_revision(void)
{
    ats_mqtt_settings_t settings;
    if (ats_mqtt_try_get_settings(&settings) != ESP_OK) {
        atomic_store(&s_settings_dirty, true);
        return;
    }
    const uint64_t revision =
        ats_wireless_config_area_revision(settings.area_names);
    engine_lock();
    ats_panel_state_set_config_revision(&s_state, revision);
    engine_unlock();
}

/* Applies one event under s_lock and leaves a copy of the result in
 * snapshot, so everything after this runs without the lock. */
static ats_lcd_signal_t apply_event(const engine_event_t *event,
                                    ats_panel_state_t *snapshot)
{
    ats_lcd_signal_t signal = ATS_LCD_SIGNAL_NONE;
    const uint64_t now_ms = (uint64_t)(esp_timer_get_time() / 1000);

    engine_lock();
    if (event->type != ENGINE_EVENT_REFRESH) {
        ats_panel_state_set_bus_status(&s_state, true, false, now_ms);
        ats_panel_state_set_ras_status(&s_state, ATS_PANEL_RAS_ONLINE);
    }

    if (event->type == ENGINE_EVENT_TEXT) {
        const ats_lcd_apply_result_t result =
            ats_lcd_emulator_apply(&s_lcd, event->payload, event->length);
        signal = result.signal;
        char text[ATS_PANEL_DISPLAY_TEXT_CAPACITY];
        ats_lcd_emulator_format(&s_lcd, text, sizeof(text));
        ats_panel_state_set_display(&s_state, text, s_lcd.cursor_row,
                                    s_lcd.cursor_column,
                                    ats_lcd_emulator_mode(text));
        record_buzzer_action(result.buzzer);

        ats_panel_buzzer_action_t control;
        if (decode_buzzer_control(event->payload, event->length, &control)) {
            record_buzzer_action(control);
        }
    } else if (event->type == ENGINE_EVENT_LEDS) {
        ats_panel_state_set_led_payload(&s_state, event->payload);
    }

    (void)ats_panel_state_track_alarm(&s_state, now_ms);
    *snapshot = s_state;
    engine_unlock();
    return signal;
}

static void engine_task(void *argument)
{
    (void)argument;
    engine_event_t event;
    ats_panel_state_t snapshot;
    uint32_t events_seen = 0;

    for (;;) {
        if (xQueueReceive(s_queue, &event, portMAX_DELAY) != pdTRUE) {
            continue;
        }
        if (atomic_exchange(&s_settings_dirty, false)) {
            refresh_config_revision();
        }

        if (event.type == ENGINE_EVENT_TEXT) {
            ++s_text_frames;
        } else if (event.type == ENGINE_EVENT_LEDS) {
            ++s_led_frames;
        }
        const ats_lcd_signal_t signal = apply_event(&event, &snapshot);

        if (signal == ATS_LCD_SIGNAL_AREA_REJECTED) {
            ats_mqtt_report_area_selection_rejection();
            ESP_LOGI(TAG, "captured standalone area-selection rejection 13");
        } else if (signal == ATS_LCD_SIGNAL_KEYPAD_REJECTED) {
            ats_mqtt_report_keypad_rejection();
            ESP_LOGI(TAG, "captured keypad rejection/reset control 12 %02X 13",
                     event.payload[1]);
        }
        if (event.type == ENGINE_EVENT_LEDS) {
            ats_mqtt_update_alarm_status(&snapshot);
        }
        (void)ats_wireless_master_publish_state(&snapshot);

        const ats_panel_engine_observer_t observer = s_observer;
        if (observer != NULL) {
            observer(s_observer_context);
        }

        /* Once, after a representative amount of traffic, so a bench run
         * shows how much of ATS_PANEL_ENGINE_TASK_STACK is really used. */
        if (events_seen < 500 && ++events_seen == 500) {
            ESP_LOGI(TAG, "engine task stack high-water mark: %u bytes free",
                     (unsigned)(uxTaskGetStackHighWaterMark(NULL)
                                * sizeof(StackType_t)));
        }
    }
}

esp_err_t ats_panel_engine_init(void)
{
    if (s_ready) {
        return ESP_OK;
    }
    s_queue = xQueueCreate(ATS_PANEL_ENGINE_QUEUE_LENGTH,
                           sizeof(engine_event_t));
    s_lock = xSemaphoreCreateMutex();
    if (s_queue == NULL || s_lock == NULL) {
        return ESP_ERR_NO_MEM;
    }

    ats_panel_state_init(&s_state);
    /* The screen shows this until the alarm panel writes its own text, and
     * the first published snapshot carries it to the secondaries. */
    ats_lcd_emulator_init(&s_lcd);
    memcpy(s_lcd.cells[0], "ATS Touch gereed", strlen("ATS Touch gereed"));
    memcpy(s_lcd.cells[1], "Touch-keypad actief",
           strlen("Touch-keypad actief"));
    char text[ATS_PANEL_DISPLAY_TEXT_CAPACITY];
    ats_lcd_emulator_format(&s_lcd, text, sizeof(text));
    ats_panel_state_set_display(&s_state, text, s_lcd.cursor_row,
                                s_lcd.cursor_column,
                                ATS_PANEL_DISPLAY_MODE_NORMAL);
    refresh_config_revision();

    const BaseType_t created = xTaskCreatePinnedToCore(
        engine_task, "ats_engine", ATS_PANEL_ENGINE_TASK_STACK, NULL,
        ATS_PANEL_ENGINE_TASK_PRIORITY, NULL, ATS_PANEL_ENGINE_TASK_CORE);
    if (created != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    s_ready = true;
    ESP_LOGI(TAG, "panel engine started");
    return ESP_OK;
}

void ats_panel_engine_set_observer(ats_panel_engine_observer_t observer,
                                   void *context)
{
    /* Set once during startup, before the observer can be called. */
    s_observer_context = context;
    s_observer = observer;
}

/* A refresh that does not fit is not lost: the model already holds the
 * change, and the next bus frame publishes and notifies it. */
static void queue_refresh(void)
{
    const engine_event_t event = {.type = ENGINE_EVENT_REFRESH};
    if (xQueueSend(s_queue, &event, 0) != pdTRUE) {
        ESP_LOGD(TAG, "engine queue full; refresh follows the next frame");
    }
}

void ats_panel_engine_process_rx_block(const uint8_t *data, size_t length)
{
    if (!s_ready || data == NULL) {
        return;
    }

    const uint8_t output_group =
        ats_group(ATS_GROUP_OUTPUT_BASE, ats_mqtt_get_panel_id());
    size_t offset = 0;
    ats_frame_t frame;
    ats_scan_result_t result;

    while ((result = ats_frame_scan(data, length, &offset, &frame))
               != ATS_SCAN_END) {
        if (result == ATS_SCAN_TRUNCATED) {
            break;
        }
        if (result == ATS_SCAN_BAD_CHECKSUM) {
            /* Only report a candidate that was addressed to this panel, so a
             * neighbouring RAS does not add noise to the diagnostics. */
            if (frame.group == output_group
                    && (frame.subcommand == ATS_SUBCOMMAND_TEXT
                        || frame.subcommand == ATS_SUBCOMMAND_LED_CONTROL)) {
                ESP_LOGW(TAG,
                         "ignored display/control frame with bad checksum"
                         " (sub 0x%02X, len %u)",
                         frame.subcommand,
                         (unsigned)frame.payload_length);
            }
            continue;
        }
        if (result != ATS_SCAN_FRAME
                || frame.group != output_group
                || (frame.subcommand != ATS_SUBCOMMAND_TEXT
                    && frame.subcommand != ATS_SUBCOMMAND_LED_CONTROL)) {
            continue;
        }

        if (frame.payload_length > ATS_PANEL_ENGINE_MAX_PAYLOAD) {
            ++s_dropped_frames;
            ESP_LOGW(TAG,
                     "dropped display/control frame with %u-byte payload",
                     (unsigned)frame.payload_length);
            continue;
        }

        const bool is_led_frame =
            frame.subcommand == ATS_SUBCOMMAND_LED_CONTROL;
        if (is_led_frame && frame.payload_length != ATS_LED_PAYLOAD_LENGTH) {
            ESP_LOGW(TAG, "ignored LED/control payload length %u",
                     (unsigned)frame.payload_length);
            continue;
        }

        engine_event_t event = {
            .type = is_led_frame ? ENGINE_EVENT_LEDS : ENGINE_EVENT_TEXT,
            .length = frame.payload_length,
        };
        if (frame.payload_length > 0) {
            memcpy(event.payload, frame.payload, frame.payload_length);
        }

        if (xQueueSend(s_queue, &event, 0) != pdTRUE) {
            const uint32_t dropped = ++s_dropped_frames;
            ESP_LOGW(TAG, "engine queue full; dropped event #%" PRIu32,
                     dropped);
        }
    }
}

void ats_panel_engine_get_state(ats_panel_state_t *out)
{
    if (out == NULL) {
        return;
    }
    if (!s_ready) {
        ats_panel_state_init(out);
        return;
    }
    engine_lock();
    *out = s_state;
    engine_unlock();
}

bool ats_panel_engine_acknowledge_alarm(void)
{
    if (!s_ready) {
        return false;
    }
    engine_lock();
    const bool acknowledged = ats_panel_state_acknowledge_alarm(&s_state);
    engine_unlock();
    if (acknowledged) {
        queue_refresh();
    }
    return acknowledged;
}

void ats_panel_engine_settings_changed(void)
{
    if (!s_ready) {
        return;
    }
    /* Recomputed on the engine task: the caller may be holding locks the
     * settings read would need. */
    atomic_store(&s_settings_dirty, true);
    queue_refresh();
}

void ats_panel_engine_format_compact_text(char *text, size_t capacity)
{
    if (text == NULL || capacity == 0U) {
        return;
    }
    if (!s_ready) {
        snprintf(text, capacity, "-");
        return;
    }
    engine_lock();
    ats_lcd_emulator_format_compact(&s_lcd, text, capacity);
    engine_unlock();
}

void ats_panel_engine_get_frame_stats(uint32_t *text_frames,
                                      uint32_t *led_frames,
                                      uint32_t *dropped_frames)
{
    if (text_frames != NULL) {
        *text_frames = s_text_frames;
    }
    if (led_frames != NULL) {
        *led_frames = s_led_frames;
    }
    if (dropped_frames != NULL) {
        *dropped_frames = s_dropped_frames;
    }
}
