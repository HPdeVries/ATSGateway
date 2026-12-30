#include "ats_mqtt.h"
#include "ats_home_info.h"
#include "ats_ui_hooks.h"
#include "ats_input_arbiter.h"
#include "ats_area_sequence.h"
#include "ats_keypad_text.h"
#include "ats_ota.h"
#include "ats_panel_engine.h"
#include "ats_panel_role.h"
#include "ats_ras_emulator.h"
#include "ats_state.h"
#include "ats_wireless_config.h"
#include "ats_wireless_discovery.h"
#include "ats_wireless_link.h"
#include "ats_wireless_master.h"
#include "ats_wireless_pairing.h"
#include "ats_wireless_slave.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "esp_event.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_netif_sntp.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "mqtt_client.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "sdkconfig.h"

#define ATS_MQTT_TASK_STACK              7168
#define ATS_MQTT_TASK_PRIORITY           4
#define ATS_MQTT_CONTROL_QUEUE_LENGTH    12
/* Setup access point: one phone or laptop, plus one spare. */
#define ATS_MQTT_AP_MAX_CONNECTIONS      2
#define ATS_MQTT_RECONNECT_MIN_MS        1000
#define ATS_MQTT_RECONNECT_MAX_MS        30000
#define ATS_MQTT_BASE_TOPIC_MAX          100
#define ATS_MQTT_TOPIC_MAX               192
#define ATS_MQTT_JSON_MAX                2048
#define ATS_MQTT_NVS_NAMESPACE           "ats_mqtt"
#define ATS_MQTT_SETTINGS_VERSION        9
#define ATS_SCREEN_TIMEOUT_DEFAULT       300
#define ATS_SCREEN_TIMEOUT_MAX           3600
#ifdef CONFIG_ATS_LCD_BRIGHTNESS_PERCENT
#define ATS_DISPLAY_BRIGHTNESS_DEFAULT   CONFIG_ATS_LCD_BRIGHTNESS_PERCENT
#else
#define ATS_DISPLAY_BRIGHTNESS_DEFAULT   70
#endif
#define ATS_SCREENSAVER_BRIGHTNESS_DEFAULT 7
/* Unsaved bus monitoring setting: off for the touch panel, on for the
 * gateway, which must not answer on RS485 before an address is chosen. */
#if CONFIG_ATS_BUS_MONITOR_DEFAULT
#define ATS_BUS_MONITOR_DEFAULT          true
#else
#define ATS_BUS_MONITOR_DEFAULT          false
#endif
#define ATS_MQTT_CODE_MAX                12
#define ATS_MQTT_COMMAND_JSON_MAX        160
/* An operator note, not a document: two lines of a readable size on a
 * 480-pixel panel, plus room for the JSON around it. */
#define ATS_MQTT_MESSAGE_JSON_MAX        512
#define ATS_MQTT_OPERATION_TIMEOUT_MS    30000
#define ATS_MQTT_CODE_ACCEPT_MS          750
/* Longest wait for the closing CLEAR to reach the panel. */
#define ATS_MQTT_CLOSE_TIMEOUT_MS        2000

static const char *TAG = "ats_mqtt";

typedef struct {
    bool valid;
    bool global_alarm;
    uint32_t area_states;
    char display_text[ATS_PANEL_DISPLAY_TEXT_CAPACITY];
} ats_alarm_status_t;

typedef enum {
    CONTROL_RECONFIGURE,
    CONTROL_SAVE_AND_RECONFIGURE,
    CONTROL_WIFI_DISCONNECTED,
    CONTROL_WIFI_GOT_IP,
    CONTROL_MQTT_CONNECTED,
    CONTROL_MQTT_DISCONNECTED,
    CONTROL_HA_BIRTH,
    CONTROL_KEYPAD_REJECTED,
    CONTROL_AREA_SELECTION_REJECTED,
    CONTROL_REBOOT,
    CONTROL_ACCESS_POINT,
} control_event_type_t;

typedef struct {
    control_event_type_t type;
} control_event_t;

typedef enum {
    REMOTE_STAGE_PREFIX,
    REMOTE_STAGE_ACCEPTANCE,
    REMOTE_STAGE_SELECT,   /* area by area, see ats_area_sequence.h */
    REMOTE_STAGE_CLOSING,  /* CLEAR queued, result already known */
} remote_stage_t;

typedef struct {
    bool active;
    bool arm;
    bool all_areas;
    uint16_t area_mask;
    remote_stage_t stage;
    ats_area_sequence_t sequence;
    ats_area_control_result_t result;
    int64_t stage_deadline_us;
    int64_t operation_deadline_us;
} remote_operation_t;

typedef struct {
    bool active;
    uint8_t profile;
    uint16_t active_area_mask;
    uint16_t pending_area_mask;
    uint16_t desired_armed_mask;
    uint8_t operations_total;
    uint8_t operations_completed;
    uint8_t current_area;
    uint8_t current_batch_count;
    bool arm;
    bool cancelled;
    size_t code_length;
    char code[ATS_MQTT_CODE_MAX + 1U];
} remote_profile_operation_t;

static QueueHandle_t s_control_queue;
static QueueHandle_t s_status_queue;
static SemaphoreHandle_t s_settings_mutex;
static SemaphoreHandle_t s_operation_mutex;
static ats_mqtt_settings_t s_saved_settings;
static ats_mqtt_settings_t s_active_settings;
static ats_alarm_status_t s_alarm_status;
/* Last retained payload actually published by publish_alarm_state(), so a
 * confirmed LED frame that changes nothing does not trigger a republish.
 * An empty string means "nothing published yet" (the real payload is never
 * empty), so the first publish after boot or reconfiguration always goes
 * out. Cleared in stop_mqtt() and reconfigure() whenever topics or the
 * exposure rules can have changed. */
static char s_last_published_alarm_payload[ATS_PANEL_DISPLAY_TEXT_CAPACITY * 2 + 128];
static char s_last_published_area_state[ATS_MQTT_AREA_COUNT][12];
static char s_last_published_profile_state[ATS_MQTT_PROFILE_COUNT_MAX][12];
/* Last retained wireless-panels payload, same skip-if-unchanged purpose as
 * s_last_published_alarm_payload above. Cleared alongside it. */
static char s_last_published_panels_payload[ATS_MQTT_JSON_MAX];
static esp_mqtt_client_handle_t s_mqtt_client;
static bool s_network_initialized;
static bool s_wifi_started;
/*
 * Setup access point, used by the gateway firmware only; the panel never
 * requests it. ats_mqtt_set_access_point() may run on any task, so it only
 * records the request (s_ap_requested, s_ap_ssid, under s_settings_mutex)
 * and queues CONTROL_ACCESS_POINT. mqtt_task stays the only task that calls
 * esp_wifi_*: it applies the request on that event and again on every
 * reconfigure(), which restarts Wi-Fi. That serializes the AP with settings
 * saves and station retries without a second lock around the driver.
 * The remaining AP state is owned by mqtt_task.
 */
static bool s_ap_requested;
static char s_ap_ssid[33];
static bool s_ap_running;
static char s_ap_running_ssid[33];
static esp_netif_t *s_ap_netif;
/*
 * State shared between the bus, display, MQTT event, OTA worker and network
 * tasks without a lock. These were volatile, which only stops the compiler
 * from caching an access and promises nothing about atomicity or ordering
 * between tasks; it happened to work because every one of these is a
 * word-sized, aligned type on this target. _Atomic states that intent
 * instead of inheriting it from the target.
 */
static _Atomic bool s_network_active;
static _Atomic bool s_wifi_connected;
static _Atomic bool s_mqtt_connected;
static _Atomic bool s_time_synchronized;
static _Atomic bool s_alarm_active;
/* Mirrors follow_master_areas || follow_master_profiles of the saved
 * settings, so the wireless session can ask without copying them. */
static _Atomic bool s_follows_master;
static _Atomic ats_wifi_status_t s_wifi_status = ATS_WIFI_NOT_CONFIGURED;
static bool s_sntp_initialized;
static bool s_mqtt_configuration_valid;
static _Atomic ats_mqtt_connection_status_t s_connection_status =
    ATS_MQTT_STATUS_DISABLED;
static uint32_t s_wifi_retry_ms;
static int64_t s_next_wifi_retry_us;
static uint64_t s_alarm_event_id;
static uint8_t s_boot_panel_id = CONFIG_ATS_RAS_ADDRESS;
static bool s_boot_bus_monitor_mode = ATS_BUS_MONITOR_DEFAULT;
static char s_device_id[ATS_MQTT_DEVICE_ID_MAX + 1] = "ats_touch";
static char s_base_topic[ATS_MQTT_BASE_TOPIC_MAX];
static char s_availability_topic[ATS_MQTT_TOPIC_MAX];
static char s_alarm_topic[ATS_MQTT_TOPIC_MAX];
static char s_alarm_event_topic[ATS_MQTT_TOPIC_MAX];
static char s_info_topic[ATS_MQTT_TOPIC_MAX];
static char s_wireless_panels_topic[ATS_MQTT_TOPIC_MAX];
static char s_ha_status_topic[ATS_MQTT_TOPIC_MAX];
/* Operator messages: one addressed to this panel alone, one to every panel
 * sharing the topic prefix. Both are subscribed by every panel, wired or
 * wireless -- a wireless secondary reaches the broker for exactly this. */
static char s_message_topic[ATS_MQTT_TOPIC_MAX];
static char s_message_broadcast_topic[ATS_MQTT_TOPIC_MAX];
/* Home Assistant information for every panel sharing the topic prefix
 * (temperatures, rain alert); see ats_home_info.h. */
static char s_home_topic[ATS_MQTT_TOPIC_MAX];
/* True on a wireless secondary: it subscribes, but every publish is dropped
 * at panel_publish(). The master owns the alarm state, the discovery
 * entities and the availability topic; a second panel announcing the same
 * alarm would double every entity in Home Assistant. */
static bool s_mqtt_receive_only;
/* Dotted-quad from the most recent IP_EVENT_STA_GOT_IP, published in the
 * panel info snapshot. Empty until the first successful DHCP lease. */
static char s_wifi_ip[16];
static remote_operation_t s_remote_operation;
static remote_profile_operation_t s_remote_profile_operation;
static ats_mqtt_profile_progress_t s_profile_progress;
/* s_area_results has the widest exposure: mqtt_task and the MQTT event task
 * both write it, and the LVGL task reads it through the accessors below. */
static _Atomic ats_area_control_result_t s_area_results[ATS_MQTT_AREA_COUNT];
static _Atomic ats_area_control_result_t
    s_profile_results[ATS_MQTT_PROFILE_COUNT_MAX];
static _Atomic ats_area_control_result_t s_all_areas_result =
    AREA_RESULT_READY;

static bool remote_area_is_confirmed(const remote_operation_t *operation,
                                     size_t area);

static void copy_string(char *destination, size_t capacity, const char *source)
{
    if (capacity == 0) {
        return;
    }
    snprintf(destination, capacity, "%s", source != NULL ? source : "");
}

static void settings_defaults(ats_mqtt_settings_t *settings)
{
    memset(settings, 0, sizeof(*settings));
    settings->role = ATS_PANEL_ROLE_WIRED;
    settings->panel_id = CONFIG_ATS_RAS_ADDRESS;
    settings->screen_timeout_seconds = ATS_SCREEN_TIMEOUT_DEFAULT;
    settings->display_brightness_percent = ATS_DISPLAY_BRIGHTNESS_DEFAULT;
    settings->screensaver_brightness_percent =
        ATS_SCREENSAVER_BRIGHTNESS_DEFAULT;
    settings->screensaver_clock_enabled = true;
    settings->keypad_beep_enabled = true;
    settings->keypad_enabled = true;
    settings->area_enter_enabled = true;
    settings->bus_monitor_mode = ATS_BUS_MONITOR_DEFAULT;
    settings->mqtt_port = 1883;
    copy_string(settings->topic_prefix, sizeof(settings->topic_prefix),
                "ats-touch");
    copy_string(settings->device_name, sizeof(settings->device_name),
                "ATS Touch");
    copy_string(settings->discovery_prefix,
                sizeof(settings->discovery_prefix), "homeassistant");
}

static esp_err_t nvs_get_string_or_default(nvs_handle_t handle,
                                           const char *key,
                                           char *value, size_t capacity)
{
    size_t required = capacity;
    const esp_err_t result = nvs_get_str(handle, key, value, &required);
    return result == ESP_ERR_NVS_NOT_FOUND ? ESP_OK : result;
}

static esp_err_t load_settings(void)
{
    settings_defaults(&s_saved_settings);

    nvs_handle_t handle;
    esp_err_t result = nvs_open(ATS_MQTT_NVS_NAMESPACE, NVS_READONLY, &handle);
    if (result == ESP_ERR_NVS_NOT_FOUND) {
        return ESP_OK;
    }
    if (result != ESP_OK) {
        return result;
    }

    uint8_t enabled = 0;
    uint8_t control_enabled = 0;
    uint8_t named_areas_only = 0;
    uint8_t screensaver_clock_enabled = 1;
    uint8_t keypad_beep_enabled = 1;
    uint8_t keypad_enabled = 1;
    uint8_t bus_monitor_mode = ATS_BUS_MONITOR_DEFAULT ? 1 : 0;
    uint8_t version = 0;
    bool load_role = false;
    (void)nvs_get_u8(handle, "version", &version);
    if (version >= 1 && version <= ATS_MQTT_SETTINGS_VERSION) {
        (void)nvs_get_u8(handle, "enabled", &enabled);
        s_saved_settings.enabled = enabled != 0;
        (void)nvs_get_u8(handle, "control", &control_enabled);
        s_saved_settings.control_enabled = control_enabled != 0;
        uint8_t keypad_mqtt = 0;
        (void)nvs_get_u8(handle, "kp_mqtt", &keypad_mqtt);
        s_saved_settings.keypad_mqtt_enabled = keypad_mqtt != 0;
        uint8_t area_enter = 1;
        (void)nvs_get_u8(handle, "area_enter", &area_enter);
        s_saved_settings.area_enter_enabled = area_enter != 0;
        uint8_t follow_areas = 0;
        uint8_t follow_profiles = 0;
        (void)nvs_get_u8(handle, "follow_ar", &follow_areas);
        (void)nvs_get_u8(handle, "follow_pr", &follow_profiles);
        s_saved_settings.follow_master_areas = follow_areas != 0;
        s_saved_settings.follow_master_profiles = follow_profiles != 0;
        (void)nvs_get_u8(handle, "panel_id", &s_saved_settings.panel_id);
        if (s_saved_settings.panel_id < 1 || s_saved_settings.panel_id > 16) {
            s_saved_settings.panel_id = CONFIG_ATS_RAS_ADDRESS;
        }
        if (version >= 2) {
            (void)nvs_get_u16(handle, "screen_to",
                              &s_saved_settings.screen_timeout_seconds);
            if (s_saved_settings.screen_timeout_seconds
                    > ATS_SCREEN_TIMEOUT_MAX) {
                s_saved_settings.screen_timeout_seconds =
                    ATS_SCREEN_TIMEOUT_DEFAULT;
            }
        }
        (void)nvs_get_string_or_default(handle, "wifi_ssid",
                                        s_saved_settings.wifi_ssid,
                                        sizeof(s_saved_settings.wifi_ssid));
        (void)nvs_get_string_or_default(handle, "wifi_pass",
                                        s_saved_settings.wifi_password,
                                        sizeof(s_saved_settings.wifi_password));
        (void)nvs_get_string_or_default(handle, "host",
                                        s_saved_settings.mqtt_host,
                                        sizeof(s_saved_settings.mqtt_host));
        (void)nvs_get_u16(handle, "port", &s_saved_settings.mqtt_port);
        (void)nvs_get_string_or_default(handle, "user",
                                        s_saved_settings.mqtt_username,
                                        sizeof(s_saved_settings.mqtt_username));
        (void)nvs_get_string_or_default(handle, "mqtt_pass",
                                        s_saved_settings.mqtt_password,
                                        sizeof(s_saved_settings.mqtt_password));
        (void)nvs_get_string_or_default(handle, "topic",
                                        s_saved_settings.topic_prefix,
                                        sizeof(s_saved_settings.topic_prefix));
        (void)nvs_get_string_or_default(handle, "device_name",
                                        s_saved_settings.device_name,
                                        sizeof(s_saved_settings.device_name));
        (void)nvs_get_string_or_default(handle, "hostname",
                                        s_saved_settings.hostname,
                                        sizeof(s_saved_settings.hostname));
        if (!ats_hostname_valid(s_saved_settings.hostname)) {
            s_saved_settings.hostname[0] = '\0';
        }
        (void)nvs_get_string_or_default(handle, "discovery",
                                        s_saved_settings.discovery_prefix,
                                        sizeof(s_saved_settings.discovery_prefix));
        if (version >= 3) {
            (void)nvs_get_u8(handle, "named_only", &named_areas_only);
            s_saved_settings.named_areas_only = named_areas_only != 0;
            for (size_t area = 0; area < ATS_MQTT_AREA_COUNT; ++area) {
                char key[12];
                snprintf(key, sizeof(key), "area_%02u",
                         (unsigned)(area + 1U));
                (void)nvs_get_string_or_default(
                    handle, key, s_saved_settings.area_names[area],
                    sizeof(s_saved_settings.area_names[area]));
            }
        }
        if (version >= 4) {
            for (size_t profile = 0;
                 profile < ATS_MQTT_PROFILE_COUNT_MAX; ++profile) {
                char name_key[12];
                char mask_key[12];
                snprintf(name_key, sizeof(name_key), "prof_%02u",
                         (unsigned)(profile + 1U));
                snprintf(mask_key, sizeof(mask_key), "pmask_%02u",
                         (unsigned)(profile + 1U));
                (void)nvs_get_string_or_default(
                    handle, name_key,
                    s_saved_settings.profile_names[profile],
                    sizeof(s_saved_settings.profile_names[profile]));
                (void)nvs_get_u16(
                    handle, mask_key,
                    &s_saved_settings.profile_armed_masks[profile]);
            }
        }
        if (version >= 5) {
            (void)nvs_get_u8(handle, "clock_save",
                             &screensaver_clock_enabled);
            s_saved_settings.screensaver_clock_enabled =
                screensaver_clock_enabled != 0;
            (void)nvs_get_u8(handle, "disp_bri",
                             &s_saved_settings.display_brightness_percent);
            (void)nvs_get_u8(
                handle, "save_bri",
                &s_saved_settings.screensaver_brightness_percent);
            if (s_saved_settings.display_brightness_percent < 5U
                    || s_saved_settings.display_brightness_percent > 100U) {
                s_saved_settings.display_brightness_percent =
                    ATS_DISPLAY_BRIGHTNESS_DEFAULT;
            }
            if (s_saved_settings.screensaver_brightness_percent < 1U
                    || s_saved_settings.screensaver_brightness_percent > 30U) {
                s_saved_settings.screensaver_brightness_percent =
                    ATS_SCREENSAVER_BRIGHTNESS_DEFAULT;
            }
        }
        if (version >= 6) {
            (void)nvs_get_u8(handle, "key_beep", &keypad_beep_enabled);
            s_saved_settings.keypad_beep_enabled = keypad_beep_enabled != 0;
        }
        load_role = version >= 7;
        if (version >= 8) {
            (void)nvs_get_u8(handle, "keypad", &keypad_enabled);
        }
        /* Panels saved before version 8 keep their keypad; the switch is new,
         * not a policy change. */
        s_saved_settings.keypad_enabled = keypad_enabled != 0;
        if (version >= 9) {
            (void)nvs_get_u8(handle, "bus_mon", &bus_monitor_mode);
        }
        s_saved_settings.bus_monitor_mode = bus_monitor_mode != 0;
    }
    (void)nvs_get_u64(handle, "event_id", &s_alarm_event_id);
    nvs_close(handle);

    if (load_role) {
        s_saved_settings.role = ats_panel_role_load();
    }
    s_follows_master = s_saved_settings.follow_master_areas
                    || s_saved_settings.follow_master_profiles;

    /* Rebrand only the untouched legacy default. User-supplied device names
     * and the stored MQTT topic prefix remain stable across the update. */
    if (strcmp(s_saved_settings.device_name, "ATS Keypanel") == 0) {
        copy_string(s_saved_settings.device_name,
                    sizeof(s_saved_settings.device_name), "ATS Touch");
    }
    return ESP_OK;
}

static esp_err_t persist_settings(const ats_mqtt_settings_t *settings)
{
    nvs_handle_t handle;
    esp_err_t result = nvs_open(ATS_MQTT_NVS_NAMESPACE, NVS_READWRITE, &handle);
    if (result != ESP_OK) {
        return result;
    }

#define SET_NVS(call) do { result = (call); if (result != ESP_OK) goto done; } while (0)
    SET_NVS(nvs_set_u8(handle, "version", ATS_MQTT_SETTINGS_VERSION));
    SET_NVS(nvs_set_u8(handle, "role", (uint8_t)settings->role));
    SET_NVS(nvs_set_u8(handle, "enabled", settings->enabled ? 1 : 0));
    SET_NVS(nvs_set_u8(handle, "control",
                       settings->control_enabled ? 1 : 0));
    SET_NVS(nvs_set_u8(handle, "kp_mqtt",
                       settings->keypad_mqtt_enabled ? 1 : 0));
    SET_NVS(nvs_set_u8(handle, "area_enter",
                       settings->area_enter_enabled ? 1 : 0));
    SET_NVS(nvs_set_u8(handle, "follow_ar",
                       settings->follow_master_areas ? 1 : 0));
    SET_NVS(nvs_set_u8(handle, "follow_pr",
                       settings->follow_master_profiles ? 1 : 0));
    SET_NVS(nvs_set_u8(handle, "named_only",
                       settings->named_areas_only ? 1 : 0));
    SET_NVS(nvs_set_u8(handle, "clock_save",
                       settings->screensaver_clock_enabled ? 1 : 0));
    SET_NVS(nvs_set_u8(handle, "key_beep",
                       settings->keypad_beep_enabled ? 1 : 0));
    SET_NVS(nvs_set_u8(handle, "keypad",
                       settings->keypad_enabled ? 1 : 0));
    SET_NVS(nvs_set_u8(handle, "bus_mon",
                       settings->bus_monitor_mode ? 1 : 0));
    SET_NVS(nvs_set_u8(handle, "panel_id", settings->panel_id));
    SET_NVS(nvs_set_u8(handle, "disp_bri",
                       settings->display_brightness_percent));
    SET_NVS(nvs_set_u8(handle, "save_bri",
                       settings->screensaver_brightness_percent));
    SET_NVS(nvs_set_u16(handle, "screen_to",
                        settings->screen_timeout_seconds));
    SET_NVS(nvs_set_str(handle, "wifi_ssid", settings->wifi_ssid));
    SET_NVS(nvs_set_str(handle, "wifi_pass", settings->wifi_password));
    SET_NVS(nvs_set_str(handle, "host", settings->mqtt_host));
    SET_NVS(nvs_set_u16(handle, "port", settings->mqtt_port));
    SET_NVS(nvs_set_str(handle, "user", settings->mqtt_username));
    SET_NVS(nvs_set_str(handle, "mqtt_pass", settings->mqtt_password));
    SET_NVS(nvs_set_str(handle, "topic", settings->topic_prefix));
    SET_NVS(nvs_set_str(handle, "device_name", settings->device_name));
    SET_NVS(nvs_set_str(handle, "hostname", settings->hostname));
    SET_NVS(nvs_set_str(handle, "discovery", settings->discovery_prefix));
    for (size_t area = 0; area < ATS_MQTT_AREA_COUNT; ++area) {
        char key[12];
        snprintf(key, sizeof(key), "area_%02u", (unsigned)(area + 1U));
        SET_NVS(nvs_set_str(handle, key, settings->area_names[area]));
    }
    for (size_t profile = 0;
         profile < ATS_MQTT_PROFILE_COUNT_MAX; ++profile) {
        char name_key[12];
        char mask_key[12];
        snprintf(name_key, sizeof(name_key), "prof_%02u",
                 (unsigned)(profile + 1U));
        snprintf(mask_key, sizeof(mask_key), "pmask_%02u",
                 (unsigned)(profile + 1U));
        SET_NVS(nvs_set_str(handle, name_key,
                            settings->profile_names[profile]));
        SET_NVS(nvs_set_u16(handle, mask_key,
                            settings->profile_armed_masks[profile]));
    }
    SET_NVS(nvs_commit(handle));
done:
#undef SET_NVS
    nvs_close(handle);
    return result;
}

static void persist_event_id(void)
{
    nvs_handle_t handle;
    if (nvs_open(ATS_MQTT_NVS_NAMESPACE, NVS_READWRITE, &handle) != ESP_OK) {
        return;
    }
    if (nvs_set_u64(handle, "event_id", s_alarm_event_id) == ESP_OK) {
        (void)nvs_commit(handle);
    }
    nvs_close(handle);
}

static bool topic_part_is_valid(const char *value)
{
    if (value == NULL || value[0] == '\0') {
        return false;
    }
    const size_t length = strlen(value);
    if (value[0] == '/' || value[length - 1U] == '/') {
        return false;
    }
    for (size_t i = 0; i < length; ++i) {
        const unsigned char character = (unsigned char)value[i];
        if (character < 0x20 || character == '#' || character == '+') {
            return false;
        }
    }
    return true;
}

static esp_err_t validate_settings(const ats_mqtt_settings_t *settings,
                                   char *error_text, size_t error_capacity)
{
#define INVALID(message) do { \
    if (error_text != NULL && error_capacity > 0) { \
        copy_string(error_text, error_capacity, (message)); \
    } \
    return ESP_ERR_INVALID_ARG; \
} while (0)
    if (settings == NULL) {
        INVALID("Instellingen ontbreken");
    }
    if (!ats_hostname_valid(settings->hostname)) {
        INVALID("Hostnaam: 1-32 tekens a-z, 0-9 en '-', niet beginnend of "
                "eindigend met '-'");
    }
    if (settings->role != ATS_PANEL_ROLE_WIRED
            && settings->role != ATS_PANEL_ROLE_WIRELESS_SECONDARY) {
        INVALID("Paneelrol is ongeldig");
    }
    if (settings->panel_id < 1 || settings->panel_id > 16) {
        INVALID("Paneel-ID moet 1-16 zijn");
    }
    if (settings->screen_timeout_seconds > ATS_SCREEN_TIMEOUT_MAX
            || (settings->screen_timeout_seconds > 0
                && settings->screen_timeout_seconds < 10)) {
        INVALID("Scherm-time-out: 0 of 10-3600 seconden");
    }
    if (settings->display_brightness_percent < 5U
            || settings->display_brightness_percent > 100U) {
        INVALID("Schermhelderheid moet 5-100% zijn");
    }
    if (settings->screensaver_brightness_percent < 1U
            || settings->screensaver_brightness_percent > 30U) {
        INVALID("Screensaverhelderheid moet 1-30% zijn");
    }
    if (settings->bus_monitor_mode
            && settings->role == ATS_PANEL_ROLE_WIRELESS_SECONDARY) {
        INVALID("Monitormodus vereist een bekabeld paneel");
    }
    if (settings->role == ATS_PANEL_ROLE_WIRELESS_SECONDARY) {
        return ESP_OK;
    }
    if (settings->bus_monitor_mode && settings->control_enabled) {
        INVALID("Bediening is niet mogelijk in monitormodus");
    }
    if (settings->keypad_mqtt_enabled && !settings->control_enabled) {
        INVALID("Toetsen via MQTT vereist bediening via MQTT");
    }
    if (!settings->enabled) {
        if (settings->control_enabled) {
            INVALID("Bediening vereist actieve MQTT-monitoring");
        }
        return ESP_OK;
    }
    if (settings->wifi_ssid[0] == '\0') {
        INVALID("Wifi-SSID is verplicht");
    }
    if (settings->mqtt_host[0] == '\0') {
        INVALID("MQTT-host is verplicht");
    }
    if (strstr(settings->mqtt_host, "://") != NULL
            || strchr(settings->mqtt_host, '/') != NULL
            || strchr(settings->mqtt_host, ' ') != NULL) {
        INVALID("Vul alleen de MQTT-hostnaam of het IP-adres in");
    }
    if (settings->mqtt_port == 0) {
        INVALID("MQTT-poort moet 1-65535 zijn");
    }
    if (!topic_part_is_valid(settings->topic_prefix)) {
        INVALID("Topic-prefix is ongeldig");
    }
    if (!topic_part_is_valid(settings->discovery_prefix)) {
        INVALID("Discovery-prefix is ongeldig");
    }
    if (settings->device_name[0] == '\0') {
        INVALID("Apparaatnaam is verplicht");
    }
    return ESP_OK;
#undef INVALID
}

static void queue_control(control_event_type_t type)
{
    if (s_control_queue == NULL) {
        return;
    }
    const control_event_t event = {.type = type};
    (void)xQueueSend(s_control_queue, &event, 0);
}

static void time_sync_callback(struct timeval *time_value)
{
    (void)time_value;
    s_time_synchronized = true;
    ESP_LOGI(TAG, "NTP time synchronized (Europe/Amsterdam)");
}

static void start_time_sync(void)
{
    if (!s_sntp_initialized) {
        esp_sntp_config_t config =
            ESP_NETIF_SNTP_DEFAULT_CONFIG("pool.ntp.org");
        config.smooth_sync = true;
        config.sync_cb = time_sync_callback;
        const esp_err_t result = esp_netif_sntp_init(&config);
        if (result != ESP_OK) {
            ESP_LOGW(TAG, "could not initialize NTP: %s",
                     esp_err_to_name(result));
            return;
        }
        s_sntp_initialized = true;
        return;
    }
    const esp_err_t result = esp_netif_sntp_start();
    if (result != ESP_OK) {
        ESP_LOGW(TAG, "could not restart NTP: %s", esp_err_to_name(result));
    }
}

static void wifi_event_handler(void *argument, esp_event_base_t event_base,
                               int32_t event_id, void *event_data)
{
    (void)argument;
    if (!s_network_active) {
        return;
    }
    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
        (void)esp_wifi_connect();
    } else if (event_base == WIFI_EVENT
               && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        s_wifi_connected = false;
        s_wifi_status = ATS_WIFI_ERROR;
        queue_control(CONTROL_WIFI_DISCONNECTED);
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        const ip_event_got_ip_t *ip_event = event_data;
        (void)esp_ip4addr_ntoa(&ip_event->ip_info.ip, s_wifi_ip,
                               sizeof(s_wifi_ip));
        s_wifi_connected = true;
        s_wifi_status = ATS_WIFI_CONNECTED;
        queue_control(CONTROL_WIFI_GOT_IP);
    }
}

static bool mqtt_data_equals(const esp_mqtt_event_t *event,
                             const char *topic, const char *data)
{
    return event->topic != NULL && event->data != NULL
        && event->topic_len == (int)strlen(topic)
        && event->data_len == (int)strlen(data)
        && memcmp(event->topic, topic, (size_t)event->topic_len) == 0
        && memcmp(event->data, data, (size_t)event->data_len) == 0;
}

static bool handle_area_command(const esp_mqtt_event_t *event);
static bool handle_keypad_command(const esp_mqtt_event_t *event);
static size_t json_escape(char *output, size_t capacity, const char *input);
/* Last display text sent to <base>/display; mqtt_task only. */
static char s_published_display[ATS_PANEL_DISPLAY_TEXT_CAPACITY];
static bool handle_profile_command(const esp_mqtt_event_t *event);
static bool handle_panel_message(const esp_mqtt_event_t *event);
static bool handle_home_info(const esp_mqtt_event_t *event);

static void mqtt_event_handler(void *argument, esp_event_base_t event_base,
                               int32_t event_id, void *event_data)
{
    (void)argument;
    (void)event_base;
    esp_mqtt_event_t *event = event_data;

    switch ((esp_mqtt_event_id_t)event_id) {
    case MQTT_EVENT_CONNECTED:
        s_mqtt_connected = true;
        queue_control(CONTROL_MQTT_CONNECTED);
        break;
    case MQTT_EVENT_DISCONNECTED:
        s_mqtt_connected = false;
        queue_control(CONTROL_MQTT_DISCONNECTED);
        break;
    case MQTT_EVENT_DATA:
        if (mqtt_data_equals(event, s_ha_status_topic, "online")) {
            queue_control(CONTROL_HA_BIRTH);
        } else if (!handle_panel_message(event)
                && !handle_home_info(event)
                && !handle_area_command(event)
                && !handle_keypad_command(event)) {
            handle_profile_command(event);
        }
        break;
    case MQTT_EVENT_ERROR:
        ESP_LOGW(TAG, "MQTT transport or broker error");
        break;
    default:
        break;
    }
}

static esp_netif_t *s_sta_netif;

static esp_err_t network_init_once(void)
{
    if (s_network_initialized) {
        return ESP_OK;
    }

    esp_err_t result = esp_netif_init();
    if (result != ESP_OK && result != ESP_ERR_INVALID_STATE) {
        return result;
    }
    result = esp_event_loop_create_default();
    if (result != ESP_OK && result != ESP_ERR_INVALID_STATE) {
        return result;
    }
    s_sta_netif = esp_netif_create_default_wifi_sta();
    if (s_sta_netif == NULL) {
        return ESP_FAIL;
    }

    wifi_init_config_t wifi_config = WIFI_INIT_CONFIG_DEFAULT();
    result = esp_wifi_init(&wifi_config);
    if (result != ESP_OK) {
        return result;
    }
    ESP_RETURN_ON_ERROR(esp_wifi_set_storage(WIFI_STORAGE_RAM), TAG,
                        "could not select RAM-only Wi-Fi config");
#if CONFIG_ATS_WIFI_POWER_SAVE_OFF
    ESP_RETURN_ON_ERROR(esp_wifi_set_ps(WIFI_PS_NONE), TAG,
                        "could not turn Wi-Fi power save off");
#endif
    ESP_RETURN_ON_ERROR(esp_event_handler_register(WIFI_EVENT,
                                                   ESP_EVENT_ANY_ID,
                                                   wifi_event_handler, NULL),
                        TAG, "could not register Wi-Fi events");
    ESP_RETURN_ON_ERROR(esp_event_handler_register(IP_EVENT,
                                                   IP_EVENT_STA_GOT_IP,
                                                   wifi_event_handler, NULL),
                        TAG, "could not register IP events");
    s_network_initialized = true;
    return ESP_OK;
}

static void invalidate_published_alarm_cache(void);

static void stop_mqtt(void)
{
    s_mqtt_connected = false;
    invalidate_published_alarm_cache();
    if (s_mqtt_client == NULL) {
        return;
    }
    (void)esp_mqtt_client_stop(s_mqtt_client);
    (void)esp_mqtt_client_destroy(s_mqtt_client);
    s_mqtt_client = NULL;
}

static void stop_network(void)
{
    ats_wireless_link_set_network_available(false);
    ats_wireless_pairing_set_network_available(false);
    ats_wireless_discovery_set_network_available(false);
    s_network_active = false;
    stop_mqtt();
    s_wifi_connected = false;
    if (s_wifi_started) {
        (void)esp_wifi_disconnect();
        (void)esp_wifi_stop();
        s_wifi_started = false;
        s_ap_running = false;
    }
}

static void configure_wireless_discovery(void)
{
    ats_wireless_discovery_config_t config = {
        .master = ats_panel_role_get() == ATS_PANEL_ROLE_WIRED,
        .port = ATS_WIRELESS_MASTER_DEFAULT_PORT,
        .pairable = false,
    };
    snprintf(config.device_id, sizeof(config.device_id), "%s", s_device_id);
    snprintf(config.name, sizeof(config.name), "%s",
             s_active_settings.device_name);
    snprintf(config.hostname, sizeof(config.hostname), "%s",
             s_active_settings.hostname);
    if (!ats_wireless_discovery_configure(&config)) {
        ESP_LOGE(TAG, "could not configure wireless discovery");
    }
}

static void configure_wireless_link(void)
{
    ats_wireless_link_config_t config = {
        .master = ats_panel_role_get() == ATS_PANEL_ROLE_WIRED,
    };
    snprintf(config.device_id, sizeof(config.device_id), "%s", s_device_id);
    if (!ats_wireless_link_configure(&config)) {
        ESP_LOGE(TAG, "could not configure the wireless panel link");
    }
}

static void configure_wireless_pairing(void)
{
    ats_wireless_pairing_config_t config = {
        .master = ats_panel_role_get() == ATS_PANEL_ROLE_WIRED,
    };
    snprintf(config.device_id, sizeof(config.device_id), "%s", s_device_id);
    snprintf(config.name, sizeof(config.name), "%.*s",
             (int)sizeof(config.name) - 1,
             s_active_settings.device_name);
    if (!ats_wireless_pairing_configure(&config)) {
        ESP_LOGE(TAG, "could not configure wireless pairing");
    }
}

static void build_topics(void)
{
    snprintf(s_base_topic, sizeof(s_base_topic), "%s/%s",
             s_active_settings.topic_prefix, s_device_id);
    snprintf(s_availability_topic, sizeof(s_availability_topic),
             "%s/availability", s_base_topic);
    snprintf(s_alarm_topic, sizeof(s_alarm_topic), "%s/alarm", s_base_topic);
    snprintf(s_alarm_event_topic, sizeof(s_alarm_event_topic),
             "%s/event/alarm", s_base_topic);
    snprintf(s_info_topic, sizeof(s_info_topic), "%s/info", s_base_topic);
    snprintf(s_wireless_panels_topic, sizeof(s_wireless_panels_topic),
             "%s/wireless/panels", s_base_topic);
    snprintf(s_ha_status_topic, sizeof(s_ha_status_topic), "%s/status",
             s_active_settings.discovery_prefix);
    snprintf(s_message_topic, sizeof(s_message_topic), "%s/message",
             s_base_topic);
    snprintf(s_message_broadcast_topic, sizeof(s_message_broadcast_topic),
             "%s/message", s_active_settings.topic_prefix);
    snprintf(s_home_topic, sizeof(s_home_topic), "%s/home",
             s_active_settings.topic_prefix);
}

/* Every outbound publish goes through here. A wireless secondary subscribes
 * to the broker so it can be sent operator messages, but it must never
 * publish panel state: the master owns the alarm state, the discovery
 * entities and the availability topic. One gate rather than a guard at each
 * of the nineteen call sites, so a publish added later cannot forget it.
 * publish_own_identity() below is the single deliberate exception. */
static int panel_publish(const char *topic, const char *data, int length,
                         int qos, int retain)
{
    if (s_mqtt_client == NULL || s_mqtt_receive_only) {
        return -1;
    }
    return esp_mqtt_client_publish(s_mqtt_client, topic, data, length, qos,
                                   retain);
}

/* The one thing a receive-only panel does publish, and the reason it is safe
 * to: a panel's identity is its own. It is scoped to that panel's own device
 * id, it duplicates nothing the master publishes, and without it a wireless
 * panel's firmware version and address are visible only by asking the master
 * for its roster. Liveness is still the master's to report, through
 * wireless/panels -- this says what the panel is, never how it is doing. */
static int publish_own_identity(const char *topic, const char *data,
                                int length, int qos, int retain)
{
    if (s_mqtt_client == NULL) {
        return -1;
    }
    return esp_mqtt_client_publish(s_mqtt_client, topic, data, length, qos,
                                   retain);
}

/* Keep the blank-character set in sync with area_name_configured() in
 * the touch panels so the UI and MQTT agree on what counts as a named area. */
static bool configured_name(const char *name)
{
    while (*name != '\0') {
        if (*name != ' ' && *name != '\t' && *name != '\r' && *name != '\n') {
            return true;
        }
        ++name;
    }
    return false;
}

static uint16_t configured_area_mask(void)
{
    uint16_t mask = 0;
    for (size_t area = 0; area < ATS_MQTT_AREA_COUNT; ++area) {
        if (configured_name(s_active_settings.area_names[area])) {
            mask |= (uint16_t)(1U << area);
        }
    }
    return mask;
}

static bool area_is_exposed(size_t area)
{
    return area < ATS_MQTT_AREA_COUNT
        && (!s_active_settings.named_areas_only
            || configured_name(s_active_settings.area_names[area]));
}

/* Profiles exist as soon as areas are named; the MQTT control switch only
 * decides whether they are also offered over MQTT. */
static bool profile_is_configured(size_t profile)
{
    return s_active_settings.named_areas_only
        && configured_area_mask() != 0U
        && profile < ATS_MQTT_PROFILE_COUNT_MAX
        && configured_name(s_active_settings.profile_names[profile]);
}

static bool profile_is_exposed(size_t profile)
{
    return s_active_settings.control_enabled
        && profile_is_configured(profile);
}

const char *ats_mqtt_area_control_result_text(
    ats_area_control_result_t result)
{
    switch (result) {
    case AREA_RESULT_READY:       return "Gereed";
    case AREA_RESULT_BUSY:        return "Bezig";
    case AREA_RESULT_SUCCESS:     return "Geslaagd";
    case AREA_RESULT_WRONG_CODE:  return "Foute code";
    case AREA_RESULT_TIMEOUT:     return "Timeout";
    case AREA_RESULT_REJECTED:    return "Geweigerd";
    case AREA_RESULT_CONTROL_OFF: return "Bediening uit";
    case AREA_RESULT_INVALID:     return "Ongeldig commando";
    case AREA_RESULT_KEYPAD_BUSY: return "Keypad bezet";
    case AREA_RESULT_NO_STATUS:   return "Gebiedsstatus onbekend";
    case AREA_RESULT_ALARM_BLOCKED: return "Inschakelen geblokkeerd door alarm";
    case AREA_RESULT_STOPPED:     return "Gestopt";
    case AREA_RESULT_NO_BUS:      return "Alleen op het bedrade paneel";
    default:                      return "Onbekend";
    }
}

static void enqueue_area_result(size_t area, ats_area_control_result_t result)
{
    if (!area_is_exposed(area)) {
        return;
    }
    if (!s_mqtt_connected || s_mqtt_client == NULL) {
        return;
    }
    char topic[ATS_MQTT_TOPIC_MAX];
    snprintf(topic, sizeof(topic), "%s/area/%u/result", s_base_topic,
             (unsigned)(area + 1U));
    (void)esp_mqtt_client_enqueue(s_mqtt_client, topic,
                                  ats_mqtt_area_control_result_text(result),
                                  0, 1, 1, true);
}

static void publish_area_result(size_t area, ats_area_control_result_t result)
{
    if (area >= ATS_MQTT_AREA_COUNT) {
        return;
    }
    s_area_results[area] = result;
    enqueue_area_result(area, result);
}

static void enqueue_profile_result(size_t profile,
                                   ats_area_control_result_t result)
{
    if (profile >= ATS_MQTT_PROFILE_COUNT_MAX
            || !s_mqtt_connected || s_mqtt_client == NULL) {
        return;
    }
    char topic[ATS_MQTT_TOPIC_MAX];
    snprintf(topic, sizeof(topic), "%s/profile/%u/result", s_base_topic,
             (unsigned)(profile + 1U));
    (void)esp_mqtt_client_enqueue(s_mqtt_client, topic,
                                  ats_mqtt_area_control_result_text(result),
                                  0, 1, 1, true);
}

static void publish_profile_result(size_t profile,
                                   ats_area_control_result_t result)
{
    if (profile >= ATS_MQTT_PROFILE_COUNT_MAX) {
        return;
    }
    s_profile_results[profile] = result;
    enqueue_profile_result(profile, result);
}

static void publish_operation_result(size_t area, bool all_areas,
                                     ats_area_control_result_t result)
{
    if (all_areas) {
        s_all_areas_result = result;
    } else {
        publish_area_result(area, result);
    }
}

static void publish_area_mask_result(uint16_t area_mask,
                                     ats_area_control_result_t result)
{
    for (size_t area = 0; area < ATS_MQTT_AREA_COUNT; ++area) {
        if ((area_mask & (uint16_t)(1U << area)) != 0U) {
            publish_area_result(area, result);
        }
    }
}

/*
 * Match "<base topic>/<section>/<1-based number>/command" and return the
 * zero-based index, or -1. Generating all twenty-four candidate topics for
 * every received message was measurably wasteful in the MQTT event task.
 */
static int command_index(const esp_mqtt_event_t *event, const char *section,
                         size_t count)
{
    static const char suffix[] = "/command";
    const size_t suffix_length = sizeof(suffix) - 1U;

    if (event->topic == NULL || event->topic_len <= 0) {
        return -1;
    }
    const size_t topic_length = (size_t)event->topic_len;
    const size_t base_length = strlen(s_base_topic);
    const size_t section_length = strlen(section);
    const size_t prefix_length = base_length + 1U + section_length + 1U;

    if (topic_length <= prefix_length + suffix_length
            || memcmp(event->topic, s_base_topic, base_length) != 0
            || event->topic[base_length] != '/'
            || memcmp(event->topic + base_length + 1U, section,
                      section_length) != 0
            || event->topic[base_length + 1U + section_length] != '/'
            || memcmp(event->topic + topic_length - suffix_length, suffix,
                      suffix_length) != 0) {
        return -1;
    }

    const char *digits = event->topic + prefix_length;
    const size_t digit_count = topic_length - prefix_length - suffix_length;
    /* A leading zero would let "01" address the same area as "1". */
    if (digit_count == 0U || digit_count > 2U || digits[0] == '0') {
        return -1;
    }
    unsigned number = 0;
    for (size_t i = 0; i < digit_count; ++i) {
        if (digits[i] < '0' || digits[i] > '9') {
            return -1;
        }
        number = (number * 10U) + (unsigned)(digits[i] - '0');
    }
    if (number == 0U || number > count) {
        return -1;
    }
    return (int)(number - 1U);
}

static int command_area(const esp_mqtt_event_t *event)
{
    return command_index(event, "area", ATS_MQTT_AREA_COUNT);
}

static bool extract_json_string(const char *json, const char *field,
                                char *output, size_t capacity)
{
    char pattern[32];
    snprintf(pattern, sizeof(pattern), "\"%s\"", field);
    const char *cursor = strstr(json, pattern);
    if (cursor == NULL) {
        return false;
    }
    cursor += strlen(pattern);
    while (*cursor == ' ' || *cursor == '\t' || *cursor == '\r'
            || *cursor == '\n') {
        ++cursor;
    }
    if (*cursor++ != ':') {
        return false;
    }
    while (*cursor == ' ' || *cursor == '\t' || *cursor == '\r'
            || *cursor == '\n') {
        ++cursor;
    }
    if (*cursor++ != '"') {
        return false;
    }

    size_t length = 0;
    while (*cursor != '\0' && *cursor != '"') {
        if ((unsigned char)*cursor < 0x20 || length + 1U >= capacity) {
            return false;
        }
        /* Operator text carries quotes and line breaks, so the escapes JSON
         * needs for them are decoded rather than rejected. \u is deliberately
         * not handled: this is a panel, not a JSON library, and a payload
         * that needs it is better rejected than half understood. */
        if (*cursor == '\\') {
            ++cursor;
            switch (*cursor) {
            case '"': case '\\': case '/': output[length++] = *cursor; break;
            case 'n': output[length++] = '\n'; break;
            case 't': output[length++] = '\t'; break;
            case 'r': ++cursor; continue;
            default: return false;
            }
            ++cursor;
            continue;
        }
        output[length++] = *cursor++;
    }
    if (*cursor != '"') {
        return false;
    }
    output[length] = '\0';
    return true;
}

static void secure_clear(void *memory, size_t length)
{
    volatile uint8_t *bytes = memory;
    while (length-- > 0) {
        *bytes++ = 0;
    }
}

static esp_err_t start_area_mask_operation(uint16_t area_mask, bool arm,
                                           const char *code,
                                           size_t code_length,
                                           bool require_mqtt_control,
                                           bool all_areas, bool profile_step)
{
    if (require_mqtt_control && !s_active_settings.control_enabled) {
        if (all_areas) {
            publish_operation_result(0U, true, AREA_RESULT_CONTROL_OFF);
        } else {
            publish_area_mask_result(area_mask, AREA_RESULT_CONTROL_OFF);
        }
        return ESP_ERR_INVALID_STATE;
    }
    /* Say so before claiming the lease and finding out at the emulator, which
     * would report a busy keypad for a panel that simply has no bus. */
    if (ats_panel_role_get() != ATS_PANEL_ROLE_WIRED) {
        if (all_areas) {
            publish_operation_result(0U, true, AREA_RESULT_NO_BUS);
        } else {
            publish_area_mask_result(area_mask, AREA_RESULT_NO_BUS);
        }
        return ESP_ERR_INVALID_STATE;
    }
    if (!s_alarm_status.valid) {
        if (all_areas) {
            publish_operation_result(0U, true, AREA_RESULT_NO_STATUS);
        } else {
            publish_area_mask_result(area_mask, AREA_RESULT_NO_STATUS);
        }
        return ESP_ERR_INVALID_STATE;
    }
    if (!all_areas && area_mask == 0U) {
        return ESP_ERR_INVALID_ARG;
    }
    if ((area_mask & ~ATS_SINGLE_DIGIT_AREA_MASK) != 0U
            && (area_mask & (uint16_t)(area_mask - 1U)) != 0U) {
        publish_area_mask_result(area_mask, AREA_RESULT_INVALID);
        return ESP_ERR_INVALID_ARG;
    }

    if (all_areas) {
        if (arm && s_alarm_status.global_alarm) {
            publish_operation_result(0U, true, AREA_RESULT_REJECTED);
            return ESP_ERR_INVALID_STATE;
        }
    } else {
        uint16_t effective_mask = area_mask;
        for (size_t area = 0; area < ATS_MQTT_AREA_COUNT; ++area) {
            const uint16_t bit = (uint16_t)(1U << area);
            if ((area_mask & bit) == 0U) {
                continue;
            }
            const uint8_t current = ats_state_area(s_alarm_status.area_states,
                                                   area);
            if ((arm && current == 1U) || (!arm && current == 0U)) {
                publish_area_result(area, AREA_RESULT_SUCCESS);
                effective_mask &= (uint16_t)~bit;
                continue;
            }
            if ((arm && current != 0U)
                    || (!arm && current != 1U
                        && !(current == 3U && s_alarm_status.global_alarm))) {
                const ats_area_control_result_t result =
                    arm && current == 3U
                    ? AREA_RESULT_REJECTED : AREA_RESULT_NO_STATUS;
                publish_area_mask_result(area_mask, result);
                return ESP_ERR_INVALID_STATE;
            }
        }
        area_mask = effective_mask;
        if (area_mask == 0U) {
            return ESP_OK;
        }
    }
    if (s_operation_mutex == NULL
            || xSemaphoreTake(s_operation_mutex, 0) != pdTRUE) {
        if (all_areas) {
            publish_operation_result(0U, true, AREA_RESULT_KEYPAD_BUSY);
        } else {
            publish_area_mask_result(area_mask, AREA_RESULT_KEYPAD_BUSY);
        }
        return ESP_ERR_TIMEOUT;
    }
    if (s_remote_operation.active
            || (s_remote_profile_operation.active && !profile_step)) {
        xSemaphoreGive(s_operation_mutex);
        if (all_areas) {
            publish_operation_result(0U, true, AREA_RESULT_KEYPAD_BUSY);
        } else {
            publish_area_mask_result(area_mask, AREA_RESULT_KEYPAD_BUSY);
        }
        return ESP_ERR_TIMEOUT;
    }

    uint8_t prefix[ATS_MQTT_CODE_MAX + 1U];
    memcpy(prefix, code, code_length);
    prefix[code_length] = arm ? 0x3E : 0x3F;
    /* The area/profile run is the third operating source next to local keys
     * and a wireless secondary, so it claims the same single lease instead of
     * relying on a second, independent exclusivity slot. */
    if (!ats_input_arbiter_automation_acquire()
            || !ats_ras_emulator_begin_remote_transaction(prefix,
                                                          code_length + 1U)) {
        ats_input_arbiter_automation_release();
        secure_clear(prefix, sizeof(prefix));
        xSemaphoreGive(s_operation_mutex);
        if (all_areas) {
            publish_operation_result(0U, true, AREA_RESULT_KEYPAD_BUSY);
        } else {
            publish_area_mask_result(area_mask, AREA_RESULT_KEYPAD_BUSY);
        }
        return ESP_ERR_TIMEOUT;
    }
    secure_clear(prefix, sizeof(prefix));

    const int64_t now = esp_timer_get_time();
    s_remote_operation = (remote_operation_t) {
        .active = true,
        .arm = arm,
        .all_areas = all_areas,
        .area_mask = area_mask,
        .stage = REMOTE_STAGE_PREFIX,
        .operation_deadline_us = now
            + (int64_t)ATS_MQTT_OPERATION_TIMEOUT_MS * 1000,
    };
    xSemaphoreGive(s_operation_mutex);
    if (all_areas) {
        publish_operation_result(0U, true, AREA_RESULT_BUSY);
        ESP_LOGI(TAG, "%s requested for technical area 0",
                 arm ? "arm" : "disarm");
    } else {
        publish_area_mask_result(area_mask, AREA_RESULT_BUSY);
        ESP_LOGI(TAG, "%s requested for area mask 0x%04X",
                 arm ? "arm" : "disarm", area_mask);
    }
    return ESP_OK;
}

static esp_err_t start_area_operation(size_t area, bool arm,
                                      const char *code, size_t code_length,
                                      bool require_mqtt_control,
                                      bool all_areas, bool profile_step)
{
    const uint16_t area_mask = all_areas
        ? 0U : (uint16_t)(1U << area);
    return start_area_mask_operation(area_mask, arm, code, code_length,
                                     require_mqtt_control, all_areas,
                                     profile_step);
}

/* <base>/keypad/command: a key sequence as text (ats_keypad_text.h), sent
 * to the alarm panel as if typed on this keypad. Only subscribed when
 * keypad_mqtt_enabled. Result on <base>/keypad/result: ok, invalid, busy.
 * The keys may be a PIN, so they are never logged. */
static bool handle_keypad_command(const esp_mqtt_event_t *event)
{
    char topic[ATS_MQTT_TOPIC_MAX];
    snprintf(topic, sizeof(topic), "%s/keypad/command", s_base_topic);
    if (event->topic_len != (int)strlen(topic)
            || memcmp(event->topic, topic, (size_t)event->topic_len) != 0) {
        return false;
    }
    char result_topic[ATS_MQTT_TOPIC_MAX];
    snprintf(result_topic, sizeof(result_topic), "%s/keypad/result",
             s_base_topic);
    if (event->dup) {
        return true;
    }
    char text[96];
    uint8_t codes[ATS_KEYPAD_TEXT_MAX_KEYS];
    size_t count = 0;
    if (s_active_settings.keypad_mqtt_enabled && !event->retain
            && event->current_data_offset == 0
            && event->data_len == event->total_data_len
            && event->data_len > 0 && event->data_len < (int)sizeof(text)) {
        memcpy(text, event->data, (size_t)event->data_len);
        text[event->data_len] = '\0';
        count = ats_keypad_text_parse(text, codes, sizeof(codes));
        secure_clear(text, sizeof(text));
    }
    if (count == 0) {
        (void)panel_publish(result_topic, "invalid", 0, 1, 0);
        return true;
    }
    bool sent = ats_input_arbiter_automation_acquire();
    for (size_t i = 0; sent && i < count; ++i) {
        sent = ats_ras_emulator_queue_key(codes[i]);
    }
    ats_input_arbiter_automation_release();
    secure_clear(codes, sizeof(codes));
    ESP_LOGI(TAG, "MQTT keypad: %u key(s) %s", (unsigned)count,
             sent ? "queued" : "refused (keypad busy)");
    (void)panel_publish(result_topic, sent ? "ok" : "busy", 0, 1, 0);
    return true;
}

/* Mirror the alarm panel's display text to <base>/display/state (both lines
 * joined by " | ") and /attributes ({"line1","line2"}), on change. */
static void publish_display_if_changed(void)
{
    if (!s_mqtt_connected || s_mqtt_receive_only) {
        return;
    }
    static ats_panel_state_t state;
    ats_panel_engine_get_state(&state);
    if (strcmp(state.display_text, s_published_display) == 0) {
        return;
    }
    /* mqtt_task only: static to keep ~2 KB off its stack. */
    static char line1[ATS_PANEL_DISPLAY_TEXT_CAPACITY];
    static char line2[ATS_PANEL_DISPLAY_TEXT_CAPACITY];
    line1[0] = line2[0] = '\0';
    const char *newline = strchr(state.display_text, '\n');
    if (newline != NULL) {
        snprintf(line1, sizeof(line1), "%.*s",
                 (int)(newline - state.display_text), state.display_text);
        snprintf(line2, sizeof(line2), "%s", newline + 1);
    } else {
        snprintf(line1, sizeof(line1), "%s", state.display_text);
    }
    char topic[ATS_MQTT_TOPIC_MAX];
    static char payload[(ATS_PANEL_DISPLAY_TEXT_CAPACITY * 4) + 48];
    snprintf(topic, sizeof(topic), "%s/display/state", s_base_topic);
    snprintf(payload, sizeof(payload), "%s%s%s", line1,
             line2[0] != '\0' ? " | " : "", line2);
    if (panel_publish(topic, payload, 0, 1, 1) < 0) {
        return;
    }
    static char escaped1[ATS_PANEL_DISPLAY_TEXT_CAPACITY * 2];
    static char escaped2[ATS_PANEL_DISPLAY_TEXT_CAPACITY * 2];
    json_escape(escaped1, sizeof(escaped1), line1);
    json_escape(escaped2, sizeof(escaped2), line2);
    snprintf(topic, sizeof(topic), "%s/display/attributes", s_base_topic);
    snprintf(payload, sizeof(payload), "{\"line1\":\"%s\",\"line2\":\"%s\"}",
             escaped1, escaped2);
    (void)panel_publish(topic, payload, 0, 1, 1);
    snprintf(s_published_display, sizeof(s_published_display), "%s",
             state.display_text);
}

static bool handle_area_command(const esp_mqtt_event_t *event)
{
    const int area = command_area(event);
    if (area < 0) {
        return false;
    }
    /* From here the topic was ours, so the profile handler must not run. */
    if (!area_is_exposed((size_t)area)) {
        ESP_LOGW(TAG, "ignored command for hidden area %u",
                 (unsigned)(area + 1));
        return true;
    }
    if (event->dup) {
        return true;
    }
    if (event->retain || event->current_data_offset != 0
            || event->data_len != event->total_data_len
            || event->data_len <= 0
            || event->data_len >= ATS_MQTT_COMMAND_JSON_MAX) {
        publish_area_result((size_t)area, AREA_RESULT_INVALID);
        return true;
    }

    char json[ATS_MQTT_COMMAND_JSON_MAX];
    char action[20] = "";
    char code[ATS_MQTT_CODE_MAX + 1U] = "";
    memcpy(json, event->data, (size_t)event->data_len);
    json[event->data_len] = '\0';
    const bool parsed = extract_json_string(json, "action", action,
                                             sizeof(action))
                     && extract_json_string(json, "code", code,
                                             sizeof(code));
    const size_t code_length = strlen(code);
    bool numeric_code = code_length > 0 && code_length <= ATS_MQTT_CODE_MAX;
    for (size_t i = 0; numeric_code && i < code_length; ++i) {
        numeric_code = code[i] >= '0' && code[i] <= '9';
    }

    const bool arm = strcmp(action, "ARM_AWAY") == 0;
    const bool disarm = strcmp(action, "DISARM") == 0;
    if (parsed && numeric_code && (arm || disarm)) {
        (void)start_area_operation((size_t)area, arm, code, code_length,
                                   true, false, false);
    } else {
        publish_area_result((size_t)area, AREA_RESULT_INVALID);
    }
    secure_clear(code, sizeof(code));
    secure_clear(json, sizeof(json));
    secure_clear(action, sizeof(action));
    return true;
}

static int command_profile(const esp_mqtt_event_t *event)
{
    return command_index(event, "profile", ATS_MQTT_PROFILE_COUNT_MAX);
}

static uint8_t area_count(uint16_t mask)
{
    return (uint8_t)__builtin_popcount(mask);
}

static void record_profile_result(size_t profile,
                                  ats_area_control_result_t result,
                                  uint8_t detail_area)
{
    s_profile_progress.active = false;
    s_profile_progress.profile = (uint8_t)(profile + 1U);
    s_profile_progress.result = result;
    s_profile_progress.detail_area = detail_area;
    s_profile_progress.current_area = 0;
    s_profile_progress.current_batch_count = 0;
}

static bool local_code_is_valid(const char *code, size_t code_length);

/* A wireless panel sends an area intent, not a profile: it resolves its own
 * tile to a scope and an end state, and this panel owns the real area states
 * to diff against. There is no profile number to report under. */
#define AREA_INTENT_NO_PROFILE ATS_MQTT_PROFILE_COUNT_MAX

static void report_intent_result(size_t profile,
                                 ats_area_control_result_t result,
                                 uint8_t detail_area)
{
    if (profile < ATS_MQTT_PROFILE_COUNT_MAX) {
        publish_profile_result(profile, result);
        record_profile_result(profile, result, detail_area);
        return;
    }
    s_profile_progress = (ats_mqtt_profile_progress_t) {
        .active = false,
        .result = result,
        .detail_area = detail_area,
    };
}

static esp_err_t start_area_intent(uint16_t named_mask,
                                   uint16_t desired_armed_mask, size_t profile,
                                   const char *code, size_t code_length)
{
    uint16_t pending_area_mask = 0;
    for (size_t area = 0; area < ATS_MQTT_AREA_COUNT; ++area) {
        const uint16_t bit = (uint16_t)(1U << area);
        if ((named_mask & bit) == 0U) {
            continue;
        }
        const uint8_t state = ats_state_area(s_alarm_status.area_states, area);
        if (state == 2U) {
            report_intent_result(profile, AREA_RESULT_NO_STATUS,
                                 (uint8_t)(area + 1U));
            return ESP_ERR_INVALID_STATE;
        }
        const bool currently_armed = state == 1U || state == 3U;
        const bool desired_armed = (desired_armed_mask & bit) != 0U;
        if (currently_armed != desired_armed) {
            pending_area_mask |= bit;
        }
    }

    if (pending_area_mask == 0U) {
        report_intent_result(profile, AREA_RESULT_SUCCESS, 0);
        return ESP_OK;
    }
    if (s_operation_mutex == NULL
            || xSemaphoreTake(s_operation_mutex, 0) != pdTRUE) {
        report_intent_result(profile, AREA_RESULT_KEYPAD_BUSY, 0);
        return ESP_ERR_TIMEOUT;
    }
    if (s_remote_operation.active || s_remote_profile_operation.active) {
        xSemaphoreGive(s_operation_mutex);
        report_intent_result(profile, AREA_RESULT_KEYPAD_BUSY, 0);
        return ESP_ERR_TIMEOUT;
    }

    s_remote_profile_operation = (remote_profile_operation_t) {
        .active = true,
        .profile = (uint8_t)profile,
        .pending_area_mask = pending_area_mask,
        .desired_armed_mask = desired_armed_mask,
        .operations_total = area_count(pending_area_mask),
        .code_length = code_length,
    };
    memcpy(s_remote_profile_operation.code, code, code_length);
    s_remote_profile_operation.code[code_length] = '\0';
    xSemaphoreGive(s_operation_mutex);
    if (profile < ATS_MQTT_PROFILE_COUNT_MAX) {
        publish_profile_result(profile, AREA_RESULT_BUSY);
        ESP_LOGI(TAG, "apply profile %u (%s): %u area operation(s)",
                 (unsigned)(profile + 1U),
                 s_active_settings.profile_names[profile],
                 (unsigned)area_count(pending_area_mask));
    } else {
        ESP_LOGI(TAG, "area intent from a wireless panel: scope 0x%04X "
                 "target 0x%04X, %u area operation(s)",
                 named_mask, desired_armed_mask,
                 (unsigned)area_count(pending_area_mask));
    }
    s_profile_progress.active = true;
    return ESP_OK;
}

static esp_err_t start_profile_operation(size_t profile, bool apply_profile,
                                         const char *code,
                                         size_t code_length,
                                         bool require_mqtt_control)
{
    /* Local control deliberately does not require the MQTT control switch. */
    const bool allowed = require_mqtt_control ? profile_is_exposed(profile)
                                              : profile_is_configured(profile);
    if (!allowed) {
        report_intent_result(profile, AREA_RESULT_CONTROL_OFF, 0);
        return ESP_ERR_INVALID_STATE;
    }
    if (ats_panel_role_get() != ATS_PANEL_ROLE_WIRED) {
        report_intent_result(profile, AREA_RESULT_NO_BUS, 0);
        return ESP_ERR_INVALID_STATE;
    }
    if (!s_alarm_status.valid) {
        report_intent_result(profile, AREA_RESULT_NO_STATUS, 0);
        return ESP_ERR_INVALID_STATE;
    }
    const uint16_t named_mask = configured_area_mask();
    const uint16_t desired_armed_mask = apply_profile
        ? s_active_settings.profile_armed_masks[profile] & named_mask : 0U;
    return start_area_intent(named_mask, desired_armed_mask, profile, code,
                             code_length);
}

void ats_mqtt_apply_remote_progress(
    uint8_t profile_1based, uint16_t scope_mask,
    const ats_mqtt_profile_progress_t *progress)
{
    if (progress == NULL) {
        return;
    }
    /* The master ran the operation; this writes its outcome into the same two
     * places a local run would, so the popup and the area tiles need to know
     * nothing about where the work happened. */
    s_profile_progress = *progress;
    s_profile_progress.profile = profile_1based;
    const ats_area_control_result_t result = progress->active
        ? AREA_RESULT_BUSY : progress->result;
    for (size_t area = 0; area < ATS_MQTT_AREA_COUNT; ++area) {
        if ((scope_mask & (uint16_t)(1U << area)) != 0U) {
            s_area_results[area] = result;
        }
    }
    if (scope_mask != 0U) {
        s_all_areas_result = result;
    }
}

esp_err_t ats_mqtt_start_area_intent(uint16_t scope_mask,
                                     uint16_t desired_armed_mask,
                                     const char *code, size_t code_length)
{
    if (scope_mask == 0U || (desired_armed_mask & ~scope_mask) != 0U
            || !local_code_is_valid(code, code_length)) {
        report_intent_result(AREA_INTENT_NO_PROFILE, AREA_RESULT_INVALID, 0);
        return ESP_ERR_INVALID_ARG;
    }
    if (ats_panel_role_get() != ATS_PANEL_ROLE_WIRED) {
        report_intent_result(AREA_INTENT_NO_PROFILE, AREA_RESULT_NO_BUS, 0);
        return ESP_ERR_INVALID_STATE;
    }
    if (!s_alarm_status.valid) {
        report_intent_result(AREA_INTENT_NO_PROFILE, AREA_RESULT_NO_STATUS, 0);
        return ESP_ERR_INVALID_STATE;
    }
    /* Only areas this panel knows by name are operable, exactly as for a
     * profile started here. */
    const uint16_t named_mask = scope_mask & configured_area_mask();
    if (named_mask == 0U) {
        report_intent_result(AREA_INTENT_NO_PROFILE, AREA_RESULT_INVALID, 0);
        return ESP_ERR_INVALID_ARG;
    }
    return start_area_intent(named_mask, desired_armed_mask & named_mask,
                             AREA_INTENT_NO_PROFILE, code, code_length);
}

/* An operator note pushed at this panel, or at every panel sharing the topic
 * prefix. Shown and dismissed, never acted on: nothing here reaches the bus,
 * so it is the one inbound topic a receive-only wireless panel subscribes to.
 *
 * A retained message is refused on purpose. Retained, it would pop again on
 * every reconnect long after it stopped being true, and the panel has no way
 * to tell a fresh instruction from yesterday's.
 */
static bool handle_panel_message(const esp_mqtt_event_t *event)
{
    if (event->topic == NULL || event->topic_len <= 0) {
        return false;
    }
    const size_t topic_length = (size_t)event->topic_len;
    const bool addressed =
        (topic_length == strlen(s_message_topic)
         && memcmp(event->topic, s_message_topic, topic_length) == 0)
        || (topic_length == strlen(s_message_broadcast_topic)
            && memcmp(event->topic, s_message_broadcast_topic,
                      topic_length) == 0);
    if (!addressed) {
        return false;
    }
    if (event->dup) {
        return true;
    }
    if (event->retain) {
        ESP_LOGW(TAG, "retained panel message ignored; publish it without "
                      "the retain flag");
        return true;
    }
    if (event->current_data_offset != 0
            || event->data_len != event->total_data_len
            || event->data_len <= 0
            || event->data_len >= ATS_MQTT_MESSAGE_JSON_MAX) {
        ESP_LOGW(TAG, "panel message rejected: payload is %d bytes",
                 event->data_len);
        return true;
    }

    char json[ATS_MQTT_MESSAGE_JSON_MAX];
    char type[8] = "";
    char text[ATS_MQTT_MESSAGE_MAX + 1U] = "";
    memcpy(json, event->data, (size_t)event->data_len);
    json[event->data_len] = '\0';
    const bool parsed = extract_json_string(json, "message", text,
                                            sizeof(text))
                     && text[0] != '\0';
    if (!parsed) {
        ESP_LOGW(TAG, "panel message rejected: no usable \"message\" field");
        return true;
    }
    /* Absent or unknown type reads as info: a message that arrives is worth
     * showing quietly, and only "error" is allowed to wake a dark panel. */
    (void)extract_json_string(json, "type", type, sizeof(type));
    const bool error = strcmp(type, "error") == 0;
    ESP_LOGI(TAG, "panel message (%s): %s", error ? "error" : "info", text);
    ats_ui_show_message(error, text);
    return true;
}

/* Home Assistant pushes the information the panel shows beside the alarm,
 * as {"binnen":"19,7°","buiten":"3,4°","regen":"Regen over 15 min"}, already
 * formatted. Unlike an operator message this is retained on purpose: it is
 * state, and a panel that restarts should show it at once. It is only ever
 * displayed, and ats_home_info drops it once it is older than twenty
 * minutes, so a stale retained copy cannot pass for current. */
static bool handle_home_info(const esp_mqtt_event_t *event)
{
    if (event->topic == NULL || event->topic_len <= 0
            || (size_t)event->topic_len != strlen(s_home_topic)
            || memcmp(event->topic, s_home_topic,
                      (size_t)event->topic_len) != 0) {
        return false;
    }
    if (event->current_data_offset != 0
            || event->data_len != event->total_data_len
            || event->data_len <= 0
            || event->data_len >= ATS_MQTT_MESSAGE_JSON_MAX) {
        ESP_LOGW(TAG, "home info rejected: payload is %d bytes",
                 event->data_len);
        return true;
    }

    char json[ATS_MQTT_MESSAGE_JSON_MAX];
    memcpy(json, event->data, (size_t)event->data_len);
    json[event->data_len] = '\0';
    char indoor[ATS_HOME_INFO_VALUE_MAX + 1] = "";
    char outdoor[ATS_HOME_INFO_VALUE_MAX + 1] = "";
    char rain[ATS_HOME_INFO_RAIN_MAX + 1] = "";
    const bool any =
        extract_json_string(json, "binnen", indoor, sizeof(indoor))
        | extract_json_string(json, "buiten", outdoor, sizeof(outdoor))
        | extract_json_string(json, "regen", rain, sizeof(rain));
    if (!any) {
        ESP_LOGW(TAG, "home info rejected: no binnen/buiten/regen field");
        return true;
    }
    ESP_LOGI(TAG, "home info: binnen=%s buiten=%s regen=%s", indoor, outdoor,
             rain);
    ats_home_info_set(indoor, outdoor, rain);
    return true;
}

static bool handle_profile_command(const esp_mqtt_event_t *event)
{
    const int profile = command_profile(event);
    if (profile < 0) {
        return false;
    }
    if (event->dup) {
        return true;
    }
    if (event->retain || event->current_data_offset != 0
            || event->data_len != event->total_data_len
            || event->data_len <= 0
            || event->data_len >= ATS_MQTT_COMMAND_JSON_MAX) {
        publish_profile_result((size_t)profile, AREA_RESULT_INVALID);
        return true;
    }

    char json[ATS_MQTT_COMMAND_JSON_MAX];
    char action[20] = "";
    char code[ATS_MQTT_CODE_MAX + 1U] = "";
    memcpy(json, event->data, (size_t)event->data_len);
    json[event->data_len] = '\0';
    const bool parsed = extract_json_string(json, "action", action,
                                             sizeof(action))
                     && extract_json_string(json, "code", code,
                                             sizeof(code));
    const size_t code_length = strlen(code);
    bool numeric_code = code_length > 0U
                     && code_length <= ATS_MQTT_CODE_MAX;
    for (size_t i = 0; numeric_code && i < code_length; ++i) {
        numeric_code = code[i] >= '0' && code[i] <= '9';
    }

    const bool arm = strcmp(action, "ARM_AWAY") == 0;
    const bool disarm = strcmp(action, "DISARM") == 0;
    if (parsed && numeric_code && (arm || disarm)) {
        (void)start_profile_operation((size_t)profile, arm,
                                      code, code_length, true);
    } else {
        publish_profile_result((size_t)profile, AREA_RESULT_INVALID);
    }
    secure_clear(code, sizeof(code));
    secure_clear(json, sizeof(json));
    secure_clear(action, sizeof(action));
    return true;
}

/* Created once and kept: esp_netif_create_default_wifi_ap() must not be
 * called twice, and an unused AP netif costs nothing while Wi-Fi is STA. */
static esp_err_t ensure_access_point_netif(void)
{
    if (s_ap_netif == NULL) {
        s_ap_netif = esp_netif_create_default_wifi_ap();
    }
    return s_ap_netif != NULL ? ESP_OK : ESP_FAIL;
}

/*
 * Open AP for at most ATS_MQTT_AP_MAX_CONNECTIONS clients. The radio has a
 * single channel, so in APSTA the AP must sit on the station's channel: that
 * channel when the station is connected, channel 1 otherwise. The driver
 * moves the AP along when the station associates later.
 */
static esp_err_t configure_access_point(const char *ssid)
{
    wifi_config_t ap = {0};
    const size_t length = strnlen(ssid, sizeof(ap.ap.ssid));
    memcpy(ap.ap.ssid, ssid, length);
    ap.ap.ssid_len = (uint8_t)length;
    ap.ap.authmode = WIFI_AUTH_OPEN;
    ap.ap.max_connection = ATS_MQTT_AP_MAX_CONNECTIONS;
    ap.ap.channel = 1;
    wifi_ap_record_t station_ap;
    if (s_wifi_connected && esp_wifi_sta_get_ap_info(&station_ap) == ESP_OK) {
        ap.ap.channel = station_ap.primary;
    }
    const esp_err_t result = esp_wifi_set_config(WIFI_IF_AP, &ap);
    if (result == ESP_OK) {
        copy_string(s_ap_running_ssid, sizeof(s_ap_running_ssid), ssid);
    }
    return result;
}

/* No station configured: Wi-Fi runs as an access point alone. The station
 * flags stay down, so no connect retries interfere with the AP. */
static esp_err_t start_access_point_only(const char *ssid)
{
    ESP_RETURN_ON_ERROR(network_init_once(), TAG,
                        "could not initialize the network");
    ESP_RETURN_ON_ERROR(ensure_access_point_netif(), TAG,
                        "could not create the access point interface");
    ESP_RETURN_ON_ERROR(esp_wifi_set_mode(WIFI_MODE_AP), TAG,
                        "could not set access point mode");
    ESP_RETURN_ON_ERROR(configure_access_point(ssid), TAG,
                        "could not configure the access point");
    ESP_RETURN_ON_ERROR(esp_wifi_start(), TAG,
                        "could not start the access point");
    /* A fixed 20 MHz channel: the default lets the AP switch to HT40 while
     * idle, and phones then join slowly and lose frames during setup. */
    const esp_err_t bandwidth_result =
        esp_wifi_set_bandwidth(WIFI_IF_AP, WIFI_BW20);
    if (bandwidth_result != ESP_OK) {
        ESP_LOGW(TAG, "access point stays on the default bandwidth (%s)",
                 esp_err_to_name(bandwidth_result));
    }
    s_wifi_started = true;
    s_ap_running = true;
    return ESP_OK;
}

static esp_err_t apply_wifi_settings(bool access_point, const char *ap_ssid)
{
    esp_err_t result = network_init_once();
    if (result != ESP_OK) {
        return result;
    }
    if (access_point) {
        ESP_RETURN_ON_ERROR(ensure_access_point_netif(), TAG,
                            "could not create the access point interface");
    }

    wifi_config_t wifi = {0};
    copy_string((char *)wifi.sta.ssid, sizeof(wifi.sta.ssid),
                s_active_settings.wifi_ssid);
    copy_string((char *)wifi.sta.password, sizeof(wifi.sta.password),
                s_active_settings.wifi_password);
    wifi.sta.threshold.authmode = s_active_settings.wifi_password[0] == '\0'
                                ? WIFI_AUTH_OPEN : WIFI_AUTH_WPA2_PSK;
    wifi.sta.sae_pwe_h2e = WPA3_SAE_PWE_BOTH;

    ESP_RETURN_ON_ERROR(esp_wifi_set_mode(access_point ? WIFI_MODE_APSTA
                                                       : WIFI_MODE_STA),
                        TAG, "could not set station mode");
    ESP_RETURN_ON_ERROR(esp_wifi_set_config(WIFI_IF_STA, &wifi), TAG,
                        "could not apply Wi-Fi settings");
    if (access_point) {
        ESP_RETURN_ON_ERROR(configure_access_point(ap_ssid), TAG,
                            "could not configure the access point");
    }
    s_network_active = true;
    s_wifi_status = ATS_WIFI_CONNECTING;
    result = esp_wifi_start();
    if (result == ESP_OK) {
        s_wifi_started = true;
        s_ap_running = access_point;
        s_wifi_retry_ms = ATS_MQTT_RECONNECT_MIN_MS;
        s_connection_status = ATS_MQTT_STATUS_WIFI_CONNECTING;
    } else {
        s_network_active = false;
        s_wifi_status = ATS_WIFI_ERROR;
    }
    return result;
}

static esp_err_t start_mqtt(void)
{
    if (s_mqtt_client != NULL) {
        return esp_mqtt_client_reconnect(s_mqtt_client);
    }

    const esp_mqtt_client_config_t config = {
        .broker.address = {
            .hostname = s_active_settings.mqtt_host,
            .transport = MQTT_TRANSPORT_OVER_TCP,
            .port = s_active_settings.mqtt_port,
        },
        .credentials = {
            .username = s_active_settings.mqtt_username[0] != '\0'
                      ? s_active_settings.mqtt_username : NULL,
            .client_id = s_device_id,
            .authentication.password =
                s_active_settings.mqtt_password[0] != '\0'
                ? s_active_settings.mqtt_password : NULL,
        },
        .session = {
            /* A receive-only panel never publishes "online", so leaving it a
             * will would strand a retained "offline" under a topic that has
             * no entities behind it. */
            .last_will = {
                .topic = s_mqtt_receive_only ? NULL : s_availability_topic,
                .msg = s_mqtt_receive_only ? NULL : "offline",
                .qos = 1,
                .retain = s_mqtt_receive_only ? 0 : 1,
            },
            .keepalive = 60,
        },
        .network.reconnect_timeout_ms = 5000,
        .task = {
            .priority = 4,
            .stack_size = 6144,
        },
    };

    s_mqtt_client = esp_mqtt_client_init(&config);
    if (s_mqtt_client == NULL) {
        return ESP_ERR_NO_MEM;
    }
    esp_err_t result = esp_mqtt_client_register_event(
        s_mqtt_client, ESP_EVENT_ANY_ID, mqtt_event_handler, NULL);
    if (result == ESP_OK) {
        result = esp_mqtt_client_start(s_mqtt_client);
    }
    if (result != ESP_OK) {
        stop_mqtt();
        return result;
    }
    s_connection_status = ATS_MQTT_STATUS_MQTT_CONNECTING;
    return ESP_OK;
}

static size_t json_escape(char *output, size_t capacity, const char *input)
{
    size_t position = 0;
    if (capacity == 0) {
        return 0;
    }
    for (size_t i = 0; input[i] != '\0' && position + 1U < capacity; ++i) {
        const char character = input[i];
        if (character == '"' || character == '\\') {
            if (position + 2U >= capacity) {
                /* No room for the escape pair; stop rather than emit
                 * the character unescaped and produce invalid JSON. */
                break;
            }
            output[position++] = '\\';
            output[position++] = character;
        } else if ((unsigned char)character >= 0x20) {
            output[position++] = character;
        }
    }
    output[position] = '\0';
    return position;
}

static void publish_discovery(void)
{
    /* A receive-only panel announces no entities -- every publish below is
     * dropped anyway, and building three kilobytes of payloads to throw away
     * on every reconnect is worth skipping outright. */
    if (s_mqtt_receive_only) {
        return;
    }
    /*
     * Only mqtt_task reaches publish_discovery(), so these buffers can live
     * outside its stack. Together they are over three kilobytes against an
     * ATS_MQTT_TASK_STACK of 7168, and every one of them is fully written
     * before it is read in each iteration.
     */
    static char payload[ATS_MQTT_JSON_MAX];
    static char config_topic[ATS_MQTT_TOPIC_MAX];
    static char result_config_topic[ATS_MQTT_TOPIC_MAX];
    static char state_topic[ATS_MQTT_TOPIC_MAX];
    static char command_topic[ATS_MQTT_TOPIC_MAX];
    static char result_topic[ATS_MQTT_TOPIC_MAX];
    static char attributes_topic[ATS_MQTT_TOPIC_MAX];

    char device_name[(ATS_MQTT_DEVICE_NAME_MAX * 2) + 1];
    json_escape(device_name, sizeof(device_name), s_active_settings.device_name);

    for (size_t area = 0; area < ATS_MQTT_AREA_COUNT; ++area) {
        snprintf(config_topic, sizeof(config_topic),
                 "%s/alarm_control_panel/%s/area_%u/config",
                 s_active_settings.discovery_prefix, s_device_id,
                 (unsigned)(area + 1U));
        snprintf(result_config_topic, sizeof(result_config_topic),
                 "%s/sensor/%s/area_%u_control_result/config",
                 s_active_settings.discovery_prefix, s_device_id,
                 (unsigned)(area + 1U));
        snprintf(state_topic, sizeof(state_topic), "%s/area/%u/state",
                 s_base_topic, (unsigned)(area + 1U));
        snprintf(command_topic, sizeof(command_topic), "%s/area/%u/command",
                 s_base_topic, (unsigned)(area + 1U));
        snprintf(result_topic, sizeof(result_topic), "%s/area/%u/result",
                 s_base_topic, (unsigned)(area + 1U));
        snprintf(attributes_topic, sizeof(attributes_topic),
                 "%s/area/%u/attributes", s_base_topic,
                 (unsigned)(area + 1U));

        if (!area_is_exposed(area)) {
            (void)panel_publish(config_topic, "",
                                          0, 1, 1);
            (void)panel_publish(
                                          result_config_topic, "", 0, 1, 1);
            (void)panel_publish(state_topic, "",
                                          0, 1, 1);
            (void)panel_publish(result_topic, "",
                                          0, 1, 1);
            (void)panel_publish(attributes_topic, "",
                                          0, 1, 1);
            continue;
        }

        const char *stored_area_name = s_active_settings.area_names[area];
        const char *display_area_name = stored_area_name;
        char fallback_name[24];
        if (!configured_name(display_area_name)) {
            snprintf(fallback_name, sizeof(fallback_name), "Gebied %u",
                     (unsigned)(area + 1U));
            display_area_name = fallback_name;
        }
        char area_name[(ATS_MQTT_AREA_NAME_MAX * 2) + 24];
        char configured_area_name[(ATS_MQTT_AREA_NAME_MAX * 2) + 1];
        json_escape(area_name, sizeof(area_name), display_area_name);
        json_escape(configured_area_name, sizeof(configured_area_name),
                    stored_area_name);
        if (s_active_settings.control_enabled) {
            snprintf(payload, sizeof(payload),
                     "{\"name\":\"%s\","
                     "\"unique_id\":\"%s_area_%u\","
                     "\"state_topic\":\"%s\","
                     "\"command_topic\":\"%s\","
                     "\"supported_features\":[\"arm_away\"],"
                     "\"payload_arm_away\":\"ARM_AWAY\","
                     "\"payload_disarm\":\"DISARM\","
                     "\"code\":\"REMOTE_CODE\","
                     "\"code_arm_required\":true,"
                     "\"code_disarm_required\":true,"
                     "\"command_template\":"
                     "\"{\\\"action\\\":\\\"{{ action }}\\\","
                     "\\\"code\\\":\\\"{{ code }}\\\"}\","
                     "\"retain\":false,"
                     "\"json_attributes_topic\":\"%s\","
                     "\"availability_topic\":\"%s\","
                     "\"payload_available\":\"online\","
                     "\"payload_not_available\":\"offline\","
                     "\"device\":{\"identifiers\":[\"%s\"],"
                     "\"name\":\"%s\",\"manufacturer\":\"ATS Touch\","
                     "\"model\":\"ESP32-S3 Touch LCD 4\"},"
                     "\"origin\":{\"name\":\"ATS Touch\"}}",
                     area_name, s_device_id,
                     (unsigned)(area + 1U), state_topic, command_topic,
                     attributes_topic, s_availability_topic,
                     s_device_id, device_name);
        } else {
            /* Home Assistant requires a command topic even status-only. */
            snprintf(payload, sizeof(payload),
                     "{\"name\":\"%s\","
                     "\"unique_id\":\"%s_area_%u\","
                     "\"state_topic\":\"%s\","
                     "\"command_topic\":\"%s\","
                     "\"supported_features\":[],"
                     "\"json_attributes_topic\":\"%s\","
                     "\"availability_topic\":\"%s\","
                     "\"payload_available\":\"online\","
                     "\"payload_not_available\":\"offline\","
                     "\"device\":{\"identifiers\":[\"%s\"],"
                     "\"name\":\"%s\",\"manufacturer\":\"ATS Touch\","
                     "\"model\":\"ESP32-S3 Touch LCD 4\"},"
                     "\"origin\":{\"name\":\"ATS Touch\"}}",
                     area_name, s_device_id,
                     (unsigned)(area + 1U), state_topic, command_topic,
                     attributes_topic, s_availability_topic,
                     s_device_id, device_name);
        }
        (void)panel_publish(config_topic, payload,
                                      0, 1, 1);

        snprintf(payload, sizeof(payload),
                 "{\"name\":\"Bediening %s\","
                 "\"unique_id\":\"%s_area_%u_control_result\","
                 "\"state_topic\":\"%s\",\"icon\":\"mdi:shield-key\","
                 "\"json_attributes_topic\":\"%s\","
                 "\"availability_topic\":\"%s\","
                 "\"payload_available\":\"online\","
                 "\"payload_not_available\":\"offline\","
                 "\"device\":{\"identifiers\":[\"%s\"],"
                 "\"name\":\"%s\",\"manufacturer\":\"ATS Touch\","
                 "\"model\":\"ESP32-S3 Touch LCD 4\"},"
                 "\"origin\":{\"name\":\"ATS Touch\"}}",
                 area_name, s_device_id,
                 (unsigned)(area + 1U), result_topic, attributes_topic,
                 s_availability_topic, s_device_id, device_name);
        (void)panel_publish(result_config_topic,
                                      payload, 0, 1, 1);

        snprintf(payload, sizeof(payload),
                 "{\"configured_name\":\"%s\"}", configured_area_name);
        (void)panel_publish(attributes_topic,
                                      payload, 0, 1, 1);
    }

    for (size_t profile = 0;
         profile < ATS_MQTT_PROFILE_COUNT_MAX; ++profile) {
        snprintf(config_topic, sizeof(config_topic),
                 "%s/alarm_control_panel/%s/profile_%u/config",
                 s_active_settings.discovery_prefix, s_device_id,
                 (unsigned)(profile + 1U));
        /* A configured profile is shown even without MQTT control, as a
         * status-only entity (like the areas): its state says whether the
         * alarm panel currently matches it. */
        if (!profile_is_configured(profile)) {
            (void)panel_publish(config_topic, "",
                                          0, 1, 1);
            snprintf(config_topic, sizeof(config_topic),
                     "%s/sensor/%s/profile_%u_control_result/config",
                     s_active_settings.discovery_prefix, s_device_id,
                     (unsigned)(profile + 1U));
            (void)panel_publish(config_topic, "",
                                          0, 1, 1);
            continue;
        }

        char profile_name[(ATS_MQTT_PROFILE_NAME_MAX * 2) + 1];
        json_escape(profile_name, sizeof(profile_name),
                    s_active_settings.profile_names[profile]);
        snprintf(state_topic, sizeof(state_topic), "%s/profile/%u/state",
                 s_base_topic, (unsigned)(profile + 1U));
        snprintf(command_topic, sizeof(command_topic), "%s/profile/%u/command",
                 s_base_topic, (unsigned)(profile + 1U));
        if (!s_active_settings.control_enabled) {
            /* Home Assistant requires a command topic even status-only;
             * commands on it are refused with "Bediening uit". */
            snprintf(payload, sizeof(payload),
                     "{\"name\":\"%s\","
                     "\"unique_id\":\"%s_profile_%u\","
                     "\"state_topic\":\"%s\","
                     "\"command_topic\":\"%s\","
                     "\"supported_features\":[],"
                     "\"availability_topic\":\"%s\","
                     "\"payload_available\":\"online\","
                     "\"payload_not_available\":\"offline\","
                     "\"device\":{\"identifiers\":[\"%s\"],"
                     "\"name\":\"%s\",\"manufacturer\":\"ATS Touch\","
                     "\"model\":\"ESP32-S3 Touch LCD 4\"},"
                     "\"origin\":{\"name\":\"ATS Touch\"}}",
                     profile_name, s_device_id, (unsigned)(profile + 1U),
                     state_topic, command_topic, s_availability_topic,
                     s_device_id, device_name);
        } else
        snprintf(payload, sizeof(payload),
                 "{\"name\":\"%s\","
                 "\"unique_id\":\"%s_profile_%u\","
                 "\"state_topic\":\"%s\","
                 "\"command_topic\":\"%s\","
                 "\"supported_features\":[\"arm_away\"],"
                 "\"payload_arm_away\":\"ARM_AWAY\","
                 "\"payload_disarm\":\"DISARM\","
                 "\"code\":\"REMOTE_CODE\","
                 "\"code_arm_required\":true,"
                 "\"code_disarm_required\":true,"
                 "\"command_template\":"
                 "\"{\\\"action\\\":\\\"{{ action }}\\\","
                 "\\\"code\\\":\\\"{{ code }}\\\"}\","
                 "\"retain\":false,"
                 "\"availability_topic\":\"%s\","
                 "\"payload_available\":\"online\","
                 "\"payload_not_available\":\"offline\","
                 "\"device\":{\"identifiers\":[\"%s\"],"
                 "\"name\":\"%s\",\"manufacturer\":\"ATS Touch\","
                 "\"model\":\"ESP32-S3 Touch LCD 4\"},"
                 "\"origin\":{\"name\":\"ATS Touch\"}}",
                 profile_name, s_device_id, (unsigned)(profile + 1U),
                 state_topic, command_topic, s_availability_topic,
                 s_device_id, device_name);
        (void)panel_publish(config_topic, payload,
                                      0, 1, 1);

        snprintf(config_topic, sizeof(config_topic),
                 "%s/sensor/%s/profile_%u_control_result/config",
                 s_active_settings.discovery_prefix, s_device_id,
                 (unsigned)(profile + 1U));
        snprintf(result_topic, sizeof(result_topic), "%s/profile/%u/result",
                 s_base_topic, (unsigned)(profile + 1U));
        snprintf(payload, sizeof(payload),
                 "{\"name\":\"Bediening %s\","
                 "\"unique_id\":\"%s_profile_%u_control_result\","
                 "\"state_topic\":\"%s\",\"icon\":\"mdi:shield-key\","
                 "\"availability_topic\":\"%s\","
                 "\"payload_available\":\"online\","
                 "\"payload_not_available\":\"offline\","
                 "\"device\":{\"identifiers\":[\"%s\"],"
                 "\"name\":\"%s\",\"manufacturer\":\"ATS Touch\","
                 "\"model\":\"ESP32-S3 Touch LCD 4\"},"
                 "\"origin\":{\"name\":\"ATS Touch\"}}",
                 profile_name, s_device_id, (unsigned)(profile + 1U),
                 result_topic, s_availability_topic, s_device_id, device_name);
        (void)panel_publish(config_topic, payload,
                                      0, 1, 1);
    }

    /* The alarm panel's display text. */
    snprintf(config_topic, sizeof(config_topic), "%s/sensor/%s/display/config",
             s_active_settings.discovery_prefix, s_device_id);
    snprintf(payload, sizeof(payload),
             "{\"name\":\"Scherm\",\"unique_id\":\"%s_display\","
             "\"state_topic\":\"%s/display/state\","
             "\"json_attributes_topic\":\"%s/display/attributes\","
             "\"icon\":\"mdi:monitor\","
             "\"availability_topic\":\"%s\","
             "\"payload_available\":\"online\","
             "\"payload_not_available\":\"offline\","
             "\"device\":{\"identifiers\":[\"%s\"],"
             "\"name\":\"%s\",\"manufacturer\":\"ATS Touch\","
             "\"model\":\"ESP32-S3 Touch LCD 4\"},"
             "\"origin\":{\"name\":\"ATS Touch\"}}",
             s_device_id, s_base_topic, s_base_topic, s_availability_topic,
             s_device_id, device_name);
    (void)panel_publish(config_topic, payload, 0, 1, 1);

    /* Free key entry: a text entity whose value is sent as keys. Removed
     * (empty config) while keypad_mqtt_enabled is off. */
    snprintf(config_topic, sizeof(config_topic), "%s/text/%s/keypad/config",
             s_active_settings.discovery_prefix, s_device_id);
    snprintf(result_config_topic, sizeof(result_config_topic),
             "%s/sensor/%s/keypad_result/config",
             s_active_settings.discovery_prefix, s_device_id);
    if (!s_active_settings.keypad_mqtt_enabled) {
        (void)panel_publish(config_topic, "", 0, 1, 1);
        (void)panel_publish(result_config_topic, "", 0, 1, 1);
        return;
    }

    /* Outcome of the last key sequence (<base>/keypad/result is not
     * retained), shown in Dutch. expire_after clears it so a dashboard only
     * shows a fresh result. */
    snprintf(payload, sizeof(payload),
             "{\"name\":\"Toetsresultaat\",\"unique_id\":\"%s_keypad_result\","
             "\"state_topic\":\"%s/keypad/result\","
             "\"value_template\":\"{{ {'ok':'Ontvangen','busy':'Bezet',"
             "'invalid':'Geweigerd'}.get(value, value) }}\","
             "\"expire_after\":15,"
             "\"icon\":\"mdi:keyboard-outline\","
             "\"entity_category\":\"diagnostic\","
             "\"availability_topic\":\"%s\","
             "\"payload_available\":\"online\","
             "\"payload_not_available\":\"offline\","
             "\"device\":{\"identifiers\":[\"%s\"],"
             "\"name\":\"%s\",\"manufacturer\":\"ATS Touch\","
             "\"model\":\"ESP32-S3 Touch LCD 4\"},"
             "\"origin\":{\"name\":\"ATS Touch\"}}",
             s_device_id, s_base_topic, s_availability_topic,
             s_device_id, device_name);
    (void)panel_publish(result_config_topic, payload, 0, 1, 1);
    snprintf(payload, sizeof(payload),
             "{\"name\":\"Toetsen\",\"unique_id\":\"%s_keypad\","
             "\"command_topic\":\"%s/keypad/command\","
             "\"mode\":\"password\",\"max\":95,"
             "\"icon\":\"mdi:dialpad\","
             "\"availability_topic\":\"%s\","
             "\"payload_available\":\"online\","
             "\"payload_not_available\":\"offline\","
             "\"device\":{\"identifiers\":[\"%s\"],"
             "\"name\":\"%s\",\"manufacturer\":\"ATS Touch\","
             "\"model\":\"ESP32-S3 Touch LCD 4\"},"
             "\"origin\":{\"name\":\"ATS Touch\"}}",
             s_device_id, s_base_topic, s_availability_topic,
             s_device_id, device_name);
    (void)panel_publish(config_topic, payload, 0, 1, 1);
}

static size_t append_areas_json(char *output, size_t capacity,
                                uint16_t area_mask)
{
    size_t position = 0;
    if (capacity == 0) {
        return 0;
    }
    output[position++] = '[';
    bool first = true;
    for (size_t area = 0; area < ATS_MQTT_AREA_COUNT; ++area) {
        if ((area_mask & (1U << area)) == 0) {
            continue;
        }
        const int written = snprintf(output + position, capacity - position,
                                     "%s%u", first ? "" : ",",
                                     (unsigned)(area + 1U));
        if (written < 0 || (size_t)written >= capacity - position) {
            break;
        }
        position += (size_t)written;
        first = false;
    }
    if (position + 1U < capacity) {
        output[position++] = ']';
    }
    output[position] = '\0';
    return position;
}

static uint8_t area_led_state(const ats_alarm_status_t *status, size_t area)
{
    return ats_state_area(status->area_states, area);
}

static uint16_t alarm_area_mask(const ats_alarm_status_t *status)
{
    return ats_state_alarm_area_mask(status->area_states);
}

static const char *profile_alarm_state(const ats_alarm_status_t *status,
                                       size_t profile)
{
    switch (ats_state_profile_match(
                status->area_states, configured_area_mask(),
                s_active_settings.profile_armed_masks[profile],
                status->global_alarm)) {
    case ATS_PROFILE_ALARM:
        return "triggered";
    case ATS_PROFILE_ARMED:
    case ATS_PROFILE_DISARMED:
        /* An exact match is armed_away, including a deliberate all-off
         * profile. */
        return "armed_away";
    case ATS_PROFILE_NO_MATCH:
        return "disarmed";
    case ATS_PROFILE_UNKNOWN:
    default:
        /* Preserve the last confirmed retained profile state. */
        return NULL;
    }
}

/* Clears the "last published" cache used by publish_alarm_state() to skip
 * unchanged retained publishes. Must be called wherever the topics or the
 * exposure rules can change, so a stale cached value never suppresses a
 * publish that Home Assistant actually needs (e.g. after a settings save
 * that renames an area, changes the topic prefix or toggles
 * named_areas_only). */
static void invalidate_published_alarm_cache(void)
{
    s_last_published_alarm_payload[0] = '\0';
    memset(s_last_published_area_state, 0, sizeof(s_last_published_area_state));
    memset(s_last_published_profile_state, 0,
          sizeof(s_last_published_profile_state));
    s_last_published_panels_payload[0] = '\0';
}

static void publish_alarm_state(const ats_alarm_status_t *status, bool force)
{
    if (!s_mqtt_connected || !status->valid) {
        return;
    }

    char areas[64];
    const uint16_t triggered_areas = alarm_area_mask(status);
    append_areas_json(areas, sizeof(areas),
                      status->global_alarm ? triggered_areas : 0);
    char message[(ATS_PANEL_DISPLAY_TEXT_CAPACITY * 2) + 1];
    json_escape(message, sizeof(message), status->display_text);
    char alarm_payload[ATS_PANEL_DISPLAY_TEXT_CAPACITY * 2 + 128];
    snprintf(alarm_payload, sizeof(alarm_payload),
             "{\"alarm\":%s,\"areas\":%s,\"message\":\"%s\"}",
             status->global_alarm ? "true" : "false", areas, message);
    if (force
            || strcmp(alarm_payload, s_last_published_alarm_payload) != 0) {
        (void)panel_publish(s_alarm_topic,
                                      alarm_payload, 0, 1, 1);
        snprintf(s_last_published_alarm_payload,
                sizeof(s_last_published_alarm_payload), "%s", alarm_payload);
    }

    for (size_t area = 0; area < ATS_MQTT_AREA_COUNT; ++area) {
        if (!area_is_exposed(area)) {
            continue;
        }
        const uint8_t led_state = area_led_state(status, area);
        const bool triggered = status->global_alarm
                            && led_state == 3U;
        const char *state;
        if (triggered) {
            state = "triggered";
        } else if (led_state == 1U) {
            state = "armed_away";
        } else if (led_state == 0U) {
            state = "disarmed";
        } else {
            /* Keep the previous retained state through short transitions;
             * the cache is left untouched so a later real state change is
             * still detected as a change. */
            continue;
        }
        if (!force && strcmp(state, s_last_published_area_state[area]) == 0) {
            continue;
        }
        char topic[ATS_MQTT_TOPIC_MAX];
        snprintf(topic, sizeof(topic), "%s/area/%u/state", s_base_topic,
                 (unsigned)(area + 1U));
        (void)panel_publish(topic,
                                      state, 0, 1, 1);
        snprintf(s_last_published_area_state[area],
                sizeof(s_last_published_area_state[area]), "%s", state);
    }

    for (size_t profile = 0;
         profile < ATS_MQTT_PROFILE_COUNT_MAX; ++profile) {
        if (!profile_is_configured(profile)) {
            continue;
        }
        const char *state = profile_alarm_state(status, profile);
        if (state == NULL) {
            continue;
        }
        if (!force
                && strcmp(state, s_last_published_profile_state[profile])
                       == 0) {
            continue;
        }
        char topic[ATS_MQTT_TOPIC_MAX];
        snprintf(topic, sizeof(topic), "%s/profile/%u/state", s_base_topic,
                 (unsigned)(profile + 1U));
        (void)panel_publish(topic,
                                      state, 0, 1, 1);
        snprintf(s_last_published_profile_state[profile],
                sizeof(s_last_published_profile_state[profile]), "%s",
                state);
    }
}

static void publish_alarm_event(const char *event_type, uint16_t area_mask)
{
    if (!s_mqtt_connected) {
        return;
    }
    ++s_alarm_event_id;
    persist_event_id();

    char areas[64];
    append_areas_json(areas, sizeof(areas), area_mask);
    char payload[192];
    snprintf(payload, sizeof(payload),
             "{\"event_id\":%" PRIu64 ",\"event\":\"%s\","
             "\"areas\":%s}", s_alarm_event_id, event_type, areas);
    (void)panel_publish(s_alarm_event_topic,
                                  payload, 0, 1, 0);
}

/* Same "%s.local" derivation ats_wireless_discovery.c uses for the mDNS
 * hostname it actually publishes (mdns_hostname_set() there), so this field
 * names the panel the way other panels and mDNS browsers already see it.
 * Keep the substitution in sync with that copy if it ever changes. */
static void build_panel_hostname(char *output, size_t capacity)
{
    ats_hostname_effective(s_active_settings.hostname, s_device_id,
                           output, capacity);
}

static void publish_panel_info(void)
{
    if (!s_mqtt_connected) {
        return;
    }
    char device_name[(ATS_MQTT_DEVICE_NAME_MAX * 2) + 1];
    json_escape(device_name, sizeof(device_name), s_active_settings.device_name);
    char hostname[ATS_MQTT_DEVICE_ID_MAX + 1];
    build_panel_hostname(hostname, sizeof(hostname));
    char payload[ATS_MQTT_DEVICE_NAME_MAX * 2 + ATS_MQTT_DEVICE_ID_MAX * 2 + 128];
    snprintf(payload, sizeof(payload),
             "{\"id\":\"%s\",\"name\":\"%s\",\"firmware\":\"%s\","
             "\"ip\":\"%s\",\"hostname\":\"%s.local\"}",
             s_device_id, device_name, ats_ota_running_version(), s_wifi_ip,
             hostname);
    /* Retained: identity, not state. A panel that is switched off should
     * still be findable by what it was, and the master's wireless/panels
     * topic is what says whether it is currently connected. */
    (void)publish_own_identity(s_info_topic, payload, 0, 1, 1);
}

static void publish_wireless_panels(bool force)
{
    if (!s_mqtt_connected) {
        return;
    }
    /* Only mqtt_task reaches this, so the peer array can live outside its
     * stack alongside the payload buffers below. */
    static ats_wireless_link_peer_t peers[ATS_PAIRING_MAX_PEERS];
    const size_t count = ats_wireless_link_get_peers(peers,
                                                      ATS_PAIRING_MAX_PEERS);
    static char payload[ATS_MQTT_JSON_MAX];
    size_t written = (size_t)snprintf(payload, sizeof(payload), "[");
    for (size_t index = 0; index < count && written < sizeof(payload);
         ++index) {
        char name[(ATS_PAIRING_NAME_CAPACITY * 2) + 1];
        json_escape(name, sizeof(name), peers[index].name);
        /* No connected_seconds field: it ticks every second, which would
         * defeat the change-only publish below and flood the broker. */
        written += (size_t)snprintf(payload + written,
                sizeof(payload) - written,
                "%s{\"id\":\"%s\",\"name\":\"%s\",\"connected\":%s,"
                "\"holds_lease\":%s}",
                index == 0 ? "" : ",", peers[index].device_id, name,
                peers[index].connected ? "true" : "false",
                peers[index].holds_lease ? "true" : "false");
    }
    if (written < sizeof(payload)) {
        written += (size_t)snprintf(payload + written,
                                    sizeof(payload) - written, "]");
    }
    if (force || strcmp(payload, s_last_published_panels_payload) != 0) {
        (void)panel_publish(s_wireless_panels_topic,
                                      payload, 0, 1, 1);
        snprintf(s_last_published_panels_payload,
                sizeof(s_last_published_panels_payload), "%s", payload);
    }
}

static void publish_online_snapshot(void)
{
    if (!s_mqtt_connected) {
        return;
    }
    (void)panel_publish(s_availability_topic,
                                  "online", 0, 1, 1);
    publish_discovery();
    publish_alarm_state(&s_alarm_status, true);
    publish_panel_info();
    publish_wireless_panels(true);
    (void)esp_mqtt_client_subscribe(s_mqtt_client, s_ha_status_topic, 1);
    /* Not behind control_enabled: a message is shown, never acted on, and a
     * wireless secondary subscribes to these two and nothing else. */
    (void)esp_mqtt_client_subscribe(s_mqtt_client, s_message_topic, 1);
    /* Display-only as well, so every panel takes it, wired or wireless. */
    (void)esp_mqtt_client_subscribe(s_mqtt_client, s_home_topic, 0);
    (void)esp_mqtt_client_subscribe(s_mqtt_client, s_message_broadcast_topic,
                                    1);
    if (s_active_settings.control_enabled) {
        char command_topic[ATS_MQTT_TOPIC_MAX];
        snprintf(command_topic, sizeof(command_topic), "%s/area/+/command",
                 s_base_topic);
        (void)esp_mqtt_client_subscribe(s_mqtt_client, command_topic, 1);
        snprintf(command_topic, sizeof(command_topic), "%s/profile/+/command",
                 s_base_topic);
        (void)esp_mqtt_client_subscribe(s_mqtt_client, command_topic, 1);
        if (s_active_settings.keypad_mqtt_enabled) {
            snprintf(command_topic, sizeof(command_topic),
                     "%s/keypad/command", s_base_topic);
            (void)esp_mqtt_client_subscribe(s_mqtt_client, command_topic, 1);
        }
    }
    s_published_display[0] = '\x01'; /* force the next display publish */
    for (size_t area = 0; area < ATS_MQTT_AREA_COUNT; ++area) {
        if (!area_is_exposed(area)) {
            continue;
        }
        ats_area_control_result_t result = s_area_results[area];
        if (!s_active_settings.control_enabled) {
            enqueue_area_result(area, AREA_RESULT_CONTROL_OFF);
            continue;
        } else if (result == AREA_RESULT_CONTROL_OFF) {
            result = AREA_RESULT_READY;
        }
        publish_area_result(area, result);
    }
    for (size_t profile = 0;
         profile < ATS_MQTT_PROFILE_COUNT_MAX; ++profile) {
        if (!profile_is_configured(profile)) {
            continue;
        }
        ats_area_control_result_t result = s_profile_results[profile];
        if (!s_active_settings.control_enabled) {
            result = AREA_RESULT_CONTROL_OFF;
        } else if (result == AREA_RESULT_CONTROL_OFF) {
            result = AREA_RESULT_READY;
        }
        publish_profile_result(profile, result);
    }
}

static void finish_remote_operation(ats_area_control_result_t result)
{
    if (s_operation_mutex == NULL
            || xSemaphoreTake(s_operation_mutex, pdMS_TO_TICKS(20)) != pdTRUE) {
        return;
    }
    if (!s_remote_operation.active) {
        xSemaphoreGive(s_operation_mutex);
        return;
    }
    const remote_operation_t operation = s_remote_operation;
    s_remote_operation.active = false;
    xSemaphoreGive(s_operation_mutex);

    ats_ras_emulator_end_remote_transaction();
    ats_input_arbiter_automation_release();
    if (operation.all_areas) {
        publish_operation_result(0U, true, result);
        ESP_LOGI(TAG, "area operation for area 0 finished: %s",
                 ats_mqtt_area_control_result_text(result));
        return;
    }

    for (size_t area = 0; area < ATS_MQTT_AREA_COUNT; ++area) {
        if ((operation.area_mask & (uint16_t)(1U << area)) == 0U) {
            continue;
        }
        const ats_area_control_result_t area_result =
            result != AREA_RESULT_SUCCESS
                && remote_area_is_confirmed(&operation, area)
            ? AREA_RESULT_SUCCESS : result;
        publish_area_result(area, area_result);
    }
    ESP_LOGI(TAG, "area operation for mask 0x%04X finished: %s",
             operation.area_mask,
             ats_mqtt_area_control_result_text(result));
}

static void finish_remote_profile_operation(ats_area_control_result_t result)
{
    if (s_operation_mutex == NULL
            || xSemaphoreTake(s_operation_mutex, pdMS_TO_TICKS(20)) != pdTRUE) {
        return;
    }
    if (!s_remote_profile_operation.active) {
        xSemaphoreGive(s_operation_mutex);
        return;
    }
    const size_t profile = s_remote_profile_operation.profile;
    const uint8_t total = s_remote_profile_operation.operations_total;
    const uint8_t completed = s_remote_profile_operation.operations_completed;
    const uint16_t unconfirmed = s_remote_profile_operation.active_area_mask;
    secure_clear(s_remote_profile_operation.code,
                 sizeof(s_remote_profile_operation.code));
    s_remote_profile_operation = (remote_profile_operation_t) {0};
    xSemaphoreGive(s_operation_mutex);

    /* Name the first area of the stopped batch that the panel never
     * confirmed, so the local popup can be specific about the cause. */
    uint8_t detail_area = 0;
    if (result != AREA_RESULT_SUCCESS) {
        for (size_t area = 0; area < ATS_MQTT_AREA_COUNT; ++area) {
            if ((unconfirmed & (uint16_t)(1U << area)) != 0U
                    && s_area_results[area] != AREA_RESULT_SUCCESS) {
                detail_area = (uint8_t)(area + 1U);
                break;
            }
        }
    }

    s_profile_progress = (ats_mqtt_profile_progress_t) {
        .active = false,
        .profile = (uint8_t)(profile + 1U),
        .operations_total = total,
        .operations_completed = completed,
        .result = result,
        .detail_area = detail_area,
    };

    publish_profile_result(profile, result);
    if (profile < ATS_MQTT_PROFILE_COUNT_MAX) {
        ESP_LOGI(TAG, "profile operation %u finished: %s (%u/%u)",
                 (unsigned)(profile + 1U),
                 ats_mqtt_area_control_result_text(result),
                 (unsigned)completed, (unsigned)total);
    } else {
        /* An area intent from a wireless panel carries no profile number. */
        ESP_LOGI(TAG, "area intent finished: %s (%u/%u)",
                 ats_mqtt_area_control_result_text(result),
                 (unsigned)completed, (unsigned)total);
    }
}

/* Leave the panel's area prompt with CLEAR, then report the result. Without
 * it the digits of a next code would land in the open prompt. */
static void close_remote_operation(ats_area_control_result_t result)
{
    static const uint8_t clear = ATS_AREA_SEQUENCE_CLEAR_KEY;
    if (s_operation_mutex == NULL
            || xSemaphoreTake(s_operation_mutex, pdMS_TO_TICKS(20))
               != pdTRUE) {
        return;
    }
    const bool closing = s_remote_operation.active
        && ats_ras_emulator_continue_remote_transaction(&clear, 1U);
    if (closing) {
        s_remote_operation.stage = REMOTE_STAGE_CLOSING;
        s_remote_operation.result = result;
        s_remote_operation.stage_deadline_us = esp_timer_get_time()
            + (int64_t)ATS_MQTT_CLOSE_TIMEOUT_MS * 1000;
    }
    xSemaphoreGive(s_operation_mutex);
    if (!closing) {
        finish_remote_operation(result);
    }
}

static void finish_remote_area_selection_rejection(void)
{
    if (s_operation_mutex == NULL
            || xSemaphoreTake(s_operation_mutex, pdMS_TO_TICKS(20))
               != pdTRUE) {
        return;
    }
    const bool awaiting_area_result = s_remote_operation.active
        && s_remote_operation.stage == REMOTE_STAGE_SELECT;
    xSemaphoreGive(s_operation_mutex);

    if (awaiting_area_result) {
        close_remote_operation(AREA_RESULT_REJECTED);
    }
}

static bool remote_area_is_confirmed(const remote_operation_t *operation,
                                     size_t area)
{
    const uint8_t state = ats_state_area(s_alarm_status.area_states, area);
    return s_alarm_status.valid
        && ((operation->arm && state == 1U)
            || (!operation->arm && state == 0U));
}

static uint16_t remote_confirmed_mask(const remote_operation_t *operation)
{
    uint16_t confirmed = 0U;
    for (size_t area = 0; area < ATS_MQTT_AREA_COUNT; ++area) {
        if (remote_area_is_confirmed(operation, area)) {
            confirmed |= (uint16_t)(1U << area);
        }
    }
    return confirmed;
}

static void process_remote_operation(void)
{
    if (s_operation_mutex == NULL
            || xSemaphoreTake(s_operation_mutex, pdMS_TO_TICKS(20)) != pdTRUE) {
        return;
    }
    if (!s_remote_operation.active) {
        xSemaphoreGive(s_operation_mutex);
        return;
    }
    remote_operation_t operation = s_remote_operation;
    xSemaphoreGive(s_operation_mutex);

    const int64_t now = esp_timer_get_time();
    if (operation.stage == REMOTE_STAGE_CLOSING) {
        if (ats_ras_emulator_remote_keys_pending() == 0
                || now >= operation.stage_deadline_us) {
            finish_remote_operation(operation.result);
        }
        return;
    }
    if (now >= operation.operation_deadline_us) {
        if (operation.stage == REMOTE_STAGE_SELECT) {
            close_remote_operation(AREA_RESULT_TIMEOUT);
        } else {
            finish_remote_operation(AREA_RESULT_TIMEOUT);
        }
        return;
    }

    if (operation.stage == REMOTE_STAGE_PREFIX
            && ats_ras_emulator_remote_keys_pending() == 0) {
        if (xSemaphoreTake(s_operation_mutex, pdMS_TO_TICKS(20)) == pdTRUE) {
            if (s_remote_operation.active
                    && s_remote_operation.stage == REMOTE_STAGE_PREFIX) {
                s_remote_operation.stage = REMOTE_STAGE_ACCEPTANCE;
                s_remote_operation.stage_deadline_us = now
                    + (int64_t)ATS_MQTT_CODE_ACCEPT_MS * 1000;
            }
            xSemaphoreGive(s_operation_mutex);
        }
        return;
    }

    if (operation.stage == REMOTE_STAGE_ACCEPTANCE
            && now >= operation.stage_deadline_us) {
        if (xSemaphoreTake(s_operation_mutex, pdMS_TO_TICKS(20)) == pdTRUE) {
            if (s_remote_operation.active
                    && s_remote_operation.stage == REMOTE_STAGE_ACCEPTANCE) {
                ats_area_sequence_start(&s_remote_operation.sequence,
                                        operation.area_mask,
                                        operation.all_areas,
                                        s_active_settings.area_enter_enabled);
                s_remote_operation.stage = REMOTE_STAGE_SELECT;
            }
            xSemaphoreGive(s_operation_mutex);
        }
        return;
    }

    if (operation.stage != REMOTE_STAGE_SELECT
            || xSemaphoreTake(s_operation_mutex, pdMS_TO_TICKS(20))
               != pdTRUE) {
        return;
    }
    uint8_t keys[ATS_AREA_SEQUENCE_KEYS_MAX];
    size_t key_count = 0;
    ats_area_sequence_action_t action = ATS_AREA_SEQUENCE_WAIT;
    if (s_remote_operation.active
            && s_remote_operation.stage == REMOTE_STAGE_SELECT) {
        action = ats_area_sequence_step(
            &s_remote_operation.sequence,
            remote_confirmed_mask(&s_remote_operation),
            ats_ras_emulator_remote_keys_pending() > 0,
            (uint64_t)(now / 1000), keys, &key_count);
    }
    xSemaphoreGive(s_operation_mutex);

    if (action == ATS_AREA_SEQUENCE_SEND) {
        if (!ats_ras_emulator_continue_remote_transaction(keys, key_count)) {
            finish_remote_operation(AREA_RESULT_REJECTED);
        }
    } else if (action == ATS_AREA_SEQUENCE_CLOSE) {
        /* Area 0 has no LED of its own, so there the accepted code and the
         * transmitted 0 are the only local confirmation available. */
        close_remote_operation(AREA_RESULT_SUCCESS);
    }
}

static void process_remote_profile_operation(void)
{
    if (s_operation_mutex == NULL
            || xSemaphoreTake(s_operation_mutex, pdMS_TO_TICKS(20)) != pdTRUE) {
        return;
    }
    if (!s_remote_profile_operation.active || s_remote_operation.active) {
        xSemaphoreGive(s_operation_mutex);
        return;
    }
    remote_profile_operation_t profile_operation =
        s_remote_profile_operation;
    xSemaphoreGive(s_operation_mutex);

    if (profile_operation.active_area_mask != 0U) {
        ats_area_control_result_t batch_result = AREA_RESULT_SUCCESS;
        for (size_t area = 0; area < ATS_MQTT_AREA_COUNT; ++area) {
            if ((profile_operation.active_area_mask
                    & (uint16_t)(1U << area)) == 0U) {
                continue;
            }
            const ats_area_control_result_t area_result = s_area_results[area];
            if (area_result == AREA_RESULT_BUSY) {
                return;
            }
            if (area_result != AREA_RESULT_SUCCESS
                    && batch_result == AREA_RESULT_SUCCESS) {
                batch_result = area_result;
            }
        }
        if (batch_result != AREA_RESULT_SUCCESS) {
            finish_remote_profile_operation(batch_result);
            return;
        }
        if (xSemaphoreTake(s_operation_mutex, pdMS_TO_TICKS(20)) != pdTRUE) {
            return;
        }
        bool advanced = false;
        if (s_remote_profile_operation.active
                && s_remote_profile_operation.active_area_mask
                   == profile_operation.active_area_mask) {
            s_remote_profile_operation.pending_area_mask &=
                (uint16_t)~profile_operation.active_area_mask;
            s_remote_profile_operation.operations_completed +=
                area_count(profile_operation.active_area_mask);
            s_remote_profile_operation.active_area_mask = 0U;
            s_remote_profile_operation.current_area = 0;
            s_remote_profile_operation.current_batch_count = 0;
            profile_operation = s_remote_profile_operation;
            advanced = true;
        }
        xSemaphoreGive(s_operation_mutex);
        if (!advanced) {
            return;
        }
    }

    /* An explicit stop takes effect between steps, never inside one: the
     * keys of a running step are already on the bus. */
    if (profile_operation.cancelled) {
        finish_remote_profile_operation(AREA_RESULT_STOPPED);
        return;
    }

    if (profile_operation.pending_area_mask == 0U) {
        finish_remote_profile_operation(AREA_RESULT_SUCCESS);
        return;
    }

    /*
     * A confirmed alarm blocks further arming but must never block
     * disarming, which is how a false alarm gets silenced. Areas the profile
     * wants armed are simply dropped from the selectable set; because the
     * step selector batches areas 1-9 per action, this removes at most the
     * single arming block from the run.
     */
    uint16_t selectable = profile_operation.pending_area_mask;
    if (s_alarm_status.valid && s_alarm_status.global_alarm) {
        selectable &= (uint16_t)~profile_operation.desired_armed_mask;
        if (selectable == 0U) {
            finish_remote_profile_operation(AREA_RESULT_ALARM_BLOCKED);
            return;
        }
    }

    uint16_t operation_mask = 0U;
    bool arm = false;
    size_t first_area = 0U;
    const uint16_t low_pending = selectable & ATS_SINGLE_DIGIT_AREA_MASK;
    if (low_pending != 0U) {
        while ((low_pending & (uint16_t)(1U << first_area)) == 0U) {
            ++first_area;
        }
        arm = (profile_operation.desired_armed_mask
              & (uint16_t)(1U << first_area)) != 0U;
        operation_mask = low_pending
            & (arm ? profile_operation.desired_armed_mask
                   : (uint16_t)~profile_operation.desired_armed_mask);
    } else {
        first_area = 9U;
        while (first_area < ATS_MQTT_AREA_COUNT
                && (selectable & (uint16_t)(1U << first_area)) == 0U) {
            ++first_area;
        }
        if (first_area >= ATS_MQTT_AREA_COUNT) {
            finish_remote_profile_operation(AREA_RESULT_SUCCESS);
            return;
        }
        operation_mask = (uint16_t)(1U << first_area);
        arm = (profile_operation.desired_armed_mask & operation_mask) != 0U;
    }

    if (xSemaphoreTake(s_operation_mutex, pdMS_TO_TICKS(20)) != pdTRUE) {
        return;
    }
    if (!s_remote_profile_operation.active
            || s_remote_profile_operation.active_area_mask != 0U
            || s_remote_operation.active) {
        xSemaphoreGive(s_operation_mutex);
        return;
    }
    const uint8_t batch_count = area_count(operation_mask);
    s_remote_profile_operation.active_area_mask = operation_mask;
    s_remote_profile_operation.arm = arm;
    s_remote_profile_operation.current_batch_count = batch_count;
    s_remote_profile_operation.current_area =
        batch_count == 1U ? (uint8_t)(first_area + 1U) : 0U;
    char code[ATS_MQTT_CODE_MAX + 1U];
    const size_t code_length = s_remote_profile_operation.code_length;
    memcpy(code, s_remote_profile_operation.code, code_length + 1U);
    xSemaphoreGive(s_operation_mutex);

    const esp_err_t started = start_area_mask_operation(
        operation_mask, arm, code, code_length, true, false, true);
    secure_clear(code, sizeof(code));
    if (started != ESP_OK) {
        ats_area_control_result_t result = AREA_RESULT_REJECTED;
        for (size_t area = 0; area < ATS_MQTT_AREA_COUNT; ++area) {
            if ((operation_mask & (uint16_t)(1U << area)) != 0U) {
                result = s_area_results[area];
                if (result != AREA_RESULT_SUCCESS) {
                    break;
                }
            }
        }
        finish_remote_profile_operation(
            result == AREA_RESULT_BUSY ? AREA_RESULT_KEYPAD_BUSY : result);
    }
}

static void process_alarm_status(const ats_alarm_status_t *status)
{
    const ats_alarm_status_t previous = s_alarm_status;
    const uint16_t previous_alarm_areas = alarm_area_mask(&previous);
    const uint16_t alarm_areas = alarm_area_mask(status);
    s_alarm_status = *status;
    publish_alarm_state(status, false);

    if (!previous.valid || !status->valid) {
        return;
    }
    if (!previous.global_alarm && status->global_alarm) {
        publish_alarm_event("alarm", alarm_areas);
    } else if (previous.global_alarm && status->global_alarm
               && previous_alarm_areas != alarm_areas) {
        publish_alarm_event("alarm_update", alarm_areas);
    } else if (previous.global_alarm && !status->global_alarm) {
        publish_alarm_event("restore", previous_alarm_areas);
    }
}

/*
 * Brings the running Wi-Fi mode in line with the access point request
 * without restarting the station: switching between STA and APSTA keeps
 * the station's association. Without a station, Wi-Fi runs (or stops) as
 * a plain AP.
 */
static void apply_access_point(void)
{
    char ssid[sizeof(s_ap_ssid)];
    if (xSemaphoreTake(s_settings_mutex, pdMS_TO_TICKS(100)) != pdTRUE) {
        /* The caller was already told ESP_OK; try again next loop. */
        queue_control(CONTROL_ACCESS_POINT);
        return;
    }
    const bool requested = s_ap_requested;
    copy_string(ssid, sizeof(ssid), s_ap_ssid);
    xSemaphoreGive(s_settings_mutex);

    if (requested == s_ap_running
            && (!requested || strcmp(ssid, s_ap_running_ssid) == 0)) {
        return;
    }

    esp_err_t result = ESP_OK;
    if (s_network_active) {
        if (requested) {
            result = ensure_access_point_netif();
            if (result == ESP_OK) {
                result = esp_wifi_set_mode(WIFI_MODE_APSTA);
            }
            if (result == ESP_OK) {
                result = configure_access_point(ssid);
            }
        } else {
            result = esp_wifi_set_mode(WIFI_MODE_STA);
        }
        if (result == ESP_OK) {
            s_ap_running = requested;
        }
    } else if (requested) {
        result = s_wifi_started ? configure_access_point(ssid)
                                : start_access_point_only(ssid);
    } else if (s_wifi_started) {
        result = esp_wifi_stop();
        s_wifi_started = false;
        s_ap_running = false;
    }

    if (result != ESP_OK) {
        ESP_LOGE(TAG, "could not %s the access point: %s",
                 requested ? "start" : "stop", esp_err_to_name(result));
    } else if (requested) {
        ESP_LOGI(TAG, "access point %s is up", ssid);
    } else {
        ESP_LOGI(TAG, "access point is down");
    }
}

static void reconfigure(bool persist)
{
    ats_mqtt_settings_t settings;
    char ap_ssid[sizeof(s_ap_ssid)];
    if (xSemaphoreTake(s_settings_mutex, pdMS_TO_TICKS(100)) != pdTRUE) {
        s_connection_status = ATS_MQTT_STATUS_ERROR;
        return;
    }
    settings = s_saved_settings;
    const bool access_point = s_ap_requested;
    copy_string(ap_ssid, sizeof(ap_ssid), s_ap_ssid);
    xSemaphoreGive(s_settings_mutex);

    if (persist) {
        const esp_err_t save_result = persist_settings(&settings);
        if (save_result != ESP_OK) {
            ESP_LOGE(TAG, "could not persist MQTT settings: %s",
                     esp_err_to_name(save_result));
            s_connection_status = ATS_MQTT_STATUS_ERROR;
            return;
        }
    }

    finish_remote_operation(AREA_RESULT_REJECTED);
    finish_remote_profile_operation(AREA_RESULT_REJECTED);
    /* A save that leaves the Wi-Fi, the role and the device name alone keeps
     * the network up: only the MQTT client restarts (so discovery picks up
     * new area names). Restarting Wi-Fi for an area rename dropped the web
     * interface's response and every wireless panel link. */
    if (persist && s_network_active && s_wifi_connected
        && settings.role == s_active_settings.role
        && strcmp(settings.wifi_ssid, s_active_settings.wifi_ssid) == 0
        && strcmp(settings.wifi_password, s_active_settings.wifi_password) == 0
        && strcmp(settings.device_name, s_active_settings.device_name) == 0
        && strcmp(settings.hostname, s_active_settings.hostname) == 0) {
        stop_mqtt();
        s_active_settings = settings;
        s_mqtt_receive_only =
            ats_panel_role_get() == ATS_PANEL_ROLE_WIRELESS_SECONDARY;
        if (s_mqtt_receive_only || s_active_settings.bus_monitor_mode) {
            s_active_settings.control_enabled = false;
        }
        if (!s_active_settings.control_enabled) {
            s_active_settings.keypad_mqtt_enabled = false;
        }
        build_topics();
        invalidate_published_alarm_cache();
        s_mqtt_configuration_valid =
            validate_settings(&s_active_settings, NULL, 0) == ESP_OK;
        if (!s_active_settings.enabled) {
            s_connection_status = ATS_MQTT_STATUS_WIFI_CONNECTED;
        } else if (!s_mqtt_configuration_valid) {
            s_connection_status = ATS_MQTT_STATUS_INCOMPLETE;
        } else if (start_mqtt() != ESP_OK) {
            s_connection_status = ATS_MQTT_STATUS_ERROR;
        }
        ESP_LOGI(TAG, "settings applied without restarting Wi-Fi");
        return;
    }
    stop_network();
    s_active_settings = settings;
    if (s_sta_netif != NULL) {
        char hostname[ATS_HOSTNAME_MAX + 1];
        ats_hostname_effective(s_active_settings.hostname, s_device_id,
                               hostname, sizeof(hostname));
        /* Before Wi-Fi starts, so DHCP (option 12) carries it. */
        if (esp_netif_set_hostname(s_sta_netif, hostname) != ESP_OK) {
            ESP_LOGW(TAG, "could not set hostname %s", hostname);
        } else {
            ESP_LOGI(TAG, "hostname %s", hostname);
        }
    }
    /* A wireless secondary talks to the broker, it just never talks back:
     * subscribing is how an operator message reaches it directly instead of
     * being relayed by the master, and panel_publish() drops everything it
     * would otherwise send. Control stays off regardless -- it has no bus to
     * carry a command to. */
    s_mqtt_receive_only =
        ats_panel_role_get() == ATS_PANEL_ROLE_WIRELESS_SECONDARY;
    if (s_mqtt_receive_only) {
        s_active_settings.control_enabled = false;
    }
    /* Monitoring mode never transmits on RS485, so a remote command has
     * nowhere to go -- forced off here too in case saved settings predate
     * this rule, not just when the settings screen submits both together. */
    if (s_active_settings.bus_monitor_mode) {
        s_active_settings.control_enabled = false;
    }
    if (!s_active_settings.control_enabled) {
        s_active_settings.keypad_mqtt_enabled = false;
    }
    configure_wireless_discovery();
    configure_wireless_pairing();
    configure_wireless_link();
    if (ats_panel_role_get() == ATS_PANEL_ROLE_WIRELESS_SECONDARY) {
        /* Only a nudge. The session task reads the name itself and states it
         * on every session, so the reconnect this save forces already carries
         * it; this covers a rename that somehow leaves the link up. */
        ats_wireless_slave_name_changed();
    }
    build_topics();
    invalidate_published_alarm_cache();

    s_mqtt_configuration_valid =
        validate_settings(&s_active_settings, NULL, 0) == ESP_OK;
    if (s_active_settings.wifi_ssid[0] == '\0') {
        s_wifi_status = ATS_WIFI_NOT_CONFIGURED;
        s_connection_status = s_active_settings.enabled
                            ? ATS_MQTT_STATUS_INCOMPLETE
                            : ATS_MQTT_STATUS_DISABLED;
        if (access_point) {
            const esp_err_t ap_result = start_access_point_only(ap_ssid);
            if (ap_result != ESP_OK) {
                ESP_LOGE(TAG, "could not start the access point: %s",
                         esp_err_to_name(ap_result));
            }
        }
        return;
    }
    const esp_err_t result = apply_wifi_settings(access_point, ap_ssid);
    if (result != ESP_OK) {
        ESP_LOGE(TAG, "could not start Wi-Fi monitoring: %s",
                 esp_err_to_name(result));
        s_connection_status = ATS_MQTT_STATUS_ERROR;
    } else if (!s_mqtt_configuration_valid) {
        s_connection_status = ATS_MQTT_STATUS_INCOMPLETE;
    }
}

static void mqtt_task(void *argument)
{
    (void)argument;
    reconfigure(false);

    for (;;) {
        control_event_t event;
        publish_display_if_changed();
        if (xQueueReceive(s_control_queue, &event, pdMS_TO_TICKS(200)) == pdTRUE) {
            switch (event.type) {
            case CONTROL_RECONFIGURE:
                reconfigure(false);
                break;
            case CONTROL_SAVE_AND_RECONFIGURE:
                reconfigure(true);
                break;
            case CONTROL_WIFI_DISCONNECTED:
                ats_wireless_link_set_network_available(false);
                ats_wireless_pairing_set_network_available(false);
                ats_wireless_discovery_set_network_available(false);
                s_mqtt_connected = false;
                s_connection_status = ATS_MQTT_STATUS_WIFI_CONNECTING;
                s_next_wifi_retry_us = esp_timer_get_time()
                                     + (int64_t)s_wifi_retry_ms * 1000;
                if (s_wifi_retry_ms < ATS_MQTT_RECONNECT_MAX_MS) {
                    s_wifi_retry_ms *= 2;
                    if (s_wifi_retry_ms > ATS_MQTT_RECONNECT_MAX_MS) {
                        s_wifi_retry_ms = ATS_MQTT_RECONNECT_MAX_MS;
                    }
                }
                break;
            case CONTROL_WIFI_GOT_IP:
                ats_wireless_discovery_set_network_available(true);
                ats_wireless_pairing_set_network_available(true);
                ats_wireless_link_set_network_available(true);
                s_wifi_retry_ms = ATS_MQTT_RECONNECT_MIN_MS;
                s_next_wifi_retry_us = 0;
                start_time_sync();
                if (!s_active_settings.enabled) {
                    s_connection_status = ATS_MQTT_STATUS_WIFI_CONNECTED;
                } else if (!s_mqtt_configuration_valid) {
                    s_connection_status = ATS_MQTT_STATUS_INCOMPLETE;
                } else if (start_mqtt() != ESP_OK) {
                    s_connection_status = ATS_MQTT_STATUS_ERROR;
                }
                break;
            case CONTROL_MQTT_CONNECTED:
                s_connection_status = ATS_MQTT_STATUS_ONLINE;
                publish_online_snapshot();
                ESP_LOGI(TAG, "MQTT monitoring online as %s", s_device_id);
                break;
            case CONTROL_MQTT_DISCONNECTED:
                s_connection_status = s_wifi_connected
                    ? ATS_MQTT_STATUS_MQTT_CONNECTING
                    : ATS_MQTT_STATUS_WIFI_CONNECTING;
                break;
            case CONTROL_HA_BIRTH:
                publish_online_snapshot();
                break;
            case CONTROL_KEYPAD_REJECTED:
                finish_remote_operation(AREA_RESULT_WRONG_CODE);
                break;
            case CONTROL_AREA_SELECTION_REJECTED:
                finish_remote_area_selection_rejection();
                break;
            case CONTROL_ACCESS_POINT:
                apply_access_point();
                break;
            case CONTROL_REBOOT:
                ESP_LOGW(TAG, "reboot requested from local settings screen");
                vTaskDelay(pdMS_TO_TICKS(250));
                esp_restart();
                break;
            }
        }

        ats_alarm_status_t status;
        while (xQueueReceive(s_status_queue, &status, 0) == pdTRUE) {
            process_alarm_status(&status);
        }

        process_remote_operation();
        process_remote_profile_operation();
        publish_wireless_panels(false);

        if (s_network_active && !s_wifi_connected
                && s_next_wifi_retry_us > 0
                && esp_timer_get_time() >= s_next_wifi_retry_us) {
            s_next_wifi_retry_us = 0;
            (void)esp_wifi_connect();
        }
    }
}

esp_err_t ats_mqtt_init(void)
{
    const esp_err_t nvs_result = nvs_flash_init();
    if (nvs_result != ESP_OK) {
        ESP_LOGE(TAG, "NVS initialization failed: %s",
                 esp_err_to_name(nvs_result));
        return nvs_result;
    }

    /* POSIX TZ rule for Europe/Amsterdam including automatic DST changes. */
    (void)setenv("TZ", "CET-1CEST,M3.5.0,M10.5.0/3", 1);
    tzset();
    s_time_synchronized = time(NULL) >= 1704067200;

    uint8_t mac[6];
    if (esp_read_mac(mac, ESP_MAC_WIFI_STA) == ESP_OK) {
        snprintf(s_device_id, sizeof(s_device_id),
                 "ats_%02x%02x%02x%02x%02x%02x",
                 mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    }

    s_settings_mutex = xSemaphoreCreateMutex();
    s_operation_mutex = xSemaphoreCreateMutex();
    s_control_queue = xQueueCreate(ATS_MQTT_CONTROL_QUEUE_LENGTH,
                                   sizeof(control_event_t));
    s_status_queue = xQueueCreate(1, sizeof(ats_alarm_status_t));
    if (s_settings_mutex == NULL || s_operation_mutex == NULL
            || s_control_queue == NULL
            || s_status_queue == NULL) {
        return ESP_ERR_NO_MEM;
    }

    const esp_err_t load_result = load_settings();
    if (load_result != ESP_OK) {
        ESP_LOGE(TAG, "could not load MQTT settings: %s",
                 esp_err_to_name(load_result));
        return load_result;
    }
    s_boot_panel_id = s_saved_settings.panel_id;
    s_boot_bus_monitor_mode = s_saved_settings.bus_monitor_mode;
    ESP_LOGI(TAG, "active panel role: %s",
             ats_panel_role_get() == ATS_PANEL_ROLE_WIRELESS_SECONDARY
                 ? "wireless secondary" : "wired");

    if (xTaskCreate(mqtt_task, "ats_mqtt", ATS_MQTT_TASK_STACK, NULL,
                    ATS_MQTT_TASK_PRIORITY, NULL) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(TAG, "MQTT monitoring task ready (device id %s)", s_device_id);
    return ESP_OK;
}

void ats_mqtt_get_hostname(char *hostname, size_t capacity)
{
    if (hostname == NULL || capacity == 0U) {
        return;
    }
    hostname[0] = '\0';
    if (s_device_id[0] == '\0') {
        return;
    }
    char configured[ATS_HOSTNAME_MAX + 1] = "";
    if (s_settings_mutex != NULL
            && xSemaphoreTake(s_settings_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        copy_string(configured, sizeof(configured), s_saved_settings.hostname);
        xSemaphoreGive(s_settings_mutex);
    }
    ats_hostname_effective(configured, s_device_id, hostname, capacity);
}

bool ats_mqtt_get_device_name(char *name, size_t capacity)
{
    if (name == NULL || capacity == 0U || s_settings_mutex == NULL) {
        return false;
    }
    if (xSemaphoreTake(s_settings_mutex, pdMS_TO_TICKS(100)) != pdTRUE) {
        return false;
    }
    const bool named = s_saved_settings.device_name[0] != '\0';
    if (named) {
        snprintf(name, capacity, "%s", s_saved_settings.device_name);
    }
    xSemaphoreGive(s_settings_mutex);
    return named;
}

esp_err_t ats_mqtt_try_get_settings(ats_mqtt_settings_t *settings)
{
    if (settings == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (s_settings_mutex == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    if (xSemaphoreTake(s_settings_mutex, pdMS_TO_TICKS(100)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }
    *settings = s_saved_settings;
    xSemaphoreGive(s_settings_mutex);
    return ESP_OK;
}

void ats_mqtt_get_settings(ats_mqtt_settings_t *settings)
{
    if (settings == NULL) {
        return;
    }
    if (ats_mqtt_try_get_settings(settings) != ESP_OK) {
        settings_defaults(settings);
    }
}

esp_err_t ats_mqtt_save_settings(const ats_mqtt_settings_t *settings,
                                 char *error_text, size_t error_capacity)
{
    const esp_err_t validation = validate_settings(settings, error_text,
                                                   error_capacity);
    if (validation != ESP_OK) {
        return validation;
    }
    if (s_settings_mutex == NULL || s_control_queue == NULL) {
        if (error_text != NULL) {
            copy_string(error_text, error_capacity, "MQTT-taak is niet gereed");
        }
        return ESP_ERR_INVALID_STATE;
    }
    if (xSemaphoreTake(s_settings_mutex, pdMS_TO_TICKS(100)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }
    s_saved_settings = *settings;
    s_follows_master = settings->follow_master_areas
                    || settings->follow_master_profiles;
    xSemaphoreGive(s_settings_mutex);
    /* Only after the lock is released: the engine reads the saved area
     * names back through ats_mqtt_get_settings(). */
    ats_panel_engine_settings_changed();
    /* Switching following on should not wait for the next periodic pull. */
    ats_wireless_config_follow_now();

    const control_event_t event = {.type = CONTROL_SAVE_AND_RECONFIGURE};
    if (xQueueSend(s_control_queue, &event, 0) != pdTRUE) {
        if (error_text != NULL) {
            copy_string(error_text, error_capacity, "Netwerkqueue is vol");
        }
        return ESP_ERR_TIMEOUT;
    }
    return ESP_OK;
}

ats_mqtt_connection_status_t ats_mqtt_get_connection_status(void)
{
    return s_connection_status;
}

const char *ats_mqtt_connection_status_text(
    ats_mqtt_connection_status_t status)
{
    switch (status) {
    case ATS_MQTT_STATUS_DISABLED:        return "Wifi niet geconfigureerd";
    case ATS_MQTT_STATUS_INCOMPLETE:      return "Instellingen onvolledig";
    case ATS_MQTT_STATUS_WIFI_CONNECTING: return "Wifi verbinden...";
    case ATS_MQTT_STATUS_WIFI_CONNECTED:  return "Wifi online, MQTT uit";
    case ATS_MQTT_STATUS_MQTT_CONNECTING: return "MQTT verbinden...";
    case ATS_MQTT_STATUS_ONLINE:          return "MQTT online";
    case ATS_MQTT_STATUS_ERROR:           return "Netwerkfout";
    default:                              return "Onbekend";
    }
}

ats_wifi_status_t ats_mqtt_get_wifi_status(void)
{
    return s_wifi_status;
}

int16_t ats_mqtt_get_wifi_rssi(void)
{
    if (!s_wifi_connected) {
        return INT16_MIN;
    }

    int rssi = 0;
    if (esp_wifi_sta_get_rssi(&rssi) != ESP_OK) {
        return INT16_MIN;
    }
    return (int16_t)rssi;
}

bool ats_mqtt_time_is_synchronized(void)
{
    return s_time_synchronized;
}

const char *ats_mqtt_get_device_id(void)
{
    return s_device_id;
}

uint8_t ats_mqtt_get_panel_id(void)
{
    return s_boot_panel_id;
}

bool ats_mqtt_get_bus_monitor_mode(void)
{
    return s_boot_bus_monitor_mode;
}

bool ats_mqtt_panel_reboot_required(void)
{
    bool required = false;
    if (s_settings_mutex != NULL
            && xSemaphoreTake(s_settings_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        required = s_saved_settings.panel_id != s_boot_panel_id
                || s_saved_settings.bus_monitor_mode != s_boot_bus_monitor_mode;
        xSemaphoreGive(s_settings_mutex);
    }
    return required;
}

esp_err_t ats_mqtt_set_access_point(bool enabled, const char *ssid)
{
    if (enabled && (ssid == NULL || ssid[0] == '\0'
                    || strlen(ssid) >= sizeof(s_ap_ssid))) {
        return ESP_ERR_INVALID_ARG;
    }
    if (s_settings_mutex == NULL || s_control_queue == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    if (xSemaphoreTake(s_settings_mutex, pdMS_TO_TICKS(100)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }
    s_ap_requested = enabled;
    if (enabled) {
        copy_string(s_ap_ssid, sizeof(s_ap_ssid), ssid);
    }
    xSemaphoreGive(s_settings_mutex);

    const control_event_t event = {.type = CONTROL_ACCESS_POINT};
    return xQueueSend(s_control_queue, &event, 0) == pdTRUE
         ? ESP_OK : ESP_ERR_TIMEOUT;
}

esp_err_t ats_mqtt_request_reboot(void)
{
    if (s_control_queue == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    const control_event_t event = {.type = CONTROL_REBOOT};
    return xQueueSend(s_control_queue, &event, 0) == pdTRUE
         ? ESP_OK : ESP_ERR_TIMEOUT;
}

void ats_mqtt_update_alarm_status(const ats_panel_state_t *state)
{
    if (state == NULL) {
        return;
    }
    s_alarm_active = state->valid && state->global_alarm;
    if (s_status_queue == NULL) {
        return;
    }
    ats_alarm_status_t status = {
        .valid = state->valid,
        .global_alarm = state->global_alarm,
        .area_states = state->area_states,
    };
    snprintf(status.display_text, sizeof(status.display_text), "%s",
             state->display_text);
    (void)xQueueOverwrite(s_status_queue, &status);
}

bool ats_mqtt_panel_operation_idle(void)
{
    if (s_alarm_active) {
        return false;
    }
    if (s_operation_mutex == NULL
            || xSemaphoreTake(s_operation_mutex, 0) != pdTRUE) {
        return false;
    }
    const bool operation_active = s_remote_operation.active
                               || s_remote_profile_operation.active;
    xSemaphoreGive(s_operation_mutex);
    return !operation_active
        && !ats_ras_emulator_sensitive_transaction_active();
}

bool ats_mqtt_follows_master(void)
{
    return s_follows_master;
}

esp_err_t ats_mqtt_follow_master_config(const ats_mqtt_settings_t *master,
                                        bool *changed)
{
    if (changed != NULL) {
        *changed = false;
    }
    if (master == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (s_settings_mutex == NULL || s_control_queue == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    /* Saving restarts the MQTT client and ends any operation in flight, so
     * an adoption waits for a quiet moment. */
    if (!ats_mqtt_panel_operation_idle()) {
        return ESP_ERR_INVALID_STATE;
    }
    ats_mqtt_settings_t *updated = malloc(sizeof(*updated));
    if (updated == NULL) {
        return ESP_ERR_NO_MEM;
    }
    if (xSemaphoreTake(s_settings_mutex, pdMS_TO_TICKS(100)) != pdTRUE) {
        free(updated);
        return ESP_ERR_TIMEOUT;
    }
    *updated = s_saved_settings;
    if (updated->follow_master_areas) {
        memcpy(updated->area_names, master->area_names,
               sizeof(updated->area_names));
    }
    if (updated->follow_master_profiles) {
        memcpy(updated->profile_names, master->profile_names,
               sizeof(updated->profile_names));
        memcpy(updated->profile_armed_masks, master->profile_armed_masks,
               sizeof(updated->profile_armed_masks));
    }
    const bool differs =
        memcmp(updated->area_names, s_saved_settings.area_names,
               sizeof(updated->area_names)) != 0
        || memcmp(updated->profile_names, s_saved_settings.profile_names,
                  sizeof(updated->profile_names)) != 0
        || memcmp(updated->profile_armed_masks,
                  s_saved_settings.profile_armed_masks,
                  sizeof(updated->profile_armed_masks)) != 0;
    char error[96] = "";
    esp_err_t result = ESP_OK;
    if (differs) {
        result = validate_settings(updated, error, sizeof(error));
        if (result == ESP_OK) {
            s_saved_settings = *updated;
        }
    }
    xSemaphoreGive(s_settings_mutex);
    free(updated);

    if (!differs) {
        return ESP_OK;
    }
    if (result != ESP_OK) {
        ESP_LOGW(TAG, "master configuration not adopted: %s", error);
        return result;
    }
    ats_panel_engine_settings_changed();
    const control_event_t event = {.type = CONTROL_SAVE_AND_RECONFIGURE};
    if (xQueueSend(s_control_queue, &event, 0) != pdTRUE) {
        ESP_LOGW(TAG, "master configuration adopted but not yet persisted");
    }
    if (changed != NULL) {
        *changed = true;
    }
    ESP_LOGI(TAG, "area names/profiles taken over from the master");
    return ESP_OK;
}

void ats_mqtt_report_keypad_rejection(void)
{
    queue_control(CONTROL_KEYPAD_REJECTED);
}

void ats_mqtt_report_area_selection_rejection(void)
{
    queue_control(CONTROL_AREA_SELECTION_REJECTED);
}

static bool local_code_is_valid(const char *code, size_t code_length)
{
    if (code == NULL || code_length == 0U
            || code_length > ATS_MQTT_CODE_MAX) {
        return false;
    }
    for (size_t i = 0; i < code_length; ++i) {
        if (code[i] < '0' || code[i] > '9') {
            return false;
        }
    }
    return true;
}

esp_err_t ats_mqtt_start_local_area_control(uint8_t area_number, bool arm,
                                            const char *code,
                                            size_t code_length)
{
    const bool all_areas = area_number == 0U;
    if (area_number > ATS_MQTT_AREA_COUNT
            || !local_code_is_valid(code, code_length)) {
        if (area_number <= ATS_MQTT_AREA_COUNT) {
            publish_operation_result(all_areas ? 0U : area_number - 1U,
                                     all_areas, AREA_RESULT_INVALID);
        }
        return ESP_ERR_INVALID_ARG;
    }
    return start_area_operation(all_areas ? 0U : area_number - 1U,
                                arm, code, code_length, false, all_areas,
                                false);
}

esp_err_t ats_mqtt_start_local_area_batch(uint16_t area_mask, bool arm,
                                          const char *code,
                                          size_t code_length)
{
    if (area_mask == 0U
            || (area_mask & ~ATS_SINGLE_DIGIT_AREA_MASK) != 0U
            || !local_code_is_valid(code, code_length)) {
        publish_area_mask_result(area_mask, AREA_RESULT_INVALID);
        return ESP_ERR_INVALID_ARG;
    }
    return start_area_mask_operation(area_mask, arm, code, code_length,
                                     false, false, false);
}

esp_err_t ats_mqtt_start_local_profile(uint8_t profile, const char *code,
                                       size_t code_length)
{
    if (profile >= ATS_MQTT_PROFILE_COUNT_MAX
            || !local_code_is_valid(code, code_length)) {
        record_profile_result(profile < ATS_MQTT_PROFILE_COUNT_MAX
                                  ? profile : 0U,
                              AREA_RESULT_INVALID, 0);
        return ESP_ERR_INVALID_ARG;
    }
    return start_profile_operation(profile, true, code, code_length, false);
}

void ats_mqtt_cancel_local_profile(void)
{
    if (s_operation_mutex == NULL
            || xSemaphoreTake(s_operation_mutex, pdMS_TO_TICKS(20)) != pdTRUE) {
        return;
    }
    if (s_remote_profile_operation.active) {
        /* Leave a step that is already on the bus alone; only stop the
         * profile from starting the next one. */
        s_remote_profile_operation.cancelled = true;
        s_remote_profile_operation.pending_area_mask = 0U;
        ESP_LOGW(TAG, "local profile %u stopped by the operator",
                 (unsigned)(s_remote_profile_operation.profile + 1U));
    }
    xSemaphoreGive(s_operation_mutex);
}

bool ats_mqtt_get_profile_progress(ats_mqtt_profile_progress_t *out)
{
    if (out == NULL || s_operation_mutex == NULL
            || xSemaphoreTake(s_operation_mutex, pdMS_TO_TICKS(20)) != pdTRUE) {
        return false;
    }
    if (s_remote_profile_operation.active) {
        *out = (ats_mqtt_profile_progress_t) {
            .active = true,
            .profile = (uint8_t)(s_remote_profile_operation.profile + 1U),
            .operations_total = s_remote_profile_operation.operations_total,
            .operations_completed =
                s_remote_profile_operation.operations_completed,
            .current_area = s_remote_profile_operation.current_area,
            .current_batch_count =
                s_remote_profile_operation.current_batch_count,
            .arm = s_remote_profile_operation.arm,
            .result = AREA_RESULT_BUSY,
            .detail_area = 0,
        };
    } else {
        *out = s_profile_progress;
    }
    xSemaphoreGive(s_operation_mutex);
    return true;
}

ats_area_control_result_t ats_mqtt_get_area_control_result(
    uint8_t area_number)
{
    if (area_number == 0U) {
        return s_all_areas_result;
    }
    if (area_number > ATS_MQTT_AREA_COUNT) {
        return AREA_RESULT_INVALID;
    }
    return s_area_results[area_number - 1U];
}

ats_area_control_result_t ats_mqtt_get_area_batch_result(uint16_t area_mask)
{
    if (area_mask == 0U) {
        return AREA_RESULT_INVALID;
    }
    ats_area_control_result_t combined = AREA_RESULT_SUCCESS;
    for (size_t area = 0; area < ATS_MQTT_AREA_COUNT; ++area) {
        if ((area_mask & (uint16_t)(1U << area)) == 0U) {
            continue;
        }
        const ats_area_control_result_t result = s_area_results[area];
        if (result == AREA_RESULT_BUSY) {
            return AREA_RESULT_BUSY;
        }
        if (result != AREA_RESULT_SUCCESS
                && combined == AREA_RESULT_SUCCESS) {
            combined = result;
        }
    }
    return combined;
}
