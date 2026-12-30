#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define ATS_PAIRING_MAX_PEERS 8U
#define ATS_PAIRING_DEVICE_ID_CAPACITY 32U
#define ATS_PAIRING_NAME_CAPACITY 48U
#define ATS_PAIRING_FINGERPRINT_SIZE 32U
#define ATS_PAIRING_PRIVATE_KEY_PEM_CAPACITY 512U
#define ATS_PAIRING_CERTIFICATE_PEM_CAPACITY 1024U
#define ATS_PAIRING_PEER_RECORD_MAX_ENCODED 1200U

/* Measured: 541 free NVS entries on a normally configured panel.
 * Full peer certificates are retained because the TLS listener needs them as
 * trust anchors. The worst-case identity plus eight records remains below
 * this deliberately conservative budget. */
#define ATS_PAIRING_MEASURED_FREE_NVS_ENTRIES 541U
#define ATS_PAIRING_WORST_CASE_NVS_ENTRIES 384U

typedef enum {
    ATS_PAIRING_OK = 0,
    ATS_PAIRING_NOT_FOUND,
    ATS_PAIRING_INVALID_ARGUMENT,
    ATS_PAIRING_STORAGE_ERROR,
    ATS_PAIRING_CORRUPT,
    ATS_PAIRING_FULL,
    ATS_PAIRING_CRYPTO_ERROR,
} ats_pairing_status_t;

typedef struct {
    char device_id[ATS_PAIRING_DEVICE_ID_CAPACITY];
    char private_key_pem[ATS_PAIRING_PRIVATE_KEY_PEM_CAPACITY];
    char certificate_pem[ATS_PAIRING_CERTIFICATE_PEM_CAPACITY];
    uint8_t fingerprint[ATS_PAIRING_FINGERPRINT_SIZE];
} ats_pairing_identity_t;

typedef struct {
    char device_id[ATS_PAIRING_DEVICE_ID_CAPACITY];
    char name[ATS_PAIRING_NAME_CAPACITY];
    char certificate_pem[ATS_PAIRING_CERTIFICATE_PEM_CAPACITY];
    uint8_t fingerprint[ATS_PAIRING_FINGERPRINT_SIZE];
    bool enabled;
    bool revoked;
    uint64_t last_seen;
    uint16_t protocol_major;
    uint16_t protocol_minor;
    uint32_t capabilities;
} ats_pairing_peer_t;

bool ats_pairing_peer_encode(const ats_pairing_peer_t *peer,
                             uint8_t *output, size_t capacity,
                             size_t *output_length);
bool ats_pairing_peer_decode(const uint8_t *data, size_t length,
                             ats_pairing_peer_t *peer);
ats_pairing_status_t ats_pairing_certificate_fingerprint(
    const char *certificate_pem,
    uint8_t fingerprint[ATS_PAIRING_FINGERPRINT_SIZE]);

ats_pairing_status_t ats_pairing_identity_load_or_create(
    const char *device_id, ats_pairing_identity_t *identity);
ats_pairing_status_t ats_pairing_peer_save(const ats_pairing_peer_t *peer);
ats_pairing_status_t ats_pairing_peer_load(size_t slot,
                                           ats_pairing_peer_t *peer);
ats_pairing_status_t ats_pairing_peer_find(const char *device_id,
                                           ats_pairing_peer_t *peer,
                                           size_t *slot);
ats_pairing_status_t ats_pairing_peer_revoke(const char *device_id);
ats_pairing_status_t ats_pairing_peer_count(size_t *count);

/**
 * Erase every stored peer. A wireless secondary follows exactly one master,
 * so pairing it to a different panel has to drop the old record: peers are
 * addressed by device id, and a stale one would otherwise keep its slot and
 * be picked first.
 */
ats_pairing_status_t ats_pairing_peer_clear_all(void);

#ifdef __cplusplus
}
#endif
