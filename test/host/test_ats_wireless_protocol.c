#include <limits.h>
#include <string.h>

#include "ats_wireless_protocol.h"
#include "test_util.h"

static void fill_id(uint8_t id[ATS_WIRELESS_ID_SIZE], uint8_t start)
{
    for (size_t i = 0; i < ATS_WIRELESS_ID_SIZE; ++i) {
        id[i] = (uint8_t)(start + i);
    }
}

static void build_message(ats_wireless_message_t *message,
                          ats_wireless_message_type_t type)
{
    memset(message, 0, sizeof(*message));
    message->protocol_major = ATS_WIRELESS_PROTOCOL_MAJOR;
    message->protocol_minor = ATS_WIRELESS_PROTOCOL_MINOR;
    message->type = type;
    memcpy(message->device_id, "panel-a1b2c3", sizeof("panel-a1b2c3"));
    fill_id(message->boot_id, 0x10);
    message->sequence = 0xF1234567U;

    switch (type) {
    case ATS_WIRELESS_MESSAGE_HELLO:
        message->payload.hello.capabilities = 0xA5A55A5AU;
        break;
    case ATS_WIRELESS_MESSAGE_WELCOME:
        message->payload.welcome.state_revision = UINT64_C(0x1020304050607080);
        break;
    case ATS_WIRELESS_MESSAGE_STATE_SNAPSHOT:
    case ATS_WIRELESS_MESSAGE_STATE_DELTA:
        message->payload.state.length = 269U;
        for (size_t i = 0; i < message->payload.state.length; ++i) {
            message->payload.state.data[i] = (uint8_t)(i * 29U + type);
        }
        break;
    case ATS_WIRELESS_MESSAGE_BUZZER_EVENT:
        message->payload.buzzer.action = 5U;
        message->payload.buzzer.event_id = 0x81234567U;
        break;
    case ATS_WIRELESS_MESSAGE_RESYNC_REQUEST:
        message->payload.resync.known_revision = UINT64_C(0x9988776655443322);
        break;
    case ATS_WIRELESS_MESSAGE_CONTROL_REQUEST:
        break;
    case ATS_WIRELESS_MESSAGE_CONTROL_GRANTED:
        fill_id(message->payload.control_granted.lease_id, 0x20);
        message->payload.control_granted.epoch = UINT64_C(0x123456789ABCDEF0);
        message->payload.control_granted.duration_ms = 15000U;
        break;
    case ATS_WIRELESS_MESSAGE_CONTROL_DENIED:
        message->payload.control_denied.reason =
            ATS_WIRELESS_CONTROL_DENIED_BUSY;
        break;
    case ATS_WIRELESS_MESSAGE_CONTROL_REVOKED:
        fill_id(message->payload.control_revoked.lease_id, 0x30);
        message->payload.control_revoked.epoch = 72U;
        message->payload.control_revoked.reason =
            ATS_WIRELESS_CONTROL_DENIED_BLOCKED;
        break;
    case ATS_WIRELESS_MESSAGE_CONTROL_RELEASE:
        fill_id(message->payload.control_release.lease_id, 0x40);
        message->payload.control_release.epoch = 73U;
        break;
    case ATS_WIRELESS_MESSAGE_KEY_ACTION:
        fill_id(message->payload.key_action.lease_id, 0x50);
        message->payload.key_action.epoch = 74U;
        message->payload.key_action.action_id =
            UINT64_C(0xFEDCBA9876543210);
        message->payload.key_action.key_code = 0x3DU;
        message->payload.key_action.sensitive = true;
        break;
    case ATS_WIRELESS_MESSAGE_KEY_RESULT:
        message->payload.key_result.action_id =
            UINT64_C(0x0123456789ABCDEF);
        message->payload.key_result.result = ATS_WIRELESS_KEY_SENT;
        break;
    case ATS_WIRELESS_MESSAGE_PING:
    case ATS_WIRELESS_MESSAGE_PONG:
        message->payload.ping.nonce = UINT64_C(0x8877665544332211);
        break;
    case ATS_WIRELESS_MESSAGE_AREA_REQUEST:
        message->payload.area_request.scope_mask = 0x01FFU;
        message->payload.area_request.desired_armed_mask = 0x0105U;
        memcpy(message->payload.area_request.code, "482913",
               sizeof("482913"));
        break;
    case ATS_WIRELESS_MESSAGE_AREA_PROGRESS:
        message->payload.area_progress.active = true;
        message->payload.area_progress.arm = true;
        message->payload.area_progress.result = 2U;
        message->payload.area_progress.operations_total = 5U;
        message->payload.area_progress.operations_completed = 2U;
        message->payload.area_progress.current_area = 3U;
        message->payload.area_progress.current_batch_count = 1U;
        message->payload.area_progress.detail_area = 0U;
        break;
    case ATS_WIRELESS_MESSAGE_CONFIG_REQUEST:
        break;
    case ATS_WIRELESS_MESSAGE_CONFIG_PAYLOAD:
        /* A named area, an unnamed one and a name that exactly fills its
         * slot, so the terminator and the padding are both exercised. */
        memcpy(message->payload.config.area_names[0], "Garage",
               sizeof("Garage"));
        memcpy(message->payload.config.area_names[3], "Woonkamer123",
               sizeof("Woonkamer123"));
        memcpy(message->payload.config.profile_names[0], "Nacht",
               sizeof("Nacht"));
        memcpy(message->payload.config.profile_names[2], "Volledig weg1234",
               sizeof("Volledig weg1234"));
        message->payload.config.profile_armed_masks[0] = 0x0003U;
        message->payload.config.profile_armed_masks[2] = 0xFFFFU;
        message->payload.config.config_revision =
            UINT64_C(0x00FF00FF00FF00FF);
        break;
    case ATS_WIRELESS_MESSAGE_ERROR:
        message->payload.error.code = 0x1234U;
        break;
    case ATS_WIRELESS_MESSAGE_PANEL_NAME:
        memcpy(message->payload.panel_name.name, "Achterdeur",
               sizeof("Achterdeur"));
        break;
    }
}

static size_t encode_message(const ats_wireless_message_t *message,
                             uint8_t *encoded, size_t capacity)
{
    size_t length = 0;
    EXPECT(ats_wireless_message_encode(
        message, encoded, capacity, &length));
    EXPECT(length > 4U);
    const size_t payload_length =
        ((size_t)encoded[0] << 24) | ((size_t)encoded[1] << 16)
      | ((size_t)encoded[2] << 8) | encoded[3];
    EXPECT(payload_length == length - 4U);
    return length;
}

static void test_all_message_roundtrips(void)
{
    for (int type = ATS_WIRELESS_MESSAGE_HELLO;
         type <= ATS_WIRELESS_MESSAGE_TYPE_LAST; ++type) {
        ats_wireless_message_t expected;
        build_message(&expected, (ats_wireless_message_type_t)type);
        uint8_t encoded[ATS_WIRELESS_MAX_PAYLOAD + 4U];
        const size_t encoded_length =
            encode_message(&expected, encoded, sizeof(encoded));

        ats_wireless_message_t decoded;
        memset(&decoded, 0xA5, sizeof(decoded));
        EXPECT(ats_wireless_message_decode(
            encoded + 4U, encoded_length - 4U, &decoded));

        uint8_t reencoded[ATS_WIRELESS_MAX_PAYLOAD + 4U];
        const size_t reencoded_length =
            encode_message(&decoded, reencoded, sizeof(reencoded));
        EXPECT(reencoded_length == encoded_length);
        EXPECT(memcmp(reencoded, encoded, encoded_length) == 0);
    }
}

typedef struct {
    size_t count;
    ats_wireless_message_type_t types[4];
    uint32_t sequences[4];
} received_messages_t;

static bool collect_message(const ats_wireless_message_t *message,
                            void *context)
{
    received_messages_t *received = context;
    if (received->count >= 4U) {
        return false;
    }
    received->types[received->count] = message->type;
    received->sequences[received->count] = message->sequence;
    ++received->count;
    return true;
}

static uint32_t next_random(uint32_t *state)
{
    uint32_t value = *state;
    value ^= value << 13;
    value ^= value >> 17;
    value ^= value << 5;
    *state = value;
    return value;
}

static void test_random_stream_segmentation(void)
{
    ats_wireless_message_t first;
    ats_wireless_message_t second;
    build_message(&first, ATS_WIRELESS_MESSAGE_HELLO);
    build_message(&second, ATS_WIRELESS_MESSAGE_KEY_RESULT);
    second.sequence = first.sequence + 1U;

    uint8_t stream_data[(ATS_WIRELESS_MAX_PAYLOAD + 4U) * 2U];
    size_t length = encode_message(&first, stream_data, sizeof(stream_data));
    length += encode_message(
        &second, stream_data + length, sizeof(stream_data) - length);

    for (uint32_t seed = 1U; seed <= 64U; ++seed) {
        ats_wireless_stream_t stream;
        ats_wireless_stream_init(&stream);
        received_messages_t received = {0};
        size_t position = 0;
        uint32_t random = seed;
        while (position < length) {
            size_t chunk = 1U + next_random(&random) % 23U;
            if (chunk > length - position) {
                chunk = length - position;
            }
            EXPECT(ats_wireless_stream_feed(
                &stream, stream_data + position, chunk,
                collect_message, &received));
            position += chunk;
        }
        EXPECT(ats_wireless_stream_finish(&stream));
        EXPECT(received.count == 2U);
        EXPECT(received.types[0] == first.type);
        EXPECT(received.types[1] == second.type);
        EXPECT(received.sequences[1] == first.sequence + 1U);
    }
}

static void test_malformed_and_truncated_frames(void)
{
    ats_wireless_message_t message;
    build_message(&message, ATS_WIRELESS_MESSAGE_HELLO);
    uint8_t encoded[ATS_WIRELESS_MAX_PAYLOAD + 4U];
    const size_t encoded_length =
        encode_message(&message, encoded, sizeof(encoded));
    ats_wireless_message_t decoded;

    encoded[8] = 0xFFU;
    EXPECT(!ats_wireless_message_decode(
        encoded + 4U, encoded_length - 4U, &decoded));
    encoded[8] = ATS_WIRELESS_MESSAGE_HELLO;

    encoded[5] = 2U;
    EXPECT(!ats_wireless_message_decode(
        encoded + 4U, encoded_length - 4U, &decoded));
    encoded[5] = 1U;

    for (size_t length = 0; length < encoded_length - 4U; ++length) {
        EXPECT(!ats_wireless_message_decode(encoded + 4U, length, &decoded));
    }

    ats_wireless_stream_t stream;
    ats_wireless_stream_init(&stream);
    received_messages_t received = {0};
    EXPECT(ats_wireless_stream_feed(
        &stream, encoded, encoded_length - 1U,
        collect_message, &received));
    EXPECT(!ats_wireless_stream_finish(&stream));
    EXPECT(received.count == 0U);

    const uint8_t oversized_prefix[4] = {0x00, 0x00, 0x10, 0x01};
    ats_wireless_stream_init(&stream);
    EXPECT(!ats_wireless_stream_feed(
        &stream, oversized_prefix, sizeof(oversized_prefix),
        collect_message, &received));
    EXPECT(stream.failed);
    EXPECT(!ats_wireless_stream_finish(&stream));
}

static void test_encoder_bounds(void)
{
    ats_wireless_message_t message;
    build_message(&message, ATS_WIRELESS_MESSAGE_KEY_ACTION);
    uint8_t encoded[ATS_WIRELESS_MAX_PAYLOAD + 4U];
    size_t encoded_length = 0;
    EXPECT(ats_wireless_message_encode(
        &message, encoded, sizeof(encoded), &encoded_length));

    size_t failed_length = 99U;
    EXPECT(!ats_wireless_message_encode(
        &message, encoded, encoded_length - 1U, &failed_length));
    EXPECT(failed_length == 0U);

    memset(message.device_id, 'X', sizeof(message.device_id));
    EXPECT(!ats_wireless_message_encode(
        &message, encoded, sizeof(encoded), &failed_length));
    EXPECT(failed_length == 0U);

    build_message(&message, ATS_WIRELESS_MESSAGE_STATE_SNAPSHOT);
    message.payload.state.length =
        ATS_WIRELESS_STATE_DATA_CAPACITY + 1U;
    EXPECT(!ats_wireless_message_encode(
        &message, encoded, sizeof(encoded), &failed_length));
}

static void test_sequence_wrap_and_new_boot(void)
{
    ats_wireless_sequence_tracker_t tracker;
    ats_wireless_sequence_tracker_init(&tracker);
    ats_wireless_message_t message;
    build_message(&message, ATS_WIRELESS_MESSAGE_PING);
    message.sequence = UINT32_MAX;

    EXPECT(ats_wireless_sequence_observe(&tracker, &message)
           == ATS_WIRELESS_SEQUENCE_NEW_SESSION);
    message.sequence = 0U;
    EXPECT(ats_wireless_sequence_observe(&tracker, &message)
           == ATS_WIRELESS_SEQUENCE_NEXT);
    EXPECT(ats_wireless_sequence_observe(&tracker, &message)
           == ATS_WIRELESS_SEQUENCE_DUPLICATE);
    message.sequence = 2U;
    EXPECT(ats_wireless_sequence_observe(&tracker, &message)
           == ATS_WIRELESS_SEQUENCE_GAP);
    EXPECT(tracker.last_sequence == 0U);

    message.boot_id[0] ^= 0x80U;
    EXPECT(ats_wireless_sequence_observe(&tracker, &message)
           == ATS_WIRELESS_SEQUENCE_NEW_SESSION);
    EXPECT(tracker.last_sequence == 2U);
}

static void test_config_payload_name_validation(void)
{
    ats_wireless_message_t message;
    uint8_t encoded[ATS_WIRELESS_MAX_PAYLOAD + 4U];
    ats_wireless_message_t decoded;
    size_t rejected = 0;

    build_message(&message, ATS_WIRELESS_MESSAGE_CONFIG_PAYLOAD);
    const size_t encoded_length =
        encode_message(&message, encoded, sizeof(encoded));
    EXPECT(ats_wireless_message_decode(
        encoded + 4U, encoded_length - 4U, &decoded));
    EXPECT(strcmp(decoded.payload.config.area_names[0], "Garage") == 0);
    EXPECT(decoded.payload.config.area_names[1][0] == '\0');
    EXPECT(strcmp(decoded.payload.config.profile_names[2],
                  "Volledig weg1234") == 0);
    EXPECT(decoded.payload.config.profile_armed_masks[2] == 0xFFFFU);
    EXPECT(decoded.payload.config.config_revision
           == UINT64_C(0x00FF00FF00FF00FF));

    /* The encoder refuses to put a control character on the wire: these
     * names end up in LVGL labels on the other panel. */
    build_message(&message, ATS_WIRELESS_MESSAGE_CONFIG_PAYLOAD);
    message.payload.config.area_names[0][2] = '\n';
    EXPECT(!ats_wireless_message_encode(
        &message, encoded, sizeof(encoded), &rejected));

    /* A slot filled to its capacity has no room for the terminator. */
    build_message(&message, ATS_WIRELESS_MESSAGE_CONFIG_PAYLOAD);
    memset(message.payload.config.area_names[5], 'A',
           ATS_WIRELESS_CONFIG_AREA_NAME_CAPACITY);
    EXPECT(!ats_wireless_message_encode(
        &message, encoded, sizeof(encoded), &rejected));

    /* A peer that skips those checks must not get past the decoder either.
     * Locate the first name on the wire and corrupt it in place. */
    build_message(&message, ATS_WIRELESS_MESSAGE_CONFIG_PAYLOAD);
    const size_t valid_length =
        encode_message(&message, encoded, sizeof(encoded));
    size_t offset = 0;
    while (offset + 6U <= valid_length
            && memcmp(encoded + offset, "Garage", 6U) != 0) {
        ++offset;
    }
    EXPECT(offset + 6U <= valid_length);

    encoded[offset + 1U] = 0x07U;
    EXPECT(!ats_wireless_message_decode(
        encoded + 4U, valid_length - 4U, &decoded));
    encoded[offset + 1U] = 'a';

    /* Padding past the terminator must be NUL, so that two panels holding
     * the same names hold the same bytes. */
    encoded[offset + 7U] = 'X';
    EXPECT(!ats_wireless_message_decode(
        encoded + 4U, valid_length - 4U, &decoded));
    encoded[offset + 7U] = '\0';
    EXPECT(ats_wireless_message_decode(
        encoded + 4U, valid_length - 4U, &decoded));
}

static void test_panel_name_validation(void)
{
    ats_wireless_message_t message;
    uint8_t encoded[ATS_WIRELESS_MAX_PAYLOAD + 4U];
    ats_wireless_message_t decoded;
    size_t rejected = 0;

    build_message(&message, ATS_WIRELESS_MESSAGE_PANEL_NAME);
    const size_t encoded_length =
        encode_message(&message, encoded, sizeof(encoded));
    EXPECT(ats_wireless_message_decode(
        encoded + 4U, encoded_length - 4U, &decoded));
    EXPECT(strcmp(decoded.payload.panel_name.name, "Achterdeur") == 0);

    /* An empty name is refused: a slave with nothing to say does not send. */
    build_message(&message, ATS_WIRELESS_MESSAGE_PANEL_NAME);
    message.payload.panel_name.name[0] = '\0';
    EXPECT(!ats_wireless_message_encode(
        &message, encoded, sizeof(encoded), &rejected));

    /* A control character never reaches the wire: this name goes straight
     * into an LVGL label and a settings-screen list entry on the master. */
    build_message(&message, ATS_WIRELESS_MESSAGE_PANEL_NAME);
    message.payload.panel_name.name[3] = '\n';
    EXPECT(!ats_wireless_message_encode(
        &message, encoded, sizeof(encoded), &rejected));

    /* A peer that skips those checks must not get past the decoder either. */
    build_message(&message, ATS_WIRELESS_MESSAGE_PANEL_NAME);
    const size_t valid_length =
        encode_message(&message, encoded, sizeof(encoded));
    size_t offset = 0;
    while (offset + 10U <= valid_length
            && memcmp(encoded + offset, "Achterdeur", 10U) != 0) {
        ++offset;
    }
    EXPECT(offset + 10U <= valid_length);

    encoded[offset + 3U] = 0x01U;
    EXPECT(!ats_wireless_message_decode(
        encoded + 4U, valid_length - 4U, &decoded));
}

static void test_area_revision(void)
{
    char names[ATS_WIRELESS_CONFIG_AREA_COUNT]
              [ATS_WIRELESS_CONFIG_AREA_NAME_CAPACITY];
    memset(names, 0, sizeof(names));

    /* Two panels holding the same names agree without exchanging anything;
     * that equality is the whole basis of the drift check. */
    char other[ATS_WIRELESS_CONFIG_AREA_COUNT]
              [ATS_WIRELESS_CONFIG_AREA_NAME_CAPACITY];
    memset(other, 0, sizeof(other));
    memcpy(names[0], "Garage", sizeof("Garage"));
    memcpy(other[0], "Garage", sizeof("Garage"));
    EXPECT(ats_wireless_config_area_revision(names)
           == ats_wireless_config_area_revision(other));

    const uint64_t base = ats_wireless_config_area_revision(names);

    /* Renaming changes it. */
    memcpy(names[0], "Schuur", sizeof("Schuur"));
    EXPECT(ats_wireless_config_area_revision(names) != base);
    memcpy(names[0], "Garage", sizeof("Garage"));
    EXPECT(ats_wireless_config_area_revision(names) == base);

    /* Moving a name to the next area changes it: without the separator
     * between slots, "Garage" in area 1 and in area 2 would hash alike. */
    memset(names[0], 0, sizeof(names[0]));
    memcpy(names[1], "Garage", sizeof("Garage"));
    EXPECT(ats_wireless_config_area_revision(names) != base);

    /* Bytes past a terminator never count. A settings record that kept the
     * tail of a longer previous name must not read as a difference. */
    memset(names, 0, sizeof(names));
    memcpy(names[0], "Garage", sizeof("Garage"));
    memcpy(other, names, sizeof(names));
    other[0][7] = 'X';
    other[0][8] = 'Y';
    EXPECT(ats_wireless_config_area_revision(other)
           == ats_wireless_config_area_revision(names));

    /* An empty set is still a defined value, and differs from a named one. */
    memset(other, 0, sizeof(other));
    EXPECT(ats_wireless_config_area_revision(other)
           != ats_wireless_config_area_revision(names));
}

int main(void)
{
    test_all_message_roundtrips();
    test_random_stream_segmentation();
    test_malformed_and_truncated_frames();
    test_encoder_bounds();
    test_sequence_wrap_and_new_boot();
    test_config_payload_name_validation();
    test_panel_name_validation();
    test_area_revision();
    return test_summary("test_ats_wireless_protocol");
}
