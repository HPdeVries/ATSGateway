#include "ats_wireless_master.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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

ats_wireless_peer_auth_result_t ats_wireless_master_authorize_peer(
    const ats_pairing_peer_t *peers, size_t peer_count,
    const uint8_t fingerprint[ATS_PAIRING_FINGERPRINT_SIZE],
    const char *hello_device_id, size_t *peer_index)
{
    if (peers == NULL || fingerprint == NULL || hello_device_id == NULL
            || peer_count > ATS_PAIRING_MAX_PEERS) {
        return ATS_WIRELESS_PEER_UNKNOWN;
    }
    for (size_t index = 0; index < peer_count; ++index) {
        if (memcmp(peers[index].fingerprint, fingerprint,
                   ATS_PAIRING_FINGERPRINT_SIZE) != 0) {
            continue;
        }
        if (peers[index].revoked) {
            return ATS_WIRELESS_PEER_REVOKED;
        }
        if (!peers[index].enabled) {
            return ATS_WIRELESS_PEER_DISABLED;
        }
        if (strcmp(peers[index].device_id, hello_device_id) != 0) {
            return ATS_WIRELESS_PEER_ID_MISMATCH;
        }
        if (peer_index != NULL) {
            *peer_index = index;
        }
        return ATS_WIRELESS_PEER_AUTHORIZED;
    }
    return ATS_WIRELESS_PEER_UNKNOWN;
}

bool ats_wireless_master_build_truststore(
    const ats_pairing_peer_t *peers, size_t peer_count,
    char *output, size_t capacity, size_t *output_length)
{
    if (output_length != NULL) {
        *output_length = 0U;
    }
    if (output == NULL || output_length == NULL
            || (peers == NULL && peer_count > 0U)
            || peer_count > ATS_PAIRING_MAX_PEERS || capacity == 0U) {
        return false;
    }
    size_t position = 0U;
    for (size_t index = 0; index < peer_count; ++index) {
        if (!peers[index].enabled || peers[index].revoked) {
            continue;
        }
        const size_t length = bounded_length(
            peers[index].certificate_pem,
            sizeof(peers[index].certificate_pem));
        if (length == 0U || length + 1U > capacity - position) {
            return false;
        }
        memcpy(output + position, peers[index].certificate_pem, length);
        position += length;
        if (output[position - 1U] != '\n') {
            output[position++] = '\n';
        }
    }
    if (position >= capacity) {
        return false;
    }
    output[position] = '\0';
    *output_length = position + 1U;
    return true;
}

#ifdef ESP_PLATFORM

#include <errno.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "esp_tls.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lwip/inet.h"
#include "lwip/tcp.h"
#include "mbedtls/ssl.h"
#include "psa/crypto.h"

#include "ats_input_arbiter.h"
#include "ats_mqtt.h"
#include "ats_ras_emulator.h"
#include "ats_wireless_config.h"
#include "ats_wireless_link.h"
#include "ats_wireless_protocol.h"

#define MASTER_LISTENER_STACK 8192U
/* Measured on hardware: 6412 bytes peak with the peer record still on this
 * stack, and the reassembly stream already on the heap. With the record moved
 * off as well this leaves roughly three kilobytes spare. Two sessions exist at
 * once whenever a panel reconnects before its previous socket is reaped, and
 * two 8 kB blocks are far likelier to fit this heap than two of ten. */
#define MASTER_SESSION_STACK 8192U
#define MASTER_TASK_PRIORITY 4U
#define MASTER_HANDSHAKE_TIMEOUT_SECONDS 10
#define MASTER_TRUSTSTORE_CAPACITY \
    (ATS_PAIRING_MAX_PEERS * ATS_PAIRING_CERTIFICATE_PEM_CAPACITY + 1U)

static const char *TAG = "ats_wireless_master";

typedef struct {
    bool in_use;
    /* Set once the peer certificate has been matched to a stored pairing;
     * a socket that never authenticated is not a connected panel. */
    bool authenticated;
    char device_id[ATS_PAIRING_DEVICE_ID_CAPACITY];
    uint64_t connected_since_ms;
    int socket_fd;
    size_t index;
} master_session_slot_t;

typedef struct {
    SemaphoreHandle_t lock;
    bool running;
    int listen_fd;
    uint32_t generation;
    TaskHandle_t listener_task;
    ats_wireless_master_config_t config;
    ats_pairing_identity_t identity;
    uint8_t boot_id[ATS_WIRELESS_ID_SIZE];
    ats_panel_state_t current_state;
    bool current_state_valid;
    char *truststore;
    size_t truststore_length;
#ifdef CONFIG_ESP_TLS_SERVER_SESSION_TICKETS
    /* Only the ticket_ctx member is used. esp-tls hands out and takes back
     * the ticket keys through a pair of calls that each take a whole server
     * configuration, so one is parked here for the listener to own. */
    esp_tls_cfg_server_t ticket_owner;
    /* mbedTLS guards a ticket context with its own mutex only when
     * MBEDTLS_THREADING_C is enabled, and enabling that would lock every
     * mbedTLS context in the image to protect this one. The session tasks
     * share a single ticket context, so their handshakes take this instead. */
    SemaphoreHandle_t handshake_lock;
#endif
    master_session_slot_t sessions[ATS_WIRELESS_MASTER_MAX_CONNECTIONS];
} master_state_t;

static master_state_t s_master = {
    .listen_fd = -1,
};

static void master_lock(void)
{
    (void)xSemaphoreTake(s_master.lock, portMAX_DELAY);
}

static void master_unlock(void)
{
    (void)xSemaphoreGive(s_master.lock);
}

static bool master_running(void)
{
    master_lock();
    const bool running = s_master.running;
    master_unlock();
    return running;
}

static size_t active_session_count(void)
{
    size_t count = 0U;
    master_lock();
    for (size_t index = 0; index < ATS_WIRELESS_MASTER_MAX_CONNECTIONS;
         ++index) {
        count += s_master.sessions[index].in_use ? 1U : 0U;
    }
    master_unlock();
    return count;
}

static void interrupt_sockets(bool include_listener)
{
    master_lock();
    if (include_listener && s_master.listen_fd >= 0) {
        (void)shutdown(s_master.listen_fd, SHUT_RDWR);
    }
    for (size_t index = 0; index < ATS_WIRELESS_MASTER_MAX_CONNECTIONS;
         ++index) {
        if (s_master.sessions[index].in_use
                && s_master.sessions[index].socket_fd >= 0) {
            (void)shutdown(s_master.sessions[index].socket_fd, SHUT_RDWR);
        }
    }
    master_unlock();
}

static bool load_authorized_peers(ats_pairing_peer_t peers[],
                                  size_t *peer_count)
{
    *peer_count = 0U;
    for (size_t slot = 0; slot < ATS_PAIRING_MAX_PEERS; ++slot) {
        ats_pairing_peer_t peer;
        const ats_pairing_status_t status = ats_pairing_peer_load(slot, &peer);
        if (status == ATS_PAIRING_NOT_FOUND) {
            continue;
        }
        if (status != ATS_PAIRING_OK) {
            ESP_LOGE(TAG, "peer slot %u cannot be loaded (%d)",
                     (unsigned)slot, status);
            return false;
        }
        peers[(*peer_count)++] = peer;
    }
    return true;
}

static bool rebuild_security_material(void)
{
    if (ats_pairing_identity_load_or_create(
            s_master.config.device_id, &s_master.identity) != ATS_PAIRING_OK) {
        ESP_LOGE(TAG, "device identity unavailable");
        return false;
    }
    ats_pairing_peer_t *peers = calloc(
        ATS_PAIRING_MAX_PEERS, sizeof(*peers));
    char *truststore = calloc(1U, MASTER_TRUSTSTORE_CAPACITY);
    if (peers == NULL || truststore == NULL) {
        free(peers);
        free(truststore);
        return false;
    }
    size_t peer_count = 0U;
    size_t truststore_length = 0U;
    const bool valid = load_authorized_peers(peers, &peer_count)
        && ats_wireless_master_build_truststore(
            peers, peer_count, truststore, MASTER_TRUSTSTORE_CAPACITY,
            &truststore_length);
    free(peers);
    if (!valid) {
        free(truststore);
        return false;
    }
    free(s_master.truststore);
    s_master.truststore = truststore;
    s_master.truststore_length = truststore_length;
    return true;
}

static bool peer_fingerprint(const mbedtls_x509_crt *certificate,
                             uint8_t fingerprint[32])
{
    if (certificate == NULL || psa_crypto_init() != PSA_SUCCESS) {
        return false;
    }
    size_t length = 0U;
    return psa_hash_compute(
               PSA_ALG_SHA_256, certificate->raw.p, certificate->raw.len,
               fingerprint, ATS_PAIRING_FINGERPRINT_SIZE, &length)
               == PSA_SUCCESS
        && length == ATS_PAIRING_FINGERPRINT_SIZE;
}

static bool find_peer_by_fingerprint(
    const uint8_t fingerprint[ATS_PAIRING_FINGERPRINT_SIZE],
    ats_pairing_peer_t *peer)
{
    for (size_t slot = 0; slot < ATS_PAIRING_MAX_PEERS; ++slot) {
        ats_pairing_peer_t candidate;
        const ats_pairing_status_t status = ats_pairing_peer_load(
            slot, &candidate);
        if (status == ATS_PAIRING_NOT_FOUND) {
            continue;
        }
        if (status != ATS_PAIRING_OK) {
            return false;
        }
        if (memcmp(candidate.fingerprint, fingerprint,
                   ATS_PAIRING_FINGERPRINT_SIZE) == 0
                && candidate.enabled && !candidate.revoked) {
            *peer = candidate;
            return true;
        }
    }
    return false;
}

typedef struct {
    const char *trusted_device_id;
    bool hello_received;
    ats_wireless_sequence_tracker_t sequence;
    esp_tls_t *tls;
    uint32_t transmit_sequence;
    ats_panel_state_t sent_state;
    bool sent_state_valid;
    /* Operating lease this session was granted, so the loop can notice that
     * the arbiter handed it to someone else and tell the peer once. */
    bool holds_lease;
    uint8_t lease_id[ATS_WIRELESS_ID_SIZE];
    uint64_t lease_epoch;
    /* An area intent this peer asked for. Progress is mirrored back until the
     * run ends, so its popup shows the same steps a local one would. */
    bool area_intent_open;
    uint16_t area_intent_scope;
    ats_mqtt_profile_progress_t sent_progress;
    bool sent_progress_valid;
} session_protocol_t;

static bool copy_current_state(ats_panel_state_t *state)
{
    master_lock();
    const bool valid = s_master.current_state_valid;
    if (valid) {
        *state = s_master.current_state;
    }
    master_unlock();
    return valid;
}

static bool send_message(session_protocol_t *protocol,
                         ats_wireless_message_t *message)
{
    message->protocol_major = ATS_WIRELESS_PROTOCOL_MAJOR;
    message->protocol_minor = ATS_WIRELESS_PROTOCOL_MINOR;
    snprintf(message->device_id, sizeof(message->device_id), "%s",
             s_master.config.device_id);
    memcpy(message->boot_id, s_master.boot_id, sizeof(message->boot_id));
    message->sequence = ++protocol->transmit_sequence;

    uint8_t *frame = malloc(ATS_WIRELESS_MAX_PAYLOAD + 4U);
    size_t frame_length = 0U;
    if (frame == NULL || !ats_wireless_message_encode(
            message, frame, ATS_WIRELESS_MAX_PAYLOAD + 4U, &frame_length)) {
        free(frame);
        return false;
    }
    size_t sent = 0U;
    while (sent < frame_length && master_running()) {
        const ssize_t result = esp_tls_conn_write(
            protocol->tls, frame + sent, frame_length - sent);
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

static bool send_snapshot(session_protocol_t *protocol)
{
    ats_panel_state_t state;
    if (!copy_current_state(&state)) {
        ats_panel_state_init(&state);
    }
    ats_wireless_message_t snapshot = {
        .type = ATS_WIRELESS_MESSAGE_STATE_SNAPSHOT,
    };
    size_t length = 0U;
    if (!ats_panel_state_serialize_snapshot(
            &state, snapshot.payload.state.data,
            sizeof(snapshot.payload.state.data), &length)) {
        return false;
    }
    snapshot.payload.state.length = (uint16_t)length;
    if (!send_message(protocol, &snapshot)) {
        return false;
    }
    protocol->sent_state = state;
    protocol->sent_state_valid = true;
    return true;
}

static bool send_pending_delta(session_protocol_t *protocol)
{
    if (!protocol->hello_received || !protocol->sent_state_valid) {
        return true;
    }
    ats_panel_state_t current;
    if (!copy_current_state(&current)
            || current.revision == protocol->sent_state.revision) {
        return true;
    }
    if (current.revision < protocol->sent_state.revision) {
        return send_snapshot(protocol);
    }
    ats_wireless_message_t delta = {
        .type = ATS_WIRELESS_MESSAGE_STATE_DELTA,
    };
    size_t length = 0U;
    if (!ats_panel_state_serialize_delta(
            &protocol->sent_state, &current, delta.payload.state.data,
            sizeof(delta.payload.state.data), &length)) {
        return send_snapshot(protocol);
    }
    delta.payload.state.length = (uint16_t)length;
    if (!send_message(protocol, &delta)) {
        return false;
    }
    protocol->sent_state = current;
    return true;
}

static bool send_area_progress(session_protocol_t *protocol,
                               const ats_mqtt_profile_progress_t *progress)
{
    ats_wireless_message_t message = {
        .type = ATS_WIRELESS_MESSAGE_AREA_PROGRESS,
    };
    message.payload.area_progress.active = progress->active;
    message.payload.area_progress.arm = progress->arm;
    message.payload.area_progress.result = (uint8_t)progress->result;
    message.payload.area_progress.operations_total =
        progress->operations_total;
    message.payload.area_progress.operations_completed =
        progress->operations_completed;
    message.payload.area_progress.current_area = progress->current_area;
    message.payload.area_progress.current_batch_count =
        progress->current_batch_count;
    message.payload.area_progress.detail_area = progress->detail_area;
    protocol->sent_progress = *progress;
    protocol->sent_progress_valid = true;
    return send_message(protocol, &message);
}

static bool handle_area_request(session_protocol_t *protocol,
                                const ats_wireless_message_t *message)
{
    protocol->area_intent_open = true;
    protocol->area_intent_scope = message->payload.area_request.scope_mask;
    protocol->sent_progress_valid = false;
    /* The code goes straight into this panel's keypad transaction; it is not
     * a key action and never touches the input queue or a log line. */
    (void)ats_mqtt_start_area_intent(
        message->payload.area_request.scope_mask,
        message->payload.area_request.desired_armed_mask,
        message->payload.area_request.code,
        strlen(message->payload.area_request.code));
    ats_mqtt_profile_progress_t progress;
    if (!ats_mqtt_get_profile_progress(&progress)) {
        return true;
    }
    return send_area_progress(protocol, &progress);
}

/* Mirror the run this peer asked for until it finishes. Only its own request
 * is reported: a run someone else started is none of its business. */
static bool send_pending_area_progress(session_protocol_t *protocol)
{
    if (!protocol->area_intent_open) {
        return true;
    }
    ats_mqtt_profile_progress_t progress;
    if (!ats_mqtt_get_profile_progress(&progress)) {
        return true;
    }
    if (protocol->sent_progress_valid
            && memcmp(&progress, &protocol->sent_progress,
                      sizeof(progress)) == 0) {
        return true;
    }
    if (!progress.active) {
        protocol->area_intent_open = false;
    }
    return send_area_progress(protocol, &progress);
}

/* Hand this panel's area and profile configuration to a peer that asked for
 * it. Read-only in this direction: a secondary never sends configuration
 * back, so the wired panel stays the one place it is edited.
 *
 * Both records are heap-allocated. Together they are roughly 1.5 KB against a
 * session stack whose measured headroom is under 4 KB, and the same reason
 * already put the peer record and the reassembly buffer on the heap. */
static bool handle_config_request(session_protocol_t *protocol)
{
    ats_mqtt_settings_t *settings = malloc(sizeof(*settings));
    ats_wireless_message_t *message = malloc(sizeof(*message));
    bool sent = false;

    bool skipped = settings == NULL || message == NULL;
    if (skipped) {
        ESP_LOGW(TAG, "no memory to answer a configuration request");
    } else if (ats_mqtt_try_get_settings(settings) != ESP_OK) {
        /* Answering with defaults would hand the peer empty area and profile
         * names to adopt. */
        ESP_LOGW(TAG, "settings busy; configuration request not answered");
        skipped = true;
    } else {
        memset(message, 0, sizeof(*message));
        message->type = ATS_WIRELESS_MESSAGE_CONFIG_PAYLOAD;
        ats_wireless_config_to_message(settings, message);
        sent = send_message(protocol, message);
    }

    free(settings);
    free(message);
    /* A skipped answer is not a protocol error: the peer's pull times out
     * after 8 s and shows "Hoofdpaneel antwoordt niet", the user asks again,
     * and the session is worth more than this one answer. */
    return skipped ? true : sent;
}

static bool handle_control_request(session_protocol_t *protocol)
{
    ats_input_lease_grant_t grant = {0};
    const ats_input_arbiter_result_t result = ats_input_arbiter_slave_acquire(
        protocol->trusted_device_id, &grant);
    if (result != ATS_INPUT_ARBITER_GRANTED) {
        protocol->holds_lease = false;
        ats_wireless_message_t denied = {
            .type = ATS_WIRELESS_MESSAGE_CONTROL_DENIED,
        };
        denied.payload.control_denied.reason =
            ats_input_arbiter_denied_reason(result);
        ESP_LOGI(TAG, "operating lease denied to %s (%d)",
                 protocol->trusted_device_id, (int)result);
        return send_message(protocol, &denied);
    }
    protocol->holds_lease = true;
    memcpy(protocol->lease_id, grant.lease_id, sizeof(protocol->lease_id));
    protocol->lease_epoch = grant.epoch;
    ats_wireless_message_t granted = {
        .type = ATS_WIRELESS_MESSAGE_CONTROL_GRANTED,
    };
    memcpy(granted.payload.control_granted.lease_id, grant.lease_id,
           sizeof(granted.payload.control_granted.lease_id));
    granted.payload.control_granted.epoch = grant.epoch;
    granted.payload.control_granted.duration_ms = grant.duration_ms;
    return send_message(protocol, &granted);
}

static bool handle_control_release(session_protocol_t *protocol,
                                   const ats_wireless_message_t *message)
{
    ats_input_arbiter_slave_release(
        protocol->trusted_device_id,
        message->payload.control_release.lease_id,
        message->payload.control_release.epoch);
    protocol->holds_lease = false;
    return true;
}

static bool handle_key_action(session_protocol_t *protocol,
                              const ats_wireless_message_t *message)
{
    const uint64_t action_id = message->payload.key_action.action_id;
    ats_input_arbiter_result_t result = ats_input_arbiter_slave_key(
        protocol->trusted_device_id, message->payload.key_action.lease_id,
        message->payload.key_action.epoch, action_id);

    ats_wireless_key_result_t reported =
        ats_input_arbiter_key_result(result);
    if (result == ATS_INPUT_ARBITER_GRANTED) {
        /* accepted means only that the key is safely in the master's input
         * queue; the RAS responder still has to be polled before it is sent. */
        if (ats_ras_emulator_queue_remote_key(
                protocol->trusted_device_id,
                message->payload.key_action.lease_id,
                message->payload.key_action.epoch, action_id,
                message->payload.key_action.key_code,
                message->payload.key_action.sensitive)) {
            reported = ATS_WIRELESS_KEY_ACCEPTED;
        } else {
            /* Fail closed: an overflowing queue drops the key rather than
             * pushing anything unexpected onto RS485. */
            reported = ATS_WIRELESS_KEY_BUSY;
        }
    }
    if (result != ATS_INPUT_ARBITER_GRANTED) {
        if (result != ATS_INPUT_ARBITER_DUPLICATE) {
            /* The peer learns from this KEY_RESULT that its lease is gone, so
             * no separate revocation has to follow. */
            protocol->holds_lease = false;
        }
        if (!message->payload.key_action.sensitive) {
            ESP_LOGW(TAG, "key 0x%02X from %s not accepted (%d)",
                     message->payload.key_action.key_code,
                     protocol->trusted_device_id, (int)result);
        } else {
            ESP_LOGW(TAG, "sensitive key from %s not accepted (%d)",
                     protocol->trusted_device_id, (int)result);
        }
    }
    ats_wireless_message_t response = {
        .type = ATS_WIRELESS_MESSAGE_KEY_RESULT,
    };
    response.payload.key_result.action_id = action_id;
    response.payload.key_result.result = reported;
    return send_message(protocol, &response);
}

/* The arbiter never calls back into a session task. Instead every session
 * notices here that its lease was handed to a local key, an automation run or
 * another panel, and tells its peer once. */
static bool send_pending_revocation(session_protocol_t *protocol)
{
    if (!protocol->holds_lease) {
        return true;
    }
    ats_input_arbiter_t lease;
    ats_input_arbiter_get_lease(&lease);
    if (lease.state == ATS_INPUT_LEASE_OWNED_BY_SLAVE
            && lease.epoch == protocol->lease_epoch
            && memcmp(lease.lease_id, protocol->lease_id,
                      sizeof(protocol->lease_id)) == 0) {
        return true;
    }
    protocol->holds_lease = false;
    ats_wireless_message_t revoked = {
        .type = ATS_WIRELESS_MESSAGE_CONTROL_REVOKED,
    };
    memcpy(revoked.payload.control_revoked.lease_id, protocol->lease_id,
           sizeof(revoked.payload.control_revoked.lease_id));
    revoked.payload.control_revoked.epoch = protocol->lease_epoch;
    revoked.payload.control_revoked.reason =
        lease.state == ATS_INPUT_LEASE_OWNED_BY_AUTOMATION
            ? ATS_WIRELESS_CONTROL_DENIED_BLOCKED
            : ATS_WIRELESS_CONTROL_DENIED_BUSY;
    ESP_LOGI(TAG, "operating lease of %s revoked", protocol->trusted_device_id);
    return send_message(protocol, &revoked);
}

/* The pairing record's name is otherwise only set at pairing time, so a
 * rename made afterwards would silently go stale on both the settings
 * screen and the wireless/panels MQTT topic. The wireless link's own
 * roster refresh (every ten seconds) picks the new name up from here.
 *
 * A peer record is 1160 bytes and ats_pairing_peer_save() walks every slot
 * with a second one plus a 1200-byte encode buffer on its own stack, so this
 * one is borrowed from the heap rather than parked on the session task's
 * 8 KiB, the same way the handshake above borrows its copy. */
static bool handle_panel_name(session_protocol_t *protocol,
                              const ats_wireless_message_t *message)
{
    ats_pairing_peer_t *peer = calloc(1U, sizeof(*peer));
    if (peer == NULL) {
        /* Dropping the rename costs a stale name until the next session;
         * dropping the session would cost the panel its mirror. */
        ESP_LOGW(TAG, "no memory to record the new name for %s",
                 protocol->trusted_device_id);
        return true;
    }
    ESP_LOGI(TAG, "panel %s reports the name \"%s\"",
             protocol->trusted_device_id, message->payload.panel_name.name);
    if (ats_pairing_peer_find(protocol->trusted_device_id, peer, NULL)
            != ATS_PAIRING_OK) {
        ESP_LOGW(TAG, "no pairing record for %s; name not stored",
                 protocol->trusted_device_id);
    } else if (strcmp(peer->name, message->payload.panel_name.name) != 0) {
        snprintf(peer->name, sizeof(peer->name), "%s",
                 message->payload.panel_name.name);
        if (ats_pairing_peer_save(peer) == ATS_PAIRING_OK) {
            ESP_LOGI(TAG, "panel %s renamed to \"%s\"",
                     protocol->trusted_device_id, peer->name);
        } else {
            ESP_LOGW(TAG, "could not persist the new name for %s",
                     protocol->trusted_device_id);
        }
    }
    free(peer);
    return true;
}

static bool handle_session_message(const ats_wireless_message_t *message,
                                   void *context)
{
    session_protocol_t *protocol = context;
    if (message == NULL || protocol == NULL
            || strcmp(message->device_id, protocol->trusted_device_id) != 0) {
        return false;
    }
    if (!protocol->hello_received) {
        if (message->type != ATS_WIRELESS_MESSAGE_HELLO) {
            return false;
        }
        if (ats_wireless_sequence_observe(&protocol->sequence, message)
                != ATS_WIRELESS_SEQUENCE_NEW_SESSION) {
            return false;
        }
        if (message->protocol_major != ATS_WIRELESS_PROTOCOL_MAJOR) {
            ats_wireless_message_t error = {
                .type = ATS_WIRELESS_MESSAGE_ERROR,
            };
            error.payload.error.code =
                ATS_WIRELESS_ERROR_INCOMPATIBLE_PROTOCOL;
            (void)send_message(protocol, &error);
            ESP_LOGW(TAG, "peer %s uses incompatible protocol %u",
                     protocol->trusted_device_id,
                     (unsigned)message->protocol_major);
            return false;
        }
        protocol->hello_received = true;
        ats_panel_state_t state;
        if (!copy_current_state(&state)) {
            ats_panel_state_init(&state);
        }
        ats_wireless_message_t welcome = {
            .type = ATS_WIRELESS_MESSAGE_WELCOME,
        };
        welcome.payload.welcome.state_revision = state.revision;
        return send_message(protocol, &welcome) && send_snapshot(protocol);
    }
    if (message->protocol_major != ATS_WIRELESS_PROTOCOL_MAJOR
            || ats_wireless_sequence_observe(&protocol->sequence, message)
                != ATS_WIRELESS_SEQUENCE_NEXT) {
        return false;
    }
    if (message->type == ATS_WIRELESS_MESSAGE_RESYNC_REQUEST) {
        return send_snapshot(protocol);
    }
    if (message->type == ATS_WIRELESS_MESSAGE_PING) {
        ats_wireless_message_t pong = {
            .type = ATS_WIRELESS_MESSAGE_PONG,
        };
        pong.payload.ping.nonce = message->payload.ping.nonce;
        return send_message(protocol, &pong);
    }
    if (message->type == ATS_WIRELESS_MESSAGE_CONTROL_REQUEST) {
        return handle_control_request(protocol);
    }
    if (message->type == ATS_WIRELESS_MESSAGE_CONTROL_RELEASE) {
        return handle_control_release(protocol, message);
    }
    if (message->type == ATS_WIRELESS_MESSAGE_KEY_ACTION) {
        return handle_key_action(protocol, message);
    }
    if (message->type == ATS_WIRELESS_MESSAGE_AREA_REQUEST) {
        return handle_area_request(protocol, message);
    }
    if (message->type == ATS_WIRELESS_MESSAGE_CONFIG_REQUEST) {
        return handle_config_request(protocol);
    }
    if (message->type == ATS_WIRELESS_MESSAGE_PANEL_NAME) {
        return handle_panel_name(protocol, message);
    }
    return message->type == ATS_WIRELESS_MESSAGE_PONG;
}

static void release_session(master_session_slot_t *slot)
{
    master_lock();
    slot->socket_fd = -1;
    slot->in_use = false;
    slot->authenticated = false;
    slot->connected_since_ms = 0U;
    slot->device_id[0] = '\0';
    master_unlock();
}

static void mark_session_authenticated(master_session_slot_t *slot,
                                       const char *device_id)
{
    int stale_sockets[ATS_WIRELESS_MASTER_MAX_CONNECTIONS];
    size_t stale_count = 0U;
    master_lock();
    slot->authenticated = true;
    snprintf(slot->device_id, sizeof(slot->device_id), "%s", device_id);
    slot->connected_since_ms = (uint64_t)(esp_timer_get_time() / 1000);
    /* A panel keeps one link. An earlier session from the same panel is a
     * half-open socket its reboot left behind: nothing will ever arrive on
     * it, and leaving it in place both miscounts the connected panels and
     * eats one of the four session slots. */
    for (size_t index = 0; index < ATS_WIRELESS_MASTER_MAX_CONNECTIONS;
         ++index) {
        master_session_slot_t *other = &s_master.sessions[index];
        if (other == slot || !other->in_use || !other->authenticated
                || other->socket_fd < 0
                || strcmp(other->device_id, device_id) != 0) {
            continue;
        }
        stale_sockets[stale_count++] = other->socket_fd;
    }
    master_unlock();
    for (size_t index = 0; index < stale_count; ++index) {
        ESP_LOGI(TAG, "replacing the earlier session of %s", device_id);
        (void)shutdown(stale_sockets[index], SHUT_RDWR);
    }
}

/* Detect a peer that vanished without closing its socket. Without this a
 * powered-off panel stays "connected" until something tries to write to it. */
static void enable_keepalive(int socket_fd)
{
    const int enabled = 1;
    const int idle_seconds = 10;
    const int interval_seconds = 3;
    const int probes = 3;
    (void)setsockopt(socket_fd, SOL_SOCKET, SO_KEEPALIVE, &enabled,
                     sizeof(enabled));
    (void)setsockopt(socket_fd, IPPROTO_TCP, TCP_KEEPIDLE, &idle_seconds,
                     sizeof(idle_seconds));
    (void)setsockopt(socket_fd, IPPROTO_TCP, TCP_KEEPINTVL, &interval_seconds,
                     sizeof(interval_seconds));
    (void)setsockopt(socket_fd, IPPROTO_TCP, TCP_KEEPCNT, &probes,
                     sizeof(probes));
}

size_t ats_wireless_master_connected_peers(void)
{
    if (s_master.lock == NULL) {
        return 0U;
    }
    size_t count = 0U;
    master_lock();
    for (size_t index = 0; index < ATS_WIRELESS_MASTER_MAX_CONNECTIONS;
         ++index) {
        count += s_master.sessions[index].authenticated ? 1U : 0U;
    }
    master_unlock();
    return count;
}

size_t ats_wireless_master_get_sessions(
    ats_wireless_master_session_info_t *sessions, size_t capacity)
{
    if (sessions == NULL || capacity == 0U || s_master.lock == NULL) {
        return 0U;
    }
    size_t count = 0U;
    master_lock();
    for (size_t index = 0;
         index < ATS_WIRELESS_MASTER_MAX_CONNECTIONS && count < capacity;
         ++index) {
        if (!s_master.sessions[index].authenticated) {
            continue;
        }
        snprintf(sessions[count].device_id, sizeof(sessions[count].device_id),
                 "%s", s_master.sessions[index].device_id);
        sessions[count].connected_since_ms =
            s_master.sessions[index].connected_since_ms;
        ++count;
    }
    master_unlock();
    return count;
}

static void master_session_task(void *argument)
{
    master_session_slot_t *slot = argument;
    const int socket_fd = slot->socket_fd;
    esp_tls_t *tls = esp_tls_init();
    /* The peer record is 1160 bytes and only its device id outlives the
     * handshake, so it is borrowed rather than parked on this stack. */
    ats_pairing_peer_t *peer = calloc(1U, sizeof(*peer));
    if (tls == NULL || peer == NULL) {
        free(peer);
        if (tls != NULL) {
            esp_tls_server_session_delete(tls);
        }
        close(socket_fd);
        release_session(slot);
        vTaskDelete(NULL);
        return;
    }
    char trusted_device_id[ATS_PAIRING_DEVICE_ID_CAPACITY] = "";
    esp_tls_cfg_server_t tls_config = {
        .cacert_buf = (const unsigned char *)s_master.truststore,
        .cacert_bytes = (unsigned int)s_master.truststore_length,
        .servercert_buf =
            (const unsigned char *)s_master.identity.certificate_pem,
        .servercert_bytes =
            (unsigned int)(strlen(s_master.identity.certificate_pem) + 1U),
        .serverkey_buf =
            (const unsigned char *)s_master.identity.private_key_pem,
        .serverkey_bytes =
            (unsigned int)(strlen(s_master.identity.private_key_pem) + 1U),
#ifdef CONFIG_ESP_TLS_SERVER_SESSION_TICKETS
        /* Written by the listener between generations, and every session task
         * of a generation is drained before the next one touches it. */
        .ticket_ctx = s_master.ticket_owner.ticket_ctx,
#endif
    };
#ifdef CONFIG_ESP_TLS_SERVER_SESSION_TICKETS
    /* One handshake at a time while tickets are live: they share the ticket
     * context, which this build does not lock for us. Four panels returning
     * together after an outage queue here instead of racing the ticket keys. */
    const bool serialised = tls_config.ticket_ctx != NULL;
    if (serialised) {
        (void)xSemaphoreTake(s_master.handshake_lock, portMAX_DELAY);
    }
#endif
    bool established = esp_tls_server_session_create(
        &tls_config, socket_fd, tls) == 0;
#ifdef CONFIG_ESP_TLS_SERVER_SESSION_TICKETS
    if (serialised) {
        (void)xSemaphoreGive(s_master.handshake_lock);
    }
#endif
    if (established) {
        mbedtls_ssl_context *ssl = esp_tls_get_ssl_context(tls);
        const mbedtls_x509_crt *certificate = ssl != NULL
            ? mbedtls_ssl_get_peer_cert(ssl) : NULL;
        uint8_t fingerprint[ATS_PAIRING_FINGERPRINT_SIZE];
        established = peer_fingerprint(certificate, fingerprint)
                   && find_peer_by_fingerprint(fingerprint, peer);
        if (established) {
            snprintf(trusted_device_id, sizeof(trusted_device_id), "%s",
                     peer->device_id);
            mark_session_authenticated(slot, trusted_device_id);
        }
    }
    free(peer);
    peer = NULL;

    /* The frame reassembly buffer alone is 4 KiB. It lives on the heap, like
     * the slave's, so the TLS handshake and the message handlers below do not
     * have to share a stack with it. */
    ats_wireless_stream_t *stream = calloc(1U, sizeof(*stream));
    if (stream == NULL) {
        established = false;
    } else {
        ats_wireless_stream_init(stream);
    }
    session_protocol_t protocol = {
        .trusted_device_id = trusted_device_id,
        .tls = tls,
    };
    ats_wireless_sequence_tracker_init(&protocol.sequence);
    uint8_t input[512];
    if (established) {
        const struct timeval timeout = {
            .tv_usec = 250000,
        };
        (void)setsockopt(socket_fd, SOL_SOCKET, SO_RCVTIMEO,
                         &timeout, sizeof(timeout));
        (void)setsockopt(socket_fd, SOL_SOCKET, SO_SNDTIMEO,
                         &timeout, sizeof(timeout));
        enable_keepalive(socket_fd);
    }
    while (established && master_running()) {
        /* Control messages take priority over replaceable state deltas. */
        if (!send_pending_revocation(&protocol)
                || !send_pending_area_progress(&protocol)
                || !send_pending_delta(&protocol)) {
            break;
        }
        const ssize_t received = esp_tls_conn_read(tls, input, sizeof(input));
        if (received == ESP_TLS_ERR_SSL_WANT_READ
                || received == ESP_TLS_ERR_SSL_WANT_WRITE
                || (received < 0 && (errno == EAGAIN
                                    || errno == EWOULDBLOCK))) {
            continue;
        }
        if (received <= 0
                || !ats_wireless_stream_feed(
                    stream, input, (size_t)received,
                    handle_session_message, &protocol)) {
            break;
        }
    }
    if (stream != NULL) {
        (void)ats_wireless_stream_finish(stream);
        free(stream);
    }
    /* The session stack is a 10 kB internal allocation, and on the wired panel
     * that is the size of the largest free block. Report the real high-water
     * mark so it can be sized down on evidence. */
    ESP_LOGI(TAG, "peer session stack headroom: %u bytes",
             (unsigned)(uxTaskGetStackHighWaterMark(NULL)
                        * sizeof(StackType_t)));
    if (established && protocol.holds_lease) {
        /* Only this session's own lease is given back. */
        /* A session that was replaced by a reconnect from the same panel must
         * never drop the lease the newer session holds. */
        ats_input_arbiter_slave_release(trusted_device_id, protocol.lease_id,
                                        protocol.lease_epoch);
    }
    esp_tls_server_session_delete(tls);
    close(socket_fd);
    release_session(slot);
    vTaskDelete(NULL);
}

static master_session_slot_t *reserve_session(int socket_fd)
{
    master_session_slot_t *slot = NULL;
    master_lock();
    for (size_t index = 0; index < ATS_WIRELESS_MASTER_MAX_CONNECTIONS;
         ++index) {
        if (!s_master.sessions[index].in_use) {
            slot = &s_master.sessions[index];
            slot->in_use = true;
            slot->socket_fd = socket_fd;
            slot->index = index;
            break;
        }
    }
    master_unlock();
    return slot;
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
            || listen(socket_fd, ATS_WIRELESS_MASTER_MAX_CONNECTIONS) != 0) {
        close(socket_fd);
        return -1;
    }
    return socket_fd;
}

#ifdef CONFIG_ESP_TLS_SERVER_SESSION_TICKETS
/* Ticket keys belong to one listener generation. Every generation rebuilds
 * the truststore, so re-deriving the keys alongside it is what makes a
 * revocation stick: a panel removed a moment ago cannot present a ticket
 * issued before it was removed and resume its way past the truststore.
 * A resumed session is checked against the truststore anyway, because the
 * ticket carries the peer certificate; this is the second lock on that door. */
static void stop_session_tickets(void)
{
    if (s_master.ticket_owner.ticket_ctx == NULL) {
        return;
    }
    esp_tls_cfg_server_session_tickets_free(&s_master.ticket_owner);
    /* esp-tls frees the mbedTLS context inside the allocation but not the
     * allocation itself, and leaves the pointer behind. Both are ours. */
    free(s_master.ticket_owner.ticket_ctx);
    s_master.ticket_owner.ticket_ctx = NULL;
}

static void start_session_tickets(void)
{
    if (s_master.handshake_lock == NULL) {
        s_master.handshake_lock = xSemaphoreCreateMutex();
    }
    if (s_master.handshake_lock == NULL) {
        ESP_LOGW(TAG, "no handshake lock, session tickets stay off");
        return;
    }
    if (esp_tls_cfg_server_session_tickets_init(&s_master.ticket_owner)
            != ESP_OK) {
        /* Not fatal. Without a ticket context every peer simply pays for a
         * full handshake, which is what it did before this existed. */
        ESP_LOGW(TAG,
                 "session tickets unavailable, full handshake per connect");
        s_master.ticket_owner.ticket_ctx = NULL;
    }
}
#else
static void stop_session_tickets(void)
{
}

static void start_session_tickets(void)
{
}
#endif

static void listener_task(void *argument)
{
    (void)argument;
    while (master_running()) {
        master_lock();
        const uint32_t generation = s_master.generation;
        master_unlock();
        /* Before anything can be accepted against the truststore this
         * iteration is about to build. */
        stop_session_tickets();
        if (!rebuild_security_material()
                || s_master.truststore_length <= 1U) {
            vTaskDelay(pdMS_TO_TICKS(1000U));
            continue;
        }
        start_session_tickets();
        const int listener = create_listener(s_master.config.port);
        if (listener < 0) {
            ESP_LOGE(TAG, "listener could not start: errno=%d", errno);
            vTaskDelay(pdMS_TO_TICKS(1000U));
            continue;
        }
        master_lock();
        if (!s_master.running || s_master.generation != generation) {
            master_unlock();
            close(listener);
            continue;
        }
        s_master.listen_fd = listener;
        master_unlock();
        ESP_LOGI(TAG, "mutual TLS listener active on port %u",
                 s_master.config.port);

        while (master_running()) {
            master_lock();
            const bool current = s_master.generation == generation;
            master_unlock();
            if (!current) {
                break;
            }
            struct sockaddr_storage source;
            socklen_t source_length = sizeof(source);
            const int client = accept(
                listener, (struct sockaddr *)&source, &source_length);
            if (client < 0) {
                break;
            }
            const struct timeval timeout = {
                .tv_sec = MASTER_HANDSHAKE_TIMEOUT_SECONDS,
            };
            (void)setsockopt(client, SOL_SOCKET, SO_RCVTIMEO,
                             &timeout, sizeof(timeout));
            (void)setsockopt(client, SOL_SOCKET, SO_SNDTIMEO,
                             &timeout, sizeof(timeout));
            master_session_slot_t *slot = reserve_session(client);
            if (slot == NULL
                    || xTaskCreate(master_session_task, "ats_tls_peer",
                                   MASTER_SESSION_STACK, slot,
                                   MASTER_TASK_PRIORITY, NULL) != pdPASS) {
                if (slot != NULL) {
                    release_session(slot);
                }
                close(client);
            }
        }
        close(listener);
        master_lock();
        if (s_master.listen_fd == listener) {
            s_master.listen_fd = -1;
        }
        master_unlock();
        interrupt_sockets(false);
        while (active_session_count() > 0U) {
            vTaskDelay(pdMS_TO_TICKS(20U));
        }
    }
    stop_session_tickets();
    free(s_master.truststore);
    s_master.truststore = NULL;
    s_master.truststore_length = 0U;
    master_lock();
    s_master.listener_task = NULL;
    master_unlock();
    vTaskDelete(NULL);
}

bool ats_wireless_master_start(const ats_wireless_master_config_t *config)
{
    if (config == NULL
            || bounded_length(config->device_id,
                              sizeof(config->device_id)) == 0U) {
        return false;
    }
    if (s_master.lock == NULL) {
        s_master.lock = xSemaphoreCreateMutex();
        if (s_master.lock == NULL) {
            return false;
        }
    }
    master_lock();
    if (s_master.running || s_master.listener_task != NULL) {
        master_unlock();
        return false;
    }
    s_master.config = *config;
    if (s_master.config.port == 0U) {
        s_master.config.port = ATS_WIRELESS_MASTER_DEFAULT_PORT;
    }
    s_master.running = true;
    ats_panel_state_init(&s_master.current_state);
    s_master.current_state_valid = true;
    esp_fill_random(s_master.boot_id, sizeof(s_master.boot_id));
    ++s_master.generation;
    master_unlock();
    if (xTaskCreate(listener_task, "ats_tls_master", MASTER_LISTENER_STACK,
                    NULL, MASTER_TASK_PRIORITY,
                    &s_master.listener_task) != pdPASS) {
        master_lock();
        s_master.running = false;
        master_unlock();
        return false;
    }
    return true;
}

void ats_wireless_master_stop(void)
{
    if (s_master.lock == NULL) {
        return;
    }
    master_lock();
    s_master.running = false;
    ++s_master.generation;
    master_unlock();
    interrupt_sockets(true);
}

bool ats_wireless_master_is_idle(void)
{
    if (s_master.lock == NULL) {
        return true;
    }
    master_lock();
    const bool idle = s_master.listener_task == NULL;
    master_unlock();
    return idle;
}

void ats_wireless_master_reload_truststore(void)
{
    if (s_master.lock == NULL) {
        return;
    }
    master_lock();
    ++s_master.generation;
    master_unlock();
    interrupt_sockets(true);
}

ats_pairing_status_t ats_wireless_master_revoke_peer(const char *device_id)
{
    const ats_pairing_status_t status = ats_pairing_peer_revoke(device_id);
    if (status == ATS_PAIRING_OK) {
        ats_wireless_master_reload_truststore();
    }
    return status;
}

bool ats_wireless_master_publish_state(const ats_panel_state_t *state)
{
    if (state == NULL || s_master.lock == NULL) {
        return false;
    }
    uint8_t encoded[ATS_PANEL_STATE_SNAPSHOT_MAX_SIZE];
    size_t encoded_length = 0U;
    if (!ats_panel_state_serialize_snapshot(
            state, encoded, sizeof(encoded), &encoded_length)) {
        return false;
    }
    master_lock();
    s_master.current_state = *state;
    s_master.current_state_valid = true;
    master_unlock();
    return true;
}

#else

bool ats_wireless_master_start(const ats_wireless_master_config_t *config)
{
    (void)config;
    return false;
}

void ats_wireless_master_stop(void)
{
}

bool ats_wireless_master_is_idle(void)
{
    return true;
}

void ats_wireless_master_reload_truststore(void)
{
}

ats_pairing_status_t ats_wireless_master_revoke_peer(const char *device_id)
{
    (void)device_id;
    return ATS_PAIRING_STORAGE_ERROR;
}

bool ats_wireless_master_publish_state(const ats_panel_state_t *state)
{
    (void)state;
    return false;
}

#endif
