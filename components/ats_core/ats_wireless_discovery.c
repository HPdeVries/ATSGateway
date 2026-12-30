#include "ats_wireless_discovery.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ats_wireless_master.h"
#include "ats_wireless_protocol.h"

static bool valid_device_id(const char *value)
{
    if (value == NULL || value[0] == '\0') {
        return false;
    }
    for (size_t index = 0U; value[index] != '\0'; ++index) {
        const unsigned char character = (unsigned char)value[index];
        if (index + 1U >= ATS_PAIRING_DEVICE_ID_CAPACITY
                || !((character >= 'a' && character <= 'z')
                     || (character >= 'A' && character <= 'Z')
                     || (character >= '0' && character <= '9')
                     || character == '-' || character == '_'
                     || character == '.')) {
            return false;
        }
    }
    return true;
}

static bool copy_txt_value(char *destination, size_t capacity,
                           const ats_wireless_discovery_txt_t *item)
{
    if (destination == NULL || capacity == 0U || item == NULL
            || item->value == NULL || item->value_length == 0U
            || item->value_length >= capacity) {
        return false;
    }
    memcpy(destination, item->value, item->value_length);
    destination[item->value_length] = '\0';
    return true;
}

static bool parse_u16(const char *value, uint16_t *result)
{
    if (value == NULL || value[0] == '\0' || result == NULL) {
        return false;
    }
    uint32_t parsed = 0U;
    for (size_t index = 0U; value[index] != '\0'; ++index) {
        if (value[index] < '0' || value[index] > '9') {
            return false;
        }
        parsed = parsed * 10U + (uint32_t)(value[index] - '0');
        if (parsed > UINT16_MAX) {
            return false;
        }
    }
    *result = (uint16_t)parsed;
    return true;
}

const char *ats_wireless_discovery_result_target(
    const ats_wireless_discovery_result_t *result)
{
    if (result == NULL) {
        return "";
    }
    return result->address[0] != '\0' ? result->address : result->hostname;
}

bool ats_wireless_discovery_parse_txt(
    const ats_wireless_discovery_txt_t *items, size_t item_count,
    ats_wireless_discovery_announcement_t *announcement)
{
    if (items == NULL || announcement == NULL || item_count > 16U) {
        return false;
    }
    ats_wireless_discovery_announcement_t candidate = {0};
    candidate.pairing_port = ATS_WIRELESS_DISCOVERY_DEFAULT_PAIRING_PORT;
    bool role_seen = false;
    bool major_seen = false;
    bool minor_seen = false;
    bool id_seen = false;
    bool name_seen = false;
    bool pairable_seen = false;
    bool multi_slave_seen = false;
    char value[ATS_WIRELESS_DISCOVERY_NAME_CAPACITY];

    for (size_t index = 0U; index < item_count; ++index) {
        if (items[index].key == NULL
                || !copy_txt_value(value, sizeof(value), &items[index])) {
            return false;
        }
        if (strcmp(items[index].key, "role") == 0) {
            if (role_seen || strcmp(value, "wired") != 0) {
                return false;
            }
            role_seen = true;
        } else if (strcmp(items[index].key, "protocol_major") == 0) {
            if (major_seen || !parse_u16(value, &candidate.protocol_major)) {
                return false;
            }
            major_seen = true;
        } else if (strcmp(items[index].key, "protocol_minor") == 0) {
            if (minor_seen || !parse_u16(value, &candidate.protocol_minor)) {
                return false;
            }
            minor_seen = true;
        } else if (strcmp(items[index].key, "device_id") == 0) {
            if (id_seen || !valid_device_id(value)) {
                return false;
            }
            memcpy(candidate.device_id, value, strlen(value) + 1U);
            id_seen = true;
        } else if (strcmp(items[index].key, "name") == 0) {
            if (name_seen || value[0] == '\0') {
                return false;
            }
            for (size_t byte = 0U; value[byte] != '\0'; ++byte) {
                if ((unsigned char)value[byte] < 0x20U) {
                    return false;
                }
            }
            snprintf(candidate.name, sizeof(candidate.name), "%s", value);
            name_seen = true;
        } else if (strcmp(items[index].key, "pairable") == 0) {
            if (pairable_seen
                    || (strcmp(value, "yes") != 0
                        && strcmp(value, "no") != 0)) {
                return false;
            }
            candidate.pairable = strcmp(value, "yes") == 0;
            pairable_seen = true;
        } else if (strcmp(items[index].key, "multi_slave") == 0) {
            if (multi_slave_seen
                    || (strcmp(value, "1") != 0
                        && strcmp(value, "0") != 0)) {
                return false;
            }
            candidate.multi_slave = strcmp(value, "1") == 0;
            multi_slave_seen = true;
        } else if (strcmp(items[index].key, "pairing_port") == 0) {
            if (!parse_u16(value, &candidate.pairing_port)
                    || candidate.pairing_port == 0U) {
                return false;
            }
        }
    }
    if (!(role_seen && major_seen && minor_seen && id_seen
          && name_seen && pairable_seen && multi_slave_seen)) {
        return false;
    }
    candidate.compatible =
        candidate.protocol_major == ATS_WIRELESS_PROTOCOL_MAJOR;
    *announcement = candidate;
    return true;
}

#ifdef ESP_PLATFORM

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_netif_ip_addr.h"
#include "mdns.h"
#include "ats_hostname.h"

#define DISCOVERY_QUERY_INTERVAL_MS 5000U
#define DISCOVERY_QUERY_TIMEOUT_MS 1200U
#define DISCOVERY_TASK_STACK 4096U
#define DISCOVERY_TASK_PRIORITY 3U

static const char *TAG = "ats_discovery";

typedef struct {
    SemaphoreHandle_t lock;
    bool configured;
    bool network_available;
    bool mdns_started;
    bool service_published;
    TaskHandle_t browser_task;
    ats_wireless_discovery_config_t config;
    ats_wireless_discovery_result_t results[
        ATS_WIRELESS_DISCOVERY_MAX_RESULTS];
    size_t result_count;
} discovery_state_t;

static discovery_state_t s_discovery;

static void discovery_lock(void)
{
    (void)xSemaphoreTake(s_discovery.lock, portMAX_DELAY);
}

static void discovery_unlock(void)
{
    (void)xSemaphoreGive(s_discovery.lock);
}

static bool ensure_mdns_started(void)
{
    if (s_discovery.mdns_started) {
        return true;
    }
    const esp_err_t result = mdns_init();
    if (result != ESP_OK && result != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "mDNS init failed: %s", esp_err_to_name(result));
        return false;
    }
    s_discovery.mdns_started = true;
    return true;
}

static bool browser_should_run(void)
{
    discovery_lock();
    const bool run = s_discovery.configured
                  && !s_discovery.config.master
                  && s_discovery.network_available;
    discovery_unlock();
    return run;
}

static void replace_results(
    const ats_wireless_discovery_result_t *results, size_t count)
{
    discovery_lock();
    s_discovery.result_count = count;
    if (count > 0U) {
        memcpy(s_discovery.results, results, count * sizeof(*results));
    }
    discovery_unlock();
}

static void browse_once(void)
{
    mdns_result_t *answers = NULL;
    if (mdns_query_ptr("_atstouch", "_tcp", DISCOVERY_QUERY_TIMEOUT_MS,
                       ATS_WIRELESS_DISCOVERY_MAX_RESULTS,
                       &answers) != ESP_OK) {
        return;
    }
    ats_wireless_discovery_result_t found[
        ATS_WIRELESS_DISCOVERY_MAX_RESULTS] = {0};
    size_t count = 0U;
    for (mdns_result_t *answer = answers;
         answer != NULL && count < ATS_WIRELESS_DISCOVERY_MAX_RESULTS;
         answer = answer->next) {
        ats_wireless_discovery_txt_t txt[16];
        const size_t txt_count = answer->txt_count < 16U
            ? answer->txt_count : 16U;
        if (txt_count > 0U
                && (answer->txt == NULL
                    || answer->txt_value_len == NULL)) {
            continue;
        }
        for (size_t index = 0U; index < txt_count; ++index) {
            txt[index].key = answer->txt[index].key;
            txt[index].value = (const uint8_t *)answer->txt[index].value;
            txt[index].value_length = answer->txt_value_len[index];
        }
        if (answer->hostname == NULL || answer->port == 0U
                || !ats_wireless_discovery_parse_txt(
                    txt, txt_count, &found[count].announcement)) {
            continue;
        }
        snprintf(found[count].hostname, sizeof(found[count].hostname),
                 "%s.local", answer->hostname);
        for (const mdns_ip_addr_t *address = answer->addr; address != NULL;
             address = address->next) {
            if (address->addr.type != ESP_IPADDR_TYPE_V4) {
                continue;
            }
            (void)esp_ip4addr_ntoa(&address->addr.u_addr.ip4,
                                   found[count].address,
                                   sizeof(found[count].address));
            break;
        }
        found[count].port = answer->port;
        ++count;
    }
    mdns_query_results_free(answers);
    replace_results(found, count);
}

static void browser_task(void *argument)
{
    (void)argument;
    while (browser_should_run()) {
        browse_once();
        vTaskDelay(pdMS_TO_TICKS(DISCOVERY_QUERY_INTERVAL_MS));
    }
    discovery_lock();
    s_discovery.browser_task = NULL;
    discovery_unlock();
    vTaskDelete(NULL);
}

static void publish_service(void)
{
    char major[6];
    char minor[6];
    char pairing_port[6];
    snprintf(major, sizeof(major), "%u",
             (unsigned)ATS_WIRELESS_PROTOCOL_MAJOR);
    snprintf(minor, sizeof(minor), "%u",
             (unsigned)ATS_WIRELESS_PROTOCOL_MINOR);
    snprintf(pairing_port, sizeof(pairing_port), "%u",
             (unsigned)ATS_WIRELESS_DISCOVERY_DEFAULT_PAIRING_PORT);
    mdns_txt_item_t txt[] = {
        {"role", "wired"},
        {"protocol_major", major},
        {"protocol_minor", minor},
        {"device_id", s_discovery.config.device_id},
        {"name", s_discovery.config.name},
        {"pairable", s_discovery.config.pairable ? "yes" : "no"},
        {"multi_slave", "1"},
        {"pairing_port", pairing_port},
    };
    char hostname[ATS_PAIRING_DEVICE_ID_CAPACITY + 1];
    ats_hostname_effective(s_discovery.config.hostname,
                           s_discovery.config.device_id,
                           hostname, sizeof(hostname));
    if (mdns_hostname_set(hostname) == ESP_OK
            && mdns_instance_name_set(s_discovery.config.name) == ESP_OK
            && mdns_service_add(
                s_discovery.config.name, "_atstouch", "_tcp",
                s_discovery.config.port != 0U
                    ? s_discovery.config.port
                    : ATS_WIRELESS_MASTER_DEFAULT_PORT,
                txt, sizeof(txt) / sizeof(txt[0])) == ESP_OK) {
        s_discovery.service_published = true;
        ESP_LOGI(TAG, "published _atstouch._tcp as %s", hostname);
    } else {
        ESP_LOGE(TAG, "could not publish _atstouch._tcp");
    }
}

void ats_wireless_discovery_set_pairable(bool pairable)
{
    if (s_discovery.lock == NULL) {
        return;
    }
    discovery_lock();
    s_discovery.config.pairable = pairable;
    const bool update = s_discovery.service_published;
    discovery_unlock();
    if (update) {
        (void)mdns_service_txt_item_set(
            "_atstouch", "_tcp", "pairable", pairable ? "yes" : "no");
    }
}

bool ats_wireless_discovery_configure(
    const ats_wireless_discovery_config_t *config)
{
    if (config == NULL || !valid_device_id(config->device_id)
            || config->name[0] == '\0') {
        return false;
    }
    if (s_discovery.lock == NULL) {
        s_discovery.lock = xSemaphoreCreateMutex();
        if (s_discovery.lock == NULL) {
            return false;
        }
    }
    ats_wireless_discovery_set_network_available(false);
    discovery_lock();
    s_discovery.config = *config;
    s_discovery.configured = true;
    s_discovery.result_count = 0U;
    discovery_unlock();
    return true;
}

void ats_wireless_discovery_set_network_available(bool available)
{
    if (s_discovery.lock == NULL) {
        return;
    }
    discovery_lock();
    s_discovery.network_available = available;
    const bool master = s_discovery.config.master;
    const bool configured = s_discovery.configured;
    const bool create_browser = available && configured && !master
                             && s_discovery.browser_task == NULL;
    if (!available) {
        s_discovery.result_count = 0U;
    }
    discovery_unlock();

    if (!available) {
        if (s_discovery.service_published) {
            (void)mdns_service_remove("_atstouch", "_tcp");
            s_discovery.service_published = false;
        }
        return;
    }
    if (!ensure_mdns_started()) {
        return;
    }
    if (master) {
        publish_service();
    } else if (create_browser
            && xTaskCreate(browser_task, "ats_mdns_browser",
                           DISCOVERY_TASK_STACK, NULL,
                           DISCOVERY_TASK_PRIORITY,
                           &s_discovery.browser_task) != pdPASS) {
        ESP_LOGE(TAG, "could not start mDNS browser");
    }
}

size_t ats_wireless_discovery_get_results(
    ats_wireless_discovery_result_t *results, size_t capacity)
{
    if (s_discovery.lock == NULL || (results == NULL && capacity > 0U)) {
        return 0U;
    }
    discovery_lock();
    const size_t count = s_discovery.result_count < capacity
        ? s_discovery.result_count : capacity;
    if (count > 0U) {
        memcpy(results, s_discovery.results, count * sizeof(*results));
    }
    discovery_unlock();
    return count;
}

#else

bool ats_wireless_discovery_configure(
    const ats_wireless_discovery_config_t *config)
{
    (void)config;
    return false;
}

void ats_wireless_discovery_set_network_available(bool available)
{
    (void)available;
}

void ats_wireless_discovery_set_pairable(bool pairable)
{
    (void)pairable;
}

size_t ats_wireless_discovery_get_results(
    ats_wireless_discovery_result_t *results, size_t capacity)
{
    (void)results;
    (void)capacity;
    return 0U;
}

#endif
