#include <stdbool.h>

#include "esp_app_desc.h"
#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "sdkconfig.h"

#include "ats_bus_sniffer.h"
#include "ats_input_arbiter.h"
#include "ats_mqtt.h"
#include "ats_ota.h"
#include "ats_panel_engine.h"
#include "ats_panel_role.h"
#include "ats_wireless_config.h"
#include "gw_portal.h"
#include "gw_setup.h"
#include "gw_web.h"

/* The bootloader hook (bootloader_components/gw_boot_rs485) drives the RS485
 * enable low before the app exists. It cannot see the ats_core Kconfig and
 * hardcodes GPIO21, so the app's setting must name the same pin. */
_Static_assert(CONFIG_ATS_BUS_DE_GPIO == 21,
               "the ESP32-S3-RS485-CAN drives RS485_EN from GPIO21");

static const char *TAG = "ats_gateway";

/*
 * The gateway is the wired panel by definition: it has no screen to choose
 * another role on. A stored wireless role (NVS carried over from a touch
 * panel, or written by mistake) is put back to wired and the gateway
 * restarts, because the role decides which subsystems start at boot.
 * Monitoring goes back on with it: a former secondary never chose an RS485
 * address, so the gateway must not answer on the bus until the user does.
 * Returns true when a restart has been requested.
 */
static bool restore_wired_role(ats_panel_role_t role)
{
    if (role == ATS_PANEL_ROLE_WIRED) {
        return false;
    }

    ESP_LOGW(TAG, "stored panel role is not wired; restoring wired role "
                  "in monitoring mode and restarting");
    ats_mqtt_settings_t settings;
    /* The MQTT task has only just started and may briefly hold the
     * settings lock, so a busy lock is worth a few more tries. */
    esp_err_t read_result = ESP_ERR_TIMEOUT;
    for (int attempt = 0; attempt < 5 && read_result == ESP_ERR_TIMEOUT;
         ++attempt) {
        read_result = ats_mqtt_try_get_settings(&settings);
    }
    if (read_result != ESP_OK) {
        /* Saving defaults here would wipe the Wi-Fi and MQTT credentials. */
        ESP_LOGE(TAG, "could not read the settings (%s); RS485 stays off",
                 esp_err_to_name(read_result));
        return true;
    }
    settings.role = ATS_PANEL_ROLE_WIRED;
    settings.bus_monitor_mode = true;
    settings.control_enabled = false;

    char error_text[96] = "";
    const esp_err_t save_result = ats_mqtt_save_settings(
        &settings, error_text, sizeof(error_text));
    if (save_result != ESP_OK) {
        ESP_LOGE(TAG, "could not save the wired role (%s: %s); RS485 stays "
                      "off", esp_err_to_name(save_result), error_text);
        return true;
    }
    /* The settings task persists the save before it handles the reboot, so
     * the restart cannot overtake the NVS write. */
    if (ats_mqtt_request_reboot() != ESP_OK) {
        esp_restart();
    }
    return true;
}

/* Hourly internal-heap figure: a steadily falling value means a leak. */
static void log_heap_cb(void *argument)
{
    (void)argument;
    ESP_LOGI(TAG, "heap: internal free %u, minimum %u",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL));
}

static void start_heap_log(void)
{
    const esp_timer_create_args_t args = {.callback = log_heap_cb,
                                          .name = "gw_heap_log"};
    esp_timer_handle_t timer = NULL;
    if (esp_timer_create(&args, &timer) == ESP_OK) {
        (void)esp_timer_start_periodic(timer, 3600ULL * 1000000ULL);
    }
}

/* From the setup task, once, when the first-run setup AP stops. */
static void start_bus_after_setup(void)
{
    ESP_LOGI(TAG, "setup finished; starting RS485");
    ats_bus_sniffer_start();
}

void app_main(void)
{
    /* GPIO21 is already low from the bootloader hook; latch it here as well
     * before anything else can run, see ats_bus_sniffer.c. */
    ats_bus_sniffer_prepare_receive_idle();
    ESP_LOGI(TAG, "ATS gateway firmware %s",
             esp_app_get_description()->version);
    start_heap_log();
    const ats_panel_role_t panel_role = ats_panel_role_load();
    /* The operating lease guards the single logical RAS keypad; the wireless
     * panels offer keys through it, so it exists before any of them can. */
    ats_input_arbiter_init();
    ats_wireless_config_init();

    const esp_err_t mqtt_result = ats_mqtt_init();
    if (mqtt_result != ESP_OK) {
        ESP_LOGW(TAG, "MQTT settings/monitoring unavailable (%s)",
                 esp_err_to_name(mqtt_result));
    } else if (restore_wired_role(panel_role)) {
        return;
    }

    /* The engine must exist before the bus task hands it the first frame. */
    const esp_err_t engine_result = ats_panel_engine_init();
    if (engine_result != ESP_OK) {
        ESP_LOGE(TAG, "panel engine unavailable (%s)",
                 esp_err_to_name(engine_result));
    }

    /* Never blocks; from here on the setup AP (and the BOOT recovery
     * button) run independently of the bus. */
    if (mqtt_result != ESP_OK) {
        /* Without loaded settings neither the RAS address nor the
         * monitoring switch is known, so the gateway stays off the bus
         * rather than risk answering on an address another keypad owns. */
        ESP_LOGE(TAG, "settings could not be loaded; RS485 not initialized");
    } else if (panel_role != ATS_PANEL_ROLE_WIRED) {
        ESP_LOGE(TAG, "panel role is not wired and could not be restored; "
                      "RS485 not initialized");
    } else {
        /* RS485 traffic next to the antenna makes the setup AP unreliable
         * (phones fail to associate). On first run the bus therefore starts
         * only once the setup AP has stopped; there is no bus to serve
         * before the gateway is configured anyway. */
        gw_setup_on_finished(start_bus_after_setup);
    }

    /* Never blocks; from here on the setup AP (and the BOOT recovery
     * button) run independently of the bus. */
    if (mqtt_result == ESP_OK) {
        gw_setup_start_if_needed();
        if (panel_role == ATS_PANEL_ROLE_WIRED
            && gw_setup_mode() == GW_SETUP_OFF) {
            gw_setup_on_finished(NULL);
            ats_bus_sniffer_start();
        } else if (gw_setup_mode() != GW_SETUP_OFF) {
            ESP_LOGW(TAG, "RS485 waits until the setup access point stops");
        }
        /* After the setup AP: on first run that is the only network the
         * web interface is reachable on. */
        const esp_err_t web_result = gw_web_start();
        if (web_result != ESP_OK) {
            ESP_LOGE(TAG, "web interface unavailable (%s)",
                     esp_err_to_name(web_result));
        }
        /* Plain HTTP captive portal for the setup AP; independent of the
         * HTTPS server, so a missing identity does not block setup. */
        const esp_err_t portal_result = gw_portal_start();
        if (portal_result != ESP_OK) {
            ESP_LOGE(TAG, "setup portal unavailable (%s)",
                     esp_err_to_name(portal_result));
        }
    }

    /* Confirm a pending OTA image only once the required subsystems and the
     * bus task are alive; network reachability is not a health condition. */
    const bool boot_healthy = mqtt_result == ESP_OK
                           && engine_result == ESP_OK;
    if (!ats_ota_confirm_boot(boot_healthy) && !boot_healthy) {
        ESP_LOGE(TAG, "unhealthy OTA boot could not roll back; restarting");
        esp_restart();
    }
}

