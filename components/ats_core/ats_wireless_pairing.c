#include "ats_wireless_pairing.h"

#include <stdio.h>
#include <string.h>

#define PAIR_MAGIC UINT32_C(0x41545047)
#define PAIR_WIRE_VERSION 1U
#define PAIR_FIXED_SIZE 43U

static size_t bounded_length(const char *value, size_t capacity)
{
    if (value == NULL) {
        return 0U;
    }
    size_t length = 0U;
    while (length < capacity && value[length] != '\0') {
        const unsigned char character = (unsigned char)value[length];
        if (character < 0x20U || character == 0x7fU) {
            return 0U;
        }
        ++length;
    }
    return length < capacity ? length : 0U;
}

static bool valid_device_id(const char *value)
{
    const size_t length = bounded_length(
        value, ATS_PAIRING_DEVICE_ID_CAPACITY);
    if (length == 0U) {
        return false;
    }
    for (size_t index = 0U; index < length; ++index) {
        const unsigned char character = (unsigned char)value[index];
        if (!((character >= 'a' && character <= 'z')
                || (character >= 'A' && character <= 'Z')
                || (character >= '0' && character <= '9')
                || character == '-' || character == '_'
                || character == '.')) {
            return false;
        }
    }
    return true;
}

static bool certificate_valid(const char *certificate, size_t *length)
{
    static const char header[] = "-----BEGIN CERTIFICATE-----";
    static const char footer[] = "-----END CERTIFICATE-----";
    *length = 0U;
    while (*length < ATS_PAIRING_CERTIFICATE_PEM_CAPACITY
            && certificate[*length] != '\0') {
        const unsigned char character =
            (unsigned char)certificate[*length];
        if ((character < 0x20U && character != '\r' && character != '\n')
                || character == 0x7fU) {
            return false;
        }
        ++*length;
    }
    if (*length == ATS_PAIRING_CERTIFICATE_PEM_CAPACITY) {
        return false;
    }
    return *length > sizeof(header) + sizeof(footer)
        && memcmp(certificate, header, sizeof(header) - 1U) == 0
        && strstr(certificate, footer) != NULL;
}

static void write_u32(uint8_t output[4], uint32_t value)
{
    output[0] = (uint8_t)(value >> 24);
    output[1] = (uint8_t)(value >> 16);
    output[2] = (uint8_t)(value >> 8);
    output[3] = (uint8_t)value;
}

static uint32_t read_u32(const uint8_t input[4])
{
    return ((uint32_t)input[0] << 24) | ((uint32_t)input[1] << 16)
         | ((uint32_t)input[2] << 8) | input[3];
}

static void write_u16(uint8_t output[2], uint16_t value)
{
    output[0] = (uint8_t)(value >> 8);
    output[1] = (uint8_t)value;
}

static uint16_t read_u16(const uint8_t input[2])
{
    return (uint16_t)(((uint16_t)input[0] << 8) | input[1]);
}

bool ats_wireless_pair_message_encode(
    const ats_wireless_pair_message_t *message,
    uint8_t *output, size_t capacity, size_t *output_length)
{
    if (output_length != NULL) {
        *output_length = 0U;
    }
    if (message == NULL || output == NULL || output_length == NULL
            || message->type < ATS_WIRELESS_PAIR_REQUEST
            || message->type > ATS_WIRELESS_PAIR_RESULT) {
        return false;
    }
    size_t device_length = 0U;
    size_t name_length = 0U;
    size_t certificate_length = 0U;
    if (message->type == ATS_WIRELESS_PAIR_REQUEST
            || message->type == ATS_WIRELESS_PAIR_RESPONSE) {
        if (!valid_device_id(message->device_id)
                || (name_length = bounded_length(
                    message->name, sizeof(message->name))) == 0U
                || !certificate_valid(
                    message->certificate_pem, &certificate_length)) {
            return false;
        }
        device_length = strlen(message->device_id);
    }
    const size_t payload_length = PAIR_FIXED_SIZE + device_length
                                + name_length + certificate_length;
    if (payload_length > ATS_WIRELESS_PAIRING_MAX_FRAME
            || capacity < payload_length + 4U) {
        return false;
    }
    write_u32(output, (uint32_t)payload_length);
    uint8_t *payload = output + 4U;
    write_u32(payload, PAIR_MAGIC);
    payload[4] = PAIR_WIRE_VERSION;
    payload[5] = (uint8_t)message->type;
    payload[6] = (uint8_t)device_length;
    payload[7] = (uint8_t)name_length;
    write_u16(payload + 8U, (uint16_t)certificate_length);
    payload[10] = message->type == ATS_WIRELESS_PAIR_CONFIRM
        ? (message->accepted ? 1U : 0U) : message->result_code;
    memcpy(payload + 11U, message->nonce, sizeof(message->nonce));
    size_t position = PAIR_FIXED_SIZE;
    memcpy(payload + position, message->device_id, device_length);
    position += device_length;
    memcpy(payload + position, message->name, name_length);
    position += name_length;
    memcpy(payload + position, message->certificate_pem, certificate_length);
    *output_length = payload_length + 4U;
    return true;
}

bool ats_wireless_pair_message_decode(
    const uint8_t *payload, size_t length,
    ats_wireless_pair_message_t *message)
{
    if (payload == NULL || message == NULL || length < PAIR_FIXED_SIZE
            || length > ATS_WIRELESS_PAIRING_MAX_FRAME
            || read_u32(payload) != PAIR_MAGIC
            || payload[4] != PAIR_WIRE_VERSION
            || payload[5] < ATS_WIRELESS_PAIR_REQUEST
            || payload[5] > ATS_WIRELESS_PAIR_RESULT) {
        return false;
    }
    const size_t device_length = payload[6];
    const size_t name_length = payload[7];
    const size_t certificate_length = read_u16(payload + 8U);
    if (device_length >= ATS_PAIRING_DEVICE_ID_CAPACITY
            || name_length >= ATS_PAIRING_NAME_CAPACITY
            || certificate_length >= ATS_PAIRING_CERTIFICATE_PEM_CAPACITY
            || PAIR_FIXED_SIZE + device_length + name_length
                              + certificate_length != length) {
        return false;
    }
    ats_wireless_pair_message_t candidate = {
        .type = (ats_wireless_pair_message_type_t)payload[5],
    };
    candidate.accepted = payload[10] == 1U;
    candidate.result_code = payload[10];
    memcpy(candidate.nonce, payload + 11U, sizeof(candidate.nonce));
    size_t position = PAIR_FIXED_SIZE;
    memcpy(candidate.device_id, payload + position, device_length);
    position += device_length;
    memcpy(candidate.name, payload + position, name_length);
    position += name_length;
    memcpy(candidate.certificate_pem, payload + position,
           certificate_length);
    if (candidate.type == ATS_WIRELESS_PAIR_REQUEST
            || candidate.type == ATS_WIRELESS_PAIR_RESPONSE) {
        size_t checked_certificate_length = 0U;
        if (!valid_device_id(candidate.device_id)
                || bounded_length(candidate.name, sizeof(candidate.name)) == 0U
                || !certificate_valid(candidate.certificate_pem,
                                       &checked_certificate_length)
                || checked_certificate_length != certificate_length) {
            return false;
        }
    } else if (device_length != 0U || name_length != 0U
            || certificate_length != 0U
            || (candidate.type == ATS_WIRELESS_PAIR_CONFIRM
                && payload[10] > 1U)) {
        return false;
    }
    *message = candidate;
    return true;
}

void ats_wireless_pair_stream_init(ats_wireless_pair_stream_t *stream)
{
    if (stream != NULL) {
        memset(stream, 0, sizeof(*stream));
    }
}

bool ats_wireless_pair_stream_feed(
    ats_wireless_pair_stream_t *stream, const uint8_t *data, size_t length,
    ats_wireless_pair_handler_t handler, void *context)
{
    if (stream == NULL || (data == NULL && length > 0U)
            || handler == NULL || stream->failed) {
        return false;
    }
    size_t position = 0U;
    while (position < length) {
        while (stream->prefix_length < sizeof(stream->prefix)
                && position < length) {
            stream->prefix[stream->prefix_length++] = data[position++];
        }
        if (stream->prefix_length < sizeof(stream->prefix)) {
            continue;
        }
        if (stream->payload_length == 0U) {
            stream->payload_length = read_u32(stream->prefix);
            if (stream->payload_length < PAIR_FIXED_SIZE
                    || stream->payload_length
                        > ATS_WIRELESS_PAIRING_MAX_FRAME) {
                stream->failed = true;
                return false;
            }
        }
        const size_t missing = stream->payload_length
                             - stream->payload_received;
        const size_t available = length - position;
        const size_t take = missing < available ? missing : available;
        memcpy(stream->payload + stream->payload_received,
               data + position, take);
        stream->payload_received += take;
        position += take;
        if (stream->payload_received != stream->payload_length) {
            continue;
        }
        ats_wireless_pair_message_t message;
        if (!ats_wireless_pair_message_decode(
                stream->payload, stream->payload_length, &message)
                || !handler(&message, context)) {
            stream->failed = true;
            return false;
        }
        stream->prefix_length = 0U;
        stream->payload_length = 0U;
        stream->payload_received = 0U;
    }
    return true;
}

static bool transcript_add(uint8_t *output, size_t capacity,
                           size_t *position, const void *data, size_t length)
{
    if (length > capacity - *position) {
        return false;
    }
    memcpy(output + *position, data, length);
    *position += length;
    return true;
}

bool ats_wireless_pair_build_transcript(
    const char *master_device_id,
    const uint8_t master_fingerprint[ATS_PAIRING_FINGERPRINT_SIZE],
    const uint8_t master_nonce[ATS_WIRELESS_PAIRING_NONCE_SIZE],
    const char *slave_device_id,
    const uint8_t slave_fingerprint[ATS_PAIRING_FINGERPRINT_SIZE],
    const uint8_t slave_nonce[ATS_WIRELESS_PAIRING_NONCE_SIZE],
    uint8_t *output, size_t capacity, size_t *output_length)
{
    static const uint8_t domain[] = "ATS-TOUCH-PAIRING-V1";
    if (output_length != NULL) {
        *output_length = 0U;
    }
    if (!valid_device_id(master_device_id)
            || !valid_device_id(slave_device_id)
            || master_fingerprint == NULL || master_nonce == NULL
            || slave_fingerprint == NULL || slave_nonce == NULL
            || output == NULL || output_length == NULL) {
        return false;
    }
    const size_t master_length = strlen(master_device_id);
    const size_t slave_length = strlen(slave_device_id);
    size_t position = 0U;
    const uint8_t lengths[2] = {
        (uint8_t)master_length, (uint8_t)slave_length,
    };
    if (!(transcript_add(output, capacity, &position,
                         domain, sizeof(domain) - 1U)
          && transcript_add(output, capacity, &position, lengths, 1U)
          && transcript_add(output, capacity, &position,
                            master_device_id, master_length)
          && transcript_add(output, capacity, &position,
                            master_fingerprint,
                            ATS_PAIRING_FINGERPRINT_SIZE)
          && transcript_add(output, capacity, &position, master_nonce,
                            ATS_WIRELESS_PAIRING_NONCE_SIZE)
          && transcript_add(output, capacity, &position, lengths + 1U, 1U)
          && transcript_add(output, capacity, &position,
                            slave_device_id, slave_length)
          && transcript_add(output, capacity, &position,
                            slave_fingerprint,
                            ATS_PAIRING_FINGERPRINT_SIZE)
          && transcript_add(output, capacity, &position, slave_nonce,
                            ATS_WIRELESS_PAIRING_NONCE_SIZE))) {
        return false;
    }
    *output_length = position;
    return true;
}

bool ats_wireless_pair_code_from_digest(
    const uint8_t digest[ATS_WIRELESS_PAIRING_DIGEST_SIZE],
    char code[ATS_WIRELESS_PAIRING_CODE_CAPACITY])
{
    if (digest == NULL || code == NULL) {
        return false;
    }
    const uint32_t value = read_u32(digest) % UINT32_C(1000000);
    return snprintf(code, ATS_WIRELESS_PAIRING_CODE_CAPACITY,
                    "%06u", (unsigned)value) == 6;
}

#ifndef ESP_PLATFORM

bool ats_wireless_pairing_configure(
    const ats_wireless_pairing_config_t *config)
{
    (void)config;
    return false;
}

void ats_wireless_pairing_set_network_available(bool available)
{
    (void)available;
}

bool ats_wireless_pairing_open_window(uint32_t seconds)
{
    (void)seconds;
    return false;
}

bool ats_wireless_pairing_begin(
    const ats_wireless_discovery_result_t *master)
{
    (void)master;
    return false;
}

bool ats_wireless_pairing_confirm(bool accepted)
{
    (void)accepted;
    return false;
}

void ats_wireless_pairing_cancel(void)
{
}

void ats_wireless_pairing_get_status(ats_wireless_pairing_status_t *status)
{
    if (status != NULL) {
        memset(status, 0, sizeof(*status));
        status->state = ATS_WIRELESS_PAIRING_IDLE;
        snprintf(status->status_text, sizeof(status->status_text),
                 "Niet beschikbaar");
    }
}

#endif
