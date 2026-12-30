#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ats_pairing.h"
#include "ats_wireless_discovery.h"

#ifdef __cplusplus
extern "C" {
#endif

#define ATS_WIRELESS_PAIRING_PORT 4478U
#define ATS_WIRELESS_PAIRING_WINDOW_SECONDS 120U
#define ATS_WIRELESS_PAIRING_NONCE_SIZE 32U
#define ATS_WIRELESS_PAIRING_DIGEST_SIZE 32U
#define ATS_WIRELESS_PAIRING_CODE_CAPACITY 7U
#define ATS_WIRELESS_PAIRING_MAX_FRAME 1200U

typedef enum {
    ATS_WIRELESS_PAIR_REQUEST = 1,
    ATS_WIRELESS_PAIR_RESPONSE,
    ATS_WIRELESS_PAIR_CONFIRM,
    ATS_WIRELESS_PAIR_RESULT,
} ats_wireless_pair_message_type_t;

typedef struct {
    ats_wireless_pair_message_type_t type;
    char device_id[ATS_PAIRING_DEVICE_ID_CAPACITY];
    char name[ATS_PAIRING_NAME_CAPACITY];
    char certificate_pem[ATS_PAIRING_CERTIFICATE_PEM_CAPACITY];
    uint8_t nonce[ATS_WIRELESS_PAIRING_NONCE_SIZE];
    bool accepted;
    uint8_t result_code;
} ats_wireless_pair_message_t;

typedef struct {
    uint8_t prefix[4];
    size_t prefix_length;
    uint32_t payload_length;
    size_t payload_received;
    uint8_t payload[ATS_WIRELESS_PAIRING_MAX_FRAME];
    bool failed;
} ats_wireless_pair_stream_t;

typedef bool (*ats_wireless_pair_handler_t)(
    const ats_wireless_pair_message_t *message, void *context);

bool ats_wireless_pair_message_encode(
    const ats_wireless_pair_message_t *message,
    uint8_t *output, size_t capacity, size_t *output_length);
bool ats_wireless_pair_message_decode(
    const uint8_t *payload, size_t length,
    ats_wireless_pair_message_t *message);
void ats_wireless_pair_stream_init(ats_wireless_pair_stream_t *stream);
bool ats_wireless_pair_stream_feed(
    ats_wireless_pair_stream_t *stream, const uint8_t *data, size_t length,
    ats_wireless_pair_handler_t handler, void *context);

bool ats_wireless_pair_build_transcript(
    const char *master_device_id,
    const uint8_t master_fingerprint[ATS_PAIRING_FINGERPRINT_SIZE],
    const uint8_t master_nonce[ATS_WIRELESS_PAIRING_NONCE_SIZE],
    const char *slave_device_id,
    const uint8_t slave_fingerprint[ATS_PAIRING_FINGERPRINT_SIZE],
    const uint8_t slave_nonce[ATS_WIRELESS_PAIRING_NONCE_SIZE],
    uint8_t *output, size_t capacity, size_t *output_length);
bool ats_wireless_pair_code_from_digest(
    const uint8_t digest[ATS_WIRELESS_PAIRING_DIGEST_SIZE],
    char code[ATS_WIRELESS_PAIRING_CODE_CAPACITY]);

typedef enum {
    ATS_WIRELESS_PAIRING_IDLE = 0,
    ATS_WIRELESS_PAIRING_SEARCHING,
    ATS_WIRELESS_PAIRING_WINDOW_OPEN,
    ATS_WIRELESS_PAIRING_CONNECTING,
    ATS_WIRELESS_PAIRING_VERIFY_CODE,
    ATS_WIRELESS_PAIRING_WAITING_PEER,
    ATS_WIRELESS_PAIRING_PAIRED,
    ATS_WIRELESS_PAIRING_REJECTED,
    ATS_WIRELESS_PAIRING_EXPIRED,
    ATS_WIRELESS_PAIRING_ERROR,
} ats_wireless_pairing_state_t;

typedef struct {
    ats_wireless_pairing_state_t state;
    char status_text[96];
    char peer_device_id[ATS_PAIRING_DEVICE_ID_CAPACITY];
    char peer_name[ATS_PAIRING_NAME_CAPACITY];
    char verification_code[ATS_WIRELESS_PAIRING_CODE_CAPACITY];
    uint32_t seconds_remaining;
    bool local_confirmation_needed;
} ats_wireless_pairing_status_t;

typedef struct {
    bool master;
    char device_id[ATS_PAIRING_DEVICE_ID_CAPACITY];
    char name[ATS_PAIRING_NAME_CAPACITY];
} ats_wireless_pairing_config_t;

bool ats_wireless_pairing_configure(
    const ats_wireless_pairing_config_t *config);
void ats_wireless_pairing_set_network_available(bool available);
bool ats_wireless_pairing_open_window(uint32_t seconds);
bool ats_wireless_pairing_begin(
    const ats_wireless_discovery_result_t *master);
bool ats_wireless_pairing_confirm(bool accepted);
void ats_wireless_pairing_cancel(void);
void ats_wireless_pairing_get_status(ats_wireless_pairing_status_t *status);

#ifdef __cplusplus
}
#endif
