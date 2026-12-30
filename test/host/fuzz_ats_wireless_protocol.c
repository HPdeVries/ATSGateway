#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ats_wireless_protocol.h"

#define FUZZ_BUFFER_CAPACITY ((ATS_WIRELESS_MAX_PAYLOAD + 4U) * 2U + 32U)
#define DEFAULT_ITERATIONS UINT64_C(250000)

typedef struct {
    uint64_t state;
} fuzz_random_t;

typedef struct {
    size_t accepted;
    bool reject;
} fuzz_handler_context_t;

static uint64_t random_next(fuzz_random_t *random)
{
    uint64_t value = random->state;
    value ^= value >> 12;
    value ^= value << 25;
    value ^= value >> 27;
    random->state = value;
    return value * UINT64_C(2685821657736338717);
}

static size_t random_bounded(fuzz_random_t *random, size_t bound)
{
    return bound == 0U ? 0U : (size_t)(random_next(random) % bound);
}

static uint8_t random_byte(fuzz_random_t *random)
{
    return (uint8_t)random_next(random);
}

static void fill_random(fuzz_random_t *random, uint8_t *data, size_t length)
{
    for (size_t i = 0; i < length; ++i) {
        data[i] = random_byte(random);
    }
}

static bool fuzz_handler(const ats_wireless_message_t *message, void *context)
{
    fuzz_handler_context_t *handler_context = context;
    if (message == NULL || handler_context == NULL) {
        return false;
    }
    ++handler_context->accepted;
    return !handler_context->reject;
}

static void fill_id(uint8_t id[ATS_WIRELESS_ID_SIZE], uint8_t start)
{
    for (size_t i = 0; i < ATS_WIRELESS_ID_SIZE; ++i) {
        id[i] = (uint8_t)(start + i);
    }
}

static void build_valid_message(ats_wireless_message_t *message,
                                ats_wireless_message_type_t type,
                                fuzz_random_t *random)
{
    memset(message, 0, sizeof(*message));
    message->type = type;
    message->protocol_major = ATS_WIRELESS_PROTOCOL_MAJOR;
    message->protocol_minor = ATS_WIRELESS_PROTOCOL_MINOR;
    memcpy(message->device_id, "fuzz-panel", sizeof("fuzz-panel"));
    fill_id(message->boot_id, random_byte(random));
    message->sequence = (uint32_t)random_next(random);

    switch (type) {
    case ATS_WIRELESS_MESSAGE_HELLO:
        message->payload.hello.capabilities = (uint32_t)random_next(random);
        break;
    case ATS_WIRELESS_MESSAGE_WELCOME:
        message->payload.welcome.state_revision = random_next(random);
        break;
    case ATS_WIRELESS_MESSAGE_STATE_SNAPSHOT:
    case ATS_WIRELESS_MESSAGE_STATE_DELTA:
        message->payload.state.length = (uint16_t)(
            1U + random_bounded(random, ATS_WIRELESS_STATE_DATA_CAPACITY));
        fill_random(random, message->payload.state.data,
                    message->payload.state.length);
        break;
    case ATS_WIRELESS_MESSAGE_BUZZER_EVENT:
        message->payload.buzzer.action =
            (uint8_t)(1U + random_bounded(random, 5U));
        message->payload.buzzer.event_id = (uint32_t)random_next(random);
        break;
    case ATS_WIRELESS_MESSAGE_RESYNC_REQUEST:
        message->payload.resync.known_revision = random_next(random);
        break;
    case ATS_WIRELESS_MESSAGE_CONTROL_REQUEST:
        break;
    case ATS_WIRELESS_MESSAGE_CONTROL_GRANTED:
        fill_id(message->payload.control_granted.lease_id,
                random_byte(random));
        message->payload.control_granted.epoch = random_next(random);
        message->payload.control_granted.duration_ms =
            (uint32_t)random_next(random);
        break;
    case ATS_WIRELESS_MESSAGE_CONTROL_DENIED:
        message->payload.control_denied.reason =
            (ats_wireless_control_reason_t)(1U + random_bounded(random, 3U));
        break;
    case ATS_WIRELESS_MESSAGE_CONTROL_REVOKED:
        fill_id(message->payload.control_revoked.lease_id,
                random_byte(random));
        message->payload.control_revoked.epoch = random_next(random);
        message->payload.control_revoked.reason =
            (ats_wireless_control_reason_t)(1U + random_bounded(random, 3U));
        break;
    case ATS_WIRELESS_MESSAGE_CONTROL_RELEASE:
        fill_id(message->payload.control_release.lease_id,
                random_byte(random));
        message->payload.control_release.epoch = random_next(random);
        break;
    case ATS_WIRELESS_MESSAGE_KEY_ACTION:
        fill_id(message->payload.key_action.lease_id, random_byte(random));
        message->payload.key_action.epoch = random_next(random);
        message->payload.key_action.action_id = random_next(random);
        message->payload.key_action.key_code = random_byte(random);
        message->payload.key_action.sensitive =
            random_bounded(random, 2U) != 0U;
        break;
    case ATS_WIRELESS_MESSAGE_KEY_RESULT:
        message->payload.key_result.action_id = random_next(random);
        message->payload.key_result.result =
            (ats_wireless_key_result_t)(1U + random_bounded(random, 6U));
        break;
    case ATS_WIRELESS_MESSAGE_PING:
    case ATS_WIRELESS_MESSAGE_PONG:
        message->payload.ping.nonce = random_next(random);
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
        message->payload.error.code = (uint16_t)random_next(random);
        break;
    case ATS_WIRELESS_MESSAGE_PANEL_NAME:
        memcpy(message->payload.panel_name.name, "Achterdeur",
               sizeof("Achterdeur"));
        break;
    }
}

static size_t append_valid_frame(uint8_t *data, size_t length,
                                 size_t capacity, fuzz_random_t *random)
{
    ats_wireless_message_t message;
    const ats_wireless_message_type_t type =
        (ats_wireless_message_type_t)(ATS_WIRELESS_MESSAGE_HELLO
            + random_bounded(random, ATS_WIRELESS_MESSAGE_TYPE_LAST));
    build_valid_message(&message, type, random);
    size_t encoded_length = 0;
    if (!ats_wireless_message_encode(&message, data + length,
                                     capacity - length, &encoded_length)) {
        fprintf(stderr, "failed to encode valid fuzz seed\n");
        exit(EXIT_FAILURE);
    }
    return length + encoded_length;
}

static size_t mutate_frame(uint8_t *data, size_t length, size_t capacity,
                           fuzz_random_t *random)
{
    const size_t mutations = 1U + random_bounded(random, 8U);
    for (size_t mutation = 0; mutation < mutations; ++mutation) {
        switch (random_bounded(random, 6U)) {
        case 0:
            if (length > 0U) {
                data[random_bounded(random, length)] ^=
                    (uint8_t)(1U << random_bounded(random, CHAR_BIT));
            }
            break;
        case 1:
            if (length > 0U) {
                data[random_bounded(random, length)] = random_byte(random);
            }
            break;
        case 2:
            length = random_bounded(random, length + 1U);
            break;
        case 3:
            if (length < capacity) {
                const size_t position = random_bounded(random, length + 1U);
                memmove(data + position + 1U, data + position,
                        length - position);
                data[position] = random_byte(random);
                ++length;
            }
            break;
        case 4:
            if (length > 0U) {
                const size_t position = random_bounded(random, length);
                memmove(data + position, data + position + 1U,
                        length - position - 1U);
                --length;
            }
            break;
        case 5:
            if (length >= 4U) {
                const uint32_t prefix = (uint32_t)random_next(random);
                data[0] = (uint8_t)(prefix >> 24);
                data[1] = (uint8_t)(prefix >> 16);
                data[2] = (uint8_t)(prefix >> 8);
                data[3] = (uint8_t)prefix;
            }
            break;
        }
    }
    return length;
}

static void feed_fragmented(const uint8_t *data, size_t length,
                            fuzz_random_t *random, bool reject_handler)
{
    ats_wireless_stream_t stream;
    ats_wireless_stream_init(&stream);
    fuzz_handler_context_t context = {
        .reject = reject_handler,
    };
    size_t position = 0;

    (void)ats_wireless_stream_feed(
        &stream, NULL, 0U, fuzz_handler, &context);
    while (position < length && !stream.failed) {
        size_t chunk = 1U + random_bounded(random, 97U);
        if (chunk > length - position) {
            chunk = length - position;
        }
        (void)ats_wireless_stream_feed(
            &stream, data + position, chunk, fuzz_handler, &context);
        position += chunk;
    }
    (void)ats_wireless_stream_finish(&stream);
}

static void run_iteration(uint64_t iteration, fuzz_random_t *random,
                          uint8_t buffer[FUZZ_BUFFER_CAPACITY])
{
    size_t length;
    if ((iteration & 1U) == 0U) {
        length = append_valid_frame(buffer, 0U, FUZZ_BUFFER_CAPACITY, random);
        if (random_bounded(random, 3U) == 0U) {
            length = append_valid_frame(
                buffer, length, FUZZ_BUFFER_CAPACITY, random);
        }
        length = mutate_frame(
            buffer, length, FUZZ_BUFFER_CAPACITY, random);
    } else {
        length = random_bounded(random, FUZZ_BUFFER_CAPACITY + 1U);
        fill_random(random, buffer, length);
        if (length >= 4U && random_bounded(random, 2U) == 0U) {
            const uint32_t declared =
                (uint32_t)random_bounded(random, ATS_WIRELESS_MAX_PAYLOAD + 1U);
            buffer[0] = (uint8_t)(declared >> 24);
            buffer[1] = (uint8_t)(declared >> 16);
            buffer[2] = (uint8_t)(declared >> 8);
            buffer[3] = (uint8_t)declared;
        }
    }
    feed_fragmented(buffer, length, random,
                    random_bounded(random, 64U) == 0U);
}

static uint64_t parse_iterations(int argc, char **argv)
{
    if (argc < 2) {
        return DEFAULT_ITERATIONS;
    }
    errno = 0;
    char *end = NULL;
    const uintmax_t parsed = strtoumax(argv[1], &end, 10);
    if (errno != 0 || end == argv[1] || *end != '\0' || parsed == 0U
            || parsed > UINT64_MAX) {
        fprintf(stderr, "invalid iteration count: %s\n", argv[1]);
        exit(EXIT_FAILURE);
    }
    return (uint64_t)parsed;
}

static void verify_valid_seed(fuzz_random_t *random,
                              uint8_t buffer[FUZZ_BUFFER_CAPACITY])
{
    const size_t length = append_valid_frame(
        buffer, 0U, FUZZ_BUFFER_CAPACITY, random);
    ats_wireless_stream_t stream;
    ats_wireless_stream_init(&stream);
    fuzz_handler_context_t context = {0};
    if (!ats_wireless_stream_feed(
            &stream, buffer, length, fuzz_handler, &context)
            || !ats_wireless_stream_finish(&stream)
            || context.accepted != 1U) {
        fprintf(stderr, "valid seed failed parser self-check\n");
        exit(EXIT_FAILURE);
    }
}

int main(int argc, char **argv)
{
    const uint64_t iterations = parse_iterations(argc, argv);
    fuzz_random_t random = {
        .state = UINT64_C(0xD1B54A32D192ED03),
    };
    uint8_t *buffer = malloc(FUZZ_BUFFER_CAPACITY);
    if (buffer == NULL) {
        fprintf(stderr, "failed to allocate fuzz buffer\n");
        return EXIT_FAILURE;
    }

    verify_valid_seed(&random, buffer);
    for (uint64_t iteration = 0; iteration < iterations; ++iteration) {
        run_iteration(iteration, &random, buffer);
    }
    free(buffer);
    printf("PASS  fuzz_ats_wireless_protocol (%" PRIu64 " iterations)\n",
           iterations);
    return EXIT_SUCCESS;
}
