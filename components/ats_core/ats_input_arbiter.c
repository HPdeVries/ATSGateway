#include "ats_input_arbiter.h"

#include <string.h>

static bool device_id_valid(const char *device_id)
{
    if (device_id == NULL) {
        return false;
    }
    size_t length = 0U;
    while (length < ATS_PAIRING_DEVICE_ID_CAPACITY
            && device_id[length] != '\0') {
        ++length;
    }
    return length > 0U && length < ATS_PAIRING_DEVICE_ID_CAPACITY;
}

static bool same_device(const ats_input_arbiter_t *arbiter,
                        const char *device_id)
{
    return device_id_valid(device_id)
        && strncmp(arbiter->device_id, device_id,
                   ATS_PAIRING_DEVICE_ID_CAPACITY) == 0;
}

static bool same_lease(const ats_input_arbiter_t *arbiter,
                       const uint8_t lease_id[ATS_WIRELESS_ID_SIZE],
                       uint64_t epoch)
{
    return lease_id != NULL && arbiter->epoch == epoch
        && memcmp(arbiter->lease_id, lease_id, ATS_WIRELESS_ID_SIZE) == 0;
}

static uint32_t lease_timeout_ms(ats_input_source_t source)
{
    switch (source) {
    case ATS_INPUT_SOURCE_AUTOMATION:
        return ATS_INPUT_AUTOMATION_LEASE_TIMEOUT_MS;
    case ATS_INPUT_SOURCE_LOCAL:
        return ATS_INPUT_LOCAL_LEASE_TIMEOUT_MS;
    default:
        return ATS_INPUT_LEASE_TIMEOUT_MS;
    }
}

static void clear_lease(ats_input_arbiter_t *arbiter)
{
    arbiter->state = ATS_INPUT_LEASE_FREE;
    arbiter->source = ATS_INPUT_SOURCE_NONE;
    memset(arbiter->device_id, 0, sizeof(arbiter->device_id));
    memset(arbiter->lease_id, 0, sizeof(arbiter->lease_id));
    arbiter->deadline_ms = 0U;
    arbiter->highest_action_id = 0U;
    arbiter->has_action_id = false;
    /* The epoch is deliberately kept: it is monotone across the whole run so
     * a key from an ended lease can never match a later one. */
}

void ats_input_arbiter_reset(ats_input_arbiter_t *arbiter)
{
    if (arbiter == NULL) {
        return;
    }
    memset(arbiter, 0, sizeof(*arbiter));
}

const char *ats_input_arbiter_state_text(ats_input_lease_state_t state)
{
    switch (state) {
    case ATS_INPUT_LEASE_FREE:
        return "Bediening vrij";
    case ATS_INPUT_LEASE_OWNED_BY_MASTER:
        return "Bediening op het bedrade paneel";
    case ATS_INPUT_LEASE_OWNED_BY_SLAVE:
        return "Paneel wordt elders bediend";
    case ATS_INPUT_LEASE_OWNED_BY_AUTOMATION:
        return "Bediening door automatisering";
    default:
        return "Onbekende bedienstatus";
    }
}

static ats_input_lease_state_t state_for_source(ats_input_source_t source)
{
    switch (source) {
    case ATS_INPUT_SOURCE_LOCAL:
        return ATS_INPUT_LEASE_OWNED_BY_MASTER;
    case ATS_INPUT_SOURCE_SLAVE:
        return ATS_INPUT_LEASE_OWNED_BY_SLAVE;
    case ATS_INPUT_SOURCE_AUTOMATION:
        return ATS_INPUT_LEASE_OWNED_BY_AUTOMATION;
    default:
        return ATS_INPUT_LEASE_FREE;
    }
}

static void grant_lease(ats_input_arbiter_t *arbiter,
                        ats_input_source_t source, const char *device_id,
                        const uint8_t lease_id[ATS_WIRELESS_ID_SIZE],
                        uint64_t now_ms, ats_input_lease_grant_t *grant)
{
    ++arbiter->epoch;
    arbiter->state = state_for_source(source);
    arbiter->source = source;
    memset(arbiter->device_id, 0, sizeof(arbiter->device_id));
    if (source == ATS_INPUT_SOURCE_SLAVE) {
        /* device_id_valid() already proved this fits with room for the NUL. */
        memcpy(arbiter->device_id, device_id, strlen(device_id));
    }
    memcpy(arbiter->lease_id, lease_id, ATS_WIRELESS_ID_SIZE);
    arbiter->deadline_ms = now_ms + lease_timeout_ms(source);
    arbiter->highest_action_id = 0U;
    arbiter->has_action_id = false;
    if (grant != NULL) {
        memcpy(grant->lease_id, arbiter->lease_id, ATS_WIRELESS_ID_SIZE);
        grant->epoch = arbiter->epoch;
        grant->duration_ms = lease_timeout_ms(source);
    }
}

bool ats_input_arbiter_expire(ats_input_arbiter_t *arbiter, uint64_t now_ms)
{
    if (arbiter == NULL || arbiter->state == ATS_INPUT_LEASE_FREE
            || now_ms < arbiter->deadline_ms) {
        return false;
    }
    clear_lease(arbiter);
    return true;
}

ats_input_arbiter_result_t ats_input_arbiter_acquire(
    ats_input_arbiter_t *arbiter, ats_input_source_t source,
    const char *device_id, const uint8_t lease_id[ATS_WIRELESS_ID_SIZE],
    uint64_t now_ms, ats_input_lease_grant_t *grant)
{
    if (arbiter == NULL || lease_id == NULL
            || source == ATS_INPUT_SOURCE_NONE
            || (source == ATS_INPUT_SOURCE_SLAVE
                && !device_id_valid(device_id))) {
        return ATS_INPUT_ARBITER_REJECTED;
    }
    (void)ats_input_arbiter_expire(arbiter, now_ms);

    if (arbiter->state == ATS_INPUT_LEASE_FREE) {
        grant_lease(arbiter, source, device_id, lease_id, now_ms, grant);
        return ATS_INPUT_ARBITER_GRANTED;
    }

    /* Renewing an existing lease keeps the same id and epoch, so keys that
     * are already in flight stay valid. The duplicate window does reset: the
     * action ids belong to one grant, and a panel that asks again starts
     * numbering from one. */
    if (arbiter->source == source
            && (source != ATS_INPUT_SOURCE_SLAVE
                || same_device(arbiter, device_id))) {
        arbiter->deadline_ms = now_ms + lease_timeout_ms(source);
        arbiter->highest_action_id = 0U;
        arbiter->has_action_id = false;
        if (grant != NULL) {
            memcpy(grant->lease_id, arbiter->lease_id, ATS_WIRELESS_ID_SIZE);
            grant->epoch = arbiter->epoch;
            grant->duration_ms = lease_timeout_ms(source);
        }
        return ATS_INPUT_ARBITER_GRANTED;
    }

    /* A partially entered automation PIN may never be interleaved. It ends
     * through its own bounded timeout or an explicit release. */
    if (arbiter->state == ATS_INPUT_LEASE_OWNED_BY_AUTOMATION) {
        return ATS_INPUT_ARBITER_BLOCKED;
    }

    /* The local user on the master takes control back immediately and never
     * waits for the wireless secondary to answer. */
    if (source == ATS_INPUT_SOURCE_LOCAL
            && arbiter->state == ATS_INPUT_LEASE_OWNED_BY_SLAVE) {
        grant_lease(arbiter, source, device_id, lease_id, now_ms, grant);
        return ATS_INPUT_ARBITER_GRANTED;
    }

    return ATS_INPUT_ARBITER_BUSY;
}

ats_input_arbiter_result_t ats_input_arbiter_authorize_key(
    ats_input_arbiter_t *arbiter, ats_input_source_t source,
    const char *device_id, const uint8_t lease_id[ATS_WIRELESS_ID_SIZE],
    uint64_t epoch, uint64_t action_id, uint64_t now_ms)
{
    if (arbiter == NULL || source == ATS_INPUT_SOURCE_NONE) {
        return ATS_INPUT_ARBITER_REJECTED;
    }
    (void)ats_input_arbiter_expire(arbiter, now_ms);

    if (arbiter->state == ATS_INPUT_LEASE_FREE) {
        return ATS_INPUT_ARBITER_EXPIRED;
    }
    if (arbiter->source != source) {
        return ATS_INPUT_ARBITER_BUSY;
    }
    if (source == ATS_INPUT_SOURCE_SLAVE) {
        if (!same_device(arbiter, device_id)) {
            return ATS_INPUT_ARBITER_BUSY;
        }
        if (!same_lease(arbiter, lease_id, epoch)) {
            return ATS_INPUT_ARBITER_EXPIRED;
        }
        if (action_id == 0U) {
            return ATS_INPUT_ARBITER_REJECTED;
        }
        if (arbiter->has_action_id
                && action_id <= arbiter->highest_action_id) {
            return ATS_INPUT_ARBITER_DUPLICATE;
        }
        arbiter->highest_action_id = action_id;
        arbiter->has_action_id = true;
    }
    arbiter->deadline_ms = now_ms + lease_timeout_ms(source);
    return ATS_INPUT_ARBITER_GRANTED;
}

bool ats_input_arbiter_release(
    ats_input_arbiter_t *arbiter, ats_input_source_t source,
    const char *device_id, const uint8_t lease_id[ATS_WIRELESS_ID_SIZE],
    uint64_t epoch)
{
    if (arbiter == NULL || arbiter->state == ATS_INPUT_LEASE_FREE
            || arbiter->source != source) {
        return false;
    }
    if (source == ATS_INPUT_SOURCE_SLAVE
            && (!same_device(arbiter, device_id)
                || !same_lease(arbiter, lease_id, epoch))) {
        return false;
    }
    clear_lease(arbiter);
    return true;
}

bool ats_input_arbiter_drop_peer(ats_input_arbiter_t *arbiter,
                                 const char *device_id)
{
    if (arbiter == NULL
            || arbiter->state != ATS_INPUT_LEASE_OWNED_BY_SLAVE
            || !same_device(arbiter, device_id)) {
        return false;
    }
    clear_lease(arbiter);
    return true;
}

ats_wireless_control_reason_t ats_input_arbiter_denied_reason(
    ats_input_arbiter_result_t result)
{
    return result == ATS_INPUT_ARBITER_BLOCKED
        ? ATS_WIRELESS_CONTROL_DENIED_BLOCKED
        : ATS_WIRELESS_CONTROL_DENIED_BUSY;
}

ats_wireless_key_result_t ats_input_arbiter_key_result(
    ats_input_arbiter_result_t result)
{
    switch (result) {
    case ATS_INPUT_ARBITER_GRANTED:
        return ATS_WIRELESS_KEY_ACCEPTED;
    case ATS_INPUT_ARBITER_BUSY:
    case ATS_INPUT_ARBITER_BLOCKED:
        return ATS_WIRELESS_KEY_BUSY;
    case ATS_INPUT_ARBITER_EXPIRED:
        return ATS_WIRELESS_KEY_EXPIRED;
    case ATS_INPUT_ARBITER_DUPLICATE:
        return ATS_WIRELESS_KEY_DUPLICATE;
    default:
        return ATS_WIRELESS_KEY_REJECTED;
    }
}

#ifdef ESP_PLATFORM

#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#include "ats_ras_emulator.h"

static const char *TAG = "ats_arbiter";

static ats_input_arbiter_t s_arbiter;
static SemaphoreHandle_t s_arbiter_lock;

static uint64_t now_ms(void)
{
    return (uint64_t)(esp_timer_get_time() / 1000);
}

static bool arbiter_lock(void)
{
    return s_arbiter_lock != NULL
        && xSemaphoreTake(s_arbiter_lock, portMAX_DELAY) == pdTRUE;
}

static void arbiter_unlock(void)
{
    (void)xSemaphoreGive(s_arbiter_lock);
}

void ats_input_arbiter_init(void)
{
    if (s_arbiter_lock == NULL) {
        s_arbiter_lock = xSemaphoreCreateMutex();
    }
    if (!arbiter_lock()) {
        return;
    }
    ats_input_arbiter_reset(&s_arbiter);
    arbiter_unlock();
}

/* Keys of a lease that just ended may never reach the panel, so they are
 * removed from the RAS queue before the new owner adds its own. */
static void purge_ended_slave_lease(const char *device_id,
                                    const uint8_t lease_id[ATS_WIRELESS_ID_SIZE],
                                    uint64_t epoch)
{
    const size_t removed = ats_ras_emulator_purge_lease(
        device_id, lease_id, epoch);
    if (removed > 0U) {
        ESP_LOGW(TAG, "%zu unsent key(s) of an ended lease discarded",
                 removed);
    }
}

bool ats_input_arbiter_local_acquire(void)
{
    uint8_t lease_id[ATS_WIRELESS_ID_SIZE];
    esp_fill_random(lease_id, sizeof(lease_id));
    if (!arbiter_lock()) {
        /* Without an arbiter the panel falls back to the behaviour it had
         * before the lease existed: local keys are allowed, and the RAS
         * emulator still refuses them during an automation run. A wireless
         * panel gets nothing, because its keys need a granted lease. */
        return true;
    }
    char previous_device[ATS_PAIRING_DEVICE_ID_CAPACITY];
    uint8_t previous_lease[ATS_WIRELESS_ID_SIZE];
    const uint64_t previous_epoch = s_arbiter.epoch;
    const bool preempted_slave =
        s_arbiter.state == ATS_INPUT_LEASE_OWNED_BY_SLAVE;
    memcpy(previous_device, s_arbiter.device_id, sizeof(previous_device));
    memcpy(previous_lease, s_arbiter.lease_id, sizeof(previous_lease));
    const ats_input_arbiter_result_t result = ats_input_arbiter_acquire(
        &s_arbiter, ATS_INPUT_SOURCE_LOCAL, NULL, lease_id, now_ms(), NULL);
    arbiter_unlock();
    if (result == ATS_INPUT_ARBITER_GRANTED && preempted_slave) {
        ESP_LOGW(TAG, "local key took control back from a wireless panel");
        purge_ended_slave_lease(previous_device, previous_lease,
                                previous_epoch);
    }
    return result == ATS_INPUT_ARBITER_GRANTED;
}

bool ats_input_arbiter_take_control(void)
{
    if (!ats_input_arbiter_local_acquire()) {
        return false;
    }
    if (arbiter_lock()) {
        s_arbiter.deadline_ms = now_ms() + ATS_INPUT_LEASE_TIMEOUT_MS;
        arbiter_unlock();
    }
    ESP_LOGI(TAG, "operating control taken back by the local user");
    return true;
}

bool ats_input_arbiter_automation_acquire(void)
{
    uint8_t lease_id[ATS_WIRELESS_ID_SIZE];
    esp_fill_random(lease_id, sizeof(lease_id));
    if (!arbiter_lock()) {
        /* Same fallback as a local key: the emulator's own exclusivity check
         * still keeps the automation run and local keys apart. */
        return true;
    }
    char previous_device[ATS_PAIRING_DEVICE_ID_CAPACITY];
    uint8_t previous_lease[ATS_WIRELESS_ID_SIZE];
    const uint64_t previous_epoch = s_arbiter.epoch;
    const bool held_by_slave =
        s_arbiter.state == ATS_INPUT_LEASE_OWNED_BY_SLAVE;
    memcpy(previous_device, s_arbiter.device_id, sizeof(previous_device));
    memcpy(previous_lease, s_arbiter.lease_id, sizeof(previous_lease));
    /* A local lease with nothing left in the queue is someone who finished
     * typing, not someone mid-code, and the emulator is about to demand an
     * empty queue anyway. Hand it over rather than making an area or profile
     * run wait out the inactivity timeout. */
    if (s_arbiter.state == ATS_INPUT_LEASE_OWNED_BY_MASTER
            && ats_ras_emulator_key_queue_empty()) {
        (void)ats_input_arbiter_release(&s_arbiter, ATS_INPUT_SOURCE_LOCAL,
                                        NULL, NULL, 0U);
    }
    /* Automation never takes the keypad away from a panel that is entering
     * keys; acquire() only hands it over once that lease has idled out. */
    const ats_input_arbiter_result_t result = ats_input_arbiter_acquire(
        &s_arbiter, ATS_INPUT_SOURCE_AUTOMATION, NULL, lease_id, now_ms(),
        NULL);
    arbiter_unlock();
    if (result == ATS_INPUT_ARBITER_GRANTED && held_by_slave) {
        purge_ended_slave_lease(previous_device, previous_lease,
                                previous_epoch);
    }
    return result == ATS_INPUT_ARBITER_GRANTED;
}

void ats_input_arbiter_automation_release(void)
{
    if (!arbiter_lock()) {
        return;
    }
    (void)ats_input_arbiter_release(&s_arbiter, ATS_INPUT_SOURCE_AUTOMATION,
                                    NULL, NULL, 0U);
    arbiter_unlock();
}

ats_input_arbiter_result_t ats_input_arbiter_slave_acquire(
    const char *device_id, ats_input_lease_grant_t *grant)
{
    uint8_t lease_id[ATS_WIRELESS_ID_SIZE];
    esp_fill_random(lease_id, sizeof(lease_id));
    if (!arbiter_lock()) {
        return ATS_INPUT_ARBITER_REJECTED;
    }
    const ats_input_arbiter_result_t result = ats_input_arbiter_acquire(
        &s_arbiter, ATS_INPUT_SOURCE_SLAVE, device_id, lease_id, now_ms(),
        grant);
    arbiter_unlock();
    if (result == ATS_INPUT_ARBITER_GRANTED) {
        ESP_LOGI(TAG, "operating lease granted to wireless panel %s",
                 device_id);
    }
    return result;
}

void ats_input_arbiter_slave_release(
    const char *device_id, const uint8_t lease_id[ATS_WIRELESS_ID_SIZE],
    uint64_t epoch)
{
    if (!arbiter_lock()) {
        return;
    }
    const bool released = ats_input_arbiter_release(
        &s_arbiter, ATS_INPUT_SOURCE_SLAVE, device_id, lease_id, epoch);
    arbiter_unlock();
    if (released) {
        purge_ended_slave_lease(device_id, lease_id, epoch);
        ESP_LOGI(TAG, "wireless panel %s released the operating lease",
                 device_id);
    }
}

ats_input_arbiter_result_t ats_input_arbiter_slave_key(
    const char *device_id, const uint8_t lease_id[ATS_WIRELESS_ID_SIZE],
    uint64_t epoch, uint64_t action_id)
{
    if (!arbiter_lock()) {
        return ATS_INPUT_ARBITER_REJECTED;
    }
    const ats_input_arbiter_result_t result = ats_input_arbiter_authorize_key(
        &s_arbiter, ATS_INPUT_SOURCE_SLAVE, device_id, lease_id, epoch,
        action_id, now_ms());
    arbiter_unlock();
    return result;
}

void ats_input_arbiter_peer_disconnected(const char *device_id)
{
    if (!arbiter_lock()) {
        return;
    }
    uint8_t lease_id[ATS_WIRELESS_ID_SIZE];
    const uint64_t epoch = s_arbiter.epoch;
    memcpy(lease_id, s_arbiter.lease_id, sizeof(lease_id));
    const bool dropped = ats_input_arbiter_drop_peer(&s_arbiter, device_id);
    arbiter_unlock();
    if (dropped) {
        /* Nothing this peer left behind may be delivered after a reconnect. */
        purge_ended_slave_lease(device_id, lease_id, epoch);
        ESP_LOGI(TAG, "operating lease of wireless panel %s ended with its "
                 "session", device_id);
    }
}

void ats_input_arbiter_get_lease(ats_input_arbiter_t *lease)
{
    if (lease == NULL) {
        return;
    }
    if (!arbiter_lock()) {
        ats_input_arbiter_reset(lease);
        return;
    }
    (void)ats_input_arbiter_expire(&s_arbiter, now_ms());
    *lease = s_arbiter;
    arbiter_unlock();
}

#endif /* ESP_PLATFORM */
