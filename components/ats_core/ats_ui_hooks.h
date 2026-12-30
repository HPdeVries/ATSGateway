#pragma once

#include <stdbool.h>

#include "ats_panel_state.h"

/* How the display-free core modules (MQTT, wireless link) reach whatever
 * UI is present. The panel firmware registers the display here; a headless
 * build registers nothing and every call falls back to a harmless default. */
typedef struct {
    void (*show_message)(bool error, const char *text);
    void (*apply_remote_state)(const ats_panel_state_t *state);
    void (*set_link_online)(bool online);
    /* Area names or profiles were taken over from the master and saved. */
    void (*config_followed)(void);
} ats_ui_hooks_t;

/** Copies the table. Call once from app_main before the tasks that use the
 * wrappers below run; a call that races a wrapper sees each hook either unset
 * or fully set, because every pointer is read once. */
void ats_ui_hooks_register(const ats_ui_hooks_t *hooks);

/** No-op when unset. */
void ats_ui_show_message(bool error, const char *text);
/** No-op when unset. */
void ats_ui_apply_remote_state(const ats_panel_state_t *state);
/** No-op when unset. */
void ats_ui_set_link_online(bool online);
/** No-op when unset. Called from the wireless session task. */
void ats_ui_config_followed(void);
