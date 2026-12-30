#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ats_pairing.h"
#include "ats_wireless_protocol.h"

#ifdef __cplusplus
extern "C" {
#endif

/* One global operating lease guards the single logical RAS keypad. Local
 * keys, a wireless secondary panel and the MQTT area/profile automation are
 * the three sources that compete for it; the lease exists so the alarm panel
 * never sees two of them interleaved on the same keypad. */

#define ATS_INPUT_LEASE_TIMEOUT_MS 30000U
/* A local key is a single action, not a session. Holding the keypad for the
 * full lease time after one press would block an area or profile run for half
 * a minute, which is a behaviour change nobody asked for; a few seconds is
 * enough to cover someone typing a code. */
#define ATS_INPUT_LOCAL_LEASE_TIMEOUT_MS 5000U
/* An area/profile run ends through its own bounded timeout, which is
 * also 30 s. The lease it holds therefore needs headroom, so the
 * arbiter can never pull the keypad out from under a run that is still
 * inside that timeout, while a lost release still cannot leak forever. */
#define ATS_INPUT_AUTOMATION_LEASE_TIMEOUT_MS 60000U

typedef enum {
    ATS_INPUT_SOURCE_NONE = 0,
    ATS_INPUT_SOURCE_LOCAL,
    ATS_INPUT_SOURCE_SLAVE,
    ATS_INPUT_SOURCE_AUTOMATION,
} ats_input_source_t;

typedef enum {
    ATS_INPUT_LEASE_FREE = 0,
    ATS_INPUT_LEASE_OWNED_BY_MASTER,
    ATS_INPUT_LEASE_OWNED_BY_SLAVE,
    ATS_INPUT_LEASE_OWNED_BY_AUTOMATION,
} ats_input_lease_state_t;

typedef enum {
    ATS_INPUT_ARBITER_GRANTED = 0,
    /* Another source holds the lease. */
    ATS_INPUT_ARBITER_BUSY,
    /* The lease is held by an automation run that must not be interrupted. */
    ATS_INPUT_ARBITER_BLOCKED,
    /* The presented lease id or epoch belongs to a lease that has ended. */
    ATS_INPUT_ARBITER_EXPIRED,
    /* This action id was already accepted for the current lease. */
    ATS_INPUT_ARBITER_DUPLICATE,
    /* Malformed request, unknown source or unusable arguments. */
    ATS_INPUT_ARBITER_REJECTED,
} ats_input_arbiter_result_t;

typedef struct {
    uint8_t lease_id[ATS_WIRELESS_ID_SIZE];
    uint64_t epoch;
    uint32_t duration_ms;
} ats_input_lease_grant_t;

typedef struct {
    ats_input_lease_state_t state;
    ats_input_source_t source;
    char device_id[ATS_PAIRING_DEVICE_ID_CAPACITY];
    uint8_t lease_id[ATS_WIRELESS_ID_SIZE];
    uint64_t epoch;
    uint64_t deadline_ms;
    /* Highest action id already accepted for the current lease, so a
     * retransmitted KEY_ACTION is answered as a duplicate instead of being
     * queued a second time. */
    uint64_t highest_action_id;
    bool has_action_id;
} ats_input_arbiter_t;

/* ---------------------------------------------------------------------
 * Portable core. Every function takes the caller's monotonic millisecond
 * clock so the state machine stays host-testable.
 * ------------------------------------------------------------------ */

void ats_input_arbiter_reset(ats_input_arbiter_t *arbiter);

const char *ats_input_arbiter_state_text(ats_input_lease_state_t state);

/**
 * Acquire the lease for one source. A local key always wins: it preempts a
 * wireless secondary immediately, which is the invariant that the master's
 * user can never be locked out by a slave. An automation run is not preempted,
 * because its partially entered PIN must finish or time out first.
 * lease_id supplies the caller's random bytes for a newly granted lease.
 */
ats_input_arbiter_result_t ats_input_arbiter_acquire(
    ats_input_arbiter_t *arbiter, ats_input_source_t source,
    const char *device_id, const uint8_t lease_id[ATS_WIRELESS_ID_SIZE],
    uint64_t now_ms, ats_input_lease_grant_t *grant);

/**
 * Authorize one key from a source that already holds the lease. Slave keys
 * must present the lease id and epoch they were granted. Returns GRANTED when
 * the key may be queued; the action id is only recorded on GRANTED.
 */
ats_input_arbiter_result_t ats_input_arbiter_authorize_key(
    ats_input_arbiter_t *arbiter, ats_input_source_t source,
    const char *device_id, const uint8_t lease_id[ATS_WIRELESS_ID_SIZE],
    uint64_t epoch, uint64_t action_id, uint64_t now_ms);

/** Voluntarily give up a lease. A stale lease id or epoch changes nothing. */
bool ats_input_arbiter_release(
    ats_input_arbiter_t *arbiter, ats_input_source_t source,
    const char *device_id, const uint8_t lease_id[ATS_WIRELESS_ID_SIZE],
    uint64_t epoch);

/**
 * Drop the lease of one wireless peer, for instance when its session ends.
 * Returns true when that peer actually held the lease.
 */
bool ats_input_arbiter_drop_peer(ats_input_arbiter_t *arbiter,
                                 const char *device_id);

/** Release a lease whose inactivity timeout has passed. */
bool ats_input_arbiter_expire(ats_input_arbiter_t *arbiter, uint64_t now_ms);

/* ---------------------------------------------------------------------
 * Process-wide singleton used by the firmware. All calls are safe from any
 * task; the wireless master, the local UI and the MQTT bridge share one lease.
 * ------------------------------------------------------------------ */

void ats_input_arbiter_init(void);

/** Take the lease for a local touch key, preempting a wireless secondary. */
bool ats_input_arbiter_local_acquire(void);

/**
 * Take control back from a wireless panel by an explicit choice rather than
 * by pressing a key. Sends nothing to the alarm panel, and holds the keypad
 * for a full lease rather than the few seconds a stray key press earns, so
 * the panel it was taken from cannot quietly reclaim it a moment later.
 */
bool ats_input_arbiter_take_control(void);

/** Take and release the lease around an MQTT area/profile keypad run. */
bool ats_input_arbiter_automation_acquire(void);
void ats_input_arbiter_automation_release(void);

/** Handle CONTROL_REQUEST / CONTROL_RELEASE from one wireless secondary. */
ats_input_arbiter_result_t ats_input_arbiter_slave_acquire(
    const char *device_id, ats_input_lease_grant_t *grant);
void ats_input_arbiter_slave_release(
    const char *device_id, const uint8_t lease_id[ATS_WIRELESS_ID_SIZE],
    uint64_t epoch);

/** Authorize one KEY_ACTION from a wireless secondary. */
ats_input_arbiter_result_t ats_input_arbiter_slave_key(
    const char *device_id, const uint8_t lease_id[ATS_WIRELESS_ID_SIZE],
    uint64_t epoch, uint64_t action_id);

/** Forget the lease of a peer whose session ended. */
void ats_input_arbiter_peer_disconnected(const char *device_id);

/**
 * Current lease owner and epoch. A session task compares the epoch it was
 * granted with this to notice that its lease was taken away, without any
 * cross-task callback.
 */
void ats_input_arbiter_get_lease(ats_input_arbiter_t *lease);

/** Map an arbiter result onto the wire types of the panel protocol. */
ats_wireless_control_reason_t ats_input_arbiter_denied_reason(
    ats_input_arbiter_result_t result);
ats_wireless_key_result_t ats_input_arbiter_key_result(
    ats_input_arbiter_result_t result);

#ifdef __cplusplus
}
#endif
