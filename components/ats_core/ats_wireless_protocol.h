#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define ATS_WIRELESS_PROTOCOL_MAJOR 1U
#define ATS_WIRELESS_PROTOCOL_MINOR 0U
#define ATS_WIRELESS_MAX_PAYLOAD 4096U
#define ATS_WIRELESS_DEVICE_ID_CAPACITY 32U
#define ATS_WIRELESS_ID_SIZE 16U
#define ATS_WIRELESS_STATE_DATA_CAPACITY 512U
/* Mirrors ATS_PAIRING_NAME_CAPACITY: this is the same display name, just
 * spelled out again because the wire contract does not depend on
 * ats_pairing.h. */
#define ATS_WIRELESS_NAME_CAPACITY 48U

typedef enum {
    ATS_WIRELESS_MESSAGE_HELLO = 1,
    ATS_WIRELESS_MESSAGE_WELCOME,
    ATS_WIRELESS_MESSAGE_STATE_SNAPSHOT,
    ATS_WIRELESS_MESSAGE_STATE_DELTA,
    ATS_WIRELESS_MESSAGE_BUZZER_EVENT,
    ATS_WIRELESS_MESSAGE_RESYNC_REQUEST,
    ATS_WIRELESS_MESSAGE_CONTROL_REQUEST,
    ATS_WIRELESS_MESSAGE_CONTROL_GRANTED,
    ATS_WIRELESS_MESSAGE_CONTROL_DENIED,
    ATS_WIRELESS_MESSAGE_CONTROL_REVOKED,
    ATS_WIRELESS_MESSAGE_CONTROL_RELEASE,
    ATS_WIRELESS_MESSAGE_KEY_ACTION,
    ATS_WIRELESS_MESSAGE_KEY_RESULT,
    ATS_WIRELESS_MESSAGE_PING,
    ATS_WIRELESS_MESSAGE_PONG,
    ATS_WIRELESS_MESSAGE_ERROR,
    /* A wireless panel asks the master to reach an end state for a set of
     * areas. It sends the intent, never the steps: the master owns the real
     * area states and diffs against them at the moment it acts, so a panel
     * working from a slightly stale mirror cannot aim at the wrong areas. */
    ATS_WIRELESS_MESSAGE_AREA_REQUEST,
    ATS_WIRELESS_MESSAGE_AREA_PROGRESS,
    /* A wireless panel asks the master for its area and profile
     * configuration. Names describe physical reality and must not differ
     * between panels; profiles are deliberately per-panel, so the payload
     * carries both and the panel decides which half to adopt. Pull only:
     * the master never pushes, and never accepts configuration back. */
    ATS_WIRELESS_MESSAGE_CONFIG_REQUEST,
    ATS_WIRELESS_MESSAGE_CONFIG_PAYLOAD,
    /* A wireless panel tells the master its current display name, so the
     * master's copy (used for the settings screen and the MQTT panel list)
     * does not go stale after a rename. Push only, no answer: sent once per
     * change, or on the next reconnect if the link was down at the time. */
    ATS_WIRELESS_MESSAGE_PANEL_NAME,
} ats_wireless_message_type_t;

/* Highest defined type. The decoder rejects everything above it, so a type
 * added to the enum without moving this is silently undecodable. The
 * round-trip test iterates up to here, which is what makes that loud. */
#define ATS_WIRELESS_MESSAGE_TYPE_LAST ATS_WIRELESS_MESSAGE_PANEL_NAME

#define ATS_WIRELESS_CODE_CAPACITY 13U

/* Shape of the configuration payload. Deliberately spelled out here rather
 * than included from ats_mqtt.h: this header is the wire contract and the
 * host tests build it without the ESP application. ats_wireless_config.h
 * static-asserts that these still match the settings they mirror. */
#define ATS_WIRELESS_CONFIG_AREA_COUNT 16U
#define ATS_WIRELESS_CONFIG_AREA_NAME_CAPACITY 13U
#define ATS_WIRELESS_CONFIG_PROFILE_COUNT 8U
#define ATS_WIRELESS_CONFIG_PROFILE_NAME_CAPACITY 17U

typedef enum {
    ATS_WIRELESS_CONTROL_DENIED_BUSY = 1,
    ATS_WIRELESS_CONTROL_DENIED_BLOCKED,
    ATS_WIRELESS_CONTROL_DENIED_INCOMPATIBLE,
} ats_wireless_control_reason_t;

typedef enum {
    ATS_WIRELESS_KEY_ACCEPTED = 1,
    ATS_WIRELESS_KEY_SENT,
    ATS_WIRELESS_KEY_DUPLICATE,
    ATS_WIRELESS_KEY_EXPIRED,
    ATS_WIRELESS_KEY_BUSY,
    ATS_WIRELESS_KEY_REJECTED,
} ats_wireless_key_result_t;

typedef enum {
    ATS_WIRELESS_ERROR_INCOMPATIBLE_PROTOCOL = 1,
} ats_wireless_error_code_t;

typedef struct {
    uint16_t protocol_major;
    uint16_t protocol_minor;
    ats_wireless_message_type_t type;
    char device_id[ATS_WIRELESS_DEVICE_ID_CAPACITY];
    uint8_t boot_id[ATS_WIRELESS_ID_SIZE];
    uint32_t sequence;
    union {
        struct {
            uint32_t capabilities;
        } hello;
        struct {
            uint64_t state_revision;
        } welcome;
        struct {
            uint16_t length;
            uint8_t data[ATS_WIRELESS_STATE_DATA_CAPACITY];
        } state;
        struct {
            uint8_t action;
            uint32_t event_id;
        } buzzer;
        struct {
            uint64_t known_revision;
        } resync;
        struct {
            uint8_t lease_id[ATS_WIRELESS_ID_SIZE];
            uint64_t epoch;
            uint32_t duration_ms;
        } control_granted;
        struct {
            ats_wireless_control_reason_t reason;
        } control_denied;
        struct {
            uint8_t lease_id[ATS_WIRELESS_ID_SIZE];
            uint64_t epoch;
            ats_wireless_control_reason_t reason;
        } control_revoked;
        struct {
            uint8_t lease_id[ATS_WIRELESS_ID_SIZE];
            uint64_t epoch;
        } control_release;
        struct {
            uint8_t lease_id[ATS_WIRELESS_ID_SIZE];
            uint64_t epoch;
            uint64_t action_id;
            uint8_t key_code;
            bool sensitive;
        } key_action;
        struct {
            uint64_t action_id;
            ats_wireless_key_result_t result;
        } key_result;
        struct {
            /* Which areas this request covers, and which of them must end up
             * armed. Everything outside the scope is left alone. */
            uint16_t scope_mask;
            uint16_t desired_armed_mask;
            /* Never logged, never queued as keys: the master hands it to its
             * own keypad transaction. */
            char code[ATS_WIRELESS_CODE_CAPACITY];
        } area_request;
        struct {
            bool active;
            bool arm;
            uint8_t result;
            uint8_t operations_total;
            uint8_t operations_completed;
            uint8_t current_area;
            uint8_t current_batch_count;
            uint8_t detail_area;
        } area_progress;
        struct {
            /* Fixed-size blobs: every slot is NUL-terminated and padded with
             * NUL, so the decoder can validate the shape exactly instead of
             * parsing a variable list. An empty slot is an unnamed area. */
            char area_names[ATS_WIRELESS_CONFIG_AREA_COUNT]
                           [ATS_WIRELESS_CONFIG_AREA_NAME_CAPACITY];
            char profile_names[ATS_WIRELESS_CONFIG_PROFILE_COUNT]
                              [ATS_WIRELESS_CONFIG_PROFILE_NAME_CAPACITY];
            uint16_t profile_armed_masks[ATS_WIRELESS_CONFIG_PROFILE_COUNT];
            uint64_t config_revision;
        } config;
        struct {
            uint64_t nonce;
        } ping;
        struct {
            uint16_t code;
        } error;
        struct {
            char name[ATS_WIRELESS_NAME_CAPACITY];
        } panel_name;
    } payload;
} ats_wireless_message_t;

typedef struct {
    uint8_t prefix[4];
    size_t prefix_length;
    uint32_t payload_length;
    size_t payload_received;
    uint8_t payload[ATS_WIRELESS_MAX_PAYLOAD];
    bool failed;
} ats_wireless_stream_t;

typedef bool (*ats_wireless_message_handler_t)(
    const ats_wireless_message_t *message, void *context);

typedef enum {
    ATS_WIRELESS_SEQUENCE_NEW_SESSION,
    ATS_WIRELESS_SEQUENCE_NEXT,
    ATS_WIRELESS_SEQUENCE_DUPLICATE,
    ATS_WIRELESS_SEQUENCE_GAP,
} ats_wireless_sequence_result_t;

typedef struct {
    bool valid;
    uint8_t boot_id[ATS_WIRELESS_ID_SIZE];
    uint32_t last_sequence;
} ats_wireless_sequence_tracker_t;

bool ats_wireless_message_encode(const ats_wireless_message_t *message,
                                 uint8_t *output, size_t capacity,
                                 size_t *output_length);
bool ats_wireless_message_decode(const uint8_t *payload, size_t length,
                                 ats_wireless_message_t *message);

void ats_wireless_stream_init(ats_wireless_stream_t *stream);
bool ats_wireless_stream_feed(ats_wireless_stream_t *stream,
                              const uint8_t *data, size_t length,
                              ats_wireless_message_handler_t handler,
                              void *context);
bool ats_wireless_stream_finish(const ats_wireless_stream_t *stream);

/**
 * Revision of a set of area names: a hash over the names themselves, not a
 * counter. Two panels showing the same names compute the same value without
 * having exchanged anything, which is what lets a wireless panel tell "the
 * master changed a name" from "we already agree".
 *
 * Hashed up to each terminator, so bytes past a name never affect it, and
 * with a separator between slots, so moving a name to the next area changes
 * the result. Part of the wire contract: it travels both in CONFIG_PAYLOAD
 * and in the mirrored panel state.
 */
uint64_t ats_wireless_config_area_revision(
    const char names[ATS_WIRELESS_CONFIG_AREA_COUNT]
                    [ATS_WIRELESS_CONFIG_AREA_NAME_CAPACITY]);

void ats_wireless_sequence_tracker_init(
    ats_wireless_sequence_tracker_t *tracker);
ats_wireless_sequence_result_t ats_wireless_sequence_observe(
    ats_wireless_sequence_tracker_t *tracker,
    const ats_wireless_message_t *message);

#ifdef __cplusplus
}
#endif
