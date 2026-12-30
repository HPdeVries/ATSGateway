#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ats_pairing.h"
#include "ats_panel_state.h"

#ifdef __cplusplus
extern "C" {
#endif

#define ATS_WIRELESS_MASTER_DEFAULT_PORT 4477U
#define ATS_WIRELESS_MASTER_MAX_CONNECTIONS 4U

typedef enum {
    ATS_WIRELESS_PEER_AUTHORIZED = 0,
    ATS_WIRELESS_PEER_UNKNOWN,
    ATS_WIRELESS_PEER_DISABLED,
    ATS_WIRELESS_PEER_REVOKED,
    ATS_WIRELESS_PEER_ID_MISMATCH,
} ats_wireless_peer_auth_result_t;

typedef struct {
    char device_id[ATS_PAIRING_DEVICE_ID_CAPACITY];
    uint16_t port;
} ats_wireless_master_config_t;

ats_wireless_peer_auth_result_t ats_wireless_master_authorize_peer(
    const ats_pairing_peer_t *peers, size_t peer_count,
    const uint8_t fingerprint[ATS_PAIRING_FINGERPRINT_SIZE],
    const char *hello_device_id, size_t *peer_index);

bool ats_wireless_master_build_truststore(
    const ats_pairing_peer_t *peers, size_t peer_count,
    char *output, size_t capacity, size_t *output_length);

typedef struct {
    char device_id[ATS_PAIRING_DEVICE_ID_CAPACITY];
    /* Monotonic milliseconds since boot at which the session was accepted. */
    uint64_t connected_since_ms;
} ats_wireless_master_session_info_t;

/** Wireless panels with an authenticated session right now. */
size_t ats_wireless_master_connected_peers(void);

/**
 * Snapshot of the live sessions, for the network screen. Returns how many
 * entries were written, at most ATS_WIRELESS_MASTER_MAX_CONNECTIONS.
 */
size_t ats_wireless_master_get_sessions(
    ats_wireless_master_session_info_t *sessions, size_t capacity);

bool ats_wireless_master_start(const ats_wireless_master_config_t *config);
void ats_wireless_master_stop(void);

/**
 * True once the listener and every peer session task have actually exited
 * after a stop, not merely been told to. ats_wireless_master_stop() only
 * signals the sockets closed; the listener task still has to drain each
 * session's ~10 KB internal-RAM stack before it deletes itself. A caller
 * that needs that memory back -- OTA's own TLS download, notably -- has to
 * wait for this rather than for the stop call to return.
 */
bool ats_wireless_master_is_idle(void);

void ats_wireless_master_reload_truststore(void);
ats_pairing_status_t ats_wireless_master_revoke_peer(const char *device_id);
bool ats_wireless_master_publish_state(const ats_panel_state_t *state);

#ifdef __cplusplus
}
#endif
