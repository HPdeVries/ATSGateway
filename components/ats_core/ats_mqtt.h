#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ats_hostname.h"
#include "ats_panel_role.h"
#include "ats_panel_state.h"
#include "esp_err.h"

#define ATS_MQTT_WIFI_SSID_MAX          32
#define ATS_MQTT_WIFI_PASSWORD_MAX      64
#define ATS_MQTT_HOST_MAX               127
#define ATS_MQTT_USERNAME_MAX           63
#define ATS_MQTT_PASSWORD_MAX           127
#define ATS_MQTT_TOPIC_PREFIX_MAX       63
#define ATS_MQTT_DEVICE_NAME_MAX        63
/* An operator message as shown in the panel popup. Long enough for a
 * couple of sentences, short enough to fit without scrolling. */
#define ATS_MQTT_MESSAGE_MAX            240
#define ATS_MQTT_DISCOVERY_PREFIX_MAX   31
#define ATS_MQTT_DEVICE_ID_MAX          31
#define ATS_MQTT_AREA_COUNT             16
/* Areas the panel accepts as a single digit (areas 1-9); higher areas
 * require two digits. */
#define ATS_SINGLE_DIGIT_AREA_MASK      0x01FFU
#define ATS_MQTT_AREA_NAME_MAX          12
#define ATS_MQTT_PROFILE_COUNT_MAX      8
#define ATS_MQTT_PROFILE_NAME_MAX       16

typedef struct {
    ats_panel_role_t role;
    bool enabled;
    bool control_enabled;
    /* Raw keys over MQTT (<base>/keypad/command); needs control_enabled. */
    bool keypad_mqtt_enabled;
    /* Send ENTER right behind every area number when arming or disarming.
     * On by default; switch off for a panel that acts on the number alone. */
    bool area_enter_enabled;
    bool named_areas_only;
    bool screensaver_clock_enabled;
    bool keypad_beep_enabled;
    /* Show the touch keypad on the home screen. Switching it off leaves the
     * areas and profiles screen as the only way to operate this panel, which
     * is how a wireless panel is kept away from the alarm panel's menus. */
    bool keypad_enabled;
    /* Wired panels only. Never transmit on RS485: panel_id names the RAS
     * address to listen to instead of respond as. The touch keypad and the
     * areas/profiles screen are inaccessible (HOME still works), and control
     * over MQTT is forced off along with it. A saved change takes effect
     * after reboot, like panel_id and role. */
    bool bus_monitor_mode;
    /* Wireless panels only. Keep the area names, or the profiles, equal to
     * the master's: the panel pulls them on every connection and every
     * 30 s, and saves whatever changed. The editors for a followed half are
     * read-only on the settings screen. */
    bool follow_master_areas;
    bool follow_master_profiles;
    uint8_t panel_id;
    uint8_t display_brightness_percent;
    uint8_t screensaver_brightness_percent;
    uint16_t screen_timeout_seconds;
    char wifi_ssid[ATS_MQTT_WIFI_SSID_MAX + 1];
    char wifi_password[ATS_MQTT_WIFI_PASSWORD_MAX + 1];
    char mqtt_host[ATS_MQTT_HOST_MAX + 1];
    uint16_t mqtt_port;
    char mqtt_username[ATS_MQTT_USERNAME_MAX + 1];
    char mqtt_password[ATS_MQTT_PASSWORD_MAX + 1];
    char topic_prefix[ATS_MQTT_TOPIC_PREFIX_MAX + 1];
    char device_name[ATS_MQTT_DEVICE_NAME_MAX + 1];
    /* DHCP/mDNS hostname; empty = automatic (ats-<mac>), see ats_hostname.h */
    char hostname[ATS_HOSTNAME_MAX + 1];
    char discovery_prefix[ATS_MQTT_DISCOVERY_PREFIX_MAX + 1];
    char area_names[ATS_MQTT_AREA_COUNT][ATS_MQTT_AREA_NAME_MAX + 1];
    char profile_names[ATS_MQTT_PROFILE_COUNT_MAX]
                      [ATS_MQTT_PROFILE_NAME_MAX + 1];
    uint16_t profile_armed_masks[ATS_MQTT_PROFILE_COUNT_MAX];
} ats_mqtt_settings_t;

typedef enum {
    ATS_MQTT_STATUS_DISABLED,
    ATS_MQTT_STATUS_INCOMPLETE,
    ATS_MQTT_STATUS_WIFI_CONNECTING,
    ATS_MQTT_STATUS_WIFI_CONNECTED,
    ATS_MQTT_STATUS_MQTT_CONNECTING,
    ATS_MQTT_STATUS_ONLINE,
    ATS_MQTT_STATUS_ERROR,
} ats_mqtt_connection_status_t;

typedef enum {
    ATS_WIFI_NOT_CONFIGURED,
    ATS_WIFI_CONNECTING,
    ATS_WIFI_CONNECTED,
    ATS_WIFI_ERROR,
} ats_wifi_status_t;

typedef enum {
    AREA_RESULT_READY,
    AREA_RESULT_BUSY,
    AREA_RESULT_SUCCESS,
    AREA_RESULT_WRONG_CODE,
    AREA_RESULT_TIMEOUT,
    AREA_RESULT_REJECTED,
    AREA_RESULT_CONTROL_OFF,
    AREA_RESULT_INVALID,
    AREA_RESULT_KEYPAD_BUSY,
    AREA_RESULT_NO_STATUS,
    AREA_RESULT_ALARM_BLOCKED,
    AREA_RESULT_STOPPED,
    /* A wireless secondary has no RS485 bus of its own. Its keypad reaches the
     * alarm panel through the master, but an area or profile run is a staged
     * transaction that is not carried over the link. */
    AREA_RESULT_NO_BUS,
} ats_area_control_result_t;

/** Load persistent settings and start the non-blocking network/MQTT task. */
esp_err_t ats_mqtt_init(void);

/**
 * Return a snapshot of the settings shown by the local settings screen.
 * Falls back to the built-in defaults when the settings lock is not free
 * within 100 ms, so it must not feed a read-modify-write save: use
 * ats_mqtt_try_get_settings() for that.
 */
void ats_mqtt_get_settings(ats_mqtt_settings_t *settings);

/**
 * Like ats_mqtt_get_settings(), but never substitutes defaults. Returns
 * ESP_OK with a copy of the saved settings, ESP_ERR_TIMEOUT when the settings
 * lock is not free within 100 ms, ESP_ERR_INVALID_STATE before
 * ats_mqtt_init() or ESP_ERR_INVALID_ARG for NULL. *settings is left
 * untouched on any error.
 */
esp_err_t ats_mqtt_try_get_settings(ats_mqtt_settings_t *settings);

/**
 * Copy this panel's own display name. Narrow on purpose: the wireless
 * session task needs the name and nothing else, and a whole settings record
 * is far too much for that task's stack. Reads the saved copy, so it is
 * already the new name the moment a save is accepted.
 * Returns false when the name is not available.
 */
bool ats_mqtt_get_device_name(char *name, size_t capacity);

/** The hostname in use (configured or automatic); empty before init. */
void ats_mqtt_get_hostname(char *hostname, size_t capacity);

/**
 * Validate and queue settings for persistence and reconnect. Passwords are
 * never logged. error_text may be NULL.
 */
esp_err_t ats_mqtt_save_settings(const ats_mqtt_settings_t *settings,
                                 char *error_text, size_t error_capacity);

/** Current connection state for the local settings screen. */
ats_mqtt_connection_status_t ats_mqtt_get_connection_status(void);
const char *ats_mqtt_connection_status_text(
    ats_mqtt_connection_status_t status);

/** Wifi is independent from MQTT and starts whenever an SSID is configured
 * or the access point is enabled. */
ats_wifi_status_t ats_mqtt_get_wifi_status(void);

/** Current station RSSI in dBm, or INT16_MIN when it is unavailable. */
int16_t ats_mqtt_get_wifi_rssi(void);

/** True after this boot has obtained valid wall-clock time through SNTP. */
bool ats_mqtt_time_is_synchronized(void);

/** Stable hardware-derived MQTT/Home Assistant identifier. */
const char *ats_mqtt_get_device_id(void);

/** RAS panel address loaded at boot; a saved change takes effect after reboot. */
uint8_t ats_mqtt_get_panel_id(void);
/** RS485 listen-only mode loaded at boot; a saved change takes effect after
 * reboot, like the panel id. True means this wired panel must never
 * transmit on the bus. */
bool ats_mqtt_get_bus_monitor_mode(void);
bool ats_mqtt_panel_reboot_required(void);

/** False during a confirmed alarm or an active area/profile/PIN
 * transaction: the moment not to switch the panel's role. */
bool ats_mqtt_panel_operation_idle(void);

/** True when the saved settings follow the master for areas or profiles. */
bool ats_mqtt_follows_master(void);

/**
 * Take over the halves the saved settings follow (area names, profiles)
 * from master, and save them when they differ. Only those fields change, so
 * an edit saved meanwhile on the settings screen is never overwritten.
 * *changed tells whether anything was saved. ESP_ERR_INVALID_STATE while
 * an alarm or an operation is running; the caller retries later.
 */
esp_err_t ats_mqtt_follow_master_config(const ats_mqtt_settings_t *master,
                                        bool *changed);

/**
 * Enable or disable an open access point (gateway setup; the panel never
 * calls this). With a station SSID configured Wi-Fi runs as APSTA and the AP
 * follows the station's channel; without one Wi-Fi runs as AP alone.
 * Disabling returns to plain STA without dropping the station connection,
 * or stops Wi-Fi when no SSID is configured. ssid is 1-32 characters and
 * ignored when disabling. Safe from any task: the request is applied
 * asynchronously by the MQTT task, which owns the Wi-Fi driver, and it
 * survives settings saves. ESP_ERR_TIMEOUT means the request was recorded
 * but could not be queued; call again to retry.
 */
esp_err_t ats_mqtt_set_access_point(bool enabled, const char *ssid);

/** Queue a reboot after all earlier settings writes have completed. */
esp_err_t ats_mqtt_request_reboot(void);

/**
 * Consume the latest canonical ATS alarm state without waiting. The most
 * recent update replaces an older queued update.
 */
void ats_mqtt_update_alarm_status(const ats_panel_state_t *state);

/** Report the captured keypad reset/rejection control to the active command. */
void ats_mqtt_report_keypad_rejection(void);

/** Report a captured rejection after ATS Touch submitted an area number. */
void ats_mqtt_report_area_selection_rejection(void);

/**
 * Start a local area arm/disarm action. area_number 1..16 targets one area;
 * area_number 0 is the ATS "all areas" target for arm or disarm.
 */
esp_err_t ats_mqtt_start_local_area_control(uint8_t area_number, bool arm,
                                            const char *code,
                                            size_t code_length);

/**
 * Start one local profile batch for areas 1..9. Each set bit maps to the
 * corresponding one-based area and all targets use the same arm action.
 */
esp_err_t ats_mqtt_start_local_area_batch(uint16_t area_mask, bool arm,
                                          const char *code,
                                          size_t code_length);

/** Latest local/MQTT result for one 1-based area. */
ats_area_control_result_t ats_mqtt_get_area_control_result(
    uint8_t area_number);

/**
 * Start one local (touch-initiated) profile run. The code is copied into the
 * operation and cleared on completion or the first error. Local control does
 * not require the MQTT control switch.
 */
esp_err_t ats_mqtt_start_local_profile(uint8_t profile, const char *code,
                                       size_t code_length);

/**
 * Stop a running local profile after its current step. Steps already handed
 * to the RAS key queue always finish, so the panel is never left on a half
 * entered keypad sequence.
 */
void ats_mqtt_cancel_local_profile(void);

/**
 * Run an area intent that a wireless panel asked for: bring every area in
 * scope_mask to the state desired_armed_mask describes. The intent is the
 * end state, never the steps, so this panel diffs against the area status it
 * owns at the moment it acts rather than against the requester's mirror.
 * Progress is readable through ats_mqtt_get_profile_progress().
 */
esp_err_t ats_mqtt_start_area_intent(uint16_t scope_mask,
                                     uint16_t desired_armed_mask,
                                     const char *code, size_t code_length);

typedef struct {
    bool     active;
    uint8_t  profile;              /* 1-based; 0 when nothing has run yet */
    uint8_t  operations_total;
    uint8_t  operations_completed;
    uint8_t  current_area;         /* 1..16, or 0 for a multi-area batch */
    uint8_t  current_batch_count;
    bool     arm;
    ats_area_control_result_t result;  /* meaningful once active is false */
    uint8_t  detail_area;          /* area explaining result, 0 if none */
} ats_mqtt_profile_progress_t;

/**
 * Snapshot of the running or last finished profile run, for the local UI.
 * Returns false when the snapshot could not be taken; the caller keeps its
 * previous copy rather than rendering a torn read.
 */
bool ats_mqtt_get_profile_progress(ats_mqtt_profile_progress_t *out);

/**
 * Adopt progress the master reported for an area intent this panel asked for.
 * Writes the same state a local run would, so the area popup and the tiles
 * behave identically whether the work happened here or over the link.
 * profile_1based is 0 for a single-area action.
 */
void ats_mqtt_apply_remote_progress(
    uint8_t profile_1based, uint16_t scope_mask,
    const ats_mqtt_profile_progress_t *progress);

/** Combined result for a currently selected group of areas. */
ats_area_control_result_t ats_mqtt_get_area_batch_result(uint16_t area_mask);

const char *ats_mqtt_area_control_result_text(
    ats_area_control_result_t result);
