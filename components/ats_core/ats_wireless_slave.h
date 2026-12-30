#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ats_pairing.h"
#include "ats_panel_state.h"
#include "ats_wireless_protocol.h"

#ifdef __cplusplus
extern "C" {
#endif

#define ATS_WIRELESS_SLAVE_HOST_CAPACITY 64U
#define ATS_WIRELESS_SLAVE_RECONNECT_MS 2000U

typedef enum {
    ATS_WIRELESS_SLAVE_OFFLINE = 0,
    ATS_WIRELESS_SLAVE_CONNECTING,
    ATS_WIRELESS_SLAVE_NEGOTIATING,
    ATS_WIRELESS_SLAVE_WAITING_SNAPSHOT,
    ATS_WIRELESS_SLAVE_ONLINE,
    ATS_WIRELESS_SLAVE_RESYNCING,
    ATS_WIRELESS_SLAVE_INCOMPATIBLE,
    ATS_WIRELESS_SLAVE_PROTOCOL_ERROR,
} ats_wireless_slave_status_t;

typedef enum {
    ATS_WIRELESS_SLAVE_ACTION_NONE = 0,
    ATS_WIRELESS_SLAVE_ACTION_SEND_PONG,
    ATS_WIRELESS_SLAVE_ACTION_SEND_RESYNC,
    /* The operating lease was granted; queued keys may be sent. */
    ATS_WIRELESS_SLAVE_ACTION_CONTROL_READY,
    /* The lease was denied, revoked or expired; drop every unsent key. */
    ATS_WIRELESS_SLAVE_ACTION_CONTROL_LOST,
    /* The master reported progress on the area intent this panel asked for. */
    ATS_WIRELESS_SLAVE_ACTION_AREA_PROGRESS,
    /* The configuration this panel pulled has arrived. */
    ATS_WIRELESS_SLAVE_ACTION_CONFIG_PAYLOAD,
    ATS_WIRELESS_SLAVE_ACTION_DISCONNECT,
} ats_wireless_slave_action_t;

/* Why the panel is not online. The status alone cannot say this: "offline"
 * covers a master that is switched off, one that is still running firmware
 * without the panel listener, and a pairing that is no longer valid. Those
 * need different words in front of a user. */
typedef enum {
    ATS_WIRELESS_SLAVE_REASON_NONE = 0,
    ATS_WIRELESS_SLAVE_REASON_NO_IDENTITY,
    ATS_WIRELESS_SLAVE_REASON_PINNED_CERT_INVALID,
    ATS_WIRELESS_SLAVE_REASON_MASTER_NOT_FOUND,
    ATS_WIRELESS_SLAVE_REASON_CONNECTION_REFUSED,
    ATS_WIRELESS_SLAVE_REASON_CERTIFICATE_MISMATCH,
    ATS_WIRELESS_SLAVE_REASON_INCOMPATIBLE,
    ATS_WIRELESS_SLAVE_REASON_PROTOCOL_ERROR,
} ats_wireless_slave_reason_t;

typedef enum {
    /* No lease; keys are only sent after CONTROL_GRANTED. */
    ATS_WIRELESS_SLAVE_CONTROL_NONE = 0,
    ATS_WIRELESS_SLAVE_CONTROL_REQUESTED,
    ATS_WIRELESS_SLAVE_CONTROL_HELD,
    ATS_WIRELESS_SLAVE_CONTROL_ELSEWHERE,
} ats_wireless_slave_control_t;

typedef struct {
    ats_wireless_slave_status_t status;
    ats_wireless_sequence_tracker_t sequence;
    ats_panel_state_t state;
    bool has_state;
    ats_wireless_slave_control_t control;
    uint8_t lease_id[ATS_WIRELESS_ID_SIZE];
    uint64_t lease_epoch;
    /* Strictly increasing per lease, so the master can answer a retransmitted
     * key with duplicate instead of sending it twice. */
    uint64_t last_action_id;
    ats_wireless_key_result_t last_key_result;
} ats_wireless_slave_session_t;

typedef void (*ats_wireless_slave_state_callback_t)(
    const ats_panel_state_t *state, void *context);
typedef void (*ats_wireless_slave_status_callback_t)(
    ats_wireless_slave_status_t status, const char *status_text,
    void *context);
typedef void (*ats_wireless_slave_control_callback_t)(
    ats_wireless_slave_control_t control, const char *control_text,
    void *context);

typedef struct {
    char device_id[ATS_PAIRING_DEVICE_ID_CAPACITY];
    char host[ATS_WIRELESS_SLAVE_HOST_CAPACITY];
    uint16_t port;
    char master_common_name[ATS_PAIRING_DEVICE_ID_CAPACITY];
    char master_certificate_pem[ATS_PAIRING_CERTIFICATE_PEM_CAPACITY];
    ats_wireless_slave_state_callback_t state_callback;
    ats_wireless_slave_status_callback_t status_callback;
    ats_wireless_slave_control_callback_t control_callback;
    void *callback_context;
} ats_wireless_slave_config_t;

bool ats_wireless_slave_config_valid(
    const ats_wireless_slave_config_t *config);
bool ats_wireless_slave_fingerprint_matches(
    const uint8_t expected[ATS_PAIRING_FINGERPRINT_SIZE],
    const uint8_t actual[ATS_PAIRING_FINGERPRINT_SIZE]);

typedef struct {
    ats_wireless_slave_status_t status;
    ats_wireless_slave_control_t control;
    ats_wireless_slave_reason_t reason;
    /* Sessions that reached the pinned master, and attempts that did not. */
    uint32_t connects;
    uint32_t connect_failures;
    uint32_t resyncs;
    /* Monotonic milliseconds since boot; zero while not connected. */
    uint64_t connected_since_ms;
} ats_wireless_slave_stats_t;

const char *ats_wireless_slave_status_text(
    ats_wireless_slave_status_t status);
const char *ats_wireless_slave_control_text(
    ats_wireless_slave_control_t control);
/** One sentence a user can act on, not a protocol code. */
const char *ats_wireless_slave_reason_text(
    ats_wireless_slave_reason_t reason);
void ats_wireless_slave_session_init(ats_wireless_slave_session_t *session);
void ats_wireless_slave_session_reconnect(
    ats_wireless_slave_session_t *session);
ats_wireless_slave_action_t ats_wireless_slave_session_handle(
    ats_wireless_slave_session_t *session,
    const ats_wireless_message_t *message, uint64_t *pong_nonce);

/**
 * Create the module's lock, so that a panel name can be queued before the
 * panel has ever connected. ats_wireless_slave_start() also creates it, but
 * it runs on the wireless link task, which does not exist until Wi-Fi is up,
 * while the panel submits its own name from the MQTT task's very first
 * reconfigure(). Without this that first submit finds no lock and is
 * dropped, and the master then keeps the name the pairing handshake gave it
 * until the next settings save. Call once from app_main, before
 * ats_mqtt_init().
 */
bool ats_wireless_slave_init(void);

bool ats_wireless_slave_start(const ats_wireless_slave_config_t *config);
void ats_wireless_slave_stop(void);

/**
 * True once the slave task has actually exited after a stop, not merely
 * been told to. ats_wireless_slave_stop() only shuts the socket down; the
 * task still has to unwind and release its own ~10 KB internal-RAM stack
 * before it deletes itself. A caller that needs that memory back -- OTA's
 * own TLS download, notably -- has to wait for this rather than for the
 * stop call to return.
 */
bool ats_wireless_slave_is_idle(void);

bool ats_wireless_slave_is_connected(void);
ats_wireless_slave_status_t ats_wireless_slave_get_status(void);
ats_wireless_slave_control_t ats_wireless_slave_get_control(void);
void ats_wireless_slave_get_stats(ats_wireless_slave_stats_t *stats);

/**
 * Offer one local key press for delivery to the master. The key is only put
 * on a bounded outbound queue; the session task requests the operating lease
 * when needed and sends the key over the existing TLS connection. Unsent keys
 * are dropped when the lease or the connection is lost, so a reconnect never
 * replays them.
 * Returns false when the panel is not connected or the queue is full.
 */
bool ats_wireless_slave_submit_key(uint8_t key_code);

/**
 * Ask the master to bring every area in scope_mask to the state
 * desired_armed_mask describes. The intent travels, never the steps: the
 * master owns the real area states and diffs against them itself, so this
 * panel cannot aim at the wrong areas from a slightly stale mirror.
 * profile_1based labels the progress that comes back, or 0 for one area.
 * Returns false when the panel is not connected or a request is still open.
 */
bool ats_wireless_slave_submit_area_intent(uint16_t scope_mask,
                                           uint16_t desired_armed_mask,
                                           const char *code,
                                           uint8_t profile_1based);

/**
 * Note that this panel's display name changed, so the master hears about it
 * without waiting for the next session. The name itself is not passed and
 * not stored: the session task reads it from the settings when it sends it,
 * and states it once on every session regardless. That is the whole point --
 * a name held in a queue has to survive a settings save tearing the link
 * down and building it back up, and every time it did not, the master kept
 * the name the panel was paired under until it was rebooted. A name that is
 * restated on every connection cannot go stale.
 */
void ats_wireless_slave_name_changed(void);

#ifdef __cplusplus
}
#endif
