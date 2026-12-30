#pragma once

/* Area and profile configuration carried between panels.
 *
 * Area names describe physical reality: area 2 is the garage whichever panel
 * you stand at, so a difference is always a fault -- and an invisible one,
 * because a tile pointing at the wrong area looks exactly like a tile
 * pointing at the right one. The area revision below exists to make that
 * difference visible.
 *
 * Profiles are deliberately per-panel (different profiles in different
 * places), so they are copied on request and never compared. */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ats_mqtt.h"
#include "ats_wireless_protocol.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Fill a CONFIG_PAYLOAD message from this panel's settings. */
void ats_wireless_config_to_message(const ats_mqtt_settings_t *settings,
                                    ats_wireless_message_t *message);

/**
 * Copy the area names out of a received payload into settings. Profiles are
 * left untouched; the two halves are adopted separately on purpose.
 */
void ats_wireless_config_apply_areas(const ats_wireless_message_t *message,
                                     ats_mqtt_settings_t *settings);

/** Copy the profile names and masks out of a received payload. */
void ats_wireless_config_apply_profiles(const ats_wireless_message_t *message,
                                        ats_mqtt_settings_t *settings);

/* ------------------------------------------------------------------
 * Pulling configuration from the master (wireless panels only).
 *
 * Asynchronous: the request is queued here, the slave session task sends it
 * between reads, and the answer lands back here. The settings screen starts
 * a pull and then polls the status, so the LVGL task never waits on the
 * network.
 * --------------------------------------------------------------- */

typedef enum {
    ATS_WIRELESS_CONFIG_IDLE = 0,
    ATS_WIRELESS_CONFIG_PENDING,
    ATS_WIRELESS_CONFIG_READY,
    /* No answer in time, or the link went down while waiting. */
    ATS_WIRELESS_CONFIG_FAILED,
} ats_wireless_config_status_t;

/** Create the lock. Call once at start-up, before any panel role runs. */
void ats_wireless_config_init(void);

/** Queue a pull. Returns false when one is already on its way. */
bool ats_wireless_config_request(void);

ats_wireless_config_status_t ats_wireless_config_get_status(void);

/** One sentence for the settings screen. */
const char *ats_wireless_config_status_text(
    ats_wireless_config_status_t status);

/**
 * Copy the halves the user asked for out of the received payload into
 * settings. The caller saves them; nothing is written to NVS here.
 * Returns false when no payload has arrived.
 */
bool ats_wireless_config_adopt(ats_mqtt_settings_t *settings, bool areas,
                               bool profiles);

/** Drop any received payload and return to idle. */
void ats_wireless_config_forget(void);

/**
 * Pull at the next opportunity when the saved settings follow the master,
 * instead of waiting for the periodic pull. Called after a settings save.
 */
void ats_wireless_config_follow_now(void);

/* -------- called by the slave session task, not by the UI -------- */

/**
 * True when a CONFIG_REQUEST should go out now: a queued manual pull, or,
 * when following the master, a new session or 30 s since the last pull.
 * An answer to an automatic pull is saved straight away (only the followed
 * halves) and announced through ats_ui_config_followed().
 */
bool ats_wireless_config_take_pending_request(void);

/** Hand a received CONFIG_PAYLOAD over. */
void ats_wireless_config_store(const ats_wireless_message_t *message);

/** The link went down: fail a request that is still waiting. */
void ats_wireless_config_link_lost(void);

#ifdef __cplusplus
}
#endif
