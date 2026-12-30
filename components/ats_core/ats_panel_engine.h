#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ats_panel_state.h"
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* The canonical panel model of a wired panel. The engine decodes the text,
 * LED and buzzer frames addressed to this RAS, owns the LCD emulator and the
 * alarm tracker, publishes the result to MQTT and the wireless secondaries,
 * and then tells one observer (the local screen, if any) that it changed.
 * It knows nothing about a display or a buzzer: whoever observes it decides
 * what to show and what to sound. */

/* Called on the engine task after every change; must not block. */
typedef void (*ats_panel_engine_observer_t)(void *context);

/* Wired role only: creates the queue, the state lock and the engine task. */
esp_err_t ats_panel_engine_init(void);

void ats_panel_engine_set_observer(ats_panel_engine_observer_t observer,
                                   void *context);

/* Bus task: queues the frames for this RAS. Never blocks. */
void ats_panel_engine_process_rx_block(const uint8_t *data, size_t length);

/* Copies the current model under its lock. */
void ats_panel_engine_get_state(ats_panel_state_t *out);

/* Marks the active alarm as acknowledged. False when no alarm is active or
 * the engine is not running. */
bool ats_panel_engine_acknowledge_alarm(void);

/* Recomputes config_revision from the saved area names. */
void ats_panel_engine_settings_changed(void);

/* The emulated LCD as right-trimmed rows, "-" when it is empty. */
void ats_panel_engine_format_compact_text(char *text, size_t capacity);

void ats_panel_engine_get_frame_stats(uint32_t *text_frames,
                                      uint32_t *led_frames,
                                      uint32_t *dropped_frames);

#ifdef __cplusplus
}
#endif
