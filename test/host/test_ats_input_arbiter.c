#include "ats_input_arbiter.h"

#include <string.h>

#include "test_util.h"

static const uint8_t LEASE_A[ATS_WIRELESS_ID_SIZE] = {
    0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88,
    0x99, 0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF, 0x01,
};
static const uint8_t LEASE_B[ATS_WIRELESS_ID_SIZE] = {
    0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09,
    0x0A, 0x0B, 0x0C, 0x0D, 0x0E, 0x0F, 0x10, 0x11,
};

static void test_slave_lease_is_granted_and_used(void)
{
    ats_input_arbiter_t arbiter;
    ats_input_arbiter_reset(&arbiter);
    ats_input_lease_grant_t grant;

    EXPECT(ats_input_arbiter_acquire(&arbiter, ATS_INPUT_SOURCE_SLAVE,
                                     "panel-b", LEASE_A, 1000U, &grant)
           == ATS_INPUT_ARBITER_GRANTED);
    EXPECT(arbiter.state == ATS_INPUT_LEASE_OWNED_BY_SLAVE);
    EXPECT(grant.epoch == 1U);
    EXPECT(grant.duration_ms == ATS_INPUT_LEASE_TIMEOUT_MS);

    EXPECT(ats_input_arbiter_authorize_key(&arbiter, ATS_INPUT_SOURCE_SLAVE,
                                           "panel-b", grant.lease_id,
                                           grant.epoch, 1U, 1100U)
           == ATS_INPUT_ARBITER_GRANTED);
    EXPECT(ats_input_arbiter_authorize_key(&arbiter, ATS_INPUT_SOURCE_SLAVE,
                                           "panel-b", grant.lease_id,
                                           grant.epoch, 2U, 1200U)
           == ATS_INPUT_ARBITER_GRANTED);
}

static void test_duplicate_action_id_is_not_queued_twice(void)
{
    ats_input_arbiter_t arbiter;
    ats_input_arbiter_reset(&arbiter);
    ats_input_lease_grant_t grant;
    (void)ats_input_arbiter_acquire(&arbiter, ATS_INPUT_SOURCE_SLAVE,
                                    "panel-b", LEASE_A, 0U, &grant);

    EXPECT(ats_input_arbiter_authorize_key(&arbiter, ATS_INPUT_SOURCE_SLAVE,
                                           "panel-b", grant.lease_id,
                                           grant.epoch, 7U, 10U)
           == ATS_INPUT_ARBITER_GRANTED);
    /* A retransmission of the same key, and of an older one, is refused. */
    EXPECT(ats_input_arbiter_authorize_key(&arbiter, ATS_INPUT_SOURCE_SLAVE,
                                           "panel-b", grant.lease_id,
                                           grant.epoch, 7U, 20U)
           == ATS_INPUT_ARBITER_DUPLICATE);
    EXPECT(ats_input_arbiter_authorize_key(&arbiter, ATS_INPUT_SOURCE_SLAVE,
                                           "panel-b", grant.lease_id,
                                           grant.epoch, 6U, 30U)
           == ATS_INPUT_ARBITER_DUPLICATE);
    EXPECT(ats_input_arbiter_authorize_key(&arbiter, ATS_INPUT_SOURCE_SLAVE,
                                           "panel-b", grant.lease_id,
                                           grant.epoch, 8U, 40U)
           == ATS_INPUT_ARBITER_GRANTED);
    /* An action id of zero is never valid; the first key is number one. */
    EXPECT(ats_input_arbiter_authorize_key(&arbiter, ATS_INPUT_SOURCE_SLAVE,
                                           "panel-b", grant.lease_id,
                                           grant.epoch, 0U, 50U)
           == ATS_INPUT_ARBITER_REJECTED);
}

static void test_second_slave_cannot_take_an_existing_lease(void)
{
    ats_input_arbiter_t arbiter;
    ats_input_arbiter_reset(&arbiter);
    ats_input_lease_grant_t first;
    (void)ats_input_arbiter_acquire(&arbiter, ATS_INPUT_SOURCE_SLAVE,
                                    "panel-b", LEASE_A, 0U, &first);

    EXPECT(ats_input_arbiter_acquire(&arbiter, ATS_INPUT_SOURCE_SLAVE,
                                     "panel-c", LEASE_B, 100U, NULL)
           == ATS_INPUT_ARBITER_BUSY);
    EXPECT(ats_input_arbiter_authorize_key(&arbiter, ATS_INPUT_SOURCE_SLAVE,
                                           "panel-c", LEASE_B, 1U, 1U, 100U)
           == ATS_INPUT_ARBITER_BUSY);
    /* The first panel still owns it. */
    EXPECT(ats_input_arbiter_authorize_key(&arbiter, ATS_INPUT_SOURCE_SLAVE,
                                           "panel-b", first.lease_id,
                                           first.epoch, 1U, 100U)
           == ATS_INPUT_ARBITER_GRANTED);
}

static void test_stale_lease_id_or_epoch_is_refused(void)
{
    ats_input_arbiter_t arbiter;
    ats_input_arbiter_reset(&arbiter);
    ats_input_lease_grant_t first;
    (void)ats_input_arbiter_acquire(&arbiter, ATS_INPUT_SOURCE_SLAVE,
                                    "panel-b", LEASE_A, 0U, &first);
    EXPECT(ats_input_arbiter_release(&arbiter, ATS_INPUT_SOURCE_SLAVE,
                                     "panel-b", first.lease_id, first.epoch));

    ats_input_lease_grant_t second;
    EXPECT(ats_input_arbiter_acquire(&arbiter, ATS_INPUT_SOURCE_SLAVE,
                                     "panel-b", LEASE_B, 10U, &second)
           == ATS_INPUT_ARBITER_GRANTED);
    EXPECT(second.epoch == first.epoch + 1U);

    /* A key that was in flight during the handover carries the old lease. */
    EXPECT(ats_input_arbiter_authorize_key(&arbiter, ATS_INPUT_SOURCE_SLAVE,
                                           "panel-b", first.lease_id,
                                           first.epoch, 1U, 20U)
           == ATS_INPUT_ARBITER_EXPIRED);
    /* The right epoch with the wrong id, and the reverse, are both refused. */
    EXPECT(ats_input_arbiter_authorize_key(&arbiter, ATS_INPUT_SOURCE_SLAVE,
                                           "panel-b", first.lease_id,
                                           second.epoch, 1U, 20U)
           == ATS_INPUT_ARBITER_EXPIRED);
    EXPECT(ats_input_arbiter_authorize_key(&arbiter, ATS_INPUT_SOURCE_SLAVE,
                                           "panel-b", second.lease_id,
                                           first.epoch, 1U, 20U)
           == ATS_INPUT_ARBITER_EXPIRED);
    EXPECT(ats_input_arbiter_authorize_key(&arbiter, ATS_INPUT_SOURCE_SLAVE,
                                           "panel-b", second.lease_id,
                                           second.epoch, 1U, 20U)
           == ATS_INPUT_ARBITER_GRANTED);
}

static void test_local_key_takes_control_back_immediately(void)
{
    ats_input_arbiter_t arbiter;
    ats_input_arbiter_reset(&arbiter);
    ats_input_lease_grant_t slave;
    (void)ats_input_arbiter_acquire(&arbiter, ATS_INPUT_SOURCE_SLAVE,
                                    "panel-b", LEASE_A, 0U, &slave);

    EXPECT(ats_input_arbiter_acquire(&arbiter, ATS_INPUT_SOURCE_LOCAL, NULL,
                                     LEASE_B, 100U, NULL)
           == ATS_INPUT_ARBITER_GRANTED);
    EXPECT(arbiter.state == ATS_INPUT_LEASE_OWNED_BY_MASTER);
    EXPECT(arbiter.epoch == slave.epoch + 1U);
    /* Every further key of the preempted lease is refused. */
    EXPECT(ats_input_arbiter_authorize_key(&arbiter, ATS_INPUT_SOURCE_SLAVE,
                                           "panel-b", slave.lease_id,
                                           slave.epoch, 1U, 110U)
           == ATS_INPUT_ARBITER_BUSY);
}

static void test_automation_and_slave_never_overlap(void)
{
    ats_input_arbiter_t arbiter;
    ats_input_arbiter_reset(&arbiter);

    /* A running area/profile run blocks a wireless panel. */
    EXPECT(ats_input_arbiter_acquire(&arbiter, ATS_INPUT_SOURCE_AUTOMATION,
                                     NULL, LEASE_A, 0U, NULL)
           == ATS_INPUT_ARBITER_GRANTED);
    EXPECT(ats_input_arbiter_acquire(&arbiter, ATS_INPUT_SOURCE_SLAVE,
                                     "panel-b", LEASE_B, 10U, NULL)
           == ATS_INPUT_ARBITER_BLOCKED);
    /* Not even a local key interrupts a half-entered automation PIN. */
    EXPECT(ats_input_arbiter_acquire(&arbiter, ATS_INPUT_SOURCE_LOCAL, NULL,
                                     LEASE_B, 10U, NULL)
           == ATS_INPUT_ARBITER_BLOCKED);
    EXPECT(ats_input_arbiter_release(&arbiter, ATS_INPUT_SOURCE_AUTOMATION,
                                     NULL, NULL, 0U));

    /* And the other way round: a live slave lease blocks automation. */
    ats_input_lease_grant_t slave;
    EXPECT(ats_input_arbiter_acquire(&arbiter, ATS_INPUT_SOURCE_SLAVE,
                                     "panel-b", LEASE_A, 20U, &slave)
           == ATS_INPUT_ARBITER_GRANTED);
    EXPECT(ats_input_arbiter_acquire(&arbiter, ATS_INPUT_SOURCE_AUTOMATION,
                                     NULL, LEASE_B, 30U, NULL)
           == ATS_INPUT_ARBITER_BUSY);
}

static void test_lease_expires_after_inactivity(void)
{
    ats_input_arbiter_t arbiter;
    ats_input_arbiter_reset(&arbiter);
    ats_input_lease_grant_t slave;
    (void)ats_input_arbiter_acquire(&arbiter, ATS_INPUT_SOURCE_SLAVE,
                                    "panel-b", LEASE_A, 0U, &slave);

    const uint64_t after = ATS_INPUT_LEASE_TIMEOUT_MS + 1U;
    EXPECT(ats_input_arbiter_authorize_key(&arbiter, ATS_INPUT_SOURCE_SLAVE,
                                           "panel-b", slave.lease_id,
                                           slave.epoch, 1U, after)
           == ATS_INPUT_ARBITER_EXPIRED);
    EXPECT(arbiter.state == ATS_INPUT_LEASE_FREE);
    /* Automation may take over an idled-out lease. */
    EXPECT(ats_input_arbiter_acquire(&arbiter, ATS_INPUT_SOURCE_AUTOMATION,
                                     NULL, LEASE_B, after, NULL)
           == ATS_INPUT_ARBITER_GRANTED);
}

static void test_each_key_renews_the_lease(void)
{
    ats_input_arbiter_t arbiter;
    ats_input_arbiter_reset(&arbiter);
    ats_input_lease_grant_t slave;
    (void)ats_input_arbiter_acquire(&arbiter, ATS_INPUT_SOURCE_SLAVE,
                                    "panel-b", LEASE_A, 0U, &slave);

    uint64_t now = 0U;
    for (unsigned step = 1U; step <= 5U; ++step) {
        now += ATS_INPUT_LEASE_TIMEOUT_MS - 1U;
        EXPECT(ats_input_arbiter_authorize_key(
                   &arbiter, ATS_INPUT_SOURCE_SLAVE, "panel-b",
                   slave.lease_id, slave.epoch, step, now)
               == ATS_INPUT_ARBITER_GRANTED);
    }
}

static void test_disconnect_drops_only_that_peer(void)
{
    ats_input_arbiter_t arbiter;
    ats_input_arbiter_reset(&arbiter);
    ats_input_lease_grant_t slave;
    (void)ats_input_arbiter_acquire(&arbiter, ATS_INPUT_SOURCE_SLAVE,
                                    "panel-b", LEASE_A, 0U, &slave);

    EXPECT(!ats_input_arbiter_drop_peer(&arbiter, "panel-c"));
    EXPECT(arbiter.state == ATS_INPUT_LEASE_OWNED_BY_SLAVE);
    EXPECT(ats_input_arbiter_drop_peer(&arbiter, "panel-b"));
    EXPECT(arbiter.state == ATS_INPUT_LEASE_FREE);

    /* Reconnecting gets a new lease, so nothing from the old one revives. */
    ats_input_lease_grant_t again;
    EXPECT(ats_input_arbiter_acquire(&arbiter, ATS_INPUT_SOURCE_SLAVE,
                                     "panel-b", LEASE_B, 10U, &again)
           == ATS_INPUT_ARBITER_GRANTED);
    EXPECT(again.epoch != slave.epoch);
    EXPECT(ats_input_arbiter_authorize_key(&arbiter, ATS_INPUT_SOURCE_SLAVE,
                                           "panel-b", slave.lease_id,
                                           slave.epoch, 1U, 10U)
           == ATS_INPUT_ARBITER_EXPIRED);
}

static void test_release_needs_the_matching_lease(void)
{
    ats_input_arbiter_t arbiter;
    ats_input_arbiter_reset(&arbiter);
    ats_input_lease_grant_t slave;
    (void)ats_input_arbiter_acquire(&arbiter, ATS_INPUT_SOURCE_SLAVE,
                                    "panel-b", LEASE_A, 0U, &slave);

    EXPECT(!ats_input_arbiter_release(&arbiter, ATS_INPUT_SOURCE_SLAVE,
                                      "panel-c", slave.lease_id,
                                      slave.epoch));
    EXPECT(!ats_input_arbiter_release(&arbiter, ATS_INPUT_SOURCE_SLAVE,
                                      "panel-b", LEASE_B, slave.epoch));
    EXPECT(!ats_input_arbiter_release(&arbiter, ATS_INPUT_SOURCE_SLAVE,
                                      "panel-b", slave.lease_id,
                                      slave.epoch + 1U));
    EXPECT(!ats_input_arbiter_release(&arbiter, ATS_INPUT_SOURCE_LOCAL, NULL,
                                      NULL, 0U));
    EXPECT(ats_input_arbiter_release(&arbiter, ATS_INPUT_SOURCE_SLAVE,
                                     "panel-b", slave.lease_id, slave.epoch));
}

static void test_invalid_arguments_are_rejected(void)
{
    ats_input_arbiter_t arbiter;
    ats_input_arbiter_reset(&arbiter);

    EXPECT(ats_input_arbiter_acquire(&arbiter, ATS_INPUT_SOURCE_NONE, NULL,
                                     LEASE_A, 0U, NULL)
           == ATS_INPUT_ARBITER_REJECTED);
    EXPECT(ats_input_arbiter_acquire(&arbiter, ATS_INPUT_SOURCE_SLAVE, NULL,
                                     LEASE_A, 0U, NULL)
           == ATS_INPUT_ARBITER_REJECTED);
    EXPECT(ats_input_arbiter_acquire(&arbiter, ATS_INPUT_SOURCE_SLAVE, "",
                                     LEASE_A, 0U, NULL)
           == ATS_INPUT_ARBITER_REJECTED);
    EXPECT(ats_input_arbiter_acquire(&arbiter, ATS_INPUT_SOURCE_SLAVE,
                                     "panel-b", NULL, 0U, NULL)
           == ATS_INPUT_ARBITER_REJECTED);
    EXPECT(arbiter.state == ATS_INPUT_LEASE_FREE);
}

static void test_results_map_onto_the_wire_types(void)
{
    EXPECT(ats_input_arbiter_key_result(ATS_INPUT_ARBITER_GRANTED)
           == ATS_WIRELESS_KEY_ACCEPTED);
    EXPECT(ats_input_arbiter_key_result(ATS_INPUT_ARBITER_BUSY)
           == ATS_WIRELESS_KEY_BUSY);
    EXPECT(ats_input_arbiter_key_result(ATS_INPUT_ARBITER_BLOCKED)
           == ATS_WIRELESS_KEY_BUSY);
    EXPECT(ats_input_arbiter_key_result(ATS_INPUT_ARBITER_EXPIRED)
           == ATS_WIRELESS_KEY_EXPIRED);
    EXPECT(ats_input_arbiter_key_result(ATS_INPUT_ARBITER_DUPLICATE)
           == ATS_WIRELESS_KEY_DUPLICATE);
    EXPECT(ats_input_arbiter_key_result(ATS_INPUT_ARBITER_REJECTED)
           == ATS_WIRELESS_KEY_REJECTED);
    EXPECT(ats_input_arbiter_denied_reason(ATS_INPUT_ARBITER_BLOCKED)
           == ATS_WIRELESS_CONTROL_DENIED_BLOCKED);
    EXPECT(ats_input_arbiter_denied_reason(ATS_INPUT_ARBITER_BUSY)
           == ATS_WIRELESS_CONTROL_DENIED_BUSY);
}

static void test_renewed_grant_restarts_the_duplicate_window(void)
{
    ats_input_arbiter_t arbiter;
    ats_input_arbiter_reset(&arbiter);
    ats_input_lease_grant_t grant;
    (void)ats_input_arbiter_acquire(&arbiter, ATS_INPUT_SOURCE_SLAVE,
                                    "panel-b", LEASE_A, 0U, &grant);
    EXPECT(ats_input_arbiter_authorize_key(&arbiter, ATS_INPUT_SOURCE_SLAVE,
                                           "panel-b", grant.lease_id,
                                           grant.epoch, 5U, 10U)
           == ATS_INPUT_ARBITER_GRANTED);

    /* The panel asked again, for instance after a refused key, and restarts
     * its action ids at one. The renewed grant must accept those. */
    ats_input_lease_grant_t renewed;
    EXPECT(ats_input_arbiter_acquire(&arbiter, ATS_INPUT_SOURCE_SLAVE,
                                     "panel-b", LEASE_B, 20U, &renewed)
           == ATS_INPUT_ARBITER_GRANTED);
    EXPECT(renewed.epoch == grant.epoch);
    EXPECT(memcmp(renewed.lease_id, grant.lease_id,
                  ATS_WIRELESS_ID_SIZE) == 0);
    EXPECT(ats_input_arbiter_authorize_key(&arbiter, ATS_INPUT_SOURCE_SLAVE,
                                           "panel-b", renewed.lease_id,
                                           renewed.epoch, 1U, 30U)
           == ATS_INPUT_ARBITER_GRANTED);
    EXPECT(ats_input_arbiter_authorize_key(&arbiter, ATS_INPUT_SOURCE_SLAVE,
                                           "panel-b", renewed.lease_id,
                                           renewed.epoch, 1U, 40U)
           == ATS_INPUT_ARBITER_DUPLICATE);
}

static void test_local_lease_frees_the_keypad_quickly(void)
{
    ats_input_arbiter_t arbiter;
    ats_input_arbiter_reset(&arbiter);

    /* One local key press is a single action, not a session. Holding the
     * keypad for the full lease time would refuse every area and profile run
     * for half a minute after someone touched the panel. */
    EXPECT(ats_input_arbiter_acquire(&arbiter, ATS_INPUT_SOURCE_LOCAL, NULL,
                                     LEASE_A, 0U, NULL)
           == ATS_INPUT_ARBITER_GRANTED);
    EXPECT(ATS_INPUT_LOCAL_LEASE_TIMEOUT_MS < ATS_INPUT_LEASE_TIMEOUT_MS);
    EXPECT(ats_input_arbiter_acquire(&arbiter, ATS_INPUT_SOURCE_AUTOMATION,
                                     NULL, LEASE_B,
                                     ATS_INPUT_LOCAL_LEASE_TIMEOUT_MS - 1U,
                                     NULL)
           == ATS_INPUT_ARBITER_BUSY);
    EXPECT(ats_input_arbiter_acquire(&arbiter, ATS_INPUT_SOURCE_AUTOMATION,
                                     NULL, LEASE_B,
                                     ATS_INPUT_LOCAL_LEASE_TIMEOUT_MS, NULL)
           == ATS_INPUT_ARBITER_GRANTED);
    EXPECT(arbiter.state == ATS_INPUT_LEASE_OWNED_BY_AUTOMATION);

    /* An automation run keeps its own, longer window: it must outlive the
     * bounded transaction timeout that ends it. */
    EXPECT(ATS_INPUT_AUTOMATION_LEASE_TIMEOUT_MS > ATS_INPUT_LEASE_TIMEOUT_MS);
}

int main(void)
{
    test_slave_lease_is_granted_and_used();
    test_duplicate_action_id_is_not_queued_twice();
    test_renewed_grant_restarts_the_duplicate_window();
    test_second_slave_cannot_take_an_existing_lease();
    test_stale_lease_id_or_epoch_is_refused();
    test_local_key_takes_control_back_immediately();
    test_automation_and_slave_never_overlap();
    test_local_lease_frees_the_keypad_quickly();
    test_lease_expires_after_inactivity();
    test_each_key_renews_the_lease();
    test_disconnect_drops_only_that_peer();
    test_release_needs_the_matching_lease();
    test_invalid_arguments_are_rejected();
    test_results_map_onto_the_wire_types();
    return test_summary("ats_input_arbiter");
}
