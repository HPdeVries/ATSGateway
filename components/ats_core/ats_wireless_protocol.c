#include "ats_wireless_protocol.h"

#include <limits.h>
#include <string.h>

enum field_id {
    FIELD_MESSAGE_TYPE = 1,
    FIELD_PROTOCOL_MAJOR,
    FIELD_PROTOCOL_MINOR,
    FIELD_DEVICE_ID,
    FIELD_BOOT_ID,
    FIELD_SEQUENCE,
    FIELD_CAPABILITIES = 32,
    FIELD_STATE_REVISION,
    FIELD_STATE_DATA,
    FIELD_BUZZER_ACTION,
    FIELD_BUZZER_EVENT_ID,
    FIELD_LEASE_ID,
    FIELD_LEASE_EPOCH,
    FIELD_LEASE_DURATION_MS,
    FIELD_CONTROL_REASON,
    FIELD_ACTION_ID,
    FIELD_KEY_CODE,
    FIELD_SENSITIVE,
    FIELD_KEY_RESULT,
    FIELD_PING_NONCE,
    FIELD_ERROR_CODE,
    FIELD_SCOPE_MASK,
    FIELD_DESIRED_ARMED_MASK,
    FIELD_AREA_CODE,
    FIELD_AREA_ACTIVE,
    FIELD_AREA_ARM,
    FIELD_AREA_RESULT,
    FIELD_AREA_TOTAL,
    FIELD_AREA_COMPLETED,
    FIELD_AREA_CURRENT,
    FIELD_AREA_BATCH,
    FIELD_AREA_DETAIL,
    FIELD_CONFIG_AREA_NAMES,
    FIELD_CONFIG_PROFILE_NAMES,
    FIELD_CONFIG_PROFILE_MASKS,
    FIELD_CONFIG_REVISION,
    FIELD_PANEL_NAME,
};

/* field_bit() returns 0 for ids at or past 64, which would make the
 * required-field check pass for a message that is missing that very field --
 * silently, and only for the newest field added. One id is left; running
 * out must break the build, not the decoder. */
_Static_assert(FIELD_PANEL_NAME < 64,
               "wire field ids must stay below 64 for field_bit()");

#define CONFIG_AREA_NAMES_SIZE \
    (ATS_WIRELESS_CONFIG_AREA_COUNT * ATS_WIRELESS_CONFIG_AREA_NAME_CAPACITY)
#define CONFIG_PROFILE_NAMES_SIZE \
    (ATS_WIRELESS_CONFIG_PROFILE_COUNT \
     * ATS_WIRELESS_CONFIG_PROFILE_NAME_CAPACITY)
#define CONFIG_PROFILE_MASKS_SIZE (ATS_WIRELESS_CONFIG_PROFILE_COUNT * 2U)

enum field_type {
    FIELD_TYPE_U8 = 1,
    FIELD_TYPE_U16,
    FIELD_TYPE_U32,
    FIELD_TYPE_U64,
    FIELD_TYPE_BOOL,
    FIELD_TYPE_STRING,
    FIELD_TYPE_BYTES,
};

typedef struct {
    uint8_t *data;
    size_t capacity;
    size_t position;
} wire_writer_t;

static bool writer_bytes(wire_writer_t *writer, const void *data, size_t length)
{
    if (writer == NULL || writer->data == NULL || data == NULL
            || writer->position > writer->capacity
            || length > writer->capacity - writer->position) {
        return false;
    }
    memcpy(writer->data + writer->position, data, length);
    writer->position += length;
    return true;
}

static bool writer_u8(wire_writer_t *writer, uint8_t value)
{
    return writer_bytes(writer, &value, sizeof(value));
}

static bool writer_u16(wire_writer_t *writer, uint16_t value)
{
    const uint8_t bytes[2] = {
        (uint8_t)(value >> 8), (uint8_t)value,
    };
    return writer_bytes(writer, bytes, sizeof(bytes));
}

static bool writer_u32(wire_writer_t *writer, uint32_t value)
{
    const uint8_t bytes[4] = {
        (uint8_t)(value >> 24), (uint8_t)(value >> 16),
        (uint8_t)(value >> 8), (uint8_t)value,
    };
    return writer_bytes(writer, bytes, sizeof(bytes));
}

static bool writer_u64(wire_writer_t *writer, uint64_t value)
{
    const uint8_t bytes[8] = {
        (uint8_t)(value >> 56), (uint8_t)(value >> 48),
        (uint8_t)(value >> 40), (uint8_t)(value >> 32),
        (uint8_t)(value >> 24), (uint8_t)(value >> 16),
        (uint8_t)(value >> 8), (uint8_t)value,
    };
    return writer_bytes(writer, bytes, sizeof(bytes));
}

static bool writer_tlv_header(wire_writer_t *writer, uint8_t id,
                              uint8_t type, size_t length)
{
    return length <= UINT16_MAX
        && writer_u8(writer, id)
        && writer_u8(writer, type)
        && writer_u16(writer, (uint16_t)length);
}

static bool writer_tlv_bytes(wire_writer_t *writer, uint8_t id, uint8_t type,
                             const void *data, size_t length)
{
    return writer_tlv_header(writer, id, type, length)
        && writer_bytes(writer, data, length);
}

static bool writer_tlv_u8(wire_writer_t *writer, uint8_t id, uint8_t value)
{
    return writer_tlv_header(writer, id, FIELD_TYPE_U8, 1U)
        && writer_u8(writer, value);
}

static bool writer_tlv_u16(wire_writer_t *writer, uint8_t id, uint16_t value)
{
    return writer_tlv_header(writer, id, FIELD_TYPE_U16, 2U)
        && writer_u16(writer, value);
}

static bool writer_tlv_u32(wire_writer_t *writer, uint8_t id, uint32_t value)
{
    return writer_tlv_header(writer, id, FIELD_TYPE_U32, 4U)
        && writer_u32(writer, value);
}

static bool writer_tlv_u64(wire_writer_t *writer, uint8_t id, uint64_t value)
{
    return writer_tlv_header(writer, id, FIELD_TYPE_U64, 8U)
        && writer_u64(writer, value);
}

static bool writer_tlv_bool(wire_writer_t *writer, uint8_t id, bool value)
{
    return writer_tlv_header(writer, id, FIELD_TYPE_BOOL, 1U)
        && writer_u8(writer, value ? 1U : 0U);
}

/* A keypad code: digits only, so a decoded request can never smuggle
 * anything else into the master's keypad transaction. */
static size_t bounded_string_length(const char *value, size_t capacity)
{
    size_t length = 0;
    if (value == NULL) {
        return 0;
    }
    while (length < capacity && value[length] != '\0') {
        if (value[length] < '0' || value[length] > '9') {
            return 0;
        }
        ++length;
    }
    return length < capacity ? length : 0;
}

/* Every slot must be NUL-terminated inside its capacity, padded with NUL to
 * the end, and hold printable ASCII only. Canonical padding matters because
 * these names go straight into LVGL labels: a slot holding trailing garbage
 * past its terminator would travel unseen and differ between panels that
 * compare configuration byte for byte. */
static bool config_names_valid(const char *names, size_t count,
                               size_t capacity)
{
    for (size_t slot = 0; slot < count; ++slot) {
        const char *name = names + (slot * capacity);
        size_t length = 0;
        while (length < capacity && name[length] != '\0') {
            const unsigned char value = (unsigned char)name[length];
            if (value < 0x20U || value > 0x7EU) {
                return false;
            }
            ++length;
        }
        if (length == capacity) {
            return false;
        }
        for (size_t pad = length; pad < capacity; ++pad) {
            if (name[pad] != '\0') {
                return false;
            }
        }
    }
    return true;
}

static bool config_payload_valid(const ats_wireless_message_t *message)
{
    return config_names_valid(
               (const char *)message->payload.config.area_names,
               ATS_WIRELESS_CONFIG_AREA_COUNT,
               ATS_WIRELESS_CONFIG_AREA_NAME_CAPACITY)
        && config_names_valid(
               (const char *)message->payload.config.profile_names,
               ATS_WIRELESS_CONFIG_PROFILE_COUNT,
               ATS_WIRELESS_CONFIG_PROFILE_NAME_CAPACITY);
}

/* A display name, not an identifier: any byte is allowed except control
 * characters and DEL, matching how ats_pairing.c validates the same name for
 * a peer record. */
static size_t panel_name_length(const char *name, size_t capacity)
{
    size_t length = 0U;
    if (name == NULL) {
        return 0U;
    }
    while (length < capacity && name[length] != '\0') {
        const unsigned char character = (unsigned char)name[length];
        if (character < 0x20U || character == 0x7FU) {
            return 0U;
        }
        ++length;
    }
    return length < capacity && length > 0U ? length : 0U;
}

static size_t device_id_length(const char *device_id)
{
    size_t length = 0;
    if (device_id == NULL) {
        return 0;
    }
    while (length < ATS_WIRELESS_DEVICE_ID_CAPACITY
            && device_id[length] != '\0') {
        const unsigned char value = (unsigned char)device_id[length];
        if (value < 0x21U || value > 0x7EU) {
            return 0;
        }
        ++length;
    }
    return length < ATS_WIRELESS_DEVICE_ID_CAPACITY ? length : 0;
}

static bool write_message_payload(wire_writer_t *writer,
                                  const ats_wireless_message_t *message)
{
    switch (message->type) {
    case ATS_WIRELESS_MESSAGE_HELLO:
        return writer_tlv_u32(writer, FIELD_CAPABILITIES,
                              message->payload.hello.capabilities);
    case ATS_WIRELESS_MESSAGE_WELCOME:
        return writer_tlv_u64(writer, FIELD_STATE_REVISION,
                              message->payload.welcome.state_revision);
    case ATS_WIRELESS_MESSAGE_STATE_SNAPSHOT:
    case ATS_WIRELESS_MESSAGE_STATE_DELTA:
        return message->payload.state.length > 0U
            && message->payload.state.length
                <= ATS_WIRELESS_STATE_DATA_CAPACITY
            && writer_tlv_bytes(writer, FIELD_STATE_DATA, FIELD_TYPE_BYTES,
                                message->payload.state.data,
                                message->payload.state.length);
    case ATS_WIRELESS_MESSAGE_BUZZER_EVENT:
        return message->payload.buzzer.action >= 1U
            && message->payload.buzzer.action <= 5U
            && writer_tlv_u8(writer, FIELD_BUZZER_ACTION,
                             message->payload.buzzer.action)
            && writer_tlv_u32(writer, FIELD_BUZZER_EVENT_ID,
                              message->payload.buzzer.event_id);
    case ATS_WIRELESS_MESSAGE_RESYNC_REQUEST:
        return writer_tlv_u64(writer, FIELD_STATE_REVISION,
                              message->payload.resync.known_revision);
    case ATS_WIRELESS_MESSAGE_CONTROL_REQUEST:
        return true;
    case ATS_WIRELESS_MESSAGE_CONTROL_GRANTED:
        return writer_tlv_bytes(
                   writer, FIELD_LEASE_ID, FIELD_TYPE_BYTES,
                   message->payload.control_granted.lease_id,
                   ATS_WIRELESS_ID_SIZE)
            && writer_tlv_u64(writer, FIELD_LEASE_EPOCH,
                              message->payload.control_granted.epoch)
            && writer_tlv_u32(writer, FIELD_LEASE_DURATION_MS,
                              message->payload.control_granted.duration_ms);
    case ATS_WIRELESS_MESSAGE_CONTROL_DENIED:
        return message->payload.control_denied.reason
                   >= ATS_WIRELESS_CONTROL_DENIED_BUSY
            && message->payload.control_denied.reason
                   <= ATS_WIRELESS_CONTROL_DENIED_INCOMPATIBLE
            && writer_tlv_u8(writer, FIELD_CONTROL_REASON,
                             message->payload.control_denied.reason);
    case ATS_WIRELESS_MESSAGE_CONTROL_REVOKED:
        return message->payload.control_revoked.reason
                   >= ATS_WIRELESS_CONTROL_DENIED_BUSY
            && message->payload.control_revoked.reason
                   <= ATS_WIRELESS_CONTROL_DENIED_INCOMPATIBLE
            && writer_tlv_bytes(
                   writer, FIELD_LEASE_ID, FIELD_TYPE_BYTES,
                   message->payload.control_revoked.lease_id,
                   ATS_WIRELESS_ID_SIZE)
            && writer_tlv_u64(writer, FIELD_LEASE_EPOCH,
                              message->payload.control_revoked.epoch)
            && writer_tlv_u8(writer, FIELD_CONTROL_REASON,
                             message->payload.control_revoked.reason);
    case ATS_WIRELESS_MESSAGE_CONTROL_RELEASE:
        return writer_tlv_bytes(
                   writer, FIELD_LEASE_ID, FIELD_TYPE_BYTES,
                   message->payload.control_release.lease_id,
                   ATS_WIRELESS_ID_SIZE)
            && writer_tlv_u64(writer, FIELD_LEASE_EPOCH,
                              message->payload.control_release.epoch);
    case ATS_WIRELESS_MESSAGE_KEY_ACTION:
        return writer_tlv_bytes(
                   writer, FIELD_LEASE_ID, FIELD_TYPE_BYTES,
                   message->payload.key_action.lease_id,
                   ATS_WIRELESS_ID_SIZE)
            && writer_tlv_u64(writer, FIELD_LEASE_EPOCH,
                              message->payload.key_action.epoch)
            && writer_tlv_u64(writer, FIELD_ACTION_ID,
                              message->payload.key_action.action_id)
            && writer_tlv_u8(writer, FIELD_KEY_CODE,
                             message->payload.key_action.key_code)
            && writer_tlv_bool(writer, FIELD_SENSITIVE,
                               message->payload.key_action.sensitive);
    case ATS_WIRELESS_MESSAGE_KEY_RESULT:
        return message->payload.key_result.result >= ATS_WIRELESS_KEY_ACCEPTED
            && message->payload.key_result.result <= ATS_WIRELESS_KEY_REJECTED
            && writer_tlv_u64(writer, FIELD_ACTION_ID,
                              message->payload.key_result.action_id)
            && writer_tlv_u8(writer, FIELD_KEY_RESULT,
                             message->payload.key_result.result);
    case ATS_WIRELESS_MESSAGE_PING:
    case ATS_WIRELESS_MESSAGE_PONG:
        return writer_tlv_u64(writer, FIELD_PING_NONCE,
                              message->payload.ping.nonce);
    case ATS_WIRELESS_MESSAGE_AREA_REQUEST: {
        const size_t code_length = bounded_string_length(
            message->payload.area_request.code, ATS_WIRELESS_CODE_CAPACITY);
        return code_length > 0U
            && writer_tlv_u16(writer, FIELD_SCOPE_MASK,
                              message->payload.area_request.scope_mask)
            && writer_tlv_u16(writer, FIELD_DESIRED_ARMED_MASK,
                              message->payload.area_request.desired_armed_mask)
            && writer_tlv_bytes(writer, FIELD_AREA_CODE, FIELD_TYPE_STRING,
                                message->payload.area_request.code,
                                code_length);
    }
    case ATS_WIRELESS_MESSAGE_AREA_PROGRESS:
        return writer_tlv_bool(writer, FIELD_AREA_ACTIVE,
                               message->payload.area_progress.active)
            && writer_tlv_bool(writer, FIELD_AREA_ARM,
                               message->payload.area_progress.arm)
            && writer_tlv_u8(writer, FIELD_AREA_RESULT,
                             message->payload.area_progress.result)
            && writer_tlv_u8(writer, FIELD_AREA_TOTAL,
                             message->payload.area_progress.operations_total)
            && writer_tlv_u8(
                   writer, FIELD_AREA_COMPLETED,
                   message->payload.area_progress.operations_completed)
            && writer_tlv_u8(writer, FIELD_AREA_CURRENT,
                             message->payload.area_progress.current_area)
            && writer_tlv_u8(
                   writer, FIELD_AREA_BATCH,
                   message->payload.area_progress.current_batch_count)
            && writer_tlv_u8(writer, FIELD_AREA_DETAIL,
                             message->payload.area_progress.detail_area);
    case ATS_WIRELESS_MESSAGE_CONFIG_REQUEST:
        return true;
    case ATS_WIRELESS_MESSAGE_CONFIG_PAYLOAD: {
        uint8_t masks[CONFIG_PROFILE_MASKS_SIZE];
        for (size_t profile = 0;
                profile < ATS_WIRELESS_CONFIG_PROFILE_COUNT; ++profile) {
            const uint16_t mask =
                message->payload.config.profile_armed_masks[profile];
            masks[profile * 2U] = (uint8_t)(mask >> 8);
            masks[(profile * 2U) + 1U] = (uint8_t)mask;
        }
        return config_payload_valid(message)
            && writer_tlv_bytes(writer, FIELD_CONFIG_AREA_NAMES,
                                FIELD_TYPE_BYTES,
                                message->payload.config.area_names,
                                CONFIG_AREA_NAMES_SIZE)
            && writer_tlv_bytes(writer, FIELD_CONFIG_PROFILE_NAMES,
                                FIELD_TYPE_BYTES,
                                message->payload.config.profile_names,
                                CONFIG_PROFILE_NAMES_SIZE)
            && writer_tlv_bytes(writer, FIELD_CONFIG_PROFILE_MASKS,
                                FIELD_TYPE_BYTES, masks, sizeof(masks))
            && writer_tlv_u64(writer, FIELD_CONFIG_REVISION,
                              message->payload.config.config_revision);
    }
    case ATS_WIRELESS_MESSAGE_ERROR:
        return writer_tlv_u16(writer, FIELD_ERROR_CODE,
                              message->payload.error.code);
    case ATS_WIRELESS_MESSAGE_PANEL_NAME: {
        const size_t name_length = panel_name_length(
            message->payload.panel_name.name, ATS_WIRELESS_NAME_CAPACITY);
        return name_length > 0U
            && writer_tlv_bytes(writer, FIELD_PANEL_NAME, FIELD_TYPE_STRING,
                                message->payload.panel_name.name,
                                name_length);
    }
    default:
        return false;
    }
}

bool ats_wireless_message_encode(const ats_wireless_message_t *message,
                                 uint8_t *output, size_t capacity,
                                 size_t *output_length)
{
    if (output_length != NULL) {
        *output_length = 0;
    }
    if (message == NULL || output == NULL || output_length == NULL
            || capacity < 4U) {
        return false;
    }
    const size_t id_length = device_id_length(message->device_id);
    if (id_length == 0U) {
        return false;
    }

    wire_writer_t writer = {
        .data = output,
        .capacity = capacity,
        .position = 4U,
    };
    if (!(writer_tlv_u8(&writer, FIELD_MESSAGE_TYPE, message->type)
          && writer_tlv_u16(&writer, FIELD_PROTOCOL_MAJOR,
                            message->protocol_major)
          && writer_tlv_u16(&writer, FIELD_PROTOCOL_MINOR,
                            message->protocol_minor)
          && writer_tlv_bytes(&writer, FIELD_DEVICE_ID, FIELD_TYPE_STRING,
                              message->device_id, id_length)
          && writer_tlv_bytes(&writer, FIELD_BOOT_ID, FIELD_TYPE_BYTES,
                              message->boot_id, ATS_WIRELESS_ID_SIZE)
          && writer_tlv_u32(&writer, FIELD_SEQUENCE, message->sequence)
          && write_message_payload(&writer, message))) {
        return false;
    }

    const size_t payload_length = writer.position - 4U;
    if (payload_length == 0U || payload_length > ATS_WIRELESS_MAX_PAYLOAD) {
        return false;
    }
    output[0] = (uint8_t)(payload_length >> 24);
    output[1] = (uint8_t)(payload_length >> 16);
    output[2] = (uint8_t)(payload_length >> 8);
    output[3] = (uint8_t)payload_length;
    *output_length = writer.position;
    return true;
}

static uint16_t read_value_u16(const uint8_t *value)
{
    return ((uint16_t)value[0] << 8) | value[1];
}

static uint32_t read_value_u32(const uint8_t *value)
{
    return ((uint32_t)value[0] << 24) | ((uint32_t)value[1] << 16)
         | ((uint32_t)value[2] << 8) | value[3];
}

static uint64_t read_value_u64(const uint8_t *value)
{
    return ((uint64_t)value[0] << 56) | ((uint64_t)value[1] << 48)
         | ((uint64_t)value[2] << 40) | ((uint64_t)value[3] << 32)
         | ((uint64_t)value[4] << 24) | ((uint64_t)value[5] << 16)
         | ((uint64_t)value[6] << 8) | value[7];
}

static bool field_shape(uint8_t actual_type, size_t actual_length,
                        uint8_t expected_type, size_t expected_length)
{
    return actual_type == expected_type && actual_length == expected_length;
}

static uint64_t field_bit(uint8_t id)
{
    return id < 64U ? UINT64_C(1) << id : 0U;
}

static uint64_t expected_specific_fields(ats_wireless_message_type_t type)
{
    switch (type) {
    case ATS_WIRELESS_MESSAGE_HELLO:
        return field_bit(FIELD_CAPABILITIES);
    case ATS_WIRELESS_MESSAGE_WELCOME:
    case ATS_WIRELESS_MESSAGE_RESYNC_REQUEST:
        return field_bit(FIELD_STATE_REVISION);
    case ATS_WIRELESS_MESSAGE_STATE_SNAPSHOT:
    case ATS_WIRELESS_MESSAGE_STATE_DELTA:
        return field_bit(FIELD_STATE_DATA);
    case ATS_WIRELESS_MESSAGE_BUZZER_EVENT:
        return field_bit(FIELD_BUZZER_ACTION)
             | field_bit(FIELD_BUZZER_EVENT_ID);
    case ATS_WIRELESS_MESSAGE_CONTROL_REQUEST:
        return 0U;
    case ATS_WIRELESS_MESSAGE_CONTROL_GRANTED:
        return field_bit(FIELD_LEASE_ID)
             | field_bit(FIELD_LEASE_EPOCH)
             | field_bit(FIELD_LEASE_DURATION_MS);
    case ATS_WIRELESS_MESSAGE_CONTROL_DENIED:
        return field_bit(FIELD_CONTROL_REASON);
    case ATS_WIRELESS_MESSAGE_CONTROL_REVOKED:
        return field_bit(FIELD_LEASE_ID)
             | field_bit(FIELD_LEASE_EPOCH)
             | field_bit(FIELD_CONTROL_REASON);
    case ATS_WIRELESS_MESSAGE_CONTROL_RELEASE:
        return field_bit(FIELD_LEASE_ID) | field_bit(FIELD_LEASE_EPOCH);
    case ATS_WIRELESS_MESSAGE_KEY_ACTION:
        return field_bit(FIELD_LEASE_ID)
             | field_bit(FIELD_LEASE_EPOCH)
             | field_bit(FIELD_ACTION_ID)
             | field_bit(FIELD_KEY_CODE)
             | field_bit(FIELD_SENSITIVE);
    case ATS_WIRELESS_MESSAGE_KEY_RESULT:
        return field_bit(FIELD_ACTION_ID) | field_bit(FIELD_KEY_RESULT);
    case ATS_WIRELESS_MESSAGE_PING:
    case ATS_WIRELESS_MESSAGE_PONG:
        return field_bit(FIELD_PING_NONCE);
    case ATS_WIRELESS_MESSAGE_AREA_REQUEST:
        return field_bit(FIELD_SCOPE_MASK)
             | field_bit(FIELD_DESIRED_ARMED_MASK)
             | field_bit(FIELD_AREA_CODE);
    case ATS_WIRELESS_MESSAGE_AREA_PROGRESS:
        return field_bit(FIELD_AREA_ACTIVE)
             | field_bit(FIELD_AREA_ARM)
             | field_bit(FIELD_AREA_RESULT)
             | field_bit(FIELD_AREA_TOTAL)
             | field_bit(FIELD_AREA_COMPLETED)
             | field_bit(FIELD_AREA_CURRENT)
             | field_bit(FIELD_AREA_BATCH)
             | field_bit(FIELD_AREA_DETAIL);
    case ATS_WIRELESS_MESSAGE_CONFIG_REQUEST:
        return 0U;
    case ATS_WIRELESS_MESSAGE_CONFIG_PAYLOAD:
        return field_bit(FIELD_CONFIG_AREA_NAMES)
             | field_bit(FIELD_CONFIG_PROFILE_NAMES)
             | field_bit(FIELD_CONFIG_PROFILE_MASKS)
             | field_bit(FIELD_CONFIG_REVISION);
    case ATS_WIRELESS_MESSAGE_ERROR:
        return field_bit(FIELD_ERROR_CODE);
    case ATS_WIRELESS_MESSAGE_PANEL_NAME:
        return field_bit(FIELD_PANEL_NAME);
    default:
        return UINT64_MAX;
    }
}

static bool decode_specific_field(ats_wireless_message_t *message, uint8_t id,
                                  uint8_t type, const uint8_t *value,
                                  size_t length)
{
    switch (message->type) {
    case ATS_WIRELESS_MESSAGE_HELLO:
        if (id != FIELD_CAPABILITIES
                || !field_shape(type, length, FIELD_TYPE_U32, 4U)) {
            return false;
        }
        message->payload.hello.capabilities = read_value_u32(value);
        return true;
    case ATS_WIRELESS_MESSAGE_WELCOME:
        if (id != FIELD_STATE_REVISION
                || !field_shape(type, length, FIELD_TYPE_U64, 8U)) {
            return false;
        }
        message->payload.welcome.state_revision = read_value_u64(value);
        return true;
    case ATS_WIRELESS_MESSAGE_STATE_SNAPSHOT:
    case ATS_WIRELESS_MESSAGE_STATE_DELTA:
        if (id != FIELD_STATE_DATA || type != FIELD_TYPE_BYTES
                || length == 0U
                || length > ATS_WIRELESS_STATE_DATA_CAPACITY) {
            return false;
        }
        message->payload.state.length = (uint16_t)length;
        memcpy(message->payload.state.data, value, length);
        return true;
    case ATS_WIRELESS_MESSAGE_BUZZER_EVENT:
        if (id == FIELD_BUZZER_ACTION
                && field_shape(type, length, FIELD_TYPE_U8, 1U)
                && value[0] >= 1U && value[0] <= 5U) {
            message->payload.buzzer.action = value[0];
            return true;
        }
        if (id == FIELD_BUZZER_EVENT_ID
                && field_shape(type, length, FIELD_TYPE_U32, 4U)) {
            message->payload.buzzer.event_id = read_value_u32(value);
            return true;
        }
        return false;
    case ATS_WIRELESS_MESSAGE_RESYNC_REQUEST:
        if (id != FIELD_STATE_REVISION
                || !field_shape(type, length, FIELD_TYPE_U64, 8U)) {
            return false;
        }
        message->payload.resync.known_revision = read_value_u64(value);
        return true;
    case ATS_WIRELESS_MESSAGE_CONTROL_REQUEST:
    case ATS_WIRELESS_MESSAGE_CONFIG_REQUEST:
        return false;
    case ATS_WIRELESS_MESSAGE_CONTROL_GRANTED:
        if (id == FIELD_LEASE_ID
                && field_shape(type, length, FIELD_TYPE_BYTES,
                               ATS_WIRELESS_ID_SIZE)) {
            memcpy(message->payload.control_granted.lease_id, value, length);
            return true;
        }
        if (id == FIELD_LEASE_EPOCH
                && field_shape(type, length, FIELD_TYPE_U64, 8U)) {
            message->payload.control_granted.epoch = read_value_u64(value);
            return true;
        }
        if (id == FIELD_LEASE_DURATION_MS
                && field_shape(type, length, FIELD_TYPE_U32, 4U)) {
            message->payload.control_granted.duration_ms =
                read_value_u32(value);
            return true;
        }
        return false;
    case ATS_WIRELESS_MESSAGE_CONTROL_DENIED:
        if (id != FIELD_CONTROL_REASON
                || !field_shape(type, length, FIELD_TYPE_U8, 1U)
                || value[0] < ATS_WIRELESS_CONTROL_DENIED_BUSY
                || value[0] > ATS_WIRELESS_CONTROL_DENIED_INCOMPATIBLE) {
            return false;
        }
        message->payload.control_denied.reason =
            (ats_wireless_control_reason_t)value[0];
        return true;
    case ATS_WIRELESS_MESSAGE_CONTROL_REVOKED:
        if (id == FIELD_LEASE_ID
                && field_shape(type, length, FIELD_TYPE_BYTES,
                               ATS_WIRELESS_ID_SIZE)) {
            memcpy(message->payload.control_revoked.lease_id, value, length);
            return true;
        }
        if (id == FIELD_LEASE_EPOCH
                && field_shape(type, length, FIELD_TYPE_U64, 8U)) {
            message->payload.control_revoked.epoch = read_value_u64(value);
            return true;
        }
        if (id == FIELD_CONTROL_REASON
                && field_shape(type, length, FIELD_TYPE_U8, 1U)
                && value[0] >= ATS_WIRELESS_CONTROL_DENIED_BUSY
                && value[0] <= ATS_WIRELESS_CONTROL_DENIED_INCOMPATIBLE) {
            message->payload.control_revoked.reason =
                (ats_wireless_control_reason_t)value[0];
            return true;
        }
        return false;
    case ATS_WIRELESS_MESSAGE_CONTROL_RELEASE:
        if (id == FIELD_LEASE_ID
                && field_shape(type, length, FIELD_TYPE_BYTES,
                               ATS_WIRELESS_ID_SIZE)) {
            memcpy(message->payload.control_release.lease_id, value, length);
            return true;
        }
        if (id == FIELD_LEASE_EPOCH
                && field_shape(type, length, FIELD_TYPE_U64, 8U)) {
            message->payload.control_release.epoch = read_value_u64(value);
            return true;
        }
        return false;
    case ATS_WIRELESS_MESSAGE_KEY_ACTION:
        if (id == FIELD_LEASE_ID
                && field_shape(type, length, FIELD_TYPE_BYTES,
                               ATS_WIRELESS_ID_SIZE)) {
            memcpy(message->payload.key_action.lease_id, value, length);
            return true;
        }
        if (id == FIELD_LEASE_EPOCH
                && field_shape(type, length, FIELD_TYPE_U64, 8U)) {
            message->payload.key_action.epoch = read_value_u64(value);
            return true;
        }
        if (id == FIELD_ACTION_ID
                && field_shape(type, length, FIELD_TYPE_U64, 8U)) {
            message->payload.key_action.action_id = read_value_u64(value);
            return true;
        }
        if (id == FIELD_KEY_CODE
                && field_shape(type, length, FIELD_TYPE_U8, 1U)) {
            message->payload.key_action.key_code = value[0];
            return true;
        }
        if (id == FIELD_SENSITIVE
                && field_shape(type, length, FIELD_TYPE_BOOL, 1U)
                && value[0] <= 1U) {
            message->payload.key_action.sensitive = value[0] != 0U;
            return true;
        }
        return false;
    case ATS_WIRELESS_MESSAGE_KEY_RESULT:
        if (id == FIELD_ACTION_ID
                && field_shape(type, length, FIELD_TYPE_U64, 8U)) {
            message->payload.key_result.action_id = read_value_u64(value);
            return true;
        }
        if (id == FIELD_KEY_RESULT
                && field_shape(type, length, FIELD_TYPE_U8, 1U)
                && value[0] >= ATS_WIRELESS_KEY_ACCEPTED
                && value[0] <= ATS_WIRELESS_KEY_REJECTED) {
            message->payload.key_result.result =
                (ats_wireless_key_result_t)value[0];
            return true;
        }
        return false;
    case ATS_WIRELESS_MESSAGE_AREA_REQUEST:
        if (id == FIELD_SCOPE_MASK
                && field_shape(type, length, FIELD_TYPE_U16, 2U)) {
            message->payload.area_request.scope_mask = read_value_u16(value);
            return true;
        }
        if (id == FIELD_DESIRED_ARMED_MASK
                && field_shape(type, length, FIELD_TYPE_U16, 2U)) {
            message->payload.area_request.desired_armed_mask =
                read_value_u16(value);
            return true;
        }
        if (id == FIELD_AREA_CODE && type == FIELD_TYPE_STRING
                && length > 0U && length < ATS_WIRELESS_CODE_CAPACITY) {
            memcpy(message->payload.area_request.code, value, length);
            message->payload.area_request.code[length] = '\0';
            return bounded_string_length(message->payload.area_request.code,
                                         ATS_WIRELESS_CODE_CAPACITY) == length;
        }
        return false;
    case ATS_WIRELESS_MESSAGE_AREA_PROGRESS:
        if (!field_shape(type, length,
                         id == FIELD_AREA_ACTIVE || id == FIELD_AREA_ARM
                             ? FIELD_TYPE_BOOL : FIELD_TYPE_U8, 1U)) {
            return false;
        }
        switch (id) {
        case FIELD_AREA_ACTIVE:
            if (value[0] > 1U) {
                return false;
            }
            message->payload.area_progress.active = value[0] != 0U;
            return true;
        case FIELD_AREA_ARM:
            if (value[0] > 1U) {
                return false;
            }
            message->payload.area_progress.arm = value[0] != 0U;
            return true;
        case FIELD_AREA_RESULT:
            message->payload.area_progress.result = value[0];
            return true;
        case FIELD_AREA_TOTAL:
            message->payload.area_progress.operations_total = value[0];
            return true;
        case FIELD_AREA_COMPLETED:
            message->payload.area_progress.operations_completed = value[0];
            return true;
        case FIELD_AREA_CURRENT:
            message->payload.area_progress.current_area = value[0];
            return true;
        case FIELD_AREA_BATCH:
            message->payload.area_progress.current_batch_count = value[0];
            return true;
        case FIELD_AREA_DETAIL:
            message->payload.area_progress.detail_area = value[0];
            return true;
        default:
            return false;
        }
    case ATS_WIRELESS_MESSAGE_PING:
    case ATS_WIRELESS_MESSAGE_PONG:
        if (id != FIELD_PING_NONCE
                || !field_shape(type, length, FIELD_TYPE_U64, 8U)) {
            return false;
        }
        message->payload.ping.nonce = read_value_u64(value);
        return true;
    case ATS_WIRELESS_MESSAGE_CONFIG_PAYLOAD:
        if (id == FIELD_CONFIG_AREA_NAMES
                && field_shape(type, length, FIELD_TYPE_BYTES,
                               CONFIG_AREA_NAMES_SIZE)) {
            /* Validated before the copy, so a hostile payload never reaches
             * the struct the UI reads. */
            if (!config_names_valid(
                    (const char *)value, ATS_WIRELESS_CONFIG_AREA_COUNT,
                    ATS_WIRELESS_CONFIG_AREA_NAME_CAPACITY)) {
                return false;
            }
            memcpy(message->payload.config.area_names, value, length);
            return true;
        }
        if (id == FIELD_CONFIG_PROFILE_NAMES
                && field_shape(type, length, FIELD_TYPE_BYTES,
                               CONFIG_PROFILE_NAMES_SIZE)) {
            if (!config_names_valid(
                    (const char *)value, ATS_WIRELESS_CONFIG_PROFILE_COUNT,
                    ATS_WIRELESS_CONFIG_PROFILE_NAME_CAPACITY)) {
                return false;
            }
            memcpy(message->payload.config.profile_names, value, length);
            return true;
        }
        if (id == FIELD_CONFIG_PROFILE_MASKS
                && field_shape(type, length, FIELD_TYPE_BYTES,
                               CONFIG_PROFILE_MASKS_SIZE)) {
            for (size_t profile = 0;
                    profile < ATS_WIRELESS_CONFIG_PROFILE_COUNT; ++profile) {
                message->payload.config.profile_armed_masks[profile] =
                    (uint16_t)(((uint16_t)value[profile * 2U] << 8)
                               | value[(profile * 2U) + 1U]);
            }
            return true;
        }
        if (id == FIELD_CONFIG_REVISION
                && field_shape(type, length, FIELD_TYPE_U64, 8U)) {
            message->payload.config.config_revision = read_value_u64(value);
            return true;
        }
        return false;
    case ATS_WIRELESS_MESSAGE_ERROR:
        if (id != FIELD_ERROR_CODE
                || !field_shape(type, length, FIELD_TYPE_U16, 2U)) {
            return false;
        }
        message->payload.error.code = read_value_u16(value);
        return true;
    case ATS_WIRELESS_MESSAGE_PANEL_NAME:
        if (id != FIELD_PANEL_NAME || type != FIELD_TYPE_STRING
                || length == 0U || length >= ATS_WIRELESS_NAME_CAPACITY) {
            return false;
        }
        memcpy(message->payload.panel_name.name, value, length);
        message->payload.panel_name.name[length] = '\0';
        return panel_name_length(message->payload.panel_name.name,
                                 ATS_WIRELESS_NAME_CAPACITY) == length;
    default:
        return false;
    }
}

bool ats_wireless_message_decode(const uint8_t *payload, size_t length,
                                 ats_wireless_message_t *message)
{
    if (payload == NULL || message == NULL || length == 0U
            || length > ATS_WIRELESS_MAX_PAYLOAD) {
        return false;
    }

    ats_wireless_message_t candidate;
    memset(&candidate, 0, sizeof(candidate));
    size_t position = 0;
    uint8_t previous_id = 0;
    uint64_t common_fields = 0;
    uint64_t specific_fields = 0;

    while (position < length) {
        if (length - position < 4U) {
            return false;
        }
        const uint8_t id = payload[position++];
        const uint8_t type = payload[position++];
        const size_t field_length =
            ((size_t)payload[position] << 8) | payload[position + 1U];
        position += 2U;
        if (id <= previous_id || field_length > length - position) {
            return false;
        }
        previous_id = id;
        const uint8_t *value = payload + position;
        position += field_length;

        bool valid = false;
        switch (id) {
        case FIELD_MESSAGE_TYPE:
            valid = field_shape(type, field_length, FIELD_TYPE_U8, 1U)
                 && value[0] >= ATS_WIRELESS_MESSAGE_HELLO
                 && value[0] <= ATS_WIRELESS_MESSAGE_TYPE_LAST;
            if (valid) {
                candidate.type = (ats_wireless_message_type_t)value[0];
            }
            break;
        case FIELD_PROTOCOL_MAJOR:
            valid = field_shape(type, field_length, FIELD_TYPE_U16, 2U);
            if (valid) {
                candidate.protocol_major = read_value_u16(value);
            }
            break;
        case FIELD_PROTOCOL_MINOR:
            valid = field_shape(type, field_length, FIELD_TYPE_U16, 2U);
            if (valid) {
                candidate.protocol_minor = read_value_u16(value);
            }
            break;
        case FIELD_DEVICE_ID:
            valid = type == FIELD_TYPE_STRING && field_length > 0U
                 && field_length < ATS_WIRELESS_DEVICE_ID_CAPACITY;
            if (valid) {
                memcpy(candidate.device_id, value, field_length);
                candidate.device_id[field_length] = '\0';
                valid = device_id_length(candidate.device_id) == field_length;
            }
            break;
        case FIELD_BOOT_ID:
            valid = field_shape(type, field_length, FIELD_TYPE_BYTES,
                                ATS_WIRELESS_ID_SIZE);
            if (valid) {
                memcpy(candidate.boot_id, value, field_length);
            }
            break;
        case FIELD_SEQUENCE:
            valid = field_shape(type, field_length, FIELD_TYPE_U32, 4U);
            if (valid) {
                candidate.sequence = read_value_u32(value);
            }
            break;
        default:
            if (id >= FIELD_CAPABILITIES
                    && candidate.type >= ATS_WIRELESS_MESSAGE_HELLO
                    && candidate.type <= ATS_WIRELESS_MESSAGE_TYPE_LAST) {
                valid = decode_specific_field(
                    &candidate, id, type, value, field_length);
                if (valid) {
                    specific_fields |= field_bit(id);
                }
            }
            break;
        }
        if (!valid) {
            return false;
        }
        if (id <= FIELD_SEQUENCE) {
            common_fields |= field_bit(id);
        }
    }

    const uint64_t required_common =
        field_bit(FIELD_MESSAGE_TYPE)
        | field_bit(FIELD_PROTOCOL_MAJOR)
        | field_bit(FIELD_PROTOCOL_MINOR)
        | field_bit(FIELD_DEVICE_ID)
        | field_bit(FIELD_BOOT_ID)
        | field_bit(FIELD_SEQUENCE);
    const uint64_t required_specific =
        expected_specific_fields(candidate.type);
    if (common_fields != required_common
            || specific_fields != required_specific
            || required_specific == UINT64_MAX) {
        return false;
    }
    *message = candidate;
    return true;
}

void ats_wireless_stream_init(ats_wireless_stream_t *stream)
{
    if (stream != NULL) {
        memset(stream, 0, sizeof(*stream));
    }
}

bool ats_wireless_stream_feed(ats_wireless_stream_t *stream,
                              const uint8_t *data, size_t length,
                              ats_wireless_message_handler_t handler,
                              void *context)
{
    if (stream == NULL || handler == NULL || stream->failed
            || (data == NULL && length > 0U)) {
        return false;
    }

    size_t position = 0;
    while (position < length) {
        if (stream->prefix_length < sizeof(stream->prefix)) {
            const size_t missing = sizeof(stream->prefix)
                                 - stream->prefix_length;
            const size_t available = length - position;
            const size_t copy_length = missing < available
                                     ? missing : available;
            memcpy(stream->prefix + stream->prefix_length,
                   data + position, copy_length);
            stream->prefix_length += copy_length;
            position += copy_length;
            if (stream->prefix_length < sizeof(stream->prefix)) {
                continue;
            }
            stream->payload_length =
                ((uint32_t)stream->prefix[0] << 24)
              | ((uint32_t)stream->prefix[1] << 16)
              | ((uint32_t)stream->prefix[2] << 8)
              | stream->prefix[3];
            if (stream->payload_length == 0U
                    || stream->payload_length > ATS_WIRELESS_MAX_PAYLOAD) {
                stream->failed = true;
                return false;
            }
        }

        const size_t missing = stream->payload_length
                             - stream->payload_received;
        const size_t available = length - position;
        const size_t copy_length = missing < available ? missing : available;
        memcpy(stream->payload + stream->payload_received,
               data + position, copy_length);
        stream->payload_received += copy_length;
        position += copy_length;
        if (stream->payload_received != stream->payload_length) {
            continue;
        }

        ats_wireless_message_t message;
        if (!ats_wireless_message_decode(stream->payload,
                                         stream->payload_length, &message)
                || !handler(&message, context)) {
            stream->failed = true;
            return false;
        }
        stream->prefix_length = 0;
        stream->payload_length = 0;
        stream->payload_received = 0;
    }
    return true;
}

bool ats_wireless_stream_finish(const ats_wireless_stream_t *stream)
{
    return stream != NULL && !stream->failed
        && stream->prefix_length == 0U
        && stream->payload_length == 0U
        && stream->payload_received == 0U;
}

#define FNV_OFFSET_BASIS UINT64_C(0xCBF29CE484222325)
#define FNV_PRIME UINT64_C(0x100000001B3)

uint64_t ats_wireless_config_area_revision(
    const char names[ATS_WIRELESS_CONFIG_AREA_COUNT]
                    [ATS_WIRELESS_CONFIG_AREA_NAME_CAPACITY])
{
    uint64_t hash = FNV_OFFSET_BASIS;
    if (names == NULL) {
        return hash;
    }
    for (size_t area = 0; area < ATS_WIRELESS_CONFIG_AREA_COUNT; ++area) {
        size_t length = 0;
        while (length < ATS_WIRELESS_CONFIG_AREA_NAME_CAPACITY - 1U
                && names[area][length] != '\0') {
            hash = (hash ^ (uint8_t)names[area][length]) * FNV_PRIME;
            ++length;
        }
        hash = (hash ^ 0xFFU) * FNV_PRIME;
    }
    return hash;
}

void ats_wireless_sequence_tracker_init(
    ats_wireless_sequence_tracker_t *tracker)
{
    if (tracker != NULL) {
        memset(tracker, 0, sizeof(*tracker));
    }
}

ats_wireless_sequence_result_t ats_wireless_sequence_observe(
    ats_wireless_sequence_tracker_t *tracker,
    const ats_wireless_message_t *message)
{
    if (tracker == NULL || message == NULL) {
        return ATS_WIRELESS_SEQUENCE_GAP;
    }
    if (!tracker->valid
            || memcmp(tracker->boot_id, message->boot_id,
                      ATS_WIRELESS_ID_SIZE) != 0) {
        tracker->valid = true;
        memcpy(tracker->boot_id, message->boot_id, ATS_WIRELESS_ID_SIZE);
        tracker->last_sequence = message->sequence;
        return ATS_WIRELESS_SEQUENCE_NEW_SESSION;
    }
    if (message->sequence == tracker->last_sequence) {
        return ATS_WIRELESS_SEQUENCE_DUPLICATE;
    }
    if (message->sequence == tracker->last_sequence + 1U) {
        tracker->last_sequence = message->sequence;
        return ATS_WIRELESS_SEQUENCE_NEXT;
    }
    return ATS_WIRELESS_SEQUENCE_GAP;
}
