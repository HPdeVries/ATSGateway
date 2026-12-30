#include "ats_ui_hooks.h"

/* Written once by ats_ui_hooks_register() during app_main. The wrappers load
 * each pointer into a local before testing it, so a concurrent first
 * registration is seen per hook as unset or set, never torn (aligned 32-bit
 * stores are atomic on the ESP32). */
static ats_ui_hooks_t s_hooks;

void ats_ui_hooks_register(const ats_ui_hooks_t *hooks)
{
    if (hooks != NULL) {
        s_hooks = *hooks;
    }
}

void ats_ui_show_message(bool error, const char *text)
{
    void (*const hook)(bool, const char *) = s_hooks.show_message;
    if (hook != NULL) {
        hook(error, text);
    }
}

void ats_ui_apply_remote_state(const ats_panel_state_t *state)
{
    void (*const hook)(const ats_panel_state_t *) = s_hooks.apply_remote_state;
    if (hook != NULL) {
        hook(state);
    }
}

void ats_ui_set_link_online(bool online)
{
    void (*const hook)(bool) = s_hooks.set_link_online;
    if (hook != NULL) {
        hook(online);
    }
}

void ats_ui_config_followed(void)
{
    void (*const hook)(void) = s_hooks.config_followed;
    if (hook != NULL) {
        hook();
    }
}
