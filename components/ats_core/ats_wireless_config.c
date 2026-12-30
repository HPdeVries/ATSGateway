#include "ats_wireless_config.h"

#include <stdlib.h>
#include <string.h>

#include "ats_ui_hooks.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

/* The wire contract spells its own capacities out so the host tests can build
 * the codec without the ESP application. They have to keep matching the
 * settings they mirror, and a mismatch must break the build rather than
 * truncate a name on one side only. */
_Static_assert(ATS_WIRELESS_CONFIG_AREA_COUNT == ATS_MQTT_AREA_COUNT,
               "wire area count must match settings");
_Static_assert(ATS_WIRELESS_CONFIG_AREA_NAME_CAPACITY
                   == ATS_MQTT_AREA_NAME_MAX + 1,
               "wire area name capacity must match settings");
_Static_assert(ATS_WIRELESS_CONFIG_PROFILE_COUNT == ATS_MQTT_PROFILE_COUNT_MAX,
               "wire profile count must match settings");
_Static_assert(ATS_WIRELESS_CONFIG_PROFILE_NAME_CAPACITY
                   == ATS_MQTT_PROFILE_NAME_MAX + 1,
               "wire profile name capacity must match settings");

/* Copies at most capacity - 1 characters and always terminates, leaving the
 * rest of the slot NUL. The encoder rejects a slot that is not canonical, so
 * this is what keeps a settings record with stale bytes past a name from
 * failing to send. */
static void copy_slot(char *destination, size_t capacity, const char *source)
{
    memset(destination, 0, capacity);
    if (source == NULL) {
        return;
    }
    const size_t length = strnlen(source, capacity - 1U);
    memcpy(destination, source, length);
}

void ats_wireless_config_to_message(const ats_mqtt_settings_t *settings,
                                    ats_wireless_message_t *message)
{
    if (settings == NULL || message == NULL) {
        return;
    }
    memset(&message->payload.config, 0, sizeof(message->payload.config));
    for (size_t area = 0; area < ATS_MQTT_AREA_COUNT; ++area) {
        copy_slot(message->payload.config.area_names[area],
                  ATS_WIRELESS_CONFIG_AREA_NAME_CAPACITY,
                  settings->area_names[area]);
    }
    for (size_t profile = 0; profile < ATS_MQTT_PROFILE_COUNT_MAX; ++profile) {
        copy_slot(message->payload.config.profile_names[profile],
                  ATS_WIRELESS_CONFIG_PROFILE_NAME_CAPACITY,
                  settings->profile_names[profile]);
        message->payload.config.profile_armed_masks[profile] =
            settings->profile_armed_masks[profile];
    }
    message->payload.config.config_revision =
        ats_wireless_config_area_revision(settings->area_names);
}

void ats_wireless_config_apply_areas(const ats_wireless_message_t *message,
                                     ats_mqtt_settings_t *settings)
{
    if (message == NULL || settings == NULL) {
        return;
    }
    for (size_t area = 0; area < ATS_MQTT_AREA_COUNT; ++area) {
        copy_slot(settings->area_names[area],
                  ATS_MQTT_AREA_NAME_MAX + 1U,
                  message->payload.config.area_names[area]);
    }
}

void ats_wireless_config_apply_profiles(const ats_wireless_message_t *message,
                                        ats_mqtt_settings_t *settings)
{
    if (message == NULL || settings == NULL) {
        return;
    }
    for (size_t profile = 0; profile < ATS_MQTT_PROFILE_COUNT_MAX; ++profile) {
        copy_slot(settings->profile_names[profile],
                  ATS_MQTT_PROFILE_NAME_MAX + 1U,
                  message->payload.config.profile_names[profile]);
        settings->profile_armed_masks[profile] =
            message->payload.config.profile_armed_masks[profile];
    }
}

/* -------------------------------------------------------------------
 * Pull state machine
 *
 * One request at a time, asked for by the settings screen (manual), by
 * following (automatic), or both: a manual pull that arrives while an
 * automatic one is on its way rides along on its answer.
 * ---------------------------------------------------------------- */

static const char *TAG = "ats_wireless_config";

/* Long enough for a master that is busy running an area transaction, short
 * enough that a user staring at the button is told something went wrong. */
#define CONFIG_REQUEST_TIMEOUT_US INT64_C(8000000)
/* How often a following panel asks again. A change on the master reaches
 * the panel within this, and an answer costs a few hundred bytes. */
#define CONFIG_FOLLOW_INTERVAL_US INT64_C(30000000)

static struct {
    SemaphoreHandle_t lock;
    ats_wireless_config_status_t status;
    /* A manual request waiting to be sent. */
    bool queued;
    bool in_flight;
    /* Who the request in flight (or queued) answers to. */
    bool manual;
    bool automatic;
    /* Ask at the next opportunity instead of waiting for the interval:
     * a new session, or following just switched on. */
    bool follow_due;
    int64_t last_follow_us;
    int64_t sent_us;
    /* Heap, because it is only alive between an answer and the moment the
     * user adopts it, and 584 bytes of .bss for that is not worth it. */
    ats_wireless_message_t *received;
} s_config = {.follow_due = true};

static void config_lock(void)
{
    if (s_config.lock != NULL) {
        xSemaphoreTake(s_config.lock, portMAX_DELAY);
    }
}

static void config_unlock(void)
{
    if (s_config.lock != NULL) {
        xSemaphoreGive(s_config.lock);
    }
}

/* Caller holds the lock. */
static void discard_received(void)
{
    free(s_config.received);
    s_config.received = NULL;
}

/* Caller holds the lock. Checked on use rather than from a timer: nothing
 * else in this module runs periodically. */
static void expire_request(int64_t now_us)
{
    if (!s_config.in_flight
            || now_us - s_config.sent_us <= CONFIG_REQUEST_TIMEOUT_US) {
        return;
    }
    s_config.in_flight = false;
    s_config.automatic = false;
    if (s_config.manual) {
        s_config.manual = false;
        s_config.status = ATS_WIRELESS_CONFIG_FAILED;
    }
    ESP_LOGW(TAG, "no configuration answer from the master in time");
}

void ats_wireless_config_init(void)
{
    if (s_config.lock == NULL) {
        s_config.lock = xSemaphoreCreateMutex();
    }
}

bool ats_wireless_config_request(void)
{
    if (s_config.lock == NULL) {
        return false;
    }
    config_lock();
    const bool busy = s_config.manual;
    if (!busy) {
        discard_received();
        s_config.manual = true;
        s_config.status = ATS_WIRELESS_CONFIG_PENDING;
        /* An automatic request already on its way answers this one too. */
        s_config.queued = !s_config.in_flight;
    }
    config_unlock();
    return !busy;
}

ats_wireless_config_status_t ats_wireless_config_get_status(void)
{
    if (s_config.lock == NULL) {
        return ATS_WIRELESS_CONFIG_IDLE;
    }
    config_lock();
    expire_request(esp_timer_get_time());
    const ats_wireless_config_status_t status = s_config.status;
    config_unlock();
    return status;
}

const char *ats_wireless_config_status_text(
    ats_wireless_config_status_t status)
{
    switch (status) {
    case ATS_WIRELESS_CONFIG_PENDING: return "Ophalen van hoofdpaneel...";
    case ATS_WIRELESS_CONFIG_READY:   return "Opgehaald";
    case ATS_WIRELESS_CONFIG_FAILED:  return "Hoofdpaneel antwoordt niet";
    case ATS_WIRELESS_CONFIG_IDLE:
    default:                          return "";
    }
}

bool ats_wireless_config_adopt(ats_mqtt_settings_t *settings, bool areas,
                               bool profiles)
{
    if (s_config.lock == NULL || settings == NULL) {
        return false;
    }
    config_lock();
    const bool available = s_config.received != NULL;
    if (available) {
        if (areas) {
            ats_wireless_config_apply_areas(s_config.received, settings);
        }
        if (profiles) {
            ats_wireless_config_apply_profiles(s_config.received, settings);
        }
    }
    config_unlock();
    return available;
}

void ats_wireless_config_forget(void)
{
    if (s_config.lock == NULL) {
        return;
    }
    config_lock();
    discard_received();
    s_config.status = ATS_WIRELESS_CONFIG_IDLE;
    config_unlock();
}

void ats_wireless_config_follow_now(void)
{
    if (s_config.lock == NULL) {
        return;
    }
    config_lock();
    s_config.follow_due = true;
    config_unlock();
}

bool ats_wireless_config_take_pending_request(void)
{
    if (s_config.lock == NULL) {
        return false;
    }
    const int64_t now = esp_timer_get_time();
    config_lock();
    expire_request(now);
    bool send = false;
    if (s_config.queued) {
        s_config.queued = false;
        send = true;
    } else if (!s_config.in_flight
               && (s_config.follow_due
                   || now - s_config.last_follow_us
                          >= CONFIG_FOLLOW_INTERVAL_US)) {
        s_config.follow_due = false;
        s_config.last_follow_us = now;
        if (ats_mqtt_follows_master()) {
            s_config.automatic = true;
            send = true;
        }
    }
    if (send) {
        s_config.in_flight = true;
        s_config.sent_us = now;
    }
    config_unlock();
    return send;
}

/* Runs on the slave session task, outside the lock. */
static void follow_master(const ats_wireless_message_t *message)
{
    ats_mqtt_settings_t *master = calloc(1, sizeof(*master));
    if (master == NULL) {
        ESP_LOGW(TAG, "no memory to follow the master's configuration");
        return;
    }
    ats_wireless_config_apply_areas(message, master);
    ats_wireless_config_apply_profiles(message, master);
    bool changed = false;
    const esp_err_t result = ats_mqtt_follow_master_config(master, &changed);
    free(master);
    if (result == ESP_OK) {
        if (changed) {
            ats_ui_config_followed();
        }
    } else if (result == ESP_ERR_INVALID_STATE
               || result == ESP_ERR_TIMEOUT) {
        /* Busy (alarm, operation, settings lock): ask again soon rather
         * than a full interval later. */
        config_lock();
        s_config.last_follow_us = esp_timer_get_time()
                                - CONFIG_FOLLOW_INTERVAL_US
                                + CONFIG_REQUEST_TIMEOUT_US;
        config_unlock();
    }
}

void ats_wireless_config_store(const ats_wireless_message_t *message)
{
    if (s_config.lock == NULL || message == NULL) {
        return;
    }
    config_lock();
    /* An unsolicited payload is dropped: the master never pushes, so one
     * arriving outside a request is not something to act on. */
    const bool follow = s_config.in_flight && s_config.automatic;
    if (s_config.in_flight && s_config.manual) {
        discard_received();
        s_config.received = malloc(sizeof(*s_config.received));
        if (s_config.received != NULL) {
            *s_config.received = *message;
            s_config.status = ATS_WIRELESS_CONFIG_READY;
        } else {
            s_config.status = ATS_WIRELESS_CONFIG_FAILED;
            ESP_LOGW(TAG, "no memory to keep the received configuration");
        }
        s_config.manual = false;
    }
    if (s_config.in_flight) {
        s_config.in_flight = false;
        s_config.automatic = false;
    }
    config_unlock();
    if (follow) {
        follow_master(message);
    }
}

void ats_wireless_config_link_lost(void)
{
    if (s_config.lock == NULL) {
        return;
    }
    config_lock();
    if (s_config.manual) {
        s_config.status = ATS_WIRELESS_CONFIG_FAILED;
    }
    s_config.queued = false;
    s_config.in_flight = false;
    s_config.manual = false;
    s_config.automatic = false;
    /* The next session starts with a pull, so a change made on the master
     * while the link was down is picked up straight away. */
    s_config.follow_due = true;
    config_unlock();
}
