#include "ats_wireless_link.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ats_wireless_discovery.h"
#include "ats_wireless_master.h"

const char *ats_wireless_link_state_text(ats_wireless_link_state_t state)
{
    switch (state) {
    case ATS_WIRELESS_LINK_DISABLED:
        return "Uitgeschakeld";
    case ATS_WIRELESS_LINK_NOT_PAIRED:
        return "Nog geen gekoppeld paneel";
    case ATS_WIRELESS_LINK_SEARCHING:
        return "Master zoeken";
    case ATS_WIRELESS_LINK_STARTING:
        return "Verbinding starten";
    case ATS_WIRELESS_LINK_RUNNING:
        return "Actief";
    default:
        return "Onbekende status";
    }
}

#ifdef ESP_PLATFORM

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "ats_ui_hooks.h"
#include "ats_input_arbiter.h"

/* The peer record, discovery table and slave config are all heap
 * allocated, so this only has to cover logging and snprintf. The
 * high-water mark is logged once the link runs, so it stays checkable. */
#define LINK_TASK_STACK 6144U
#define LINK_TASK_PRIORITY 4U
#define LINK_RETRY_MS 2000U

static const char *TAG = "ats_wireless_link";

/* Names and identifiers of the paired panels, refreshed by the link task.
 * The UI reads this copy so the LVGL task never touches NVS. */
typedef struct {
    char device_id[ATS_PAIRING_DEVICE_ID_CAPACITY];
    char name[ATS_PAIRING_NAME_CAPACITY];
} link_peer_entry_t;

typedef struct {
    SemaphoreHandle_t lock;
    bool configured;
    bool network_available;
    ats_wireless_link_config_t config;
    ats_wireless_link_state_t state;
    uint32_t pause_reasons;
    TaskHandle_t task;
    uint32_t generation;
    link_peer_entry_t peers[ATS_PAIRING_MAX_PEERS];
    size_t peer_count;
    char master_device_id[ATS_PAIRING_DEVICE_ID_CAPACITY];
    char master_name[ATS_PAIRING_NAME_CAPACITY];
    char host[ATS_WIRELESS_SLAVE_HOST_CAPACITY];
    uint16_t port;
    bool host_resolved;
} link_state_t;

static link_state_t s_link;

static void link_lock(void)
{
    (void)xSemaphoreTake(s_link.lock, portMAX_DELAY);
}

static void link_unlock(void)
{
    (void)xSemaphoreGive(s_link.lock);
}

static bool generation_active(uint32_t generation)
{
    link_lock();
    const bool active = s_link.configured && s_link.network_available
                     && s_link.pause_reasons == 0U
                     && s_link.generation == generation;
    link_unlock();
    return active;
}

static void set_state(ats_wireless_link_state_t state)
{
    link_lock();
    const bool changed = s_link.state != state;
    s_link.state = state;
    link_unlock();
    if (changed) {
        ESP_LOGI(TAG, "%s", ats_wireless_link_state_text(state));
    }
}

/* --------------------------------------------------------------------
 * Wireless secondary: find the paired master and mirror its panel state.
 * ----------------------------------------------------------------- */

/* A peer record is 1160 bytes and a discovery result table 1376. None of
 * them may live on this task's stack: together they overflow any reasonable
 * task stack, and a stack big enough to hold them would stay allocated for
 * the life of the panel. They are borrowed from the heap instead and given
 * back before the connection starts. */

static bool load_paired_master(ats_pairing_peer_t *master)
{
    for (size_t slot = 0; slot < ATS_PAIRING_MAX_PEERS; ++slot) {
        if (ats_pairing_peer_load(slot, master) == ATS_PAIRING_OK
                && master->enabled && !master->revoked) {
            return true;
        }
    }
    return false;
}

static bool resolve_master_host(const char *device_id, char *host,
                                size_t host_capacity, uint16_t *port)
{
    ats_wireless_discovery_result_t *results = calloc(
        ATS_WIRELESS_DISCOVERY_MAX_RESULTS, sizeof(*results));
    if (results == NULL) {
        return false;
    }
    const size_t count = ats_wireless_discovery_get_results(
        results, ATS_WIRELESS_DISCOVERY_MAX_RESULTS);
    bool found = false;
    for (size_t index = 0; index < count && !found; ++index) {
        if (strcmp(results[index].announcement.device_id, device_id) != 0
                || !results[index].announcement.compatible
                || results[index].hostname[0] == '\0') {
            continue;
        }
        snprintf(host, host_capacity, "%s",
                 ats_wireless_discovery_result_target(&results[index]));
        *port = results[index].port != 0U
            ? results[index].port : ATS_WIRELESS_MASTER_DEFAULT_PORT;
        found = true;
    }
    free(results);
    return found;
}

static size_t refresh_peer_roster(void)
{
    ats_pairing_peer_t *peer = calloc(1U, sizeof(*peer));
    if (peer == NULL) {
        return 0U;
    }
    link_peer_entry_t entries[ATS_PAIRING_MAX_PEERS];
    size_t count = 0U;
    for (size_t slot = 0; slot < ATS_PAIRING_MAX_PEERS; ++slot) {
        if (ats_pairing_peer_load(slot, peer) != ATS_PAIRING_OK
                || !peer->enabled || peer->revoked) {
            continue;
        }
        snprintf(entries[count].device_id, sizeof(entries[count].device_id),
                 "%s", peer->device_id);
        snprintf(entries[count].name, sizeof(entries[count].name), "%s",
                 peer->name);
        ++count;
    }
    free(peer);
    link_lock();
    memcpy(s_link.peers, entries, count * sizeof(entries[0]));
    s_link.peer_count = count;
    if (!s_link.config.master && count > 0U) {
        snprintf(s_link.master_device_id, sizeof(s_link.master_device_id),
                 "%s", entries[0].device_id);
        snprintf(s_link.master_name, sizeof(s_link.master_name), "%s",
                 entries[0].name);
    }
    link_unlock();
    return count;
}

static void slave_state_changed(const ats_panel_state_t *state, void *context)
{
    (void)context;
    /* Runs on the TLS task; the display task owns every LVGL object, so the
     * snapshot is handed over rather than rendered here. */
    ats_ui_apply_remote_state(state);
}

static void slave_status_changed(ats_wireless_slave_status_t status,
                                 const char *status_text, void *context)
{
    (void)context;
    ESP_LOGI(TAG, "master connection: %s", status_text);
    /* A resync still has a live session and resolves within one round trip,
     * so it is not worth blanking the panel for. Everything else means there
     * is no session at all, and then the mirror may not be trusted. */
    ats_ui_set_link_online(status == ATS_WIRELESS_SLAVE_ONLINE
                                || status == ATS_WIRELESS_SLAVE_RESYNCING);
}

static void slave_control_changed(ats_wireless_slave_control_t control,
                                  const char *control_text, void *context)
{
    (void)control;
    (void)context;
    ESP_LOGI(TAG, "operating lease: %s", control_text);
}

typedef struct {
    ats_pairing_peer_t master;
    ats_wireless_slave_config_t config;
} slave_startup_t;

static bool start_slave(void)
{
    slave_startup_t *startup = calloc(1U, sizeof(*startup));
    if (startup == NULL) {
        return false;
    }
    bool started = false;
    if (!load_paired_master(&startup->master)) {
        set_state(ATS_WIRELESS_LINK_NOT_PAIRED);
    } else {
        startup->config.state_callback = slave_state_changed;
        startup->config.status_callback = slave_status_changed;
        startup->config.control_callback = slave_control_changed;
        if (!resolve_master_host(startup->master.device_id,
                                 startup->config.host,
                                 sizeof(startup->config.host),
                                 &startup->config.port)) {
            link_lock();
            s_link.host_resolved = false;
            link_unlock();
            set_state(ATS_WIRELESS_LINK_SEARCHING);
        } else {
            link_lock();
            snprintf(startup->config.device_id,
                     sizeof(startup->config.device_id), "%s",
                     s_link.config.device_id);
            link_unlock();
            snprintf(startup->config.master_common_name,
                     sizeof(startup->config.master_common_name), "%s",
                     startup->master.device_id);
            snprintf(startup->config.master_certificate_pem,
                     sizeof(startup->config.master_certificate_pem), "%s",
                     startup->master.certificate_pem);
            link_lock();
            snprintf(s_link.host, sizeof(s_link.host), "%s",
                     startup->config.host);
            s_link.port = startup->config.port;
            s_link.host_resolved = true;
            link_unlock();
            set_state(ATS_WIRELESS_LINK_STARTING);
            started = ats_wireless_slave_start(&startup->config);
            if (started) {
                ESP_LOGI(TAG,
                         "wireless secondary connecting to master %s at %s:%u",
                         startup->master.device_id, startup->config.host,
                         (unsigned)startup->config.port);
            }
        }
    }
    free(startup);
    return started;
}

/* --------------------------------------------------------------------
 * Wired master: accept wireless secondaries once a peer is paired.
 * ----------------------------------------------------------------- */

static bool start_master(void)
{
    ats_wireless_master_config_t config = {
        .port = ATS_WIRELESS_MASTER_DEFAULT_PORT,
    };
    link_lock();
    snprintf(config.device_id, sizeof(config.device_id), "%s",
             s_link.config.device_id);
    link_unlock();
    set_state(ATS_WIRELESS_LINK_STARTING);
    if (!ats_wireless_master_start(&config)) {
        return false;
    }
    ESP_LOGI(TAG, "wireless master listening on port %u",
             (unsigned)config.port);
    return true;
}

static void link_task(void *argument)
{
    const uint32_t generation = (uint32_t)(uintptr_t)argument;
    link_lock();
    const bool master = s_link.config.master;
    link_unlock();
    bool started = false;

    unsigned tick = 0U;
    bool idle_exit = false;
    while (generation_active(generation)) {
        /* Every ten seconds is often enough for a roster that only changes
         * when someone pairs or revokes a panel, and it keeps NVS reads off
         * the retry path. */
        if (!started || tick % 5U == 0U) {
            const size_t peers = refresh_peer_roster();
            if (peers == 0U) {
                /* Nothing to connect to and nothing to serve. Holding a task
                 * stack for that is exactly the memory a pairing attempt
                 * needs, so the task leaves and pairing brings it back. */
                set_state(ATS_WIRELESS_LINK_NOT_PAIRED);
                idle_exit = true;
                break;
            }
        }
        ++tick;
        if (!started) {
            started = master ? start_master() : start_slave();
            if (started) {
                set_state(ATS_WIRELESS_LINK_RUNNING);
                ESP_LOGI(TAG, "link task stack headroom: %u bytes",
                         (unsigned)(uxTaskGetStackHighWaterMark(NULL)
                                    * sizeof(StackType_t)));
            }
        }
        vTaskDelay(pdMS_TO_TICKS(LINK_RETRY_MS));
    }

    if (started) {
        if (master) {
            ats_wireless_master_stop();
        } else {
            ats_wireless_slave_stop();
        }
    }
    if (!idle_exit) {
        set_state(ATS_WIRELESS_LINK_DISABLED);
    }
    link_lock();
    if (s_link.task == xTaskGetCurrentTaskHandle()) {
        s_link.task = NULL;
    }
    /* A role or identity change bumps the generation while the network stays
     * up; the connection then has to be rebuilt with the new configuration.
     * An idle exit is not restarted here: ats_wireless_link_refresh() does
     * that once a panel has actually been paired. */
    if (!idle_exit && s_link.configured && s_link.network_available
            && s_link.pause_reasons == 0U && s_link.task == NULL
            && xTaskCreate(link_task, "ats_wireless_link", LINK_TASK_STACK,
                           (void *)(uintptr_t)s_link.generation,
                           LINK_TASK_PRIORITY, &s_link.task) != pdPASS) {
        s_link.task = NULL;
        ESP_LOGE(TAG, "could not restart the wireless link task");
    }
    link_unlock();
    vTaskDelete(NULL);
}

bool ats_wireless_link_configure(const ats_wireless_link_config_t *config)
{
    if (config == NULL || config->device_id[0] == '\0') {
        return false;
    }
    if (s_link.lock == NULL) {
        s_link.lock = xSemaphoreCreateMutex();
        if (s_link.lock == NULL) {
            return false;
        }
    }
    link_lock();
    s_link.config = *config;
    s_link.configured = true;
    /* Invalidate any running task so a role or identity change restarts the
     * connection instead of silently keeping the old one. */
    ++s_link.generation;
    link_unlock();
    return true;
}

void ats_wireless_link_set_network_available(bool available)
{
    if (s_link.lock == NULL) {
        return;
    }
    link_lock();
    s_link.network_available = available;
    const bool configured = s_link.configured;
    const bool create = available && configured && s_link.task == NULL;
    if (!available) {
        ++s_link.generation;
    }
    const uint32_t generation = s_link.generation;
    link_unlock();

    if (!available) {
        /* Stop the sockets right away; the task notices its generation is
         * stale and exits on its next tick. */
        ats_wireless_master_stop();
        ats_wireless_slave_stop();
        return;
    }
    if (create && xTaskCreate(link_task, "ats_wireless_link",
                              LINK_TASK_STACK,
                              (void *)(uintptr_t)generation,
                              LINK_TASK_PRIORITY, &s_link.task) != pdPASS) {
        ESP_LOGE(TAG, "could not start the wireless link task");
        link_lock();
        s_link.task = NULL;
        link_unlock();
    }
}

bool ats_wireless_link_is_idle(void)
{
    return ats_wireless_master_is_idle() && ats_wireless_slave_is_idle();
}

void ats_wireless_link_set_paused(ats_wireless_link_pause_reason_t reason,
                                  bool paused)
{
    if (s_link.lock == NULL) {
        return;
    }
    link_lock();
    const uint32_t before = s_link.pause_reasons;
    if (paused) {
        s_link.pause_reasons |= (uint32_t)reason;
    } else {
        s_link.pause_reasons &= ~(uint32_t)reason;
    }
    const uint32_t after = s_link.pause_reasons;
    if (before == 0U && after != 0U) {
        /* Invalidate the running task so it stops on its next tick. */
        ++s_link.generation;
    }
    link_unlock();
    if ((before == 0U) == (after == 0U)) {
        return;
    }
    if (after != 0U) {
        ESP_LOGI(TAG, "panel link paused (reasons 0x%02X)", (unsigned)after);
        ats_wireless_master_stop();
        ats_wireless_slave_stop();
    } else {
        ESP_LOGI(TAG, "panel link resumed");
        ats_wireless_link_refresh();
    }
}

void ats_wireless_link_refresh_peer_names(void)
{
    if (s_link.lock == NULL) {
        return;
    }
    /* Reads NVS and borrows a peer record from the heap, so it is called
     * from the session task that received the name, never from LVGL. */
    (void)refresh_peer_roster();
}

void ats_wireless_link_refresh(void)
{
    if (s_link.lock == NULL) {
        return;
    }
    link_lock();
    const bool create = s_link.configured && s_link.network_available
                     && s_link.pause_reasons == 0U && s_link.task == NULL;
    const uint32_t generation = s_link.generation;
    if (create && xTaskCreate(link_task, "ats_wireless_link",
                              LINK_TASK_STACK,
                              (void *)(uintptr_t)generation,
                              LINK_TASK_PRIORITY, &s_link.task) != pdPASS) {
        s_link.task = NULL;
        ESP_LOGE(TAG, "could not start the wireless link task");
    }
    link_unlock();
}

ats_wireless_link_state_t ats_wireless_link_get_state(void)
{
    if (s_link.lock == NULL) {
        return ATS_WIRELESS_LINK_DISABLED;
    }
    link_lock();
    const ats_wireless_link_state_t state = s_link.state;
    link_unlock();
    return state;
}

void ats_wireless_link_get_status(ats_wireless_link_status_t *status)
{
    if (status == NULL) {
        return;
    }
    memset(status, 0, sizeof(*status));
    if (s_link.lock == NULL) {
        return;
    }
    link_lock();
    status->master = s_link.config.master;
    status->state = s_link.state;
    status->paired_peers = s_link.peer_count;
    status->port = s_link.port;
    status->host_resolved = s_link.host_resolved;
    snprintf(status->master_device_id, sizeof(status->master_device_id), "%s",
             s_link.master_device_id);
    snprintf(status->master_name, sizeof(status->master_name), "%s",
             s_link.master_name);
    snprintf(status->host, sizeof(status->host), "%s", s_link.host);
    link_unlock();
    if (status->master) {
        status->connected_peers = ats_wireless_master_connected_peers();
    } else {
        ats_wireless_slave_get_stats(&status->slave);
    }
}

size_t ats_wireless_link_get_peers(ats_wireless_link_peer_t *peers,
                                   size_t capacity)
{
    if (peers == NULL || capacity == 0U || s_link.lock == NULL) {
        return 0U;
    }
    ats_wireless_master_session_info_t sessions[
        ATS_WIRELESS_MASTER_MAX_CONNECTIONS];
    const size_t session_count = ats_wireless_master_get_sessions(
        sessions, ATS_WIRELESS_MASTER_MAX_CONNECTIONS);
    ats_input_arbiter_t lease;
    ats_input_arbiter_get_lease(&lease);

    link_lock();
    const size_t count = s_link.peer_count < capacity
        ? s_link.peer_count : capacity;
    for (size_t index = 0; index < count; ++index) {
        memset(&peers[index], 0, sizeof(peers[index]));
        snprintf(peers[index].device_id, sizeof(peers[index].device_id), "%s",
                 s_link.peers[index].device_id);
        snprintf(peers[index].name, sizeof(peers[index].name), "%s",
                 s_link.peers[index].name);
        for (size_t session = 0; session < session_count; ++session) {
            if (strcmp(sessions[session].device_id,
                       peers[index].device_id) != 0) {
                continue;
            }
            peers[index].connected = true;
            peers[index].connected_since_ms =
                sessions[session].connected_since_ms;
            break;
        }
        peers[index].holds_lease =
            lease.state == ATS_INPUT_LEASE_OWNED_BY_SLAVE
            && strcmp(lease.device_id, peers[index].device_id) == 0;
    }
    link_unlock();
    return count;
}

#else

bool ats_wireless_link_configure(const ats_wireless_link_config_t *config)
{
    (void)config;
    return false;
}

void ats_wireless_link_set_network_available(bool available)
{
    (void)available;
}

void ats_wireless_link_refresh_peer_names(void)
{
}

void ats_wireless_link_refresh(void)
{
}

bool ats_wireless_link_is_idle(void)
{
    return true;
}

void ats_wireless_link_set_paused(ats_wireless_link_pause_reason_t reason,
                                  bool paused)
{
    (void)reason;
    (void)paused;
}

ats_wireless_link_state_t ats_wireless_link_get_state(void)
{
    return ATS_WIRELESS_LINK_DISABLED;
}

void ats_wireless_link_get_status(ats_wireless_link_status_t *status)
{
    if (status != NULL) {
        memset(status, 0, sizeof(*status));
    }
}

size_t ats_wireless_link_get_peers(ats_wireless_link_peer_t *peers,
                                   size_t capacity)
{
    (void)peers;
    (void)capacity;
    return 0U;
}

#endif /* ESP_PLATFORM */

ats_wireless_slave_status_t ats_wireless_link_get_slave_status(void)
{
    return ats_wireless_slave_get_status();
}

ats_wireless_slave_control_t ats_wireless_link_get_slave_control(void)
{
    return ats_wireless_slave_get_control();
}
