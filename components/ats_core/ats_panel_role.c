#include "ats_panel_role.h"

#include <stdint.h>

#include "nvs.h"
#include "nvs_flash.h"

#define ATS_PANEL_ROLE_NVS_NAMESPACE "ats_mqtt"
#define ATS_PANEL_ROLE_NVS_KEY       "role"
/* The role has lived in the settings record since version 7. It is read here
 * rather than through ats_mqtt because the role decides which subsystems
 * start at all, long before the settings task exists.
 *
 * A minimum on purpose, never an equality: this key is written by ats_mqtt,
 * whose version advances whenever any unrelated setting is added. Requiring
 * an exact match turns every wireless panel back into a master on the next
 * bump, silently and only after a reboot -- which is what version 8 did when
 * it added the keypad switch. */
#define ATS_PANEL_ROLE_MINIMUM_SETTINGS_VERSION 7

static ats_panel_role_t s_role = ATS_PANEL_ROLE_WIRED;

ats_panel_role_t ats_panel_role_load(void)
{
    s_role = ATS_PANEL_ROLE_WIRED;

    if (nvs_flash_init() != ESP_OK) {
        return s_role;
    }

    nvs_handle_t handle;
    if (nvs_open(ATS_PANEL_ROLE_NVS_NAMESPACE, NVS_READONLY, &handle)
            != ESP_OK) {
        return s_role;
    }

    uint8_t settings_version = 0;
    const esp_err_t version_result = nvs_get_u8(handle, "version",
                                                &settings_version);
    uint8_t stored_role = ATS_PANEL_ROLE_WIRED;
    esp_err_t role_result = ESP_ERR_NVS_NOT_FOUND;
    if (version_result == ESP_OK
            && settings_version >= ATS_PANEL_ROLE_MINIMUM_SETTINGS_VERSION) {
        role_result = nvs_get_u8(handle, ATS_PANEL_ROLE_NVS_KEY,
                                 &stored_role);
    }
    nvs_close(handle);

    if (role_result == ESP_OK
            && stored_role == ATS_PANEL_ROLE_WIRELESS_SECONDARY) {
        s_role = ATS_PANEL_ROLE_WIRELESS_SECONDARY;
    }
    return s_role;
}

ats_panel_role_t ats_panel_role_get(void)
{
    return s_role;
}
