/*
 * JSON API of the gateway web interface. All handlers run on the single
 * httpd task (see gw_web.c), one request at a time.
 *
 *   GET    /api/setup            no auth  {"mode","password_set"}
 *   POST   /api/password         see password_handler      -> 204
 *   GET    /api/status           Basic    bus, display, areas, network
 *   GET    /api/settings         Basic    settings, passwords as ""
 *   PUT    /api/settings         Basic    partial update    -> 200
 *   GET    /api/panels           Basic    [{id,name,connected,holds_lease}]
 *   DELETE /api/panels/{id}      Basic    -> 204 / 404
 *   POST   /api/pairing/open     Basic    {"seconds":1..120} -> 204
 *   GET    /api/pairing          Basic    pairing window status
 *   POST   /api/pairing/confirm  Basic    {"accept":bool}   -> 204 / 409
 *   POST   /api/pairing/cancel   Basic    -> 204
 *   POST   /api/reboot           Basic    -> 202, restart 0.5 s later
 *   POST   /api/firmware         Basic    signed app image (octet-stream)
 *                                         -> 202 {"version"}, then restart
 *
 * Passwords never appear in a response or a log line.
 */
#include <math.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"

#include "ats_bus_sniffer.h"
#include "ats_input_arbiter.h"
#include "ats_mqtt.h"
#include "ats_ota.h"
#include "ats_pairing.h"
#include "ats_panel_engine.h"
#include "ats_ras_emulator.h"
#include "ats_state.h"
#include "ats_wireless_link.h"
#include "ats_wireless_master.h"
#include "ats_wireless_pairing.h"
#include "gw_api_util.h"
#include "gw_auth_store.h"
#include "gw_setup.h"
#include "gw_web.h"

static const char *TAG = "gw_api";

#define API_PANELS_PREFIX "/api/panels/"
#define API_ERROR_MAX     96
#define SETTINGS_BUSY_TEXT "Instellingen zijn bezet; probeer het opnieuw"
/* Long enough for the 202 to leave before the restart. */
#define API_REBOOT_DELAY_US (500 * 1000)

static esp_timer_handle_t s_reboot_timer;

/* ------------------------------------------------------------------
 * JSON helpers
 * ---------------------------------------------------------------- */

static const char *setup_mode_text(gw_setup_mode_t mode)
{
    switch (mode) {
    case GW_SETUP_FIRST_RUN: return "first_run";
    case GW_SETUP_RECOVERY:  return "recovery";
    case GW_SETUP_OFF:
    default:                 return "off";
    }
}

static const char *wifi_status_text(ats_wifi_status_t status)
{
    switch (status) {
    case ATS_WIFI_NOT_CONFIGURED: return "not_configured";
    case ATS_WIFI_CONNECTING:     return "connecting";
    case ATS_WIFI_CONNECTED:      return "connected";
    case ATS_WIFI_ERROR:
    default:                      return "error";
    }
}

static const char *mqtt_status_text(ats_mqtt_connection_status_t status)
{
    switch (status) {
    case ATS_MQTT_STATUS_DISABLED:        return "disabled";
    case ATS_MQTT_STATUS_INCOMPLETE:      return "incomplete";
    case ATS_MQTT_STATUS_WIFI_CONNECTING: return "wifi_connecting";
    case ATS_MQTT_STATUS_WIFI_CONNECTED:  return "wifi_connected";
    case ATS_MQTT_STATUS_MQTT_CONNECTING: return "mqtt_connecting";
    case ATS_MQTT_STATUS_ONLINE:          return "online";
    case ATS_MQTT_STATUS_ERROR:
    default:                              return "error";
    }
}

static const char *pairing_state_text(ats_wireless_pairing_state_t state)
{
    switch (state) {
    case ATS_WIRELESS_PAIRING_IDLE:         return "idle";
    case ATS_WIRELESS_PAIRING_SEARCHING:    return "searching";
    case ATS_WIRELESS_PAIRING_WINDOW_OPEN:  return "window_open";
    case ATS_WIRELESS_PAIRING_CONNECTING:   return "connecting";
    case ATS_WIRELESS_PAIRING_VERIFY_CODE:  return "verify_code";
    case ATS_WIRELESS_PAIRING_WAITING_PEER: return "waiting_peer";
    case ATS_WIRELESS_PAIRING_PAIRED:       return "paired";
    case ATS_WIRELESS_PAIRING_REJECTED:     return "rejected";
    case ATS_WIRELESS_PAIRING_EXPIRED:      return "expired";
    case ATS_WIRELESS_PAIRING_ERROR:
    default:                                return "error";
    }
}

/* Area meanings from ats_state.h; state 2 is an unproven transition. */
static const char *area_state_text(uint8_t state)
{
    switch (state) {
    case 0:  return "disarmed";
    case 1:  return "armed";
    case 2:  return "transition";
    default: return "alarm";
    }
}

/* An integer in [minimum, maximum]; 1.5, "1", true and null are not. */
static bool json_integer(const cJSON *item, uint32_t minimum,
                         uint32_t maximum, uint32_t *value)
{
    if (!cJSON_IsNumber(item)) {
        return false;
    }
    const double number = item->valuedouble;
    if (!(number >= (double)minimum && number <= (double)maximum)
            || floor(number) != number) {
        return false;
    }
    *value = (uint32_t)number;
    return true;
}

/* Copy a JSON string into a fixed buffer. Too long is an error, never a
 * silent truncation. */
static bool json_string(const cJSON *item, const char *key, char *target,
                        size_t capacity, char *error, size_t error_capacity)
{
    if (!cJSON_IsString(item) || item->valuestring == NULL) {
        snprintf(error, error_capacity, "Veld %s moet tekst zijn", key);
        return false;
    }
    const size_t length = strlen(item->valuestring);
    if (length >= capacity) {
        snprintf(error, error_capacity,
                 "Veld %s is te lang (maximaal %u tekens)", key,
                 (unsigned)(capacity - 1));
        return false;
    }
    memcpy(target, item->valuestring, length + 1);
    return true;
}

/* ------------------------------------------------------------------
 * Settings <-> JSON
 * ---------------------------------------------------------------- */

typedef struct {
    const char *key;
    size_t offset;
    size_t capacity;
    /* An empty value keeps the stored one (passwords). */
    bool keep_when_empty;
} string_field_t;

#define STRING_FIELD(name, keep) \
    { #name, offsetof(ats_mqtt_settings_t, name), \
      sizeof(((ats_mqtt_settings_t *)0)->name), (keep) }

static const string_field_t STRING_FIELDS[] = {
    STRING_FIELD(wifi_ssid, false),
    STRING_FIELD(wifi_password, true),
    STRING_FIELD(mqtt_host, false),
    STRING_FIELD(mqtt_username, false),
    STRING_FIELD(mqtt_password, true),
    STRING_FIELD(topic_prefix, false),
    STRING_FIELD(device_name, false),
    STRING_FIELD(discovery_prefix, false),
    STRING_FIELD(hostname, false),
};

typedef struct {
    const char *key;
    size_t offset;
} bool_field_t;

#define BOOL_FIELD(name) { #name, offsetof(ats_mqtt_settings_t, name) }

static const bool_field_t BOOL_FIELDS[] = {
    BOOL_FIELD(bus_monitor_mode),
    BOOL_FIELD(enabled),
    BOOL_FIELD(control_enabled),
    BOOL_FIELD(keypad_mqtt_enabled),
    BOOL_FIELD(area_enter_enabled),
    BOOL_FIELD(named_areas_only),
};

static cJSON *settings_to_json(const ats_mqtt_settings_t *settings)
{
    cJSON *json = cJSON_CreateObject();
    if (json == NULL) {
        return NULL;
    }
    bool ok = cJSON_AddNumberToObject(json, "panel_id", settings->panel_id)
              != NULL;
    for (size_t i = 0; i < sizeof(BOOL_FIELDS) / sizeof(BOOL_FIELDS[0]);
            ++i) {
        const bool value = *(const bool *)((const char *)settings
                                           + BOOL_FIELDS[i].offset);
        ok = ok && cJSON_AddBoolToObject(json, BOOL_FIELDS[i].key, value)
                   != NULL;
    }
    for (size_t i = 0; i < sizeof(STRING_FIELDS) / sizeof(STRING_FIELDS[0]);
            ++i) {
        const string_field_t *field = &STRING_FIELDS[i];
        const char *value = (const char *)settings + field->offset;
        if (field->keep_when_empty) {
            /* A password: only whether one is stored. */
            char set_key[32];
            snprintf(set_key, sizeof(set_key), "%s_set", field->key);
            ok = ok && cJSON_AddStringToObject(json, field->key, "") != NULL
                    && cJSON_AddBoolToObject(json, set_key, value[0] != '\0')
                       != NULL;
        } else {
            ok = ok && cJSON_AddStringToObject(json, field->key, value)
                       != NULL;
        }
    }
    ok = ok && cJSON_AddNumberToObject(json, "mqtt_port", settings->mqtt_port)
               != NULL;

    cJSON *areas = cJSON_AddArrayToObject(json, "area_names");
    ok = ok && areas != NULL;
    for (size_t i = 0; ok && i < ATS_MQTT_AREA_COUNT; ++i) {
        ok = cJSON_AddItemToArray(
            areas, cJSON_CreateString(settings->area_names[i]));
    }
    cJSON *profiles = cJSON_AddArrayToObject(json, "profiles");
    ok = ok && profiles != NULL;
    for (size_t i = 0; ok && i < ATS_MQTT_PROFILE_COUNT_MAX; ++i) {
        cJSON *profile = cJSON_CreateObject();
        ok = profile != NULL && cJSON_AddItemToArray(profiles, profile)
          && cJSON_AddStringToObject(profile, "name",
                                     settings->profile_names[i]) != NULL
          && cJSON_AddNumberToObject(profile, "armed_mask",
                                     settings->profile_armed_masks[i])
             != NULL;
    }
    if (!ok) {
        cJSON_Delete(json);
        return NULL;
    }
    return json;
}

/*
 * Apply the accepted fields of a PUT body to settings. Fields that are
 * absent stay as they are; unknown fields (role, keypad_*, display_*, ...)
 * are ignored. Any wrong type, range or length fails the whole request
 * with a Dutch message in error, before anything is saved.
 */
static bool settings_from_json(const cJSON *json,
                               ats_mqtt_settings_t *settings, char *error,
                               size_t error_capacity)
{
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(json, "panel_id");
    uint32_t number = 0;
    if (item != NULL) {
        if (!json_integer(item, 1, 16, &number)) {
            snprintf(error, error_capacity,
                     "Veld panel_id moet een geheel getal van 1 tot 16 zijn");
            return false;
        }
        settings->panel_id = (uint8_t)number;
    }
    item = cJSON_GetObjectItemCaseSensitive(json, "mqtt_port");
    if (item != NULL) {
        if (!json_integer(item, 1, 65535, &number)) {
            snprintf(error, error_capacity,
                     "Veld mqtt_port moet een geheel getal van 1 tot 65535 "
                     "zijn");
            return false;
        }
        settings->mqtt_port = (uint16_t)number;
    }

    for (size_t i = 0; i < sizeof(BOOL_FIELDS) / sizeof(BOOL_FIELDS[0]);
            ++i) {
        item = cJSON_GetObjectItemCaseSensitive(json, BOOL_FIELDS[i].key);
        if (item == NULL) {
            continue;
        }
        if (!cJSON_IsBool(item)) {
            snprintf(error, error_capacity, "Veld %s moet true of false zijn",
                     BOOL_FIELDS[i].key);
            return false;
        }
        *(bool *)((char *)settings + BOOL_FIELDS[i].offset) =
            cJSON_IsTrue(item);
    }

    for (size_t i = 0; i < sizeof(STRING_FIELDS) / sizeof(STRING_FIELDS[0]);
            ++i) {
        const string_field_t *field = &STRING_FIELDS[i];
        item = cJSON_GetObjectItemCaseSensitive(json, field->key);
        if (item == NULL) {
            continue;
        }
        if (field->keep_when_empty && cJSON_IsString(item)
                && item->valuestring != NULL && item->valuestring[0] == '\0') {
            continue;
        }
        if (!json_string(item, field->key, (char *)settings + field->offset,
                         field->capacity, error, error_capacity)) {
            return false;
        }
    }

    item = cJSON_GetObjectItemCaseSensitive(json, "area_names");
    if (item != NULL) {
        if (!cJSON_IsArray(item)
                || cJSON_GetArraySize(item) != ATS_MQTT_AREA_COUNT) {
            snprintf(error, error_capacity,
                     "Veld area_names moet precies %u namen bevatten",
                     (unsigned)ATS_MQTT_AREA_COUNT);
            return false;
        }
        size_t index = 0;
        const cJSON *name = NULL;
        cJSON_ArrayForEach(name, item) {
            if (!json_string(name, "area_names", settings->area_names[index],
                             sizeof(settings->area_names[index]), error,
                             error_capacity)) {
                return false;
            }
            ++index;
        }
    }

    item = cJSON_GetObjectItemCaseSensitive(json, "profiles");
    if (item != NULL) {
        if (!cJSON_IsArray(item)
                || cJSON_GetArraySize(item) != ATS_MQTT_PROFILE_COUNT_MAX) {
            snprintf(error, error_capacity,
                     "Veld profiles moet precies %u profielen bevatten",
                     (unsigned)ATS_MQTT_PROFILE_COUNT_MAX);
            return false;
        }
        size_t index = 0;
        const cJSON *profile = NULL;
        cJSON_ArrayForEach(profile, item) {
            if (!cJSON_IsObject(profile)) {
                snprintf(error, error_capacity,
                         "Elk profiel moet een object zijn");
                return false;
            }
            const cJSON *mask =
                cJSON_GetObjectItemCaseSensitive(profile, "armed_mask");
            if (!json_integer(mask, 0, 0xFFFF, &number)) {
                snprintf(error, error_capacity,
                         "Veld armed_mask moet een geheel getal van 0 tot "
                         "65535 zijn");
                return false;
            }
            if (!json_string(cJSON_GetObjectItemCaseSensitive(profile, "name"),
                             "name", settings->profile_names[index],
                             sizeof(settings->profile_names[index]), error,
                             error_capacity)) {
                return false;
            }
            settings->profile_armed_masks[index] = (uint16_t)number;
            ++index;
        }
    }
    return true;
}

/* ------------------------------------------------------------------
 * Handlers
 * ---------------------------------------------------------------- */

static esp_err_t setup_get_handler(httpd_req_t *req)
{
    cJSON *json = cJSON_CreateObject();
    if (json != NULL
            && (cJSON_AddStringToObject(json, "mode",
                                        setup_mode_text(gw_setup_mode()))
                    == NULL
                || cJSON_AddBoolToObject(json, "password_set",
                                         gw_auth_store_has_password())
                    == NULL)) {
        cJSON_Delete(json);
        json = NULL;
    }
    return gw_web_send_json(req, "200 OK", json);
}

/*
 * Without credentials only from a client on the setup access point, and
 * only while it is open: in first run while no password exists yet, in
 * recovery (BOOT held, physical access) also to replace a forgotten one.
 * Everything else needs the current password.
 */
static esp_err_t password_handler(httpd_req_t *req)
{
    if (!gw_web_check_request(req)) {
        return ESP_OK;
    }
    const gw_setup_mode_t mode = gw_setup_mode();
    const bool open_setup =
        (mode == GW_SETUP_RECOVERY
         || (mode == GW_SETUP_FIRST_RUN && !gw_auth_store_has_password()))
        && gw_web_from_setup_network(req);
    if (!open_setup && !gw_web_authorize(req)) {
        return ESP_OK;
    }

    esp_err_t result = ESP_OK;
    cJSON *json = gw_web_read_json(req, &result);
    if (json == NULL) {
        return result;
    }
    const cJSON *password = cJSON_GetObjectItemCaseSensitive(json, "password");
    if (!cJSON_IsString(password) || password->valuestring == NULL) {
        gw_web_delete_json(json);
        return gw_web_send_error(req, "400 Bad Request",
                                 "Veld password moet tekst zijn");
    }
    const esp_err_t set_result =
        gw_auth_store_set_password(password->valuestring);
    gw_web_delete_json(json);
    if (set_result == ESP_ERR_INVALID_ARG) {
        return gw_web_send_error(req, "400 Bad Request",
                                 "Het wachtwoord moet 10 tot 64 tekens "
                                 "lang zijn");
    }
    if (set_result != ESP_OK) {
        ESP_LOGE(TAG, "could not store the admin password (%s)",
                 esp_err_to_name(set_result));
        return gw_web_send_error(req, "500 Internal Server Error",
                                 "Wachtwoord kon niet worden opgeslagen");
    }
    ESP_LOGI(TAG, "admin password changed (%s)",
             open_setup ? "setup network" : "authenticated");
    return gw_web_send_empty(req, "204 No Content");
}

static cJSON *lease_holder_json(void)
{
    ats_input_arbiter_t lease;
    ats_input_arbiter_get_lease(&lease);
    const char *source = NULL;
    switch (lease.state) {
    case ATS_INPUT_LEASE_OWNED_BY_MASTER:     source = "gateway"; break;
    case ATS_INPUT_LEASE_OWNED_BY_SLAVE:      source = "panel"; break;
    case ATS_INPUT_LEASE_OWNED_BY_AUTOMATION: source = "automation"; break;
    case ATS_INPUT_LEASE_FREE:
    default:                                  return cJSON_CreateNull();
    }
    cJSON *holder = cJSON_CreateObject();
    if (holder != NULL
            && (cJSON_AddStringToObject(holder, "source", source) == NULL
                || cJSON_AddStringToObject(holder, "device_id",
                                           lease.device_id) == NULL)) {
        cJSON_Delete(holder);
        return NULL;
    }
    return holder;
}

static bool has_text(const char *text)
{
    for (; *text != '\0'; ++text) {
        if (*text != ' ' && *text != '\t' && *text != '\r' && *text != '\n') {
            return true;
        }
    }
    return false;
}

/* The configured profiles, as on the panels and in Home Assistant: they
 * exist once areas are named. "state" is active (the alarm panel matches the
 * profile exactly), alarm (matches and an area of it is in alarm), inactive,
 * or unknown (no confirmed area states). */
static bool add_profiles_json(cJSON *json, const ats_panel_state_t *state,
                              const ats_mqtt_settings_t *settings)
{
    cJSON *profiles = cJSON_AddArrayToObject(json, "profiles");
    if (profiles == NULL) {
        return false;
    }
    uint16_t named_mask = 0;
    for (size_t i = 0; i < ATS_MQTT_AREA_COUNT; ++i) {
        if (has_text(settings->area_names[i])) {
            named_mask |= (uint16_t)(1U << i);
        }
    }
    if (!settings->named_areas_only || named_mask == 0U) {
        return true;
    }
    for (size_t i = 0; i < ATS_MQTT_PROFILE_COUNT_MAX; ++i) {
        if (!has_text(settings->profile_names[i])) {
            continue;
        }
        const char *text = "unknown";
        if (state->valid) {
            switch (ats_state_profile_match(state->area_states, named_mask,
                                            settings->profile_armed_masks[i],
                                            state->global_alarm)) {
            case ATS_PROFILE_ALARM:    text = "alarm"; break;
            case ATS_PROFILE_ARMED:
            case ATS_PROFILE_DISARMED: text = "active"; break;
            case ATS_PROFILE_NO_MATCH: text = "inactive"; break;
            case ATS_PROFILE_UNKNOWN:
            default:                   text = "unknown"; break;
            }
        }
        cJSON *profile = cJSON_CreateObject();
        if (profile == NULL || !cJSON_AddItemToArray(profiles, profile)
                || cJSON_AddNumberToObject(profile, "number",
                                           (double)(i + 1)) == NULL
                || cJSON_AddStringToObject(profile, "name",
                                           settings->profile_names[i]) == NULL
                || cJSON_AddStringToObject(profile, "state", text) == NULL) {
            return false;
        }
    }
    return true;
}

static cJSON *status_json(const ats_panel_state_t *state,
                          const ats_mqtt_settings_t *settings)
{
    cJSON *json = cJSON_CreateObject();
    if (json == NULL) {
        return NULL;
    }

    uint32_t text_frames = 0;
    uint32_t led_frames = 0;
    uint32_t dropped_frames = 0;
    uint32_t tx_frames = 0;
    uint32_t tx_errors = 0;
    ats_panel_engine_get_frame_stats(&text_frames, &led_frames,
                                     &dropped_frames);
    ats_ras_emulator_get_tx_stats(&tx_frames, &tx_errors);
    cJSON *bus = cJSON_AddObjectToObject(json, "bus");
    bool ok = bus != NULL
        && cJSON_AddNumberToObject(bus, "panel_id",
                                   ats_mqtt_get_panel_id()) != NULL
        && cJSON_AddBoolToObject(bus, "monitor_mode",
                                 ats_mqtt_get_bus_monitor_mode()) != NULL
        && cJSON_AddBoolToObject(bus, "ras_online",
                                 state->ras_status == ATS_PANEL_RAS_ONLINE)
           != NULL
        && cJSON_AddBoolToObject(bus, "valid", state->valid) != NULL
        && cJSON_AddBoolToObject(bus, "stale", state->stale) != NULL
        && cJSON_AddNumberToObject(bus, "text_frames", text_frames) != NULL
        && cJSON_AddNumberToObject(bus, "led_frames", led_frames) != NULL
        && cJSON_AddNumberToObject(bus, "dropped_frames", dropped_frames)
           != NULL
        && cJSON_AddNumberToObject(bus, "tx_frames", tx_frames) != NULL
        && cJSON_AddNumberToObject(bus, "tx_errors", tx_errors) != NULL;
    const int32_t rx_age_ms = ats_bus_sniffer_rx_age_ms();
    ok = ok && (rx_age_ms < 0
            ? cJSON_AddNullToObject(bus, "rx_age_ms")
            : cJSON_AddNumberToObject(bus, "rx_age_ms", rx_age_ms)) != NULL;

    ok = ok && cJSON_AddStringToObject(json, "display_text",
                                       state->display_text) != NULL;

    cJSON *areas = cJSON_AddArrayToObject(json, "areas");
    ok = ok && areas != NULL;
    for (size_t i = 0; ok && i < ATS_MQTT_AREA_COUNT; ++i) {
        cJSON *area = cJSON_CreateObject();
        const char *area_state = state->valid
            ? area_state_text(ats_state_area(state->area_states, i))
            : "unknown";
        ok = area != NULL && cJSON_AddItemToArray(areas, area)
          && cJSON_AddNumberToObject(area, "number", (double)(i + 1))
             != NULL
          && cJSON_AddStringToObject(area, "name", settings->area_names[i])
             != NULL
          && cJSON_AddStringToObject(area, "state", area_state) != NULL;
    }

    ok = ok && add_profiles_json(json, state, settings);

    cJSON *alarm = cJSON_AddObjectToObject(json, "alarm");
    ok = ok && alarm != NULL
        && cJSON_AddBoolToObject(alarm, "active", state->global_alarm)
           != NULL
        && cJSON_AddBoolToObject(alarm, "acknowledged",
                                 state->alarm_overlay_acknowledged) != NULL
        && cJSON_AddNumberToObject(alarm, "area_mask",
                                   state->alarm_area_mask) != NULL;

    const int16_t rssi = ats_mqtt_get_wifi_rssi();
    const ats_mqtt_connection_status_t mqtt =
        ats_mqtt_get_connection_status();
    char hostname[ATS_HOSTNAME_MAX + 1];
    ats_mqtt_get_hostname(hostname, sizeof(hostname));
    ok = ok
        && cJSON_AddStringToObject(json, "hostname", hostname) != NULL
        && cJSON_AddStringToObject(json, "wifi",
                                   wifi_status_text(
                                       ats_mqtt_get_wifi_status())) != NULL
        && (rssi == INT16_MIN
                ? cJSON_AddNullToObject(json, "rssi")
                : cJSON_AddNumberToObject(json, "rssi", rssi)) != NULL
        && cJSON_AddStringToObject(json, "mqtt", mqtt_status_text(mqtt))
           != NULL
        && cJSON_AddStringToObject(json, "mqtt_text",
                                   ats_mqtt_connection_status_text(mqtt))
           != NULL;

    cJSON *holder = lease_holder_json();
    ok = ok && holder != NULL;
    if (ok) {
        cJSON_AddItemToObject(json, "lease_holder", holder);
    } else {
        cJSON_Delete(holder);
    }

    ok = ok
        && cJSON_AddStringToObject(json, "firmware",
                                   ats_ota_running_version()) != NULL
        && cJSON_AddStringToObject(json, "device_id",
                                   ats_mqtt_get_device_id()) != NULL
        && cJSON_AddBoolToObject(json, "reboot_required",
                                 ats_mqtt_panel_reboot_required()) != NULL;
    if (!ok) {
        cJSON_Delete(json);
        return NULL;
    }
    return json;
}

static esp_err_t status_handler(httpd_req_t *req)
{
    if (!gw_web_authorize(req)) {
        return ESP_OK;
    }
    ats_panel_state_t *state = malloc(sizeof(*state));
    ats_mqtt_settings_t *settings = malloc(sizeof(*settings));
    cJSON *json = NULL;
    bool busy = false;
    if (state != NULL && settings != NULL) {
        ats_panel_engine_get_state(state);
        busy = ats_mqtt_try_get_settings(settings) != ESP_OK;
        if (!busy) {
            json = status_json(state, settings);
        }
    }
    free(state);
    if (settings != NULL) {
        gw_web_wipe(settings, sizeof(*settings));
        free(settings);
    }
    if (busy) {
        return gw_web_send_error(req, "503 Service Unavailable",
                                 SETTINGS_BUSY_TEXT);
    }
    return gw_web_send_json(req, "200 OK", json);
}

static esp_err_t settings_get_handler(httpd_req_t *req)
{
    if (!gw_web_authorize(req)) {
        return ESP_OK;
    }
    ats_mqtt_settings_t *settings = malloc(sizeof(*settings));
    cJSON *json = NULL;
    bool busy = false;
    if (settings != NULL) {
        busy = ats_mqtt_try_get_settings(settings) != ESP_OK;
        if (!busy) {
            json = settings_to_json(settings);
        }
        gw_web_wipe(settings, sizeof(*settings));
        free(settings);
    }
    if (busy) {
        return gw_web_send_error(req, "503 Service Unavailable",
                                 SETTINGS_BUSY_TEXT);
    }
    return gw_web_send_json(req, "200 OK", json);
}

/*
 * Read-modify-write on a copy of the stored settings. ats_mqtt_save_settings
 * validates synchronously and queues the write; the MQTT task (priority 4,
 * below httpd's 5) then persists it and restarts Wi-Fi and MQTT. Over the
 * setup access point that restart drops the AP for about a second, so the
 * response can occasionally be lost even though it is sent first; the web
 * page polls /api/settings afterwards instead of relying on it.
 */
static esp_err_t settings_put_handler(httpd_req_t *req)
{
    if (!gw_web_check_request(req) || !gw_web_authorize(req)) {
        return ESP_OK;
    }
    esp_err_t result = ESP_OK;
    cJSON *json = gw_web_read_json(req, &result);
    if (json == NULL) {
        return result;
    }
    ats_mqtt_settings_t *settings = malloc(sizeof(*settings));
    if (settings == NULL) {
        gw_web_delete_json(json);
        return gw_web_send_error(req, "500 Internal Server Error",
                                 "Onvoldoende geheugen");
    }
    /* Never fall back to defaults here: saving them would wipe the Wi-Fi
     * and MQTT credentials. */
    if (ats_mqtt_try_get_settings(settings) != ESP_OK) {
        gw_web_delete_json(json);
        gw_web_wipe(settings, sizeof(*settings));
        free(settings);
        return gw_web_send_error(req, "503 Service Unavailable",
                                 SETTINGS_BUSY_TEXT);
    }

    char error[API_ERROR_MAX] = "";
    const bool parsed = settings_from_json(json, settings, error,
                                           sizeof(error));
    gw_web_delete_json(json);
    esp_err_t save_result = ESP_ERR_INVALID_ARG;
    if (parsed) {
        save_result = ats_mqtt_save_settings(settings, error, sizeof(error));
    }
    gw_web_wipe(settings, sizeof(*settings));
    free(settings);

    if (save_result == ESP_ERR_INVALID_ARG) {
        return gw_web_send_error(req, "400 Bad Request",
                                 error[0] != '\0' ? error
                                                  : "Ongeldige instellingen");
    }
    if (save_result != ESP_OK) {
        return gw_web_send_error(req, "503 Service Unavailable",
                                 error[0] != '\0'
                                     ? error
                                     : "Instellingen konden niet worden "
                                       "opgeslagen; probeer het opnieuw");
    }
    ESP_LOGI(TAG, "settings saved from the web interface");
    cJSON *body = cJSON_CreateObject();
    if (body != NULL
            && cJSON_AddBoolToObject(body, "reboot_required",
                                     ats_mqtt_panel_reboot_required())
               == NULL) {
        cJSON_Delete(body);
        body = NULL;
    }
    return gw_web_send_json(req, "200 OK", body);
}

static esp_err_t panels_get_handler(httpd_req_t *req)
{
    if (!gw_web_authorize(req)) {
        return ESP_OK;
    }
    ats_wireless_link_peer_t *peers =
        calloc(ATS_PAIRING_MAX_PEERS, sizeof(*peers));
    cJSON *json = peers != NULL ? cJSON_CreateArray() : NULL;
    if (json != NULL) {
        const size_t count =
            ats_wireless_link_get_peers(peers, ATS_PAIRING_MAX_PEERS);
        for (size_t i = 0; i < count; ++i) {
            cJSON *peer = cJSON_CreateObject();
            const bool ok = peer != NULL && cJSON_AddItemToArray(json, peer)
                && cJSON_AddStringToObject(peer, "id", peers[i].device_id)
                   != NULL
                && cJSON_AddStringToObject(peer, "name", peers[i].name)
                   != NULL
                && cJSON_AddBoolToObject(peer, "connected",
                                         peers[i].connected) != NULL
                && cJSON_AddBoolToObject(peer, "holds_lease",
                                         peers[i].holds_lease) != NULL;
            if (!ok) {
                cJSON_Delete(json);
                json = NULL;
                break;
            }
        }
    }
    free(peers);
    return gw_web_send_json(req, "200 OK", json);
}

static esp_err_t panel_delete_handler(httpd_req_t *req)
{
    if (!gw_web_check_request(req) || !gw_web_authorize(req)) {
        return ESP_OK;
    }
    const size_t prefix_length = strlen(API_PANELS_PREFIX);
    if (strncmp(req->uri, API_PANELS_PREFIX, prefix_length) != 0) {
        return gw_web_send_error(req, "404 Not Found", "Paneel niet gevonden");
    }
    char id[GW_API_DEVICE_ID_MAX + 2];
    const char *start = req->uri + prefix_length;
    const size_t length = strcspn(start, "?");
    if (length >= sizeof(id)) {
        return gw_web_send_error(req, "400 Bad Request",
                                 "Ongeldige paneel-id");
    }
    memcpy(id, start, length);
    id[length] = '\0';
    if (!gw_api_valid_device_id(id)) {
        return gw_web_send_error(req, "400 Bad Request",
                                 "Ongeldige paneel-id");
    }

    const ats_pairing_status_t status = ats_wireless_master_revoke_peer(id);
    if (status == ATS_PAIRING_NOT_FOUND) {
        return gw_web_send_error(req, "404 Not Found", "Paneel niet gevonden");
    }
    if (status != ATS_PAIRING_OK) {
        ESP_LOGE(TAG, "could not revoke panel %s (%d)", id, (int)status);
        return gw_web_send_error(req, "500 Internal Server Error",
                                 "Paneel kon niet worden ontkoppeld");
    }
    ESP_LOGI(TAG, "panel %s revoked from the web interface", id);
    return gw_web_send_empty(req, "204 No Content");
}

static esp_err_t pairing_open_handler(httpd_req_t *req)
{
    if (!gw_web_check_request(req) || !gw_web_authorize(req)) {
        return ESP_OK;
    }
    uint32_t seconds = ATS_WIRELESS_PAIRING_WINDOW_SECONDS;
    if (req->content_len > 0) {
        esp_err_t result = ESP_OK;
        cJSON *json = gw_web_read_json(req, &result);
        if (json == NULL) {
            return result;
        }
        const cJSON *item = cJSON_GetObjectItemCaseSensitive(json, "seconds");
        const bool valid = item == NULL
            || json_integer(item, 1, ATS_WIRELESS_PAIRING_WINDOW_SECONDS,
                            &seconds);
        cJSON_Delete(json);
        if (!valid) {
            return gw_web_send_error(req, "400 Bad Request",
                                     "Veld seconds moet een geheel getal van "
                                     "1 tot 120 zijn");
        }
    }
    if (!ats_wireless_pairing_open_window(seconds)) {
        return gw_web_send_error(req, "409 Conflict",
                                 "Het koppelvenster kan nu niet worden "
                                 "geopend (al open, of geen wifi)");
    }
    return gw_web_send_empty(req, "204 No Content");
}

static esp_err_t pairing_get_handler(httpd_req_t *req)
{
    if (!gw_web_authorize(req)) {
        return ESP_OK;
    }
    ats_wireless_pairing_status_t status;
    ats_wireless_pairing_get_status(&status);
    cJSON *json = cJSON_CreateObject();
    if (json != NULL
            && (cJSON_AddStringToObject(json, "state",
                                        pairing_state_text(status.state))
                    == NULL
                || cJSON_AddStringToObject(json, "text", status.status_text)
                    == NULL
                || cJSON_AddStringToObject(json, "peer_name",
                                           status.peer_name) == NULL
                || cJSON_AddStringToObject(json, "code",
                                           status.verification_code) == NULL
                || cJSON_AddNumberToObject(json, "seconds_remaining",
                                           status.seconds_remaining) == NULL
                || cJSON_AddBoolToObject(json, "needs_confirmation",
                                         status.state
                                             == ATS_WIRELESS_PAIRING_VERIFY_CODE
                                         && status.local_confirmation_needed)
                    == NULL)) {
        cJSON_Delete(json);
        json = NULL;
    }
    return gw_web_send_json(req, "200 OK", json);
}

/* httpd serves one request at a time, so a second confirm (another
 * browser) always sees the state the first one left: the decision is
 * recorded and local_confirmation_needed is false, hence 409. */
static esp_err_t pairing_confirm_handler(httpd_req_t *req)
{
    if (!gw_web_check_request(req) || !gw_web_authorize(req)) {
        return ESP_OK;
    }
    esp_err_t result = ESP_OK;
    cJSON *json = gw_web_read_json(req, &result);
    if (json == NULL) {
        return result;
    }
    const cJSON *accept = cJSON_GetObjectItemCaseSensitive(json, "accept");
    const bool valid = cJSON_IsBool(accept);
    const bool accepted = cJSON_IsTrue(accept);
    cJSON_Delete(json);
    if (!valid) {
        return gw_web_send_error(req, "400 Bad Request",
                                 "Veld accept moet true of false zijn");
    }

    ats_wireless_pairing_status_t status;
    ats_wireless_pairing_get_status(&status);
    if (status.state != ATS_WIRELESS_PAIRING_VERIFY_CODE
            || !status.local_confirmation_needed
            || !ats_wireless_pairing_confirm(accepted)) {
        return gw_web_send_error(req, "409 Conflict",
                                 "Er wacht geen koppelcode op bevestiging");
    }
    ESP_LOGI(TAG, "pairing code %s from the web interface",
             accepted ? "accepted" : "rejected");
    return gw_web_send_empty(req, "204 No Content");
}

static esp_err_t pairing_cancel_handler(httpd_req_t *req)
{
    if (!gw_web_check_request(req) || !gw_web_authorize(req)) {
        return ESP_OK;
    }
    ats_wireless_pairing_cancel();
    return gw_web_send_empty(req, "204 No Content");
}

static void reboot_timer_callback(void *argument)
{
    (void)argument;
    if (ats_mqtt_request_reboot() != ESP_OK) {
        esp_restart();
    }
}

esp_err_t gw_api_schedule_restart(void)
{
    esp_err_t result = ESP_OK;
    if (s_reboot_timer == NULL) {
        const esp_timer_create_args_t args = {
            .callback = reboot_timer_callback,
            .name = "gw_reboot",
        };
        result = esp_timer_create(&args, &s_reboot_timer);
    }
    if (result == ESP_OK) {
        result = esp_timer_start_once(s_reboot_timer, API_REBOOT_DELAY_US);
    }
    if (result == ESP_ERR_INVALID_STATE) {
        /* Already counting down from an earlier request. */
        result = ESP_OK;
    }
    return result;
}

static esp_err_t reboot_handler(httpd_req_t *req)
{
    if (!gw_web_check_request(req) || !gw_web_authorize(req)) {
        return ESP_OK;
    }
    if (gw_api_schedule_restart() != ESP_OK) {
        return gw_web_send_error(req, "500 Internal Server Error",
                                 "Herstart kon niet worden gepland");
    }
    ESP_LOGW(TAG, "restart requested from the web interface");
    return gw_web_send_empty(req, "202 Accepted");
}

esp_err_t gw_api_register(httpd_handle_t server)
{
    static const httpd_uri_t handlers[] = {
        {.uri = "/api/setup", .method = HTTP_GET,
         .handler = setup_get_handler},
        {.uri = "/api/password", .method = HTTP_POST,
         .handler = password_handler},
        {.uri = "/api/status", .method = HTTP_GET,
         .handler = status_handler},
        {.uri = "/api/settings", .method = HTTP_GET,
         .handler = settings_get_handler},
        {.uri = "/api/settings", .method = HTTP_PUT,
         .handler = settings_put_handler},
        {.uri = "/api/panels", .method = HTTP_GET,
         .handler = panels_get_handler},
        {.uri = API_PANELS_PREFIX "*", .method = HTTP_DELETE,
         .handler = panel_delete_handler},
        {.uri = "/api/pairing", .method = HTTP_GET,
         .handler = pairing_get_handler},
        {.uri = "/api/pairing/open", .method = HTTP_POST,
         .handler = pairing_open_handler},
        {.uri = "/api/pairing/confirm", .method = HTTP_POST,
         .handler = pairing_confirm_handler},
        {.uri = "/api/pairing/cancel", .method = HTTP_POST,
         .handler = pairing_cancel_handler},
        {.uri = "/api/reboot", .method = HTTP_POST,
         .handler = reboot_handler},
        {.uri = "/api/firmware", .method = HTTP_POST,
         .handler = gw_firmware_upload_handler},
    };
    for (size_t i = 0; i < sizeof(handlers) / sizeof(handlers[0]); ++i) {
        const esp_err_t result =
            httpd_register_uri_handler(server, &handlers[i]);
        if (result != ESP_OK) {
            return result;
        }
    }
    return ESP_OK;
}
