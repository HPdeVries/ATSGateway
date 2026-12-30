#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ats_pairing.h"
#include "ats_wireless_slave.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Lifecycle of the panel-to-panel connection. Discovery and pairing only
 * establish who may talk to whom; this module is what actually runs the TLS
 * listener on the wired panel and the TLS client on a wireless secondary,
 * and it keeps that tied to the network state the MQTT task already tracks. */

typedef struct {
    bool master;
    char device_id[ATS_PAIRING_DEVICE_ID_CAPACITY];
} ats_wireless_link_config_t;

typedef enum {
    ATS_WIRELESS_LINK_DISABLED = 0,
    /* Wireless secondary without a paired master, or master without peers. */
    ATS_WIRELESS_LINK_NOT_PAIRED,
    /* Paired, but the master has not been seen on the network yet. */
    ATS_WIRELESS_LINK_SEARCHING,
    ATS_WIRELESS_LINK_STARTING,
    ATS_WIRELESS_LINK_RUNNING,
} ats_wireless_link_state_t;

typedef struct {
    bool master;
    ats_wireless_link_state_t state;
    /* Which master this panel is paired to, also while it cannot be reached,
     * so the network screen can name it instead of saying "offline". */
    char master_device_id[ATS_PAIRING_DEVICE_ID_CAPACITY];
    char master_name[ATS_PAIRING_NAME_CAPACITY];
    char host[ATS_WIRELESS_SLAVE_HOST_CAPACITY];
    uint16_t port;
    bool host_resolved;
    /* Meaningful on a wireless secondary. */
    ats_wireless_slave_stats_t slave;
    /* Meaningful on the wired master. */
    size_t paired_peers;
    size_t connected_peers;
} ats_wireless_link_status_t;

typedef struct {
    char device_id[ATS_PAIRING_DEVICE_ID_CAPACITY];
    char name[ATS_PAIRING_NAME_CAPACITY];
    bool connected;
    bool holds_lease;
    uint64_t connected_since_ms;
} ats_wireless_link_peer_t;

/**
 * Aggregated link status for the UI. Reads cached data only: no NVS and no
 * network access, so it is safe to call from the LVGL task.
 */
void ats_wireless_link_get_status(ats_wireless_link_status_t *status);

/**
 * Paired wireless panels and whether each one is connected right now. Only
 * meaningful on the master. Returns how many entries were written.
 */
size_t ats_wireless_link_get_peers(ats_wireless_link_peer_t *peers,
                                   size_t capacity);

bool ats_wireless_link_configure(const ats_wireless_link_config_t *config);
void ats_wireless_link_set_network_available(bool available);

/**
 * True once the master listener, every peer session, and the slave task have
 * all actually exited, not merely been told to. Setting network availability
 * to false only shuts sockets down; each of those tasks still has to unwind
 * and release its own ~10 KB internal-RAM stack before it deletes itself.
 * OTA's own TLS download competes for that same memory, so it waits for this
 * rather than for ats_wireless_link_set_network_available() to return.
 */
bool ats_wireless_link_is_idle(void);

/**
 * Re-evaluate whether there is anything to connect. The link releases its
 * task while no panel is paired, so pairing has to say when that changed.
 */
void ats_wireless_link_refresh(void);

/**
 * Re-read the paired panels' names from NVS now, rather than on the link
 * task's next ten-second sweep. A panel reports its name on the session
 * task, and that copy is what the settings screen and the wireless/panels
 * MQTT topic read; without this a rename that has already arrived and been
 * stored sits invisible for up to ten seconds.
 */
void ats_wireless_link_refresh_peer_names(void);

/* Why the link is standing down. Two callers pause it for unrelated reasons
 * and a plain flag let either one resume what the other had paused. Each
 * holds its own bit and the link stays down until every bit is clear. */
typedef enum {
    /* A wireless secondary that is being paired to a different master still
     * holds its previous pairing, and its reconnect loop would otherwise
     * open a second TLS session next to the pairing one: two 16 kB record
     * buffers, competing sockets and a stale master in the log. */
    ATS_WIRELESS_LINK_PAUSE_PAIRING = 1U << 0,
    /* An OTA worker's task stack has to come out of internal RAM, and a
     * connected panel's TLS session is holding a block of about that size.
     * Freeing it is the only way the update check can start at all. */
    ATS_WIRELESS_LINK_PAUSE_UPDATE = 1U << 1,
} ats_wireless_link_pause_reason_t;

/**
 * Stand the link down, or let it come back. Idempotent per reason: setting a
 * bit that is already set changes nothing, and the link only resumes once
 * the last reason clears.
 */
void ats_wireless_link_set_paused(ats_wireless_link_pause_reason_t reason,
                                  bool paused);

/** Coarse lifecycle state for the network tab; never a per-peer detail. */
ats_wireless_link_state_t ats_wireless_link_get_state(void);
const char *ats_wireless_link_state_text(ats_wireless_link_state_t state);

/** Connection and operating state of a wireless secondary panel. */
ats_wireless_slave_status_t ats_wireless_link_get_slave_status(void);
ats_wireless_slave_control_t ats_wireless_link_get_slave_control(void);

#ifdef __cplusplus
}
#endif
