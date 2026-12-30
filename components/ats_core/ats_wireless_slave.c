#include "ats_wireless_slave.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ats_wireless_master.h"

static size_t bounded_length(const char *value, size_t capacity)
{
    if (value == NULL) {
        return 0U;
    }
    size_t length = 0U;
    while (length < capacity && value[length] != '\0') {
        ++length;
    }
    return length < capacity ? length : 0U;
}

static bool valid_device_id(const char *device_id)
{
    const size_t length = bounded_length(
        device_id, ATS_PAIRING_DEVICE_ID_CAPACITY);
    if (length == 0U) {
        return false;
    }
    for (size_t index = 0; index < length; ++index) {
        const unsigned char character = (unsigned char)device_id[index];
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

static bool certificate_is_pem(const char *certificate, size_t capacity)
{
    static const char header[] = "-----BEGIN CERTIFICATE-----";
    static const char footer[] = "-----END CERTIFICATE-----";
    const size_t length = bounded_length(certificate, capacity);
    return length > sizeof(header) + sizeof(footer)
        && memcmp(certificate, header, sizeof(header) - 1U) == 0
        && strstr(certificate, footer) != NULL;
}

bool ats_wireless_slave_config_valid(
    const ats_wireless_slave_config_t *config)
{
    return config != NULL
        && valid_device_id(config->device_id)
        && bounded_length(config->host, sizeof(config->host)) > 0U
        && valid_device_id(config->master_common_name)
        && certificate_is_pem(config->master_certificate_pem,
                              sizeof(config->master_certificate_pem));
}

bool ats_wireless_slave_fingerprint_matches(
    const uint8_t expected[ATS_PAIRING_FINGERPRINT_SIZE],
    const uint8_t actual[ATS_PAIRING_FINGERPRINT_SIZE])
{
    return expected != NULL && actual != NULL
        && memcmp(expected, actual, ATS_PAIRING_FINGERPRINT_SIZE) == 0;
}

const char *ats_wireless_slave_status_text(
    ats_wireless_slave_status_t status)
{
    switch (status) {
    case ATS_WIRELESS_SLAVE_OFFLINE:
        return "Offline";
    case ATS_WIRELESS_SLAVE_CONNECTING:
        return "Verbinden";
    case ATS_WIRELESS_SLAVE_NEGOTIATING:
        return "Verbinding controleren";
    case ATS_WIRELESS_SLAVE_WAITING_SNAPSHOT:
        return "Wachten op paneelstatus";
    case ATS_WIRELESS_SLAVE_ONLINE:
        return "Online";
    case ATS_WIRELESS_SLAVE_RESYNCING:
        return "Paneelstatus vernieuwen";
    case ATS_WIRELESS_SLAVE_INCOMPATIBLE:
        return "Niet compatibele firmware";
    case ATS_WIRELESS_SLAVE_PROTOCOL_ERROR:
        return "Verbindingsfout";
    default:
        return "Onbekende verbindingsstatus";
    }
}

const char *ats_wireless_slave_control_text(
    ats_wireless_slave_control_t control)
{
    switch (control) {
    case ATS_WIRELESS_SLAVE_CONTROL_NONE:
        return "Bediening vrij";
    case ATS_WIRELESS_SLAVE_CONTROL_REQUESTED:
        return "Bediening aanvragen";
    case ATS_WIRELESS_SLAVE_CONTROL_HELD:
        return "Bediening actief";
    case ATS_WIRELESS_SLAVE_CONTROL_ELSEWHERE:
        return "Paneel wordt elders bediend";
    default:
        return "Onbekende bedienstatus";
    }
}

const char *ats_wireless_slave_reason_text(
    ats_wireless_slave_reason_t reason)
{
    switch (reason) {
    case ATS_WIRELESS_SLAVE_REASON_NONE:
        return "";
    case ATS_WIRELESS_SLAVE_REASON_NO_IDENTITY:
        return "Dit paneel heeft geen geldige apparaatidentiteit.";
    case ATS_WIRELESS_SLAVE_REASON_PINNED_CERT_INVALID:
        return "De opgeslagen koppeling is onbruikbaar; koppel opnieuw.";
    case ATS_WIRELESS_SLAVE_REASON_MASTER_NOT_FOUND:
        return "Hoofdpaneel niet gevonden op het netwerk.";
    case ATS_WIRELESS_SLAVE_REASON_CONNECTION_REFUSED:
        return "Hoofdpaneel accepteert geen paneelverbinding. "
               "Werk het hoofdpaneel bij.";
    case ATS_WIRELESS_SLAVE_REASON_CERTIFICATE_MISMATCH:
        return "Dit is niet het gekoppelde hoofdpaneel; koppel opnieuw.";
    case ATS_WIRELESS_SLAVE_REASON_INCOMPATIBLE:
        return "Hoofdpaneel draait een andere protocolversie.";
    case ATS_WIRELESS_SLAVE_REASON_PROTOCOL_ERROR:
        return "Verbinding met het hoofdpaneel werd verbroken.";
    default:
        return "Onbekende oorzaak.";
    }
}

static void mark_session_stale(ats_wireless_slave_session_t *session)
{
    if (session->has_state) {
        session->state.stale = true;
    }
}

void ats_wireless_slave_session_init(ats_wireless_slave_session_t *session)
{
    if (session == NULL) {
        return;
    }
    memset(session, 0, sizeof(*session));
    ats_panel_state_init(&session->state);
    session->state.stale = true;
    session->status = ATS_WIRELESS_SLAVE_OFFLINE;
    session->control = ATS_WIRELESS_SLAVE_CONTROL_NONE;
    ats_wireless_sequence_tracker_init(&session->sequence);
}

/* A lease never survives the session it was granted in. */
static void drop_control(ats_wireless_slave_session_t *session,
                         ats_wireless_slave_control_t control)
{
    session->control = control;
    memset(session->lease_id, 0, sizeof(session->lease_id));
    session->lease_epoch = 0U;
    session->last_action_id = 0U;
}

void ats_wireless_slave_session_reconnect(
    ats_wireless_slave_session_t *session)
{
    if (session == NULL) {
        return;
    }
    mark_session_stale(session);
    drop_control(session, ATS_WIRELESS_SLAVE_CONTROL_NONE);
    ats_wireless_sequence_tracker_init(&session->sequence);
    session->status = ATS_WIRELESS_SLAVE_NEGOTIATING;
}

static ats_wireless_slave_action_t request_resync(
    ats_wireless_slave_session_t *session, bool reset_sequence)
{
    mark_session_stale(session);
    if (reset_sequence) {
        ats_wireless_sequence_tracker_init(&session->sequence);
    }
    if (session->status == ATS_WIRELESS_SLAVE_RESYNCING) {
        return ATS_WIRELESS_SLAVE_ACTION_NONE;
    }
    session->status = ATS_WIRELESS_SLAVE_RESYNCING;
    return ATS_WIRELESS_SLAVE_ACTION_SEND_RESYNC;
}

ats_wireless_slave_action_t ats_wireless_slave_session_handle(
    ats_wireless_slave_session_t *session,
    const ats_wireless_message_t *message, uint64_t *pong_nonce)
{
    if (session == NULL || message == NULL) {
        return ATS_WIRELESS_SLAVE_ACTION_DISCONNECT;
    }
    if (message->protocol_major != ATS_WIRELESS_PROTOCOL_MAJOR) {
        mark_session_stale(session);
        session->status = ATS_WIRELESS_SLAVE_INCOMPATIBLE;
        return ATS_WIRELESS_SLAVE_ACTION_DISCONNECT;
    }

    const ats_wireless_sequence_result_t sequence =
        ats_wireless_sequence_observe(&session->sequence, message);
    if (message->type == ATS_WIRELESS_MESSAGE_ERROR) {
        mark_session_stale(session);
        session->status = message->payload.error.code
                == ATS_WIRELESS_ERROR_INCOMPATIBLE_PROTOCOL
            ? ATS_WIRELESS_SLAVE_INCOMPATIBLE
            : ATS_WIRELESS_SLAVE_PROTOCOL_ERROR;
        return ATS_WIRELESS_SLAVE_ACTION_DISCONNECT;
    }
    if (session->status == ATS_WIRELESS_SLAVE_NEGOTIATING) {
        if (sequence != ATS_WIRELESS_SEQUENCE_NEW_SESSION
                || message->type != ATS_WIRELESS_MESSAGE_WELCOME) {
            mark_session_stale(session);
            session->status = ATS_WIRELESS_SLAVE_PROTOCOL_ERROR;
            return ATS_WIRELESS_SLAVE_ACTION_DISCONNECT;
        }
        session->status = ATS_WIRELESS_SLAVE_WAITING_SNAPSHOT;
        return ATS_WIRELESS_SLAVE_ACTION_NONE;
    }
    if (sequence == ATS_WIRELESS_SEQUENCE_DUPLICATE) {
        return ATS_WIRELESS_SLAVE_ACTION_NONE;
    }
    if (sequence == ATS_WIRELESS_SEQUENCE_GAP) {
        return request_resync(session, true);
    }
    if (sequence == ATS_WIRELESS_SEQUENCE_NEW_SESSION
            && !(session->status == ATS_WIRELESS_SLAVE_RESYNCING
                 && message->type
                    == ATS_WIRELESS_MESSAGE_STATE_SNAPSHOT)) {
        mark_session_stale(session);
        session->status = ATS_WIRELESS_SLAVE_PROTOCOL_ERROR;
        return ATS_WIRELESS_SLAVE_ACTION_DISCONNECT;
    }

    switch (message->type) {
    case ATS_WIRELESS_MESSAGE_STATE_SNAPSHOT:
        if (session->status != ATS_WIRELESS_SLAVE_WAITING_SNAPSHOT
                && session->status != ATS_WIRELESS_SLAVE_RESYNCING) {
            return request_resync(session, false);
        }
        if (!ats_panel_state_deserialize_snapshot(
                message->payload.state.data,
                message->payload.state.length, &session->state)) {
            return request_resync(session, false);
        }
        session->has_state = true;
        session->status = ATS_WIRELESS_SLAVE_ONLINE;
        return ATS_WIRELESS_SLAVE_ACTION_NONE;

    case ATS_WIRELESS_MESSAGE_STATE_DELTA:
        if (session->status != ATS_WIRELESS_SLAVE_ONLINE
                || !session->has_state
                || !ats_panel_state_apply_delta(
                    &session->state, message->payload.state.data,
                    message->payload.state.length)) {
            return request_resync(session, false);
        }
        return ATS_WIRELESS_SLAVE_ACTION_NONE;

    case ATS_WIRELESS_MESSAGE_PING:
        if (pong_nonce != NULL) {
            *pong_nonce = message->payload.ping.nonce;
        }
        return ATS_WIRELESS_SLAVE_ACTION_SEND_PONG;

    case ATS_WIRELESS_MESSAGE_AREA_PROGRESS:
        return ATS_WIRELESS_SLAVE_ACTION_AREA_PROGRESS;

    case ATS_WIRELESS_MESSAGE_CONTROL_GRANTED:
        session->control = ATS_WIRELESS_SLAVE_CONTROL_HELD;
        memcpy(session->lease_id,
               message->payload.control_granted.lease_id,
               sizeof(session->lease_id));
        session->lease_epoch = message->payload.control_granted.epoch;
        session->last_action_id = 0U;
        return ATS_WIRELESS_SLAVE_ACTION_CONTROL_READY;

    case ATS_WIRELESS_MESSAGE_CONTROL_DENIED:
        drop_control(session, ATS_WIRELESS_SLAVE_CONTROL_ELSEWHERE);
        return ATS_WIRELESS_SLAVE_ACTION_CONTROL_LOST;

    case ATS_WIRELESS_MESSAGE_CONTROL_REVOKED:
        /* A revocation for an older lease says nothing about the current
         * one, so it is ignored rather than treated as a protocol error. */
        if (session->control != ATS_WIRELESS_SLAVE_CONTROL_HELD
                || session->lease_epoch
                    != message->payload.control_revoked.epoch
                || memcmp(session->lease_id,
                          message->payload.control_revoked.lease_id,
                          sizeof(session->lease_id)) != 0) {
            return ATS_WIRELESS_SLAVE_ACTION_NONE;
        }
        drop_control(session, ATS_WIRELESS_SLAVE_CONTROL_ELSEWHERE);
        return ATS_WIRELESS_SLAVE_ACTION_CONTROL_LOST;

    case ATS_WIRELESS_MESSAGE_KEY_RESULT:
        session->last_key_result = message->payload.key_result.result;
        if (message->payload.key_result.result == ATS_WIRELESS_KEY_ACCEPTED
                || message->payload.key_result.result
                    == ATS_WIRELESS_KEY_SENT
                || message->payload.key_result.result
                    == ATS_WIRELESS_KEY_DUPLICATE) {
            return ATS_WIRELESS_SLAVE_ACTION_NONE;
        }
        /* expired, busy and rejected all mean this panel no longer owns the
         * keypad, so nothing still queued may be offered again. */
        drop_control(session,
                     message->payload.key_result.result
                         == ATS_WIRELESS_KEY_BUSY
                     ? ATS_WIRELESS_SLAVE_CONTROL_ELSEWHERE
                     : ATS_WIRELESS_SLAVE_CONTROL_NONE);
        return ATS_WIRELESS_SLAVE_ACTION_CONTROL_LOST;

    case ATS_WIRELESS_MESSAGE_CONFIG_PAYLOAD:
        /* Configuration is pulled, not mirrored: it carries no state and
         * must not disturb the snapshot revision this session tracks. */
        return ATS_WIRELESS_SLAVE_ACTION_CONFIG_PAYLOAD;

    default:
        return request_resync(session, false);
    }
}

#ifdef ESP_PLATFORM

#include <sys/socket.h>
#include <netinet/tcp.h>
#include <sys/time.h>

#include "ats_mqtt.h"
#include "ats_wireless_config.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "esp_tls.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "mbedtls/platform_util.h"
#include "mbedtls/ssl.h"
#include "mbedtls/x509_crt.h"
#include "psa/crypto.h"

#define SLAVE_TASK_STACK 10240U
#define SLAVE_TASK_PRIORITY 4U
#define SLAVE_CONNECT_TIMEOUT_MS 10000
/* Bounded outbound key queue. Deep enough for a PIN plus its command key,
 * small enough that a stalled link fails closed instead of replaying a burst
 * of keys once it recovers. */
#define SLAVE_KEY_QUEUE_LENGTH 16U
/* Give the lease back after this much keypad silence, so the master and the
 * other panels are not blocked by a panel nobody is using. */
#define SLAVE_CONTROL_IDLE_MS 10000U
/* How long "operated elsewhere" stays on screen. The master does not announce
 * when it lets go, so this is a claim with a shelf life, not a fact. */
#define SLAVE_CONTROL_ELSEWHERE_MS 10000U

static const char *TAG = "ats_wireless_slave";

typedef struct {
    SemaphoreHandle_t lock;
    bool running;
    bool connected;
    ats_wireless_slave_status_t status;
    ats_wireless_slave_control_t control;
    ats_wireless_slave_reason_t reason;
    uint32_t connects;
    uint32_t connect_failures;
    uint32_t resyncs;
    uint64_t connected_since_ms;
    TaskHandle_t task;
    esp_tls_t *tls;
    QueueHandle_t key_queue;
    /* One outstanding area intent. A second tap while one runs is refused
     * rather than queued: the popup is showing the first one's progress. */
    bool area_intent_pending;
    bool area_intent_open;
    uint16_t area_intent_scope;
    uint16_t area_intent_desired;
    uint8_t area_intent_profile;
    char area_intent_code[ATS_WIRELESS_CODE_CAPACITY];
    /* Set when the name changed, cleared once it has gone out. The name
     * itself is deliberately not kept here: it is read from the settings at
     * send time, so this flag can never carry a stale one. */
    bool name_resend;
    ats_wireless_slave_config_t config;
    ats_pairing_identity_t identity;
} slave_state_t;

static slave_state_t s_slave;

static void slave_lock(void)
{
    (void)xSemaphoreTake(s_slave.lock, portMAX_DELAY);
}

static void slave_unlock(void)
{
    (void)xSemaphoreGive(s_slave.lock);
}

static bool slave_running(void)
{
    slave_lock();
    const bool running = s_slave.running;
    slave_unlock();
    return running;
}

static bool certificate_fingerprint(
    const mbedtls_x509_crt *certificate,
    uint8_t fingerprint[ATS_PAIRING_FINGERPRINT_SIZE])
{
    if (certificate == NULL || fingerprint == NULL
            || psa_crypto_init() != PSA_SUCCESS) {
        return false;
    }
    size_t length = 0U;
    return psa_hash_compute(
               PSA_ALG_SHA_256, certificate->raw.p, certificate->raw.len,
               fingerprint, ATS_PAIRING_FINGERPRINT_SIZE, &length)
               == PSA_SUCCESS
        && length == ATS_PAIRING_FINGERPRINT_SIZE;
}

static bool expected_master_fingerprint(
    const char *certificate_pem,
    uint8_t fingerprint[ATS_PAIRING_FINGERPRINT_SIZE])
{
    mbedtls_x509_crt certificate;
    mbedtls_x509_crt_init(&certificate);
    const size_t length = strlen(certificate_pem) + 1U;
    const bool valid = mbedtls_x509_crt_parse(
                           &certificate,
                           (const unsigned char *)certificate_pem,
                           length) == 0
        && mbedtls_x509_crt_get_ca_istrue(&certificate) == 1
        && certificate_fingerprint(&certificate, fingerprint);
    mbedtls_x509_crt_free(&certificate);
    return valid;
}

static bool connected_master_matches(
    esp_tls_t *tls,
    const uint8_t expected[ATS_PAIRING_FINGERPRINT_SIZE])
{
    mbedtls_ssl_context *ssl = esp_tls_get_ssl_context(tls);
    const mbedtls_x509_crt *certificate = ssl != NULL
        ? mbedtls_ssl_get_peer_cert(ssl) : NULL;
    uint8_t actual[ATS_PAIRING_FINGERPRINT_SIZE];
    return certificate_fingerprint(certificate, actual)
        && ats_wireless_slave_fingerprint_matches(expected, actual);
}

static void set_connection(esp_tls_t *tls, bool connected)
{
    slave_lock();
    s_slave.tls = tls;
    s_slave.connected = connected;
    slave_unlock();
}

static void set_status(ats_wireless_slave_status_t status)
{
    ats_wireless_slave_status_callback_t callback;
    void *context;
    slave_lock();
    const bool changed = s_slave.status != status;
    s_slave.status = status;
    callback = s_slave.config.status_callback;
    context = s_slave.config.callback_context;
    slave_unlock();
    if (changed && callback != NULL) {
        callback(status, ats_wireless_slave_status_text(status), context);
    }
}

static void set_control(ats_wireless_slave_control_t control)
{
    ats_wireless_slave_control_callback_t callback;
    void *context;
    slave_lock();
    const bool changed = s_slave.control != control;
    s_slave.control = control;
    callback = s_slave.config.control_callback;
    context = s_slave.config.callback_context;
    slave_unlock();
    if (changed && callback != NULL) {
        callback(control, ats_wireless_slave_control_text(control), context);
    }
}

/* esp-tls reports one esp_err_t for the whole attempt. Only three outcomes
 * matter to a user: the name did not resolve, nothing accepted the socket, or
 * the far side is not who the pairing says it is. */
static ats_wireless_slave_reason_t classify_connect_failure(esp_tls_t *tls)
{
    esp_tls_error_handle_t handle = NULL;
    int code = 0;
    int flags = 0;
    if (tls == NULL || esp_tls_get_error_handle(tls, &handle) != ESP_OK
            || handle == NULL) {
        return ATS_WIRELESS_SLAVE_REASON_CONNECTION_REFUSED;
    }
    /* The esp_err_t is the return value; the out parameters carry the
     * underlying mbedTLS or socket detail, not the classification. */
    const esp_err_t last = esp_tls_get_and_clear_last_error(handle, &code,
                                                            &flags);
    switch (last) {
    case ESP_ERR_ESP_TLS_CANNOT_RESOLVE_HOSTNAME:
        return ATS_WIRELESS_SLAVE_REASON_MASTER_NOT_FOUND;
    case ESP_ERR_ESP_TLS_FAILED_CONNECT_TO_HOST:
    case ESP_ERR_ESP_TLS_CANNOT_CREATE_SOCKET:
    case ESP_ERR_ESP_TLS_CONNECTION_TIMEOUT:
    case ESP_ERR_ESP_TLS_TCP_CLOSED_FIN:
        return ATS_WIRELESS_SLAVE_REASON_CONNECTION_REFUSED;
    default:
        /* Anything left is an mbedTLS-level rejection: a handshake that got
         * far enough to disagree about certificates. */
        return flags != 0
            ? ATS_WIRELESS_SLAVE_REASON_CERTIFICATE_MISMATCH
            : ATS_WIRELESS_SLAVE_REASON_CONNECTION_REFUSED;
    }
}

static void set_reason(ats_wireless_slave_reason_t reason)
{
    slave_lock();
    s_slave.reason = reason;
    slave_unlock();
}

/* Unconfirmed keys never outlive their lease or their connection. */
static void discard_pending_keys(void)
{
    slave_lock();
    if (s_slave.key_queue != NULL) {
        (void)xQueueReset(s_slave.key_queue);
    }
    slave_unlock();
}

typedef struct {
    esp_tls_t *tls;
    ats_wireless_slave_session_t *session;
    uint8_t boot_id[ATS_WIRELESS_ID_SIZE];
    uint32_t transmit_sequence;
    /* Monotonic clock of the last outgoing key, used for the idle release. */
    int64_t last_key_us;
    /* When the lease was last refused or revoked. This panel cannot see when
     * the other one is done, so it stops claiming to know after a while
     * rather than leaving a stale "operated elsewhere" on screen. */
    int64_t control_lost_us;
    /* This panel states its name once per session; see pump_panel_name(). */
    bool name_sent;
} slave_protocol_context_t;

static bool send_message(slave_protocol_context_t *context,
                         ats_wireless_message_t *message)
{
    memcpy(message->boot_id, context->boot_id, sizeof(message->boot_id));
    message->protocol_major = ATS_WIRELESS_PROTOCOL_MAJOR;
    message->protocol_minor = ATS_WIRELESS_PROTOCOL_MINOR;
    message->sequence = ++context->transmit_sequence;
    snprintf(message->device_id, sizeof(message->device_id), "%s",
             s_slave.config.device_id);

    uint8_t *frame = malloc(ATS_WIRELESS_MAX_PAYLOAD + 4U);
    size_t frame_length = 0U;
    if (frame == NULL || !ats_wireless_message_encode(
            message, frame, ATS_WIRELESS_MAX_PAYLOAD + 4U, &frame_length)) {
        free(frame);
        return false;
    }
    size_t sent = 0U;
    while (sent < frame_length && slave_running()) {
        const ssize_t result = esp_tls_conn_write(
            context->tls, frame + sent, frame_length - sent);
        if (result == ESP_TLS_ERR_SSL_WANT_READ
                || result == ESP_TLS_ERR_SSL_WANT_WRITE) {
            continue;
        }
        if (result <= 0) {
            free(frame);
            return false;
        }
        sent += (size_t)result;
    }
    free(frame);
    return sent == frame_length;
}

static bool handle_master_message(const ats_wireless_message_t *message,
                                  void *opaque)
{
    slave_protocol_context_t *context = opaque;
    if (strcmp(message->device_id,
               s_slave.config.master_common_name) != 0) {
        context->session->status = ATS_WIRELESS_SLAVE_PROTOCOL_ERROR;
        set_status(context->session->status);
        return false;
    }

    const ats_wireless_slave_status_t previous = context->session->status;
    uint64_t nonce = 0U;
    const ats_wireless_slave_action_t action =
        ats_wireless_slave_session_handle(context->session, message, &nonce);
    if (context->session->status != previous) {
        set_status(context->session->status);
    }
    if (context->session->status == ATS_WIRELESS_SLAVE_ONLINE
            && (message->type == ATS_WIRELESS_MESSAGE_STATE_SNAPSHOT
                || message->type == ATS_WIRELESS_MESSAGE_STATE_DELTA)
            && s_slave.config.state_callback != NULL) {
        s_slave.config.state_callback(
            &context->session->state, s_slave.config.callback_context);
    }
    if (action == ATS_WIRELESS_SLAVE_ACTION_DISCONNECT) {
        return false;
    }
    if (action == ATS_WIRELESS_SLAVE_ACTION_SEND_PONG) {
        ats_wireless_message_t response = {
            .type = ATS_WIRELESS_MESSAGE_PONG,
        };
        response.payload.ping.nonce = nonce;
        return send_message(context, &response);
    }
    if (action == ATS_WIRELESS_SLAVE_ACTION_SEND_RESYNC) {
        slave_lock();
        ++s_slave.resyncs;
        slave_unlock();
        ats_wireless_message_t response = {
            .type = ATS_WIRELESS_MESSAGE_RESYNC_REQUEST,
        };
        response.payload.resync.known_revision =
            context->session->has_state
                ? context->session->state.revision : 0U;
        return send_message(context, &response);
    }
    if (action == ATS_WIRELESS_SLAVE_ACTION_CONFIG_PAYLOAD) {
        ats_wireless_config_store(message);
        return true;
    }
    if (action == ATS_WIRELESS_SLAVE_ACTION_AREA_PROGRESS) {
        slave_lock();
        const uint16_t scope = s_slave.area_intent_scope;
        const uint8_t profile = s_slave.area_intent_profile;
        if (!message->payload.area_progress.active) {
            s_slave.area_intent_open = false;
        }
        slave_unlock();
        const ats_mqtt_profile_progress_t progress = {
            .active = message->payload.area_progress.active,
            .operations_total =
                message->payload.area_progress.operations_total,
            .operations_completed =
                message->payload.area_progress.operations_completed,
            .current_area = message->payload.area_progress.current_area,
            .current_batch_count =
                message->payload.area_progress.current_batch_count,
            .arm = message->payload.area_progress.arm,
            .result = (ats_area_control_result_t)
                message->payload.area_progress.result,
            .detail_area = message->payload.area_progress.detail_area,
        };
        ats_mqtt_apply_remote_progress(profile, scope, &progress);
        return true;
    }
    if (action == ATS_WIRELESS_SLAVE_ACTION_CONTROL_READY) {
        set_control(ATS_WIRELESS_SLAVE_CONTROL_HELD);
        context->last_key_us = esp_timer_get_time();
    } else if (action == ATS_WIRELESS_SLAVE_ACTION_CONTROL_LOST) {
        discard_pending_keys();
        set_control(context->session->control);
        context->control_lost_us = esp_timer_get_time();
        ESP_LOGW(TAG, "operating lease lost; unsent keys discarded");
    }
    return true;
}

/* Called from the session loop between reads: request the lease when keys are
 * waiting, drain them once it is granted, and hand it back when the keypad
 * has been quiet. Nothing here ever blocks on the master's answer. */
/* An area intent needs no operating lease: the master runs it as its own
 * exclusive keypad transaction, which the arbiter already keeps apart from
 * local keys. */
static bool pump_area_intent(slave_protocol_context_t *context)
{
    if (context->session->status != ATS_WIRELESS_SLAVE_ONLINE) {
        return true;
    }
    ats_wireless_message_t request = {
        .type = ATS_WIRELESS_MESSAGE_AREA_REQUEST,
    };
    slave_lock();
    const bool pending = s_slave.area_intent_pending;
    if (pending) {
        request.payload.area_request.scope_mask = s_slave.area_intent_scope;
        request.payload.area_request.desired_armed_mask =
            s_slave.area_intent_desired;
        snprintf(request.payload.area_request.code,
                 sizeof(request.payload.area_request.code), "%s",
                 s_slave.area_intent_code);
        mbedtls_platform_zeroize(s_slave.area_intent_code,
                                 sizeof(s_slave.area_intent_code));
        s_slave.area_intent_pending = false;
        s_slave.area_intent_open = true;
    }
    slave_unlock();
    if (!pending) {
        return true;
    }
    const bool sent = send_message(context, &request);
    mbedtls_platform_zeroize(&request, sizeof(request));
    return sent;
}

/* Configuration is pulled, never pushed: when the user presses the button on
 * the settings screen, or periodically while the panel follows the master
 * (see ats_wireless_config_take_pending_request). */
static bool pump_config_request(slave_protocol_context_t *context)
{
    if (context->session->status != ATS_WIRELESS_SLAVE_ONLINE
            || !ats_wireless_config_take_pending_request()) {
        return true;
    }
    ats_wireless_message_t request = {
        .type = ATS_WIRELESS_MESSAGE_CONFIG_REQUEST,
    };
    return send_message(context, &request);
}

/* Stated once per session, read from the settings at that moment rather than
 * queued. A queued name has to survive a settings save tearing the link down
 * and building it back up, and while it did not, the master kept the name it
 * was paired under until the panel was rebooted -- a reboot happened to work
 * only because it queued the name again on a link that was starting clean.
 * Restating it on every session cannot go stale: a rename forces a reconnect
 * anyway, and any reconnect, for any reason, says the name again. The master
 * compares before it writes, so repeating it costs nothing. */
static bool pump_panel_name(slave_protocol_context_t *context)
{
    if (context->session->status != ATS_WIRELESS_SLAVE_ONLINE) {
        return true;
    }
    slave_lock();
    const bool changed = s_slave.name_resend;
    slave_unlock();
    if (context->name_sent && !changed) {
        return true;
    }
    ats_wireless_message_t message = {
        .type = ATS_WIRELESS_MESSAGE_PANEL_NAME,
    };
    if (!ats_mqtt_get_device_name(message.payload.panel_name.name,
                                  sizeof(message.payload.panel_name.name))) {
        /* Nothing to state yet; try again on the next pass. */
        return true;
    }
    if (!send_message(context, &message)) {
        return false;
    }
    context->name_sent = true;
    slave_lock();
    s_slave.name_resend = false;
    slave_unlock();
    ESP_LOGI(TAG, "told the master this panel is called \"%s\"",
             message.payload.panel_name.name);
    return true;
}

static bool pump_outbound_keys(slave_protocol_context_t *context)
{
    ats_wireless_slave_session_t *session = context->session;
    if (session->status != ATS_WIRELESS_SLAVE_ONLINE
            || s_slave.key_queue == NULL) {
        return true;
    }
    const bool waiting = uxQueueMessagesWaiting(s_slave.key_queue) > 0U;

    if (!waiting) {
        if (session->control == ATS_WIRELESS_SLAVE_CONTROL_ELSEWHERE
                && esp_timer_get_time() - context->control_lost_us
                    > (int64_t)SLAVE_CONTROL_ELSEWHERE_MS * 1000) {
            drop_control(session, ATS_WIRELESS_SLAVE_CONTROL_NONE);
            set_control(ATS_WIRELESS_SLAVE_CONTROL_NONE);
            return true;
        }
        if (session->control == ATS_WIRELESS_SLAVE_CONTROL_HELD
                && esp_timer_get_time() - context->last_key_us
                    > (int64_t)SLAVE_CONTROL_IDLE_MS * 1000) {
            ats_wireless_message_t release = {
                .type = ATS_WIRELESS_MESSAGE_CONTROL_RELEASE,
            };
            memcpy(release.payload.control_release.lease_id,
                   session->lease_id,
                   sizeof(release.payload.control_release.lease_id));
            release.payload.control_release.epoch = session->lease_epoch;
            drop_control(session, ATS_WIRELESS_SLAVE_CONTROL_NONE);
            set_control(ATS_WIRELESS_SLAVE_CONTROL_NONE);
            return send_message(context, &release);
        }
        return true;
    }

    if (session->control == ATS_WIRELESS_SLAVE_CONTROL_REQUESTED) {
        return true;
    }
    if (session->control != ATS_WIRELESS_SLAVE_CONTROL_HELD) {
        ats_wireless_message_t request = {
            .type = ATS_WIRELESS_MESSAGE_CONTROL_REQUEST,
        };
        session->control = ATS_WIRELESS_SLAVE_CONTROL_REQUESTED;
        set_control(ATS_WIRELESS_SLAVE_CONTROL_REQUESTED);
        return send_message(context, &request);
    }

    uint8_t key_code = 0U;
    while (xQueueReceive(s_slave.key_queue, &key_code, 0) == pdTRUE) {
        ats_wireless_message_t action = {
            .type = ATS_WIRELESS_MESSAGE_KEY_ACTION,
        };
        memcpy(action.payload.key_action.lease_id, session->lease_id,
               sizeof(action.payload.key_action.lease_id));
        action.payload.key_action.epoch = session->lease_epoch;
        action.payload.key_action.action_id = ++session->last_action_id;
        action.payload.key_action.key_code = key_code;
        action.payload.key_action.sensitive =
            key_code >= '0' && key_code <= '9';
        context->last_key_us = esp_timer_get_time();
        if (!send_message(context, &action)) {
            return false;
        }
    }
    return true;
}

static void slave_task(void *argument)
{
    (void)argument;
    if (ats_pairing_identity_load_or_create(
            s_slave.config.device_id, &s_slave.identity) != ATS_PAIRING_OK) {
        ESP_LOGE(TAG, "device identity unavailable");
        set_reason(ATS_WIRELESS_SLAVE_REASON_NO_IDENTITY);
        slave_lock();
        s_slave.running = false;
        s_slave.task = NULL;
        slave_unlock();
        vTaskDelete(NULL);
        return;
    }

    uint8_t expected_fingerprint[ATS_PAIRING_FINGERPRINT_SIZE];
    if (!expected_master_fingerprint(
            s_slave.config.master_certificate_pem, expected_fingerprint)) {
        ESP_LOGE(TAG, "pinned master certificate invalid");
        set_reason(ATS_WIRELESS_SLAVE_REASON_PINNED_CERT_INVALID);
        slave_lock();
        s_slave.running = false;
        s_slave.task = NULL;
        slave_unlock();
        vTaskDelete(NULL);
        return;
    }

#ifdef CONFIG_ESP_TLS_CLIENT_SESSION_TICKETS
    /* The ticket from the last good connection, offered on the next one. A
     * resumed handshake is symmetric-only, which is what this panel wants
     * while it retries every ATS_WIRELESS_SLAVE_RECONNECT_MS through an
     * outage. It is a resumption hint, never an authorisation: the pin below
     * is checked on a resumed session exactly as on a fresh one. */
    esp_tls_client_session_t *resume = NULL;
#endif
    while (slave_running()) {
        set_status(ATS_WIRELESS_SLAVE_CONNECTING);
        esp_tls_t *tls = esp_tls_init();
        if (tls == NULL) {
            vTaskDelay(pdMS_TO_TICKS(ATS_WIRELESS_SLAVE_RECONNECT_MS));
            continue;
        }
        esp_tls_cfg_t tls_config = {
            .cacert_buf = (const unsigned char *)
                s_slave.config.master_certificate_pem,
            .cacert_bytes = (unsigned int)(
                strlen(s_slave.config.master_certificate_pem) + 1U),
            .clientcert_buf = (const unsigned char *)
                s_slave.identity.certificate_pem,
            .clientcert_bytes = (unsigned int)(
                strlen(s_slave.identity.certificate_pem) + 1U),
            .clientkey_buf = (const unsigned char *)
                s_slave.identity.private_key_pem,
            .clientkey_bytes = (unsigned int)(
                strlen(s_slave.identity.private_key_pem) + 1U),
            .timeout_ms = SLAVE_CONNECT_TIMEOUT_MS,
            .common_name = s_slave.config.master_common_name,
            .skip_common_name = false,
#ifdef CONFIG_ESP_TLS_CLIENT_SESSION_TICKETS
            .client_session = resume,
#endif
        };
        set_connection(tls, false);
        const int connected = esp_tls_conn_new_sync(
            s_slave.config.host, (int)strlen(s_slave.config.host),
            s_slave.config.port != 0U ? s_slave.config.port
                                     : ATS_WIRELESS_MASTER_DEFAULT_PORT,
            &tls_config, tls);
        const bool pinned_match = connected == 1
            && connected_master_matches(tls, expected_fingerprint);
        if (pinned_match) {
            set_connection(tls, true);
            set_reason(ATS_WIRELESS_SLAVE_REASON_NONE);
            slave_lock();
            ++s_slave.connects;
            s_slave.connected_since_ms =
                (uint64_t)(esp_timer_get_time() / 1000);
            slave_unlock();
            ESP_LOGI(TAG, "connected to pinned master %s",
                     s_slave.config.master_common_name);
#ifdef CONFIG_ESP_TLS_CLIENT_SESSION_TICKETS
            /* TLS 1.3 is not built in, so the ticket arrived with the
             * handshake and there is nothing to wait for. The saved session
             * carries the master certificate that was just pinned, so
             * resuming with it cannot silently drop that check. */
            esp_tls_client_session_t *issued = esp_tls_get_client_session(tls);
            if (issued != NULL) {
                if (resume != NULL) {
                    esp_tls_free_client_session(resume);
                }
                resume = issued;
            }
#endif
            int socket_fd = -1;
            /* The read timeout also paces the outbound pump, so it bounds how
             * long a key press waits before it leaves this panel. */
            const struct timeval timeout = {
                .tv_usec = 100000,
            };
            if (esp_tls_get_conn_sockfd(tls, &socket_fd) == ESP_OK) {
                (void)setsockopt(socket_fd, SOL_SOCKET, SO_RCVTIMEO,
                                 &timeout, sizeof(timeout));
                (void)setsockopt(socket_fd, SOL_SOCKET, SO_SNDTIMEO,
                                 &timeout, sizeof(timeout));
                /* Notice a master that vanished without closing the socket,
                 * instead of sitting on a dead link that never delivers. */
                const int enabled = 1;
                const int idle_seconds = 10;
                const int interval_seconds = 3;
                const int probes = 3;
                (void)setsockopt(socket_fd, SOL_SOCKET, SO_KEEPALIVE,
                                 &enabled, sizeof(enabled));
                (void)setsockopt(socket_fd, IPPROTO_TCP, TCP_KEEPIDLE,
                                 &idle_seconds, sizeof(idle_seconds));
                (void)setsockopt(socket_fd, IPPROTO_TCP, TCP_KEEPINTVL,
                                 &interval_seconds,
                                 sizeof(interval_seconds));
                (void)setsockopt(socket_fd, IPPROTO_TCP, TCP_KEEPCNT,
                                 &probes, sizeof(probes));
            }
            ats_wireless_slave_session_t session;
            ats_wireless_slave_session_init(&session);
            ats_wireless_slave_session_reconnect(&session);
            set_status(session.status);
            slave_protocol_context_t protocol = {
                .tls = tls,
                .session = &session,
            };
            esp_fill_random(protocol.boot_id, sizeof(protocol.boot_id));
            ats_wireless_message_t hello = {
                .type = ATS_WIRELESS_MESSAGE_HELLO,
            };
            hello.payload.hello.capabilities = 0U;
            bool session_valid = send_message(&protocol, &hello);
            ats_wireless_stream_t *stream = calloc(1U, sizeof(*stream));
            if (stream == NULL) {
                session_valid = false;
            } else {
                ats_wireless_stream_init(stream);
            }
            uint8_t input[512];
            while (session_valid && slave_running()) {
                if (!pump_area_intent(&protocol)
                        || !pump_config_request(&protocol)
                        || !pump_panel_name(&protocol)
                        || !pump_outbound_keys(&protocol)) {
                    break;
                }
                const ssize_t received = esp_tls_conn_read(
                    tls, input, sizeof(input));
                if (received == ESP_TLS_ERR_SSL_WANT_READ
                        || received == ESP_TLS_ERR_SSL_WANT_WRITE
                        || (received < 0 && (errno == EAGAIN
                                            || errno == EWOULDBLOCK))) {
                    continue;
                }
                if (received <= 0 || !ats_wireless_stream_feed(
                        stream, input, (size_t)received,
                        handle_master_message, &protocol)) {
                    break;
                }
            }
            free(stream);
            slave_lock();
            s_slave.area_intent_pending = false;
            s_slave.area_intent_open = false;
            mbedtls_platform_zeroize(s_slave.area_intent_code,
                                     sizeof(s_slave.area_intent_code));
            slave_unlock();
            discard_pending_keys();
            set_control(ATS_WIRELESS_SLAVE_CONTROL_NONE);
        } else {
            /* "Could not connect" and "this is not your master" are entirely
             * different problems for the person standing in front of the
             * panel, so they are never reported as one failure. */
            const ats_wireless_slave_reason_t reason = connected == 1
                ? ATS_WIRELESS_SLAVE_REASON_CERTIFICATE_MISMATCH
                : classify_connect_failure(tls);
            set_reason(reason);
#ifdef CONFIG_ESP_TLS_CLIENT_SESSION_TICKETS
            /* A socket that never connected says nothing about the ticket,
             * and keeping it is the whole point of riding out an outage. A
             * handshake that got far enough to disagree about certificates is
             * a different matter: start the next attempt clean rather than
             * replaying a session tied to a master this panel no longer
             * recognises. */
            if (reason == ATS_WIRELESS_SLAVE_REASON_CERTIFICATE_MISMATCH
                    && resume != NULL) {
                esp_tls_free_client_session(resume);
                resume = NULL;
            }
#endif
            slave_lock();
            ++s_slave.connect_failures;
            slave_unlock();
            ESP_LOGW(TAG, "%s", ats_wireless_slave_reason_text(reason));
        }
        slave_lock();
        s_slave.connected_since_ms = 0U;
        slave_unlock();
        /* A pull that was still waiting will never be answered on this
         * session, and the settings screen must say so rather than spin. */
        ats_wireless_config_link_lost();
        set_connection(NULL, false);
        (void)esp_tls_conn_destroy(tls);
        if (slave_running()) {
            const ats_wireless_slave_status_t final =
                ats_wireless_slave_get_status();
            if (final == ATS_WIRELESS_SLAVE_INCOMPATIBLE) {
                set_reason(ATS_WIRELESS_SLAVE_REASON_INCOMPATIBLE);
                break;
            }
            if (final == ATS_WIRELESS_SLAVE_PROTOCOL_ERROR) {
                set_reason(ATS_WIRELESS_SLAVE_REASON_PROTOCOL_ERROR);
            }
            set_status(ATS_WIRELESS_SLAVE_OFFLINE);
            vTaskDelay(pdMS_TO_TICKS(ATS_WIRELESS_SLAVE_RECONNECT_MS));
        }
    }
#ifdef CONFIG_ESP_TLS_CLIENT_SESSION_TICKETS
    if (resume != NULL) {
        esp_tls_free_client_session(resume);
        resume = NULL;
    }
#endif
    slave_lock();
    s_slave.running = false;
    s_slave.task = NULL;
    slave_unlock();
    vTaskDelete(NULL);
}

bool ats_wireless_slave_init(void)
{
    if (s_slave.lock == NULL) {
        s_slave.lock = xSemaphoreCreateMutex();
    }
    return s_slave.lock != NULL;
}

bool ats_wireless_slave_start(const ats_wireless_slave_config_t *config)
{
    if (!ats_wireless_slave_config_valid(config)) {
        return false;
    }
    if (!ats_wireless_slave_init()) {
        return false;
    }
    if (s_slave.key_queue == NULL) {
        s_slave.key_queue = xQueueCreate(SLAVE_KEY_QUEUE_LENGTH,
                                         sizeof(uint8_t));
        if (s_slave.key_queue == NULL) {
            return false;
        }
    }
    slave_lock();
    if (s_slave.running || s_slave.task != NULL) {
        slave_unlock();
        return false;
    }
    (void)xQueueReset(s_slave.key_queue);
    s_slave.config = *config;
    s_slave.running = true;
    s_slave.connected = false;
    s_slave.status = ATS_WIRELESS_SLAVE_OFFLINE;
    s_slave.control = ATS_WIRELESS_SLAVE_CONTROL_NONE;
    slave_unlock();
    if (xTaskCreate(slave_task, "ats_tls_slave", SLAVE_TASK_STACK, NULL,
                    SLAVE_TASK_PRIORITY, &s_slave.task) != pdPASS) {
        slave_lock();
        s_slave.running = false;
        slave_unlock();
        return false;
    }
    return true;
}

void ats_wireless_slave_stop(void)
{
    if (s_slave.lock == NULL) {
        return;
    }
    slave_lock();
    s_slave.running = false;
    esp_tls_t *tls = s_slave.tls;
    if (tls != NULL) {
        int socket_fd = -1;
        if (esp_tls_get_conn_sockfd(tls, &socket_fd) == ESP_OK
                && socket_fd >= 0) {
            (void)shutdown(socket_fd, SHUT_RDWR);
        }
    }
    slave_unlock();
}

bool ats_wireless_slave_is_idle(void)
{
    if (s_slave.lock == NULL) {
        return true;
    }
    slave_lock();
    const bool idle = s_slave.task == NULL;
    slave_unlock();
    return idle;
}

bool ats_wireless_slave_is_connected(void)
{
    if (s_slave.lock == NULL) {
        return false;
    }
    slave_lock();
    const bool connected = s_slave.connected;
    slave_unlock();
    return connected;
}

ats_wireless_slave_status_t ats_wireless_slave_get_status(void)
{
    if (s_slave.lock == NULL) {
        return ATS_WIRELESS_SLAVE_OFFLINE;
    }
    slave_lock();
    const ats_wireless_slave_status_t status = s_slave.status;
    slave_unlock();
    return status;
}

ats_wireless_slave_control_t ats_wireless_slave_get_control(void)
{
    if (s_slave.lock == NULL) {
        return ATS_WIRELESS_SLAVE_CONTROL_NONE;
    }
    slave_lock();
    const ats_wireless_slave_control_t control = s_slave.control;
    slave_unlock();
    return control;
}

void ats_wireless_slave_get_stats(ats_wireless_slave_stats_t *stats)
{
    if (stats == NULL) {
        return;
    }
    memset(stats, 0, sizeof(*stats));
    if (s_slave.lock == NULL) {
        return;
    }
    slave_lock();
    stats->status = s_slave.status;
    stats->control = s_slave.control;
    stats->reason = s_slave.reason;
    stats->connects = s_slave.connects;
    stats->connect_failures = s_slave.connect_failures;
    stats->resyncs = s_slave.resyncs;
    stats->connected_since_ms = s_slave.connected_since_ms;
    slave_unlock();
}

bool ats_wireless_slave_submit_area_intent(uint16_t scope_mask,
                                           uint16_t desired_armed_mask,
                                           const char *code,
                                           uint8_t profile_1based)
{
    if (s_slave.lock == NULL || code == NULL || scope_mask == 0U
            || (desired_armed_mask & ~scope_mask) != 0U) {
        return false;
    }
    slave_lock();
    const bool accepted = s_slave.running && s_slave.connected
                       && s_slave.status == ATS_WIRELESS_SLAVE_ONLINE
                       && !s_slave.area_intent_pending
                       && !s_slave.area_intent_open;
    if (accepted) {
        s_slave.area_intent_scope = scope_mask;
        s_slave.area_intent_desired = desired_armed_mask;
        s_slave.area_intent_profile = profile_1based;
        snprintf(s_slave.area_intent_code, sizeof(s_slave.area_intent_code),
                 "%s", code);
        s_slave.area_intent_pending = true;
    }
    slave_unlock();
    if (!accepted) {
        ESP_LOGW(TAG, "area request refused: not connected, or one is running");
        return false;
    }
    /* Mark the scope busy right away. A local run publishes that before it
     * returns; without it the popup polls the result it had before the tap,
     * reads "Gereed" and concludes the run already finished. */
    const ats_mqtt_profile_progress_t pending = {
        .active = true,
        .arm = desired_armed_mask != 0U,
        .result = AREA_RESULT_BUSY,
    };
    ats_mqtt_apply_remote_progress(profile_1based, scope_mask, &pending);
    return true;
}

bool ats_wireless_slave_submit_key(uint8_t key_code)
{
    if (s_slave.lock == NULL) {
        return false;
    }
    slave_lock();
    const bool ready = s_slave.running && s_slave.connected
                    && s_slave.key_queue != NULL
                    && s_slave.status == ATS_WIRELESS_SLAVE_ONLINE;
    const bool queued = ready
        && xQueueSend(s_slave.key_queue, &key_code, 0) == pdTRUE;
    slave_unlock();
    if (!queued) {
        /* Fail closed and silently for digits: nothing is buffered for a
         * later reconnect, and a PIN digit is never named in a log. */
        if (key_code >= '0' && key_code <= '9') {
            ESP_LOGW(TAG, "numeric key not offered to the master");
        } else {
            ESP_LOGW(TAG, "key 0x%02X not offered to the master", key_code);
        }
    }
    return queued;
}

void ats_wireless_slave_name_changed(void)
{
    if (s_slave.lock == NULL) {
        return;
    }
    slave_lock();
    s_slave.name_resend = true;
    slave_unlock();
}

#else

bool ats_wireless_slave_init(void)
{
    return true;
}

bool ats_wireless_slave_start(const ats_wireless_slave_config_t *config)
{
    (void)config;
    return false;
}

void ats_wireless_slave_stop(void)
{
}

bool ats_wireless_slave_is_idle(void)
{
    return true;
}

bool ats_wireless_slave_is_connected(void)
{
    return false;
}

ats_wireless_slave_status_t ats_wireless_slave_get_status(void)
{
    return ATS_WIRELESS_SLAVE_OFFLINE;
}

ats_wireless_slave_control_t ats_wireless_slave_get_control(void)
{
    return ATS_WIRELESS_SLAVE_CONTROL_NONE;
}

void ats_wireless_slave_get_stats(ats_wireless_slave_stats_t *stats)
{
    if (stats != NULL) {
        memset(stats, 0, sizeof(*stats));
    }
}

bool ats_wireless_slave_submit_key(uint8_t key_code)
{
    (void)key_code;
    return false;
}

bool ats_wireless_slave_submit_area_intent(uint16_t scope_mask,
                                           uint16_t desired_armed_mask,
                                           const char *code,
                                           uint8_t profile_1based)
{
    (void)scope_mask;
    (void)desired_armed_mask;
    (void)code;
    (void)profile_1based;
    return false;
}

void ats_wireless_slave_name_changed(void)
{
}

#endif
