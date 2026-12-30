#include "ats_wireless_pairing.h"

#include "ats_wireless_link.h"
#include "ats_wireless_master.h"

#ifdef ESP_PLATFORM

#include <errno.h>
#include <inttypes.h>
#include <netdb.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include "esp_heap_caps.h"
#include "esp_random.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_tls.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lwip/inet.h"
#include "mbedtls/platform_util.h"
#include "mbedtls/ssl.h"
#include "psa/crypto.h"

#ifndef MBEDTLS_SSL_KEEP_PEER_CERTIFICATE
#error "Secure pairing requires MBEDTLS_SSL_KEEP_PEER_CERTIFICATE"
#endif

/* Was 20480 while the frame reassembly stream, the captured message, the
 * read buffer and the outgoing confirmation still lived on this stack. Those
 * four are now one heap block of a little over four kilobytes, so the same
 * field-proven headroom survives a four-kilobyte smaller stack. Sizing beyond
 * this should follow the "minimum free stack" that finish_task() logs, not a
 * guess. */
#define PAIR_TASK_STACK 16384U
#define PAIR_TASK_PRIORITY 4U
#define PAIR_IO_TIMEOUT_MS 10000U
#define PAIR_POLL_TIMEOUT_MS 200U

static const char *TAG = "ats_pairing";

typedef struct {
    SemaphoreHandle_t lock;
    bool configured;
    bool network_available;
    uint32_t generation;
    TaskHandle_t task;
    int listener_fd;
    int io_fd;
    int64_t deadline_us;
    bool local_decision_set;
    bool local_accepted;
    ats_wireless_pairing_config_t config;
    ats_wireless_discovery_result_t selected_master;
    ats_wireless_pairing_status_t status;
} pairing_manager_t;

static pairing_manager_t s_pairing = {
    .listener_fd = -1,
    .io_fd = -1,
};

static bool config_device_id_valid(const char *value)
{
    if (value == NULL) {
        return false;
    }
    size_t length = 0U;
    while (length < ATS_PAIRING_DEVICE_ID_CAPACITY
            && value[length] != '\0') {
        const unsigned char character = (unsigned char)value[length];
        if (!((character >= 'a' && character <= 'z')
                || (character >= 'A' && character <= 'Z')
                || (character >= '0' && character <= '9')
                || character == '-' || character == '_'
                || character == '.')) {
            return false;
        }
        ++length;
    }
    return length > 0U && length < ATS_PAIRING_DEVICE_ID_CAPACITY;
}

static bool config_name_valid(const char *value)
{
    if (value == NULL) {
        return false;
    }
    size_t length = 0U;
    while (length < ATS_PAIRING_NAME_CAPACITY && value[length] != '\0') {
        const unsigned char character = (unsigned char)value[length];
        if (character < 0x20U || character == 0x7fU) {
            return false;
        }
        ++length;
    }
    return length > 0U && length < ATS_PAIRING_NAME_CAPACITY;
}

static void manager_lock(void)
{
    (void)xSemaphoreTake(s_pairing.lock, portMAX_DELAY);
}

static void manager_unlock(void)
{
    (void)xSemaphoreGive(s_pairing.lock);
}

static bool generation_active(uint32_t generation)
{
    manager_lock();
    const bool active = s_pairing.configured
                     && s_pairing.network_available
                     && s_pairing.generation == generation;
    manager_unlock();
    return active;
}

static bool pairing_deadline_reached(void)
{
    manager_lock();
    const bool reached = s_pairing.deadline_us > 0
                      && esp_timer_get_time() >= s_pairing.deadline_us;
    manager_unlock();
    return reached;
}

static void set_status(ats_wireless_pairing_state_t state,
                       const char *text, const char *peer_id,
                       const char *peer_name, const char *code,
                       bool confirmation_needed)
{
    manager_lock();
    s_pairing.status.state = state;
    snprintf(s_pairing.status.status_text,
             sizeof(s_pairing.status.status_text), "%s",
             text != NULL ? text : "");
    snprintf(s_pairing.status.peer_device_id,
             sizeof(s_pairing.status.peer_device_id), "%s",
             peer_id != NULL ? peer_id : "");
    snprintf(s_pairing.status.peer_name,
             sizeof(s_pairing.status.peer_name), "%s",
             peer_name != NULL ? peer_name : "");
    snprintf(s_pairing.status.verification_code,
             sizeof(s_pairing.status.verification_code), "%s",
             code != NULL ? code : "");
    s_pairing.status.local_confirmation_needed = confirmation_needed;
    manager_unlock();
}

static void finish_task(uint32_t generation, bool close_window)
{
    (void)generation;
    const uint32_t stack_free =
        (uint32_t)(uxTaskGetStackHighWaterMark(NULL) * sizeof(StackType_t));
    char final_status[sizeof(s_pairing.status.status_text)];
    if (close_window) {
        ats_wireless_discovery_set_pairable(false);
    }
    manager_lock();
    /* A successor cannot start while this task is still registered, so all
     * handles owned by it can be cleared even after cancel advanced the
     * generation. */
    s_pairing.listener_fd = -1;
    s_pairing.io_fd = -1;
    if (s_pairing.task == xTaskGetCurrentTaskHandle()) {
        s_pairing.task = NULL;
    }
    snprintf(final_status, sizeof(final_status), "%s",
             s_pairing.status.status_text);
    manager_unlock();
    ESP_LOGI(TAG, "pairing task stopped: %s; minimum free stack=%" PRIu32
                  " bytes", final_status, stack_free);
    ats_wireless_link_set_paused(ATS_WIRELESS_LINK_PAUSE_PAIRING, false);
    vTaskDelete(NULL);
}

typedef ssize_t (*pair_read_fn_t)(void *context, uint8_t *data,
                                  size_t length);
typedef ssize_t (*pair_write_fn_t)(void *context, const uint8_t *data,
                                   size_t length);

static ssize_t socket_read(void *context, uint8_t *data, size_t length)
{
    const int socket_fd = (int)(intptr_t)context;
    return recv(socket_fd, data, length, 0);
}

static ssize_t socket_write(void *context, const uint8_t *data, size_t length)
{
    const int socket_fd = (int)(intptr_t)context;
    return send(socket_fd, data, length, 0);
}

static ssize_t tls_read(void *context, uint8_t *data, size_t length)
{
    return esp_tls_conn_read((esp_tls_t *)context, data, length);
}

static ssize_t tls_write(void *context, const uint8_t *data, size_t length)
{
    return esp_tls_conn_write((esp_tls_t *)context, data, length);
}

static bool send_pair_message(void *context, pair_write_fn_t write_fn,
                              const ats_wireless_pair_message_t *message,
                              uint32_t generation)
{
    uint8_t frame[ATS_WIRELESS_PAIRING_MAX_FRAME + 4U];
    size_t frame_length = 0U;
    if (!ats_wireless_pair_message_encode(
            message, frame, sizeof(frame), &frame_length)) {
        return false;
    }
    size_t sent = 0U;
    while (sent < frame_length && generation_active(generation)) {
        const ssize_t result = write_fn(
            context, frame + sent, frame_length - sent);
        if (result == ESP_TLS_ERR_SSL_WANT_READ
                || result == ESP_TLS_ERR_SSL_WANT_WRITE
                || (result < 0 && (errno == EAGAIN
                                   || errno == EWOULDBLOCK))) {
            continue;
        }
        if (result <= 0) {
            return false;
        }
        sent += (size_t)result;
    }
    return sent == frame_length;
}

typedef struct {
    bool received;
    ats_wireless_pair_message_t message;
} pair_capture_t;

/* Frame reassembly needs a 1240-byte stream, a 1144-byte captured message and
 * a read buffer. Nearly three kilobytes in the deepest frame of a task that
 * also runs a TLS handshake is what forced this task's stack to twenty
 * kilobytes, and a twenty-kilobyte contiguous internal allocation is exactly
 * what fails first on a busy panel. It is borrowed from the heap instead. */
typedef struct {
    ats_wireless_pair_stream_t stream;
    pair_capture_t capture;
    uint8_t input[512];
    ats_wireless_pair_message_t outgoing;
} pair_io_buffer_t;

static bool capture_pair_message(
    const ats_wireless_pair_message_t *message, void *context)
{
    pair_capture_t *capture = context;
    if (capture->received) {
        return false;
    }
    capture->received = true;
    capture->message = *message;
    return true;
}

static bool receive_pair_message(void *context, pair_read_fn_t read_fn,
                                 ats_wireless_pair_message_t *message,
                                 uint32_t generation, uint32_t timeout_ms)
{
    pair_io_buffer_t *io = calloc(1U, sizeof(*io));
    if (io == NULL) {
        return false;
    }
    ats_wireless_pair_stream_init(&io->stream);
    const int64_t deadline = esp_timer_get_time()
                           + (int64_t)timeout_ms * 1000;
    bool failed = false;
    while (!io->capture.received && !failed && generation_active(generation)
            && !pairing_deadline_reached()
            && esp_timer_get_time() < deadline) {
        const ssize_t received = read_fn(context, io->input,
                                         sizeof(io->input));
        if (received == ESP_TLS_ERR_SSL_WANT_READ
                || received == ESP_TLS_ERR_SSL_WANT_WRITE
                || (received < 0 && (errno == EAGAIN
                                     || errno == EWOULDBLOCK))) {
            continue;
        }
        if (received <= 0 || !ats_wireless_pair_stream_feed(
                &io->stream, io->input, (size_t)received,
                capture_pair_message, &io->capture)) {
            failed = true;
        }
    }
    const bool received_message = !failed && io->capture.received;
    if (received_message) {
        *message = io->capture.message;
    }
    /* The captured message carries a certificate and a nonce; it never
     * lingers in a freed block. */
    mbedtls_platform_zeroize(io, sizeof(*io));
    free(io);
    return received_message;
}

static void set_socket_timeout(int socket_fd, uint32_t timeout_ms)
{
    const struct timeval timeout = {
        .tv_sec = (time_t)(timeout_ms / 1000U),
        .tv_usec = (suseconds_t)((timeout_ms % 1000U) * 1000U),
    };
    (void)setsockopt(socket_fd, SOL_SOCKET, SO_RCVTIMEO,
                     &timeout, sizeof(timeout));
    (void)setsockopt(socket_fd, SOL_SOCKET, SO_SNDTIMEO,
                     &timeout, sizeof(timeout));
}

static int create_listener(uint16_t port)
{
    const int socket_fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (socket_fd < 0) {
        return -1;
    }
    const int enabled = 1;
    (void)setsockopt(socket_fd, SOL_SOCKET, SO_REUSEADDR,
                     &enabled, sizeof(enabled));
    struct sockaddr_in address = {
        .sin_family = AF_INET,
        .sin_port = htons(port),
        .sin_addr.s_addr = htonl(INADDR_ANY),
    };
    if (bind(socket_fd, (struct sockaddr *)&address, sizeof(address)) != 0
            || listen(socket_fd, 1) != 0) {
        close(socket_fd);
        return -1;
    }
    set_socket_timeout(socket_fd, 500U);
    return socket_fd;
}

static int accept_until_deadline(int listener, uint32_t generation)
{
    while (generation_active(generation)) {
        manager_lock();
        const int64_t deadline = s_pairing.deadline_us;
        manager_unlock();
        if (esp_timer_get_time() >= deadline) {
            return -1;
        }
        const int client = accept(listener, NULL, NULL);
        if (client >= 0) {
            set_socket_timeout(client, PAIR_POLL_TIMEOUT_MS);
            return client;
        }
        if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
            return -1;
        }
    }
    return -1;
}

static int connect_socket(const char *hostname, uint16_t port)
{
    char service[6];
    snprintf(service, sizeof(service), "%u", (unsigned)port);
    struct addrinfo hints = {
        .ai_family = AF_UNSPEC,
        .ai_socktype = SOCK_STREAM,
    };
    struct addrinfo *addresses = NULL;
    if (getaddrinfo(hostname, service, &hints, &addresses) != 0) {
        return -1;
    }
    int connected = -1;
    for (struct addrinfo *address = addresses;
         address != NULL; address = address->ai_next) {
        const int candidate = socket(
            address->ai_family, address->ai_socktype, address->ai_protocol);
        if (candidate >= 0
                && connect(candidate, address->ai_addr,
                           address->ai_addrlen) == 0) {
            connected = candidate;
            break;
        }
        if (candidate >= 0) {
            close(candidate);
        }
    }
    freeaddrinfo(addresses);
    if (connected >= 0) {
        set_socket_timeout(connected, PAIR_POLL_TIMEOUT_MS);
    }
    return connected;
}

static bool tls_peer_fingerprint(
    esp_tls_t *tls, uint8_t fingerprint[ATS_PAIRING_FINGERPRINT_SIZE])
{
    mbedtls_ssl_context *ssl = esp_tls_get_ssl_context(tls);
    const mbedtls_x509_crt *certificate = ssl != NULL
        ? mbedtls_ssl_get_peer_cert(ssl) : NULL;
    if (certificate == NULL || psa_crypto_init() != PSA_SUCCESS) {
        return false;
    }
    size_t digest_length = 0U;
    return psa_hash_compute(
               PSA_ALG_SHA_256, certificate->raw.p, certificate->raw.len,
               fingerprint, ATS_PAIRING_FINGERPRINT_SIZE, &digest_length)
               == PSA_SUCCESS
        && digest_length == ATS_PAIRING_FINGERPRINT_SIZE;
}

static bool compute_verification_code(
    const char *master_id, const uint8_t master_fingerprint[32],
    const uint8_t master_nonce[32], const char *slave_id,
    const uint8_t slave_fingerprint[32], const uint8_t slave_nonce[32],
    char code[ATS_WIRELESS_PAIRING_CODE_CAPACITY])
{
    uint8_t transcript[256];
    size_t transcript_length = 0U;
    uint8_t digest[ATS_WIRELESS_PAIRING_DIGEST_SIZE];
    size_t digest_length = 0U;
    return ats_wireless_pair_build_transcript(
               master_id, master_fingerprint, master_nonce,
               slave_id, slave_fingerprint, slave_nonce,
               transcript, sizeof(transcript), &transcript_length)
        && psa_crypto_init() == PSA_SUCCESS
        && psa_hash_compute(
               PSA_ALG_SHA_256, transcript, transcript_length,
               digest, sizeof(digest), &digest_length) == PSA_SUCCESS
        && digest_length == sizeof(digest)
        && ats_wireless_pair_code_from_digest(digest, code);
}

static bool pair_identity_message_equal(
    const ats_wireless_pair_message_t *left,
    const ats_wireless_pair_message_t *right)
{
    return left->type == right->type
        && strcmp(left->device_id, right->device_id) == 0
        && strcmp(left->name, right->name) == 0
        && strcmp(left->certificate_pem, right->certificate_pem) == 0
        && memcmp(left->nonce, right->nonce, sizeof(left->nonce)) == 0;
}

static bool local_decision(bool *decided, bool *accepted)
{
    manager_lock();
    *decided = s_pairing.local_decision_set;
    *accepted = s_pairing.local_accepted;
    manager_unlock();
    return *decided;
}

static ats_pairing_peer_t peer_from_message(
    const ats_wireless_pair_message_t *message,
    const uint8_t fingerprint[ATS_PAIRING_FINGERPRINT_SIZE])
{
    ats_pairing_peer_t peer = {
        .enabled = true,
        .protocol_major = 1U,
        .protocol_minor = 0U,
        .capabilities = 1U,
    };
    snprintf(peer.device_id, sizeof(peer.device_id), "%s",
             message->device_id);
    snprintf(peer.name, sizeof(peer.name), "%s", message->name);
    snprintf(peer.certificate_pem, sizeof(peer.certificate_pem), "%s",
             message->certificate_pem);
    memcpy(peer.fingerprint, fingerprint, sizeof(peer.fingerprint));
    return peer;
}

static bool wait_server_confirmations(
    esp_tls_t *tls, uint32_t generation, const char *peer_id,
    const char *peer_name, const char *code, bool *both_accepted)
{
    bool remote_decided = false;
    bool remote_accepted = false;
    pair_io_buffer_t *io = calloc(1U, sizeof(*io));
    if (io == NULL) {
        return false;
    }
    ats_wireless_pair_stream_init(&io->stream);
    bool result = false;
    while (generation_active(generation)) {
        bool decided = false;
        bool accepted = false;
        (void)local_decision(&decided, &accepted);
        if (decided && !accepted) {
            *both_accepted = false;
            result = true;
            break;
        }
        if (remote_decided && !remote_accepted) {
            *both_accepted = false;
            result = true;
            break;
        }
        if (decided && accepted && remote_decided && remote_accepted) {
            *both_accepted = true;
            result = true;
            break;
        }
        if (decided && accepted) {
            set_status(ATS_WIRELESS_PAIRING_WAITING_PEER,
                       "Wachten op bevestiging op tweede paneel",
                       peer_id, peer_name, code, false);
        }
        const ssize_t received = tls_read(tls, io->input, sizeof(io->input));
        if (received > 0) {
            if (!ats_wireless_pair_stream_feed(
                    &io->stream, io->input, (size_t)received,
                    capture_pair_message, &io->capture)) {
                break;
            }
            if (io->capture.received) {
                if (io->capture.message.type != ATS_WIRELESS_PAIR_CONFIRM) {
                    break;
                }
                remote_decided = true;
                remote_accepted = io->capture.message.accepted;
            }
        } else if (received != ESP_TLS_ERR_SSL_WANT_READ
                   && received != ESP_TLS_ERR_SSL_WANT_WRITE
                   && !(received < 0 && (errno == EAGAIN
                                         || errno == EWOULDBLOCK))) {
            break;
        }
        manager_lock();
        const bool expired = esp_timer_get_time() >= s_pairing.deadline_us;
        manager_unlock();
        if (expired) {
            break;
        }
    }
    mbedtls_platform_zeroize(io, sizeof(*io));
    free(io);
    return result;
}

static bool wait_slave_confirmation(
    esp_tls_t *tls, uint32_t generation, const char *peer_id,
    const char *peer_name, const char *code, bool *paired)
{
    bool confirmation_sent = false;
    bool accepted = false;
    pair_io_buffer_t *io = calloc(1U, sizeof(*io));
    if (io == NULL) {
        return false;
    }
    ats_wireless_pair_stream_init(&io->stream);
    bool result = false;
    while (generation_active(generation)
            && !pairing_deadline_reached()) {
        bool decided = false;
        (void)local_decision(&decided, &accepted);
        if (decided && !confirmation_sent) {
            io->outgoing = (ats_wireless_pair_message_t) {
                .type = ATS_WIRELESS_PAIR_CONFIRM,
                .accepted = accepted,
            };
            if (!send_pair_message(tls, tls_write, &io->outgoing,
                                   generation)) {
                break;
            }
            confirmation_sent = true;
            if (!accepted) {
                *paired = false;
                result = true;
                break;
            }
            set_status(ATS_WIRELESS_PAIRING_WAITING_PEER,
                       "Wachten op bevestiging op hoofdpaneel",
                       peer_id, peer_name, code, false);
        }

        const ssize_t received = tls_read(tls, io->input, sizeof(io->input));
        if (received > 0) {
            if (!ats_wireless_pair_stream_feed(
                    &io->stream, io->input, (size_t)received,
                    capture_pair_message, &io->capture)) {
                break;
            }
            if (io->capture.received) {
                if (io->capture.message.type != ATS_WIRELESS_PAIR_RESULT
                        || io->capture.message.result_code > 1U
                        || (io->capture.message.result_code == 0U
                            && (!confirmation_sent || !accepted))) {
                    break;
                }
                *paired = io->capture.message.result_code == 0U;
                result = true;
                break;
            }
        } else if (received != ESP_TLS_ERR_SSL_WANT_READ
                   && received != ESP_TLS_ERR_SSL_WANT_WRITE
                   && !(received < 0 && (errno == EAGAIN
                                         || errno == EWOULDBLOCK))) {
            break;
        }
    }
    mbedtls_platform_zeroize(io, sizeof(*io));
    free(io);
    return result;
}

static void master_pairing_task(void *argument)
{
    const uint32_t generation = (uint32_t)(uintptr_t)argument;
    manager_lock();
    const ats_wireless_pairing_config_t local_config = s_pairing.config;
    manager_unlock();
    ats_pairing_identity_t identity;
    if (ats_pairing_identity_load_or_create(
            local_config.device_id, &identity) != ATS_PAIRING_OK) {
        set_status(ATS_WIRELESS_PAIRING_ERROR,
                   "Lokale identiteit niet beschikbaar", NULL, NULL,
                   NULL, false);
        finish_task(generation, true);
        return;
    }
    const int listener = create_listener(ATS_WIRELESS_PAIRING_PORT);
    if (listener < 0) {
        set_status(ATS_WIRELESS_PAIRING_ERROR,
                   "Pairingpoort kon niet worden geopend", NULL, NULL,
                   NULL, false);
        finish_task(generation, true);
        return;
    }
    manager_lock();
    s_pairing.listener_fd = listener;
    manager_unlock();
    ats_wireless_discovery_set_pairable(true);

    int preflight = accept_until_deadline(listener, generation);
    manager_lock();
    s_pairing.io_fd = preflight;
    manager_unlock();
    ats_wireless_pair_message_t request;
    bool valid = preflight >= 0
        && receive_pair_message((void *)(intptr_t)preflight, socket_read,
                                &request, generation, PAIR_IO_TIMEOUT_MS)
        && request.type == ATS_WIRELESS_PAIR_REQUEST;
    uint8_t slave_fingerprint[ATS_PAIRING_FINGERPRINT_SIZE];
    valid = valid && ats_pairing_certificate_fingerprint(
        request.certificate_pem, slave_fingerprint) == ATS_PAIRING_OK;

    ats_wireless_pair_message_t response = {
        .type = ATS_WIRELESS_PAIR_RESPONSE,
    };
    snprintf(response.device_id, sizeof(response.device_id), "%s",
             local_config.device_id);
    snprintf(response.name, sizeof(response.name), "%s",
             local_config.name);
    snprintf(response.certificate_pem, sizeof(response.certificate_pem),
             "%s", identity.certificate_pem);
    esp_fill_random(response.nonce, sizeof(response.nonce));
    if (valid) {
        valid = send_pair_message((void *)(intptr_t)preflight, socket_write,
                                  &response, generation);
    }
    manager_lock();
    s_pairing.io_fd = -1;
    manager_unlock();
    if (preflight >= 0) {
        close(preflight);
    }

    const int client = valid ? accept_until_deadline(listener, generation) : -1;
    manager_lock();
    s_pairing.io_fd = client;
    manager_unlock();
    esp_tls_t *tls = client >= 0 ? esp_tls_init() : NULL;
    if (tls != NULL) {
        esp_tls_cfg_server_t tls_config = {
            .cacert_buf = (const unsigned char *)request.certificate_pem,
            .cacert_bytes = (unsigned int)(
                strlen(request.certificate_pem) + 1U),
            .servercert_buf =
                (const unsigned char *)identity.certificate_pem,
            .servercert_bytes = (unsigned int)(
                strlen(identity.certificate_pem) + 1U),
            .serverkey_buf =
                (const unsigned char *)identity.private_key_pem,
            .serverkey_bytes = (unsigned int)(
                strlen(identity.private_key_pem) + 1U),
        };
        valid = esp_tls_server_session_create(
            &tls_config, client, tls) == 0;
    } else {
        valid = false;
    }
    uint8_t tls_slave_fingerprint[ATS_PAIRING_FINGERPRINT_SIZE];
    valid = valid && tls_peer_fingerprint(tls, tls_slave_fingerprint)
        && memcmp(slave_fingerprint, tls_slave_fingerprint,
                  sizeof(slave_fingerprint)) == 0;
    ats_wireless_pair_message_t encrypted_request;
    valid = valid && receive_pair_message(
        tls, tls_read, &encrypted_request, generation, PAIR_IO_TIMEOUT_MS)
        && pair_identity_message_equal(&request, &encrypted_request)
        && send_pair_message(tls, tls_write, &response, generation);

    char code[ATS_WIRELESS_PAIRING_CODE_CAPACITY] = "";
    valid = valid && compute_verification_code(
        identity.device_id, identity.fingerprint, response.nonce,
        request.device_id, slave_fingerprint, request.nonce, code);
    if (valid) {
        manager_lock();
        s_pairing.local_decision_set = false;
        s_pairing.local_accepted = false;
        manager_unlock();
        set_status(ATS_WIRELESS_PAIRING_VERIFY_CODE,
                   "Vergelijk de code op beide panelen",
                   request.device_id, request.name, code, true);
        bool both_accepted = false;
        valid = wait_server_confirmations(
            tls, generation, request.device_id, request.name, code,
            &both_accepted);
        ats_wireless_pair_message_t result = {
            .type = ATS_WIRELESS_PAIR_RESULT,
            .result_code = both_accepted ? 0U : 1U,
        };
        if (valid && both_accepted) {
            const ats_pairing_peer_t peer = peer_from_message(
                &request, slave_fingerprint);
            valid = ats_pairing_peer_save(&peer) == ATS_PAIRING_OK;
            result.result_code = valid ? 0U : 2U;
            if (valid) {
                /* The TLS listener pins its trust anchors when a session
                 * starts, so it has to pick the new peer up right away
                 * instead of only after a reboot. The link released its task
                 * while nothing was paired; this is the moment it is needed. */
                ats_wireless_master_reload_truststore();
                ats_wireless_link_refresh();
            }
        }
        if (tls != NULL) {
            (void)send_pair_message(tls, tls_write, &result, generation);
        }
        if (valid && both_accepted) {
            set_status(ATS_WIRELESS_PAIRING_PAIRED,
                       "Koppeling opgeslagen", request.device_id,
                       request.name, NULL, false);
        } else if (valid) {
            set_status(ATS_WIRELESS_PAIRING_REJECTED,
                       "Koppeling geannuleerd", request.device_id,
                       request.name, NULL, false);
        }
    }
    if (!valid && generation_active(generation)) {
        const bool expired = pairing_deadline_reached();
        set_status(expired ? ATS_WIRELESS_PAIRING_EXPIRED
                           : ATS_WIRELESS_PAIRING_ERROR,
                   expired ? "Pairingvenster verlopen"
                           : "Pairingverbinding mislukt",
                   NULL, NULL, NULL, false);
    }
    manager_lock();
    s_pairing.listener_fd = -1;
    s_pairing.io_fd = -1;
    manager_unlock();
    if (tls != NULL) {
        esp_tls_server_session_delete(tls);
    }
    if (client >= 0) {
        close(client);
    }
    close(listener);
    finish_task(generation, true);
}

static bool response_matches_discovery(
    const ats_wireless_pair_message_t *response,
    const ats_wireless_discovery_result_t *discovery)
{
    return response->type == ATS_WIRELESS_PAIR_RESPONSE
        && strcmp(response->device_id,
                  discovery->announcement.device_id) == 0
        && strcmp(response->name, discovery->announcement.name) == 0;
}

static void slave_pairing_task(void *argument)
{
    const uint32_t generation = (uint32_t)(uintptr_t)argument;
    manager_lock();
    const ats_wireless_pairing_config_t local_config = s_pairing.config;
    manager_unlock();
    const ats_wireless_discovery_result_t master =
        s_pairing.selected_master;
    ats_pairing_identity_t identity;
    bool valid = ats_pairing_identity_load_or_create(
        local_config.device_id, &identity) == ATS_PAIRING_OK;
    ats_wireless_pair_message_t request = {
        .type = ATS_WIRELESS_PAIR_REQUEST,
    };
    snprintf(request.device_id, sizeof(request.device_id), "%s",
             local_config.device_id);
    snprintf(request.name, sizeof(request.name), "%s",
             local_config.name);
    if (valid) {
        snprintf(request.certificate_pem, sizeof(request.certificate_pem),
                 "%s", identity.certificate_pem);
        esp_fill_random(request.nonce, sizeof(request.nonce));
    }

    const uint16_t port = master.announcement.pairing_port != 0U
        ? master.announcement.pairing_port : ATS_WIRELESS_PAIRING_PORT;
    const char *target = ats_wireless_discovery_result_target(&master);
    const int preflight = valid ? connect_socket(target, port) : -1;
    manager_lock();
    s_pairing.io_fd = preflight;
    manager_unlock();
    valid = preflight >= 0
        && send_pair_message((void *)(intptr_t)preflight, socket_write,
                             &request, generation);
    ats_wireless_pair_message_t response;
    valid = valid && receive_pair_message(
        (void *)(intptr_t)preflight, socket_read, &response,
        generation, PAIR_IO_TIMEOUT_MS)
        && response_matches_discovery(&response, &master);
    manager_lock();
    s_pairing.io_fd = -1;
    manager_unlock();
    if (preflight >= 0) {
        close(preflight);
    }

    uint8_t master_fingerprint[ATS_PAIRING_FINGERPRINT_SIZE];
    valid = valid && ats_pairing_certificate_fingerprint(
        response.certificate_pem, master_fingerprint) == ATS_PAIRING_OK;
    esp_tls_t *tls = valid ? esp_tls_init() : NULL;
    if (tls != NULL) {
        esp_tls_cfg_t tls_config = {
            .cacert_buf =
                (const unsigned char *)response.certificate_pem,
            .cacert_bytes = (unsigned int)(
                strlen(response.certificate_pem) + 1U),
            .clientcert_buf =
                (const unsigned char *)identity.certificate_pem,
            .clientcert_bytes = (unsigned int)(
                strlen(identity.certificate_pem) + 1U),
            .clientkey_buf =
                (const unsigned char *)identity.private_key_pem,
            .clientkey_bytes = (unsigned int)(
                strlen(identity.private_key_pem) + 1U),
            .timeout_ms = (int)PAIR_IO_TIMEOUT_MS,
            .common_name = response.device_id,
            .skip_common_name = false,
        };
        valid = esp_tls_conn_new_sync(
            target, (int)strlen(target), port, &tls_config, tls) == 1;
        int socket_fd = -1;
        valid = valid
             && esp_tls_get_conn_sockfd(tls, &socket_fd) == ESP_OK
             && socket_fd >= 0;
        if (valid) {
            manager_lock();
            s_pairing.io_fd = socket_fd;
            manager_unlock();
            set_socket_timeout(socket_fd, PAIR_POLL_TIMEOUT_MS);
        }
    } else {
        valid = false;
    }
    uint8_t tls_master_fingerprint[ATS_PAIRING_FINGERPRINT_SIZE];
    valid = valid && tls_peer_fingerprint(tls, tls_master_fingerprint)
        && memcmp(master_fingerprint, tls_master_fingerprint,
                  sizeof(master_fingerprint)) == 0
        && send_pair_message(tls, tls_write, &request, generation);
    ats_wireless_pair_message_t encrypted_response;
    valid = valid && receive_pair_message(
        tls, tls_read, &encrypted_response, generation, PAIR_IO_TIMEOUT_MS)
        && pair_identity_message_equal(&response, &encrypted_response);

    char code[ATS_WIRELESS_PAIRING_CODE_CAPACITY] = "";
    valid = valid && compute_verification_code(
        response.device_id, master_fingerprint, response.nonce,
        identity.device_id, identity.fingerprint, request.nonce, code);
    if (valid) {
        manager_lock();
        s_pairing.local_decision_set = false;
        s_pairing.local_accepted = false;
        manager_unlock();
        set_status(ATS_WIRELESS_PAIRING_VERIFY_CODE,
                   "Vergelijk de code op beide panelen",
                   response.device_id, response.name, code, true);
        bool paired = false;
        valid = wait_slave_confirmation(
            tls, generation, response.device_id, response.name, code,
            &paired);
        if (valid && paired) {
            const ats_pairing_peer_t peer = peer_from_message(
                &response, master_fingerprint);
            /* Peers are addressed by device id, so pairing to a different
             * master would leave the previous one in its slot and it would
             * still be picked first. One master means one record. */
            valid = ats_pairing_peer_clear_all() == ATS_PAIRING_OK
                 && ats_pairing_peer_save(&peer) == ATS_PAIRING_OK;
            if (valid) {
                ats_wireless_link_refresh();
            }
        }
        if (valid && paired) {
            set_status(ATS_WIRELESS_PAIRING_PAIRED,
                       "Koppeling opgeslagen", response.device_id,
                       response.name, NULL, false);
        } else if (valid) {
            set_status(ATS_WIRELESS_PAIRING_REJECTED,
                       "Koppeling op een paneel geweigerd",
                       response.device_id,
                       response.name, NULL, false);
        }
    }
    if (!valid && generation_active(generation)) {
        const bool expired = pairing_deadline_reached();
        set_status(expired ? ATS_WIRELESS_PAIRING_EXPIRED
                           : ATS_WIRELESS_PAIRING_ERROR,
                   expired ? "Pairingvenster verlopen"
                           : "Veilige pairingverbinding mislukt",
                   master.announcement.device_id,
                   master.announcement.name, NULL, false);
    }
    manager_lock();
    s_pairing.io_fd = -1;
    manager_unlock();
    if (tls != NULL) {
        (void)esp_tls_conn_destroy(tls);
    }
    finish_task(generation, false);
}

static void interrupt_connections(void)
{
    manager_lock();
    if (s_pairing.listener_fd >= 0) {
        (void)shutdown(s_pairing.listener_fd, SHUT_RDWR);
    }
    if (s_pairing.io_fd >= 0) {
        (void)shutdown(s_pairing.io_fd, SHUT_RDWR);
    }
    manager_unlock();
}

bool ats_wireless_pairing_configure(
    const ats_wireless_pairing_config_t *config)
{
    if (config == NULL || !config_device_id_valid(config->device_id)
            || !config_name_valid(config->name)) {
        return false;
    }
    if (s_pairing.lock == NULL) {
        s_pairing.lock = xSemaphoreCreateMutex();
        if (s_pairing.lock == NULL) {
            return false;
        }
    }
    ats_wireless_pairing_cancel();
    manager_lock();
    s_pairing.config = *config;
    s_pairing.configured = true;
    s_pairing.status.state = config->master
        ? ATS_WIRELESS_PAIRING_IDLE : ATS_WIRELESS_PAIRING_SEARCHING;
    snprintf(s_pairing.status.status_text,
             sizeof(s_pairing.status.status_text), "%s",
             config->master ? "Pairing gesloten" : "Zoeken naar hoofdpaneel");
    manager_unlock();
    return true;
}

void ats_wireless_pairing_set_network_available(bool available)
{
    if (s_pairing.lock == NULL) {
        return;
    }
    manager_lock();
    s_pairing.network_available = available;
    if (!available) {
        ++s_pairing.generation;
    }
    const bool master = s_pairing.config.master;
    manager_unlock();
    if (!available) {
        ats_wireless_discovery_set_pairable(false);
        interrupt_connections();
        set_status(master ? ATS_WIRELESS_PAIRING_IDLE
                          : ATS_WIRELESS_PAIRING_SEARCHING,
                   master ? "Pairing gesloten"
                          : "Wifi offline; zoeken gepauzeerd",
                   NULL, NULL, NULL, false);
    } else if (!master) {
        set_status(ATS_WIRELESS_PAIRING_SEARCHING,
                   "Zoeken naar hoofdpaneel",
                   NULL, NULL, NULL, false);
    }
}

/* A pairing task stack is one large contiguous internal allocation. When it
 * fails, the number that explains it is the largest free block, not the total
 * free heap, so the log carries both and the panel says something the user
 * can act on. */
static void report_pairing_out_of_memory(const char *peer_id,
                                         const char *peer_name)
{
    const uint32_t free_internal = heap_caps_get_free_size(
        MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    const uint32_t largest = heap_caps_get_largest_free_block(
        MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    ESP_LOGE(TAG, "pairing task needs %u bytes; interne heap=%" PRIu32
             " grootste blok=%" PRIu32 " PSRAM=%" PRIu32,
             (unsigned)PAIR_TASK_STACK, free_internal, largest,
             heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    char text[96];
    snprintf(text, sizeof(text),
             "Onvoldoende geheugen voor pairing (%" PRIu32 " KB vrij, "
             "grootste blok %" PRIu32 " KB)",
             free_internal / 1024U, largest / 1024U);
    set_status(ATS_WIRELESS_PAIRING_ERROR, text, peer_id, peer_name, NULL,
               false);
}

bool ats_wireless_pairing_open_window(uint32_t seconds)
{
    if (s_pairing.lock == NULL || seconds == 0U
            || seconds > ATS_WIRELESS_PAIRING_WINDOW_SECONDS) {
        return false;
    }
    manager_lock();
    if (!s_pairing.configured || !s_pairing.config.master
            || !s_pairing.network_available || s_pairing.task != NULL) {
        manager_unlock();
        return false;
    }
    const uint32_t generation = ++s_pairing.generation;
    s_pairing.deadline_us = esp_timer_get_time()
                          + (int64_t)seconds * 1000000;
    s_pairing.local_decision_set = false;
    s_pairing.status.seconds_remaining = seconds;
    s_pairing.status.state = ATS_WIRELESS_PAIRING_WINDOW_OPEN;
    snprintf(s_pairing.status.status_text,
             sizeof(s_pairing.status.status_text),
             "Pairingvenster open");
    manager_unlock();
    /* The master keeps serving the panels it already has: its pairing
     * listener is a separate port and dropping working panels to admit a new
     * one would be a worse trade than the memory it saves. */
    if (xTaskCreatePinnedToCore(
            master_pairing_task, "ats_pair_master", PAIR_TASK_STACK,
            (void *)(uintptr_t)generation, PAIR_TASK_PRIORITY,
            &s_pairing.task, 1) != pdPASS) {
        manager_lock();
        s_pairing.task = NULL;
        manager_unlock();
        report_pairing_out_of_memory(NULL, NULL);
        return false;
    }
    return true;
}

bool ats_wireless_pairing_begin(
    const ats_wireless_discovery_result_t *master)
{
    if (s_pairing.lock == NULL || master == NULL
            || !master->announcement.compatible
            || !master->announcement.pairable
            || master->hostname[0] == '\0') {
        return false;
    }
    manager_lock();
    if (!s_pairing.configured || s_pairing.config.master
            || !s_pairing.network_available || s_pairing.task != NULL) {
        manager_unlock();
        return false;
    }
    const uint32_t generation = ++s_pairing.generation;
    s_pairing.selected_master = *master;
    s_pairing.deadline_us = esp_timer_get_time()
                          + (int64_t)ATS_WIRELESS_PAIRING_WINDOW_SECONDS
                            * 1000000;
    s_pairing.status.state = ATS_WIRELESS_PAIRING_CONNECTING;
    snprintf(s_pairing.status.status_text,
             sizeof(s_pairing.status.status_text),
             "Veilig verbinden met %s", master->announcement.name);
    manager_unlock();
    /* A wireless secondary still holds its previous pairing here, and its
     * reconnect loop would open a second TLS session beside this one. */
    ats_wireless_link_set_paused(ATS_WIRELESS_LINK_PAUSE_PAIRING, true);
    if (xTaskCreatePinnedToCore(
            slave_pairing_task, "ats_pair_slave", PAIR_TASK_STACK,
            (void *)(uintptr_t)generation, PAIR_TASK_PRIORITY,
            &s_pairing.task, 1) != pdPASS) {
        manager_lock();
        s_pairing.task = NULL;
        manager_unlock();
        ats_wireless_link_set_paused(ATS_WIRELESS_LINK_PAUSE_PAIRING, false);
        report_pairing_out_of_memory(master->announcement.device_id,
                                     master->announcement.name);
        return false;
    }
    return true;
}

bool ats_wireless_pairing_confirm(bool accepted)
{
    if (s_pairing.lock == NULL) {
        return false;
    }
    manager_lock();
    if ((s_pairing.status.state != ATS_WIRELESS_PAIRING_VERIFY_CODE
            && s_pairing.status.state != ATS_WIRELESS_PAIRING_WAITING_PEER)
            || s_pairing.local_decision_set) {
        manager_unlock();
        return false;
    }
    s_pairing.local_decision_set = true;
    s_pairing.local_accepted = accepted;
    s_pairing.status.local_confirmation_needed = false;
    manager_unlock();
    return true;
}

void ats_wireless_pairing_cancel(void)
{
    if (s_pairing.lock == NULL) {
        return;
    }
    manager_lock();
    ++s_pairing.generation;
    const bool master = s_pairing.config.master;
    manager_unlock();
    ats_wireless_discovery_set_pairable(false);
    interrupt_connections();
    set_status(master ? ATS_WIRELESS_PAIRING_IDLE
                      : ATS_WIRELESS_PAIRING_SEARCHING,
               master ? "Pairing gesloten" : "Zoeken naar hoofdpaneel",
               NULL, NULL, NULL, false);
}

void ats_wireless_pairing_get_status(ats_wireless_pairing_status_t *status)
{
    if (status == NULL) {
        return;
    }
    if (s_pairing.lock == NULL) {
        memset(status, 0, sizeof(*status));
        status->state = ATS_WIRELESS_PAIRING_IDLE;
        snprintf(status->status_text, sizeof(status->status_text),
                 "Pairing niet geïnitialiseerd");
        return;
    }
    manager_lock();
    *status = s_pairing.status;
    if (s_pairing.deadline_us > 0
            && (status->state == ATS_WIRELESS_PAIRING_WINDOW_OPEN
                || status->state == ATS_WIRELESS_PAIRING_CONNECTING
                || status->state == ATS_WIRELESS_PAIRING_VERIFY_CODE
                || status->state == ATS_WIRELESS_PAIRING_WAITING_PEER)) {
        const int64_t remaining = s_pairing.deadline_us
                                - esp_timer_get_time();
        status->seconds_remaining = remaining > 0
            ? (uint32_t)((remaining + 999999) / 1000000) : 0U;
    }
    manager_unlock();
}

#endif
