#include <string.h>

#include "ats_wireless_slave.h"
#include "test_util.h"

static void build_config(ats_wireless_slave_config_t *config)
{
    memset(config, 0, sizeof(*config));
    memcpy(config->device_id, "slave-1", sizeof("slave-1"));
    memcpy(config->host, "192.0.2.10", sizeof("192.0.2.10"));
    config->port = 4477U;
    memcpy(config->master_common_name, "master-1", sizeof("master-1"));
    static const char certificate[] =
        "-----BEGIN CERTIFICATE-----\nPINNED\n"
        "-----END CERTIFICATE-----\n";
    memcpy(config->master_certificate_pem, certificate,
           sizeof(certificate));
}

static void test_strict_config_validation(void)
{
    ats_wireless_slave_config_t config;
    build_config(&config);
    EXPECT(ats_wireless_slave_config_valid(&config));

    config.master_common_name[0] = '\0';
    EXPECT(!ats_wireless_slave_config_valid(&config));
    build_config(&config);
    config.master_certificate_pem[0] = 'X';
    EXPECT(!ats_wireless_slave_config_valid(&config));
    build_config(&config);
    config.device_id[0] = ' ';
    EXPECT(!ats_wireless_slave_config_valid(&config));
    build_config(&config);
    memset(config.host, 'x', sizeof(config.host));
    EXPECT(!ats_wireless_slave_config_valid(&config));
}

static void test_exact_fingerprint_pin(void)
{
    uint8_t expected[ATS_PAIRING_FINGERPRINT_SIZE];
    uint8_t actual[ATS_PAIRING_FINGERPRINT_SIZE];
    for (size_t index = 0; index < sizeof(expected); ++index) {
        expected[index] = (uint8_t)(index + 1U);
        actual[index] = expected[index];
    }
    EXPECT(ats_wireless_slave_fingerprint_matches(expected, actual));
    actual[17] ^= 0x80U;
    EXPECT(!ats_wireless_slave_fingerprint_matches(expected, actual));
    EXPECT(!ats_wireless_slave_fingerprint_matches(NULL, actual));
}

static void build_message(ats_wireless_message_t *message,
                          ats_wireless_message_type_t type,
                          uint32_t sequence, uint8_t boot_marker)
{
    memset(message, 0, sizeof(*message));
    message->protocol_major = ATS_WIRELESS_PROTOCOL_MAJOR;
    message->protocol_minor = ATS_WIRELESS_PROTOCOL_MINOR;
    message->type = type;
    memcpy(message->device_id, "master-1", sizeof("master-1"));
    memset(message->boot_id, boot_marker, sizeof(message->boot_id));
    message->sequence = sequence;
}

static void put_snapshot(ats_wireless_message_t *message,
                         const ats_panel_state_t *state)
{
    size_t length = 0U;
    EXPECT(ats_panel_state_serialize_snapshot(
        state, message->payload.state.data,
        sizeof(message->payload.state.data), &length));
    message->payload.state.length = (uint16_t)length;
}

static void establish_session(ats_wireless_slave_session_t *session,
                              ats_panel_state_t *master_state,
                              uint8_t boot_marker)
{
    ats_wireless_slave_session_reconnect(session);
    ats_wireless_message_t message;
    build_message(&message, ATS_WIRELESS_MESSAGE_WELCOME, 1U, boot_marker);
    message.payload.welcome.state_revision = master_state->revision;
    EXPECT(ats_wireless_slave_session_handle(session, &message, NULL)
           == ATS_WIRELESS_SLAVE_ACTION_NONE);
    EXPECT(session->status == ATS_WIRELESS_SLAVE_WAITING_SNAPSHOT);

    build_message(&message, ATS_WIRELESS_MESSAGE_STATE_SNAPSHOT,
                  2U, boot_marker);
    put_snapshot(&message, master_state);
    EXPECT(ats_wireless_slave_session_handle(session, &message, NULL)
           == ATS_WIRELESS_SLAVE_ACTION_NONE);
    EXPECT(session->status == ATS_WIRELESS_SLAVE_ONLINE);
    EXPECT(session->has_state);
    EXPECT(session->state.revision == master_state->revision);
}

static void test_deterministic_resync_and_reconnect(void)
{
    ats_wireless_slave_session_t session;
    ats_wireless_slave_session_init(&session);
    ats_panel_state_t master_state;
    ats_panel_state_init(&master_state);
    EXPECT(ats_panel_state_set_display(
        &master_state, "Gereed", 0U, 0U, ATS_PANEL_DISPLAY_MODE_NORMAL));
    establish_session(&session, &master_state, 0x11U);

    ats_panel_state_t skipped_base = master_state;
    ++skipped_base.revision;
    ats_panel_state_t later = skipped_base;
    EXPECT(ats_panel_state_set_display(
        &later, "Later", 0U, 0U, ATS_PANEL_DISPLAY_MODE_NORMAL));
    ats_wireless_message_t message;
    build_message(&message, ATS_WIRELESS_MESSAGE_STATE_DELTA, 3U, 0x11U);
    size_t length = 0U;
    EXPECT(ats_panel_state_serialize_delta(
        &skipped_base, &later, message.payload.state.data,
        sizeof(message.payload.state.data), &length));
    message.payload.state.length = (uint16_t)length;
    EXPECT(ats_wireless_slave_session_handle(&session, &message, NULL)
           == ATS_WIRELESS_SLAVE_ACTION_SEND_RESYNC);
    EXPECT(session.status == ATS_WIRELESS_SLAVE_RESYNCING);
    EXPECT(session.state.stale);

    build_message(&message, ATS_WIRELESS_MESSAGE_STATE_SNAPSHOT,
                  4U, 0x11U);
    put_snapshot(&message, &later);
    EXPECT(ats_wireless_slave_session_handle(&session, &message, NULL)
           == ATS_WIRELESS_SLAVE_ACTION_NONE);
    EXPECT(session.status == ATS_WIRELESS_SLAVE_ONLINE);
    EXPECT(session.state.revision == later.revision);

    build_message(&message, ATS_WIRELESS_MESSAGE_BUZZER_EVENT,
                  5U, 0x11U);
    EXPECT(ats_wireless_slave_session_handle(&session, &message, NULL)
           == ATS_WIRELESS_SLAVE_ACTION_SEND_RESYNC);
    EXPECT(session.status == ATS_WIRELESS_SLAVE_RESYNCING);

    ats_wireless_slave_session_reconnect(&session);
    EXPECT(session.status == ATS_WIRELESS_SLAVE_NEGOTIATING);
    EXPECT(session.state.stale);
    establish_session(&session, &later, 0x22U);
    EXPECT(session.status == ATS_WIRELESS_SLAVE_ONLINE);
}

static void test_ping_and_incompatible_status(void)
{
    ats_wireless_slave_session_t session;
    ats_wireless_slave_session_init(&session);
    ats_panel_state_t state;
    ats_panel_state_init(&state);
    establish_session(&session, &state, 0x33U);

    ats_wireless_message_t ping;
    build_message(&ping, ATS_WIRELESS_MESSAGE_PING, 3U, 0x33U);
    ping.payload.ping.nonce = UINT64_C(0x123456789abcdef0);
    uint64_t nonce = 0U;
    EXPECT(ats_wireless_slave_session_handle(&session, &ping, &nonce)
           == ATS_WIRELESS_SLAVE_ACTION_SEND_PONG);
    EXPECT(nonce == ping.payload.ping.nonce);

    ats_wireless_slave_session_reconnect(&session);
    ats_wireless_message_t welcome;
    build_message(&welcome, ATS_WIRELESS_MESSAGE_WELCOME, 1U, 0x44U);
    welcome.protocol_major = ATS_WIRELESS_PROTOCOL_MAJOR + 1U;
    EXPECT(ats_wireless_slave_session_handle(&session, &welcome, NULL)
           == ATS_WIRELESS_SLAVE_ACTION_DISCONNECT);
    EXPECT(session.status == ATS_WIRELESS_SLAVE_INCOMPATIBLE);
    EXPECT(strcmp(ats_wireless_slave_status_text(session.status),
                  "Niet compatibele firmware") == 0);

    ats_wireless_slave_session_reconnect(&session);
    build_message(&welcome, ATS_WIRELESS_MESSAGE_ERROR, 1U, 0x55U);
    welcome.payload.error.code = ATS_WIRELESS_ERROR_INCOMPATIBLE_PROTOCOL;
    EXPECT(ats_wireless_slave_session_handle(&session, &welcome, NULL)
           == ATS_WIRELESS_SLAVE_ACTION_DISCONNECT);
    EXPECT(session.status == ATS_WIRELESS_SLAVE_INCOMPATIBLE);
}

static void grant_control(ats_wireless_slave_session_t *session,
                          uint32_t sequence, uint8_t boot_marker,
                          const uint8_t lease_id[ATS_WIRELESS_ID_SIZE],
                          uint64_t epoch)
{
    ats_wireless_message_t message;
    build_message(&message, ATS_WIRELESS_MESSAGE_CONTROL_GRANTED, sequence,
                  boot_marker);
    memcpy(message.payload.control_granted.lease_id, lease_id,
           ATS_WIRELESS_ID_SIZE);
    message.payload.control_granted.epoch = epoch;
    message.payload.control_granted.duration_ms = 30000U;
    EXPECT(ats_wireless_slave_session_handle(session, &message, NULL)
           == ATS_WIRELESS_SLAVE_ACTION_CONTROL_READY);
    EXPECT(session->control == ATS_WIRELESS_SLAVE_CONTROL_HELD);
}

static void test_control_lease_lifecycle(void)
{
    static const uint8_t lease[ATS_WIRELESS_ID_SIZE] = {
        1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16,
    };
    ats_wireless_slave_session_t session;
    ats_wireless_slave_session_init(&session);
    ats_panel_state_t master_state;
    ats_panel_state_init(&master_state);
    establish_session(&session, &master_state, 0x61U);
    EXPECT(session.control == ATS_WIRELESS_SLAVE_CONTROL_NONE);

    grant_control(&session, 3U, 0x61U, lease, 7U);
    EXPECT(session.lease_epoch == 7U);
    EXPECT(session.last_action_id == 0U);

    /* A revocation for another lease says nothing about this one. */
    ats_wireless_message_t message;
    build_message(&message, ATS_WIRELESS_MESSAGE_CONTROL_REVOKED, 4U, 0x61U);
    memcpy(message.payload.control_revoked.lease_id, lease,
           ATS_WIRELESS_ID_SIZE);
    message.payload.control_revoked.epoch = 6U;
    message.payload.control_revoked.reason = ATS_WIRELESS_CONTROL_DENIED_BUSY;
    EXPECT(ats_wireless_slave_session_handle(&session, &message, NULL)
           == ATS_WIRELESS_SLAVE_ACTION_NONE);
    EXPECT(session.control == ATS_WIRELESS_SLAVE_CONTROL_HELD);

    build_message(&message, ATS_WIRELESS_MESSAGE_CONTROL_REVOKED, 5U, 0x61U);
    memcpy(message.payload.control_revoked.lease_id, lease,
           ATS_WIRELESS_ID_SIZE);
    message.payload.control_revoked.epoch = 7U;
    message.payload.control_revoked.reason = ATS_WIRELESS_CONTROL_DENIED_BUSY;
    EXPECT(ats_wireless_slave_session_handle(&session, &message, NULL)
           == ATS_WIRELESS_SLAVE_ACTION_CONTROL_LOST);
    EXPECT(session.control == ATS_WIRELESS_SLAVE_CONTROL_ELSEWHERE);
    EXPECT(session.lease_epoch == 0U);
    EXPECT(strcmp(ats_wireless_slave_control_text(session.control),
                  "Paneel wordt elders bediend") == 0);

    build_message(&message, ATS_WIRELESS_MESSAGE_CONTROL_DENIED, 6U, 0x61U);
    message.payload.control_denied.reason =
        ATS_WIRELESS_CONTROL_DENIED_BLOCKED;
    EXPECT(ats_wireless_slave_session_handle(&session, &message, NULL)
           == ATS_WIRELESS_SLAVE_ACTION_CONTROL_LOST);
    EXPECT(session.control == ATS_WIRELESS_SLAVE_CONTROL_ELSEWHERE);
}

static void test_key_result_ends_a_lost_lease(void)
{
    static const uint8_t lease[ATS_WIRELESS_ID_SIZE] = {
        16, 15, 14, 13, 12, 11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1,
    };
    ats_wireless_slave_session_t session;
    ats_wireless_slave_session_init(&session);
    ats_panel_state_t master_state;
    ats_panel_state_init(&master_state);
    establish_session(&session, &master_state, 0x62U);
    grant_control(&session, 3U, 0x62U, lease, 3U);

    /* Accepted and duplicate both leave the lease in place. */
    ats_wireless_message_t message;
    build_message(&message, ATS_WIRELESS_MESSAGE_KEY_RESULT, 4U, 0x62U);
    message.payload.key_result.action_id = 1U;
    message.payload.key_result.result = ATS_WIRELESS_KEY_ACCEPTED;
    EXPECT(ats_wireless_slave_session_handle(&session, &message, NULL)
           == ATS_WIRELESS_SLAVE_ACTION_NONE);
    EXPECT(session.control == ATS_WIRELESS_SLAVE_CONTROL_HELD);

    build_message(&message, ATS_WIRELESS_MESSAGE_KEY_RESULT, 5U, 0x62U);
    message.payload.key_result.action_id = 1U;
    message.payload.key_result.result = ATS_WIRELESS_KEY_DUPLICATE;
    EXPECT(ats_wireless_slave_session_handle(&session, &message, NULL)
           == ATS_WIRELESS_SLAVE_ACTION_NONE);
    EXPECT(session.control == ATS_WIRELESS_SLAVE_CONTROL_HELD);

    /* Expired means the master no longer accepts this lease at all. */
    build_message(&message, ATS_WIRELESS_MESSAGE_KEY_RESULT, 6U, 0x62U);
    message.payload.key_result.action_id = 2U;
    message.payload.key_result.result = ATS_WIRELESS_KEY_EXPIRED;
    EXPECT(ats_wireless_slave_session_handle(&session, &message, NULL)
           == ATS_WIRELESS_SLAVE_ACTION_CONTROL_LOST);
    EXPECT(session.control == ATS_WIRELESS_SLAVE_CONTROL_NONE);
    EXPECT(session.last_key_result == ATS_WIRELESS_KEY_EXPIRED);
}

static void test_reconnect_clears_the_lease(void)
{
    static const uint8_t lease[ATS_WIRELESS_ID_SIZE] = {
        9, 9, 9, 9, 9, 9, 9, 9, 9, 9, 9, 9, 9, 9, 9, 9,
    };
    ats_wireless_slave_session_t session;
    ats_wireless_slave_session_init(&session);
    ats_panel_state_t master_state;
    ats_panel_state_init(&master_state);
    establish_session(&session, &master_state, 0x63U);
    grant_control(&session, 3U, 0x63U, lease, 4U);

    /* No lease survives its connection, so nothing unconfirmed can be
     * offered again after a reconnect. */
    ats_wireless_slave_session_reconnect(&session);
    EXPECT(session.control == ATS_WIRELESS_SLAVE_CONTROL_NONE);
    EXPECT(session.lease_epoch == 0U);
    EXPECT(session.last_action_id == 0U);
    uint8_t zero[ATS_WIRELESS_ID_SIZE] = {0};
    EXPECT(memcmp(session.lease_id, zero, sizeof(zero)) == 0);
}

int main(void)
{
    test_strict_config_validation();
    test_exact_fingerprint_pin();
    test_deterministic_resync_and_reconnect();
    test_ping_and_incompatible_status();
    test_control_lease_lifecycle();
    test_key_result_ends_a_lost_lease();
    test_reconnect_clears_the_lease();
    return test_summary("test_ats_wireless_slave");
}
