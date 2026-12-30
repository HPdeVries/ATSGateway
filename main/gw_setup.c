#include "gw_setup.h"

#include <inttypes.h>
#include <stdatomic.h>
#include <stdio.h>

#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "ats_mqtt.h"
#include "gw_auth_store.h"

#define GW_SETUP_BOOT_GPIO        GPIO_NUM_0
#define GW_SETUP_TICK_MS          100U
/* The stop policy runs once a second, every tenth tick. */
#define GW_SETUP_TICKS_PER_CHECK  10U
/* Its own low-priority task, not an esp_timer callback: the Wi-Fi driver
 * runs its authentication and association timers on the shared esp_timer
 * task, and the NVS read and mutex wait below delayed them enough that
 * phones were dropped right after joining the setup AP. */
#define GW_SETUP_TASK_STACK       4096
#define GW_SETUP_TASK_PRIORITY    2
/* A station connection only counts once it has held this long, so the
 * setup page can still show the gateway's new address before the AP
 * goes away. */
#define GW_SETUP_STA_STABLE_US    (60LL * 1000000LL)

static const char *TAG = "gw_setup";

static _Atomic gw_setup_mode_t s_mode = GW_SETUP_OFF;
static void (*s_on_finished)(void);
/* Everything below is owned by the setup task once
 * gw_setup_start_if_needed() has started the timer. */
static char s_ssid[sizeof("ATS-Gateway-XXXX")];
/* Whether ats_mqtt has accepted our latest AP request (on or off). */
static bool s_ap_requested;
static int64_t s_started_us;
static uint32_t s_button_held_ms;
/* Set once a hold has triggered, so one long press triggers once. */
static bool s_button_handled;
static uint32_t s_tick;
/* When the station connection started; 0 while not connected. */
static int64_t s_sta_since_us;

static const char *mode_name(gw_setup_mode_t mode)
{
    switch (mode) {
    case GW_SETUP_FIRST_RUN: return "first run";
    case GW_SETUP_RECOVERY:  return "recovery";
    case GW_SETUP_OFF:
    default:                 return "off";
    }
}

/* The last two bytes of the station MAC, which also end the device id. */
static void build_ssid(void)
{
    uint8_t mac[6] = {0};
    if (esp_read_mac(mac, ESP_MAC_WIFI_STA) != ESP_OK) {
        ESP_LOGW(TAG, "could not read the Wi-Fi MAC");
    }
    snprintf(s_ssid, sizeof(s_ssid), "ATS-Gateway-%02X%02X", mac[4], mac[5]);
}

/* Retried from the tick until ats_mqtt has accepted the request. */
static void request_access_point(bool enabled)
{
    const esp_err_t result = ats_mqtt_set_access_point(enabled, s_ssid);
    if (result == ESP_OK) {
        s_ap_requested = enabled;
    } else {
        ESP_LOGW(TAG, "could not %s the setup access point (%s); retrying",
                 enabled ? "request" : "release", esp_err_to_name(result));
    }
}

/* Enters a mode with the AP on and restarts the 15-minute clock. */
static void enter_mode(gw_setup_mode_t mode)
{
    s_mode = mode;
    s_started_us = esp_timer_get_time();
    ESP_LOGW(TAG, "setup mode: %s; access point %s (open network, "
                  "http://192.168.4.1)", mode_name(mode), s_ssid);
    request_access_point(true);
}

static void poll_boot_button(void)
{
    if (gpio_get_level(GW_SETUP_BOOT_GPIO) != 0) {
        s_button_held_ms = 0;
        s_button_handled = false;
        return;
    }
    if (s_button_held_ms < UINT32_MAX - GW_SETUP_TICK_MS) {
        s_button_held_ms += GW_SETUP_TICK_MS;
    }
    if (s_button_handled || !gw_setup_policy_boot_button(s_button_held_ms)) {
        return;
    }
    s_button_handled = true;

    const gw_setup_mode_t wanted =
        gw_setup_policy_at_boot(gw_auth_store_has_password(), true);
    if (wanted == s_mode) {
        ESP_LOGI(TAG, "BOOT held; setup mode %s already active",
                 mode_name(wanted));
        return;
    }
    enter_mode(wanted);
}

static void check_stop(void)
{
    const gw_setup_mode_t mode = s_mode;
    if (mode == GW_SETUP_OFF) {
        if (s_ap_requested) {
            request_access_point(false);
        }
        return;
    }

    const int64_t now_us = esp_timer_get_time();
    const uint32_t elapsed_s =
        (uint32_t)((now_us - s_started_us) / 1000000);
    if (ats_mqtt_get_wifi_status() != ATS_WIFI_CONNECTED) {
        s_sta_since_us = 0;
    } else if (s_sta_since_us == 0) {
        s_sta_since_us = now_us;
    }
    const bool sta_connected = s_sta_since_us != 0
        && now_us - s_sta_since_us >= GW_SETUP_STA_STABLE_US;
    if (!gw_setup_policy_should_stop(mode, elapsed_s,
                                     gw_auth_store_has_password(),
                                     sta_connected)) {
        if (!s_ap_requested) {
            request_access_point(true);
        }
        return;
    }

    ESP_LOGW(TAG, "setup access point %s stopped after %" PRIu32 " s; "
                  "setup mode: off", s_ssid, elapsed_s);
    s_mode = GW_SETUP_OFF;
    request_access_point(false);
    if (s_on_finished != NULL) {
        void (*callback)(void) = s_on_finished;
        s_on_finished = NULL;
        callback();
    }
}

/* Every 100 ms on the setup task. */
static void setup_task(void *argument)
{
    (void)argument;
    TickType_t last_wake = xTaskGetTickCount();
    for (;;) {
        vTaskDelayUntil(&last_wake, pdMS_TO_TICKS(GW_SETUP_TICK_MS));
        poll_boot_button();
        if (++s_tick >= GW_SETUP_TICKS_PER_CHECK) {
            s_tick = 0;
            check_stop();
        }
    }
}

void gw_setup_start_if_needed(void)
{
    build_ssid();

    /* The 10k external pull-up keeps the pin high when released. */
    const gpio_config_t config = {
        .pin_bit_mask = 1ULL << GW_SETUP_BOOT_GPIO,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    const esp_err_t gpio_result = gpio_config(&config);
    if (gpio_result != ESP_OK) {
        ESP_LOGE(TAG, "BOOT button unavailable (%s); no recovery setup",
                 esp_err_to_name(gpio_result));
    }

    /* The button only counts while the app runs (see gw_setup.h), so boot
     * only knows about the password. */
    const gw_setup_mode_t mode =
        gw_setup_policy_at_boot(gw_auth_store_has_password(), false);
    if (mode != GW_SETUP_OFF) {
        enter_mode(mode);
    }

    if (xTaskCreate(setup_task, "gw_setup", GW_SETUP_TASK_STACK, NULL,
                    GW_SETUP_TASK_PRIORITY, NULL) != pdPASS) {
        /* No timeout and no recovery button, but a first-run AP stays
         * usable; a restart brings the normal policy back. */
        ESP_LOGE(TAG, "setup task unavailable; the access point cannot "
                      "time out and BOOT recovery is off");
    }
}

void gw_setup_on_finished(void (*callback)(void))
{
    s_on_finished = callback;
}

gw_setup_mode_t gw_setup_mode(void)
{
    return s_mode;
}

