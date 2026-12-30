#include "ats_bus_capture.h"
#include "ats_ras_emulator.h"
#include "ats_input_arbiter.h"
#include "ats_mqtt.h"
#include "ats_panel_role.h"
#include "ats_protocol.h"

#include <inttypes.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "driver/uart.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "sdkconfig.h"

#define ATS_RAS_REPLY_BOOT_STATUS        0x42
#define ATS_RAS_REPLY_STARTUP            0x53
#define ATS_RAS_BOOT_FLAG                0x01
#define ATS_KEY_REPLY_PAYLOAD_LENGTH     0x01

#define ATS_TX_MIN_WAIT_MS               30
#define ATS_TX_MARGIN_MS                 20

#define ATS_REMOTE_REQUEST_PAYLOAD_LEN   2
#define ATS_REMOTE_INFO_TEXT             "\\1ATS Connect, ATS Touch V0.1 \\70-Exit"
#define ATS_REMOTE_INFO_PAYLOAD_LEN      (sizeof(ATS_REMOTE_INFO_TEXT) - 1U)
#define ATS_REMOTE_KEY_PAYLOAD_LEN       1
#define ATS_REMOTE_EXIT_KEY              0x30
#define ATS_REMOTE_ENTER_KEY             0x3B
#define ATS_KEY_QUEUE_LENGTH             32

static const char *TAG = "ats_ras";

typedef enum {
    RAS_STARTUP_ANNOUNCE_PENDING,
    RAS_STARTUP_WAITING_FOR_CONFIG,
    RAS_ONLINE,
} ras_startup_state_t;

typedef enum {
    REMOTE_REPLY_NONE,
    REMOTE_REPLY_MENU,
    REMOTE_REPLY_MENU_WITH_EXIT_KEY,
    REMOTE_REPLY_CLOSE,
} remote_reply_t;

static uart_port_t s_uart_num;
static ras_startup_state_t s_startup_state;
static uint32_t s_tx_frames;
static uint32_t s_tx_errors;
static uint32_t s_poll_timing_samples;
static uint32_t s_poll_timing_min_us;
static uint32_t s_poll_timing_max_us;
static uint64_t s_poll_timing_total_us;
/* Every queued key carries where it came from, so control that is taken back
 * can withdraw exactly the keys of one ended lease and leave local keys and
 * keys of a newer lease untouched. */
typedef struct {
    uint64_t action_id;
    uint64_t epoch;
    char peer_id[ATS_PAIRING_DEVICE_ID_CAPACITY];
    uint8_t lease_id[ATS_WIRELESS_ID_SIZE];
    uint8_t source;
    uint8_t code;
    bool sensitive;
} queued_key_t;

static QueueHandle_t s_key_queue;
static SemaphoreHandle_t s_key_writer_mutex;
static uint32_t s_keys_queued;
static uint32_t s_keys_sent;
static uint8_t s_last_key_sent;
static volatile size_t s_remote_keys_pending;
static volatile bool s_remote_transaction_active;
static remote_reply_t s_remote_reply;
static bool s_remote_exit_selected;
static bool s_ready;

/* Keep the captured RAS menu control sequences, but identify our own bridge. */
static const uint8_t s_remote_info_payload[] = ATS_REMOTE_INFO_TEXT;

_Static_assert(ATS_REMOTE_INFO_PAYLOAD_LEN <= UINT8_MAX,
               "remote-info payload must fit in the ATS length byte");

static uint8_t panel_group(uint8_t base)
{
    return ats_group(base, ats_mqtt_get_panel_id());
}

static bool variable_frame_is_complete(const uint8_t *data, size_t length)
{
    return length >= ATS_FRAME_OVERHEAD
        && (size_t)data[3] + ATS_FRAME_OVERHEAD == length;
}

/* With a separate RS485 enable pin the UART runs in half-duplex mode and
 * drives that pin as RTS: the driver drops it from the TX_DONE interrupt.
 * A failed write or wait must not leave the transmitter on the bus, so force
 * RTS inactive (sw_rts = 1, pin low = receive) on those paths as well. A
 * frame cut short here is lost either way. */
static void release_bus_after_tx_error(void)
{
#if CONFIG_ATS_BUS_DE_GPIO >= 0
    (void)uart_set_rts(s_uart_num, 1);
#endif
}

static esp_err_t send_response(const uint8_t *data, size_t length,
                               const char *description)
{
    const int written = uart_write_bytes(s_uart_num, data, length);
    ats_bus_capture_record(written == (int)length ? ATS_BUS_CAPTURE_TX
                                                  : ATS_BUS_CAPTURE_EVENT,
                           written == (int)length
                               ? 0U : ATS_BUS_CAPTURE_EV_TX_FAILED,
                           esp_timer_get_time(), data, length);
    if (written != (int)length) {
        release_bus_after_tx_error();
        ++s_tx_errors;
        ESP_LOGE(TAG, "TX %s failed: wrote %d/%zu bytes",
                 description, written, length);
        return ESP_FAIL;
    }

    /* Allow for the full on-wire duration; the remote identity reply takes
     * about 102 ms at 49 bytes/4800 8N1. Eleven bits also safely covers
     * parity modes. */
    uint32_t wait_ms = (uint32_t)((length * 11U * 1000U
                                   + CONFIG_ATS_BUS_BAUD_RATE - 1U)
                                  / CONFIG_ATS_BUS_BAUD_RATE)
                     + ATS_TX_MARGIN_MS;
    if (wait_ms < ATS_TX_MIN_WAIT_MS) {
        wait_ms = ATS_TX_MIN_WAIT_MS;
    }

    const esp_err_t result = uart_wait_tx_done(
        s_uart_num, pdMS_TO_TICKS(wait_ms));
    if (result != ESP_OK) {
        release_bus_after_tx_error();
        ++s_tx_errors;
        ESP_LOGE(TAG, "TX %s did not finish: %s",
                 description, esp_err_to_name(result));
        return result;
    }

    ++s_tx_frames;
    ESP_LOGD(TAG, "TX #%" PRIu32 " %s", s_tx_frames, description);
    return ESP_OK;
}

static esp_err_t send_zero_ack(const char *description)
{
    const uint8_t response = 0x00;
    return send_response(&response, sizeof(response), description);
}

static esp_err_t send_display_ack(void)
{
    static const uint8_t response[] = {0x10, 0x10};
    return send_response(response, sizeof(response), "display ACK 10 10");
}

static esp_err_t send_status_reply(uint8_t type, const char *description)
{
    uint8_t response[] = {
        type,
        ats_mqtt_get_panel_id(),
        ATS_RAS_BOOT_FLAG,
        0x00,
    };
    response[3] = ats_response_checksum(response, 3);
    return send_response(response, sizeof(response), description);
}

static esp_err_t send_remote_info_reply(bool echo_exit_key)
{
    uint8_t response[ATS_REMOTE_INFO_PAYLOAD_LEN + 1U + 3U] = {
        ATS_RAS_REPLY_STARTUP,
        (uint8_t)(ATS_REMOTE_INFO_PAYLOAD_LEN + (echo_exit_key ? 1U : 0U)),
    };
    memcpy(response + 2, s_remote_info_payload,
           ATS_REMOTE_INFO_PAYLOAD_LEN);
    size_t response_length = ATS_REMOTE_INFO_PAYLOAD_LEN + 2U;
    if (echo_exit_key) {
        response[response_length++] = ATS_REMOTE_EXIT_KEY;
    }
    response[response_length] = ats_response_checksum(response, response_length);
    ++response_length;

    const esp_err_t result = send_response(
        response, response_length, "remote ATS Connect ATS Touch V0.1 info");
    if (result == ESP_OK) {
        ESP_LOGI(TAG, "remote-unit information sent (%zu bytes)",
                 response_length);
    }
    return result;
}

static esp_err_t send_key_reply(const queued_key_t *key)
{
    uint8_t response[] = {
        0x07,
        ATS_KEY_REPLY_PAYLOAD_LENGTH,
        key->code,
        0x00,
    };
    response[3] = ats_response_checksum(response, 3);

    char description[40];
    if (key->sensitive) {
        snprintf(description, sizeof(description), "sensitive keypad key");
    } else {
        snprintf(description, sizeof(description),
                 "key 0x%02X from touch keypad", key->code);
    }
    const esp_err_t result = send_response(response, sizeof(response), description);
    if (result == ESP_OK) {
        ++s_keys_sent;
        if (!key->sensitive) {
            s_last_key_sent = key->code;
            ESP_LOGI(TAG, "KEY TX: %02X %02X %02X %02X (sent=%" PRIu32 ")",
                     response[0], response[1], response[2], response[3],
                     s_keys_sent);
        } else {
            s_last_key_sent = 0;
            ESP_LOGI(TAG, "sensitive keypad key transmitted (sent=%" PRIu32 ")",
                     s_keys_sent);
        }
    }
    return result;
}

static bool handle_poll(void)
{
    if (s_startup_state == RAS_STARTUP_ANNOUNCE_PENDING) {
        if (send_status_reply(ATS_RAS_REPLY_BOOT_STATUS,
                              "boot status 42 <ras> 01 <xor>") == ESP_OK) {
            s_startup_state = RAS_STARTUP_WAITING_FOR_CONFIG;
        }
        return false;
    }

    if (s_remote_reply != REMOTE_REPLY_NONE) {
        esp_err_t result;
        if (s_remote_reply == REMOTE_REPLY_CLOSE) {
            result = send_status_reply(ATS_RAS_REPLY_STARTUP,
                                       "remote session close 53 <ras> 01 <xor>");
        } else {
            result = send_remote_info_reply(
                s_remote_reply == REMOTE_REPLY_MENU_WITH_EXIT_KEY);
        }
        if (result == ESP_OK) {
            if (s_remote_reply == REMOTE_REPLY_CLOSE) {
                s_remote_exit_selected = false;
            }
            s_remote_reply = REMOTE_REPLY_NONE;
        }
        return false;
    }

    queued_key_t key;
    if (s_key_queue != NULL
            && xQueueReceive(s_key_queue, &key, 0) == pdTRUE) {
        const esp_err_t result = send_key_reply(&key);
        if (result != ESP_OK) {
            if (xQueueSendToFront(s_key_queue, &key, 0) != pdTRUE) {
                ESP_LOGE(TAG, "KEY TX failed and key could not be requeued");
            }
            return false;
        }
        if (key.sensitive && s_remote_keys_pending > 0) {
            --s_remote_keys_pending;
        }
        return false;
    }

    return send_zero_ack("idle poll ACK 00") == ESP_OK;
}

esp_err_t ats_ras_emulator_init(uart_port_t uart_num)
{
    if (ats_panel_role_get() != ATS_PANEL_ROLE_WIRED) {
        return ESP_ERR_INVALID_STATE;
    }
    /* Monitoring mode must never transmit. Leaving s_ready false here is the
     * single choke point for that: every other entry point below already
     * refuses to queue or send a frame while s_ready is false, the same way
     * they already do on a wireless secondary. */
    if (ats_mqtt_get_bus_monitor_mode()) {
        ESP_LOGW(TAG, "monitoring mode: RAS responder not started, RS485 is "
                      "receive-only");
        return ESP_ERR_INVALID_STATE;
    }
    s_uart_num = uart_num;
    s_startup_state = RAS_STARTUP_ANNOUNCE_PENDING;
    s_tx_frames = 0;
    s_tx_errors = 0;
    s_poll_timing_samples = 0;
    s_poll_timing_min_us = 0;
    s_poll_timing_max_us = 0;
    s_poll_timing_total_us = 0;
    s_remote_reply = REMOTE_REPLY_NONE;
    s_remote_exit_selected = false;
    s_key_queue = xQueueCreate(ATS_KEY_QUEUE_LENGTH, sizeof(queued_key_t));
    s_key_writer_mutex = xSemaphoreCreateMutex();
    if (s_key_queue == NULL || s_key_writer_mutex == NULL) {
        return ESP_ERR_NO_MEM;
    }
    s_keys_queued = 0;
    s_keys_sent = 0;
    s_last_key_sent = 0;
    s_remote_keys_pending = 0;
    s_remote_transaction_active = false;
    s_ready = true;

    ESP_LOGW(TAG,
             "RAS responder %d initialized; original RAS at this address must be disconnected",
             ats_mqtt_get_panel_id());
    ESP_LOGI(TAG,
             "address groups: output=%02X startup=%02X poll=%02X followup=%02X",
             panel_group(ATS_GROUP_OUTPUT_BASE),
             panel_group(ATS_GROUP_STARTUP_BASE),
             panel_group(ATS_GROUP_POLL_BASE),
             panel_group(ATS_GROUP_FOLLOWUP_BASE));
    return ESP_OK;
}

bool ats_ras_emulator_process_rx_block(const uint8_t *data, size_t length)
{
    if (ats_panel_role_get() != ATS_PANEL_ROLE_WIRED
            || !s_ready || data == NULL || length < 4
            || data[0] != ATS_SYNC) {
        return false;
    }

    const uint8_t group = data[1];

    if (length == 4
            && group == panel_group(ATS_GROUP_POLL_BASE)
            && data[2] == 0x00
            && ats_frame_checksum_valid(data, length)) {
        const int64_t started_us = esp_timer_get_time();
        const bool idle_ack_sent = handle_poll();
        const int64_t elapsed_us = esp_timer_get_time() - started_us;
        const uint32_t duration_us = elapsed_us <= 0 ? 0
                                   : elapsed_us > UINT32_MAX
                                   ? UINT32_MAX : (uint32_t)elapsed_us;

        if (s_poll_timing_samples == 0
                || duration_us < s_poll_timing_min_us) {
            s_poll_timing_min_us = duration_us;
        }
        if (duration_us > s_poll_timing_max_us) {
            s_poll_timing_max_us = duration_us;
        }
        if (s_poll_timing_samples < UINT32_MAX) {
            ++s_poll_timing_samples;
            s_poll_timing_total_us += duration_us;
        }
        return idle_ack_sent;
    }

    if (length == 4
            && group == panel_group(ATS_GROUP_FOLLOWUP_BASE)
            && data[2] == 0x00
            && ats_frame_checksum_valid(data, length)) {
        send_zero_ack("follow-up ACK 00");
        return false;
    }

    if (group == panel_group(ATS_GROUP_STARTUP_BASE)
            && variable_frame_is_complete(data, length)
            && data[2] == ATS_SUBCOMMAND_LED_CONTROL
            && ats_frame_checksum_valid(data, length)) {
        if (send_status_reply(ATS_RAS_REPLY_STARTUP,
                              "startup reply 53 <ras> 01 <xor>") == ESP_OK) {
            s_startup_state = RAS_ONLINE;
        }
        return false;
    }

    if (group != panel_group(ATS_GROUP_OUTPUT_BASE)) {
        return false;
    }

    if (length == 4
            && data[2] == ATS_SUBCOMMAND_SHORT_CONTROL
            && ats_frame_checksum_valid(data, length)) {
        (void)send_display_ack();
        return false;
    }

    if (!variable_frame_is_complete(data, length)
            || !ats_frame_checksum_valid(data, length)) {
        return false;
    }

    if (data[2] == ATS_SUBCOMMAND_TEXT) {
        (void)send_display_ack();
    } else if (data[2] == ATS_SUBCOMMAND_LED_CONTROL) {
        send_zero_ack("LED/control ACK 00");
    } else if (data[2] == ATS_SUBCOMMAND_REMOTE_KEY
            && data[3] == ATS_REMOTE_KEY_PAYLOAD_LEN) {
        const uint8_t key_code = data[4];
        if (send_display_ack() == ESP_OK) {
            if (key_code == ATS_REMOTE_EXIT_KEY) {
                s_remote_exit_selected = true;
                s_remote_reply = REMOTE_REPLY_MENU_WITH_EXIT_KEY;
            } else if (key_code == ATS_REMOTE_ENTER_KEY
                    && s_remote_exit_selected) {
                s_remote_reply = REMOTE_REPLY_CLOSE;
            } else {
                s_remote_reply = REMOTE_REPLY_MENU;
            }
            ESP_LOGI(TAG, "remote key 0x%02X accepted; reply queued",
                     key_code);
        }
    } else if (data[2] == ATS_SUBCOMMAND_REMOTE_ACCESS
            && data[3] == ATS_REMOTE_REQUEST_PAYLOAD_LEN
            && data[4] == 0xFF
            && data[5] == 0x01) {
        if (send_display_ack() == ESP_OK) {
            s_remote_exit_selected = false;
            s_remote_reply = REMOTE_REPLY_MENU;
            ESP_LOGI(TAG,
                     "remote-unit request accepted; information queued for next poll");
        }
    }
    return false;
}

bool ats_ras_emulator_queue_key(uint8_t key_code)
{
    if (ats_panel_role_get() != ATS_PANEL_ROLE_WIRED
            || !s_ready || s_key_queue == NULL) {
        return false;
    }
    if (xSemaphoreTake(s_key_writer_mutex, 0) != pdTRUE) {
        return false;
    }
    if (s_remote_transaction_active) {
        xSemaphoreGive(s_key_writer_mutex);
        ESP_LOGW(TAG, "local key rejected while remote transaction is active");
        return false;
    }
    const queued_key_t key = {
        .source = ATS_INPUT_SOURCE_LOCAL,
        .code = key_code,
        .sensitive = key_code >= '0' && key_code <= '9',
    };
    if (xQueueSend(s_key_queue, &key, 0) != pdTRUE) {
        xSemaphoreGive(s_key_writer_mutex);
        if (key.sensitive) {
            ESP_LOGW(TAG, "KEY QUEUE full; rejected numeric key");
        } else {
            ESP_LOGW(TAG, "KEY QUEUE full; rejected 0x%02X", key_code);
        }
        return false;
    }
    ++s_keys_queued;
    xSemaphoreGive(s_key_writer_mutex);
    if (key.sensitive) {
        ESP_LOGI(TAG, "numeric keypad key queued (queued=%" PRIu32 ")",
                 s_keys_queued);
    } else {
        ESP_LOGI(TAG, "KEY QUEUED: 0x%02X (queued=%" PRIu32 ")",
                 key_code, s_keys_queued);
    }
    return true;
}

/* Scratch space for the drain/refill that targeted withdrawal needs. It is
 * only touched while the writer mutex is held, and it keeps a queue-sized
 * buffer off the caller's stack. */
static queued_key_t s_purge_scratch[ATS_KEY_QUEUE_LENGTH];

static bool key_belongs_to_lease(
    const queued_key_t *key, const char *peer_id,
    const uint8_t lease_id[ATS_WIRELESS_ID_SIZE], uint64_t epoch)
{
    return key->source == ATS_INPUT_SOURCE_SLAVE
        && key->epoch == epoch
        && memcmp(key->lease_id, lease_id, ATS_WIRELESS_ID_SIZE) == 0
        && strncmp(key->peer_id, peer_id, sizeof(key->peer_id)) == 0;
}

bool ats_ras_emulator_queue_remote_key(
    const char *peer_id, const uint8_t lease_id[ATS_WIRELESS_ID_SIZE],
    uint64_t epoch, uint64_t action_id, uint8_t key_code, bool sensitive)
{
    if (ats_panel_role_get() != ATS_PANEL_ROLE_WIRED || !s_ready
            || s_key_queue == NULL || s_key_writer_mutex == NULL
            || peer_id == NULL || lease_id == NULL) {
        return false;
    }
    if (xSemaphoreTake(s_key_writer_mutex, 0) != pdTRUE) {
        return false;
    }
    /* The exclusive automation transaction owns the queue while it runs. The
     * arbiter already rejects this case; refuse here as well so the invariant
     * does not depend on a single caller. */
    if (s_remote_transaction_active) {
        xSemaphoreGive(s_key_writer_mutex);
        ESP_LOGW(TAG, "wireless key rejected while an automation run is active");
        return false;
    }
    queued_key_t key = {
        .action_id = action_id,
        .epoch = epoch,
        .source = ATS_INPUT_SOURCE_SLAVE,
        .code = key_code,
        .sensitive = sensitive,
    };
    snprintf(key.peer_id, sizeof(key.peer_id), "%s", peer_id);
    memcpy(key.lease_id, lease_id, sizeof(key.lease_id));
    if (xQueueSend(s_key_queue, &key, 0) != pdTRUE) {
        xSemaphoreGive(s_key_writer_mutex);
        ESP_LOGW(TAG, "KEY QUEUE full; rejected wireless key");
        return false;
    }
    ++s_keys_queued;
    xSemaphoreGive(s_key_writer_mutex);
    if (sensitive) {
        ESP_LOGI(TAG, "wireless numeric key queued (queued=%" PRIu32 ")",
                 s_keys_queued);
    } else {
        ESP_LOGI(TAG, "WIRELESS KEY QUEUED: 0x%02X (queued=%" PRIu32 ")",
                 key_code, s_keys_queued);
    }
    return true;
}

bool ats_ras_emulator_key_queue_empty(void)
{
    return s_key_queue == NULL || uxQueueMessagesWaiting(s_key_queue) == 0U;
}

size_t ats_ras_emulator_purge_lease(
    const char *peer_id, const uint8_t lease_id[ATS_WIRELESS_ID_SIZE],
    uint64_t epoch)
{
    if (!s_ready || s_key_queue == NULL || s_key_writer_mutex == NULL
            || peer_id == NULL || lease_id == NULL
            || xSemaphoreTake(s_key_writer_mutex,
                              pdMS_TO_TICKS(20)) != pdTRUE) {
        return 0U;
    }
    size_t kept = 0U;
    size_t removed = 0U;
    queued_key_t key;
    while (kept < ATS_KEY_QUEUE_LENGTH
            && xQueueReceive(s_key_queue, &key, 0) == pdTRUE) {
        if (key_belongs_to_lease(&key, peer_id, lease_id, epoch)) {
            ++removed;
            continue;
        }
        s_purge_scratch[kept++] = key;
    }
    for (size_t index = 0; index < kept; ++index) {
        if (xQueueSend(s_key_queue, &s_purge_scratch[index], 0) != pdTRUE) {
            /* Unreachable: no more items go back in than came out. Losing a
             * key is safer than sending it out of order, so stop here. */
            ESP_LOGE(TAG, "key could not be restored after a lease purge");
            break;
        }
    }
    memset(s_purge_scratch, 0, sizeof(s_purge_scratch));
    xSemaphoreGive(s_key_writer_mutex);
    return removed;
}

static bool queue_remote_keys(const uint8_t *key_codes, size_t count,
                              bool begin)
{
    if (!s_ready || s_key_queue == NULL || s_key_writer_mutex == NULL
            || key_codes == NULL || count == 0
            || count > ATS_KEY_QUEUE_LENGTH
            || xSemaphoreTake(s_key_writer_mutex, 0) != pdTRUE) {
        return false;
    }

    const bool allowed = begin
        ? !s_remote_transaction_active
          && uxQueueMessagesWaiting(s_key_queue) == 0
        : s_remote_transaction_active && s_remote_keys_pending == 0;
    if (!allowed || uxQueueSpacesAvailable(s_key_queue) < count) {
        xSemaphoreGive(s_key_writer_mutex);
        return false;
    }

    if (begin) {
        s_remote_transaction_active = true;
    }
    /* Set this before enqueueing: the bus task may consume immediately. */
    s_remote_keys_pending = count;
    for (size_t i = 0; i < count; ++i) {
        const queued_key_t key = {
            .source = ATS_INPUT_SOURCE_AUTOMATION,
            .code = key_codes[i],
            .sensitive = true,
        };
        if (xQueueSend(s_key_queue, &key, 0) != pdTRUE) {
            xQueueReset(s_key_queue);
            s_remote_keys_pending = 0;
            s_remote_transaction_active = false;
            xSemaphoreGive(s_key_writer_mutex);
            return false;
        }
    }
    s_keys_queued += (uint32_t)count;
    xSemaphoreGive(s_key_writer_mutex);
    ESP_LOGI(TAG, "remote keypad stage queued (%zu sensitive keys)", count);
    return true;
}

bool ats_ras_emulator_begin_remote_transaction(const uint8_t *key_codes,
                                                size_t count)
{
    if (ats_panel_role_get() != ATS_PANEL_ROLE_WIRED) {
        return false;
    }
    return queue_remote_keys(key_codes, count, true);
}

bool ats_ras_emulator_continue_remote_transaction(const uint8_t *key_codes,
                                                   size_t count)
{
    if (ats_panel_role_get() != ATS_PANEL_ROLE_WIRED) {
        return false;
    }
    return queue_remote_keys(key_codes, count, false);
}

size_t ats_ras_emulator_remote_keys_pending(void)
{
    return s_remote_keys_pending;
}

bool ats_ras_emulator_sensitive_transaction_active(void)
{
    return s_remote_transaction_active;
}

void ats_ras_emulator_end_remote_transaction(void)
{
    if (s_key_writer_mutex == NULL
            || xSemaphoreTake(s_key_writer_mutex, pdMS_TO_TICKS(20)) != pdTRUE) {
        return;
    }
    if (s_remote_transaction_active && s_remote_keys_pending > 0) {
        xQueueReset(s_key_queue);
    }
    s_remote_keys_pending = 0;
    s_remote_transaction_active = false;
    xSemaphoreGive(s_key_writer_mutex);
}

void ats_ras_emulator_get_key_stats(uint32_t *queued, uint32_t *sent,
                                    uint8_t *last_sent)
{
    if (queued != NULL) {
        *queued = s_keys_queued;
    }
    if (sent != NULL) {
        *sent = s_keys_sent;
    }
    if (last_sent != NULL) {
        *last_sent = s_last_key_sent;
    }
}

void ats_ras_emulator_get_tx_stats(uint32_t *frames, uint32_t *errors)
{
    if (frames != NULL) {
        *frames = s_tx_frames;
    }
    if (errors != NULL) {
        *errors = s_tx_errors;
    }
}

void ats_ras_emulator_get_poll_timing_stats(uint32_t *samples,
                                            uint32_t *minimum_us,
                                            uint32_t *maximum_us,
                                            uint32_t *average_us)
{
    const uint32_t count = s_poll_timing_samples;
    if (samples != NULL) {
        *samples = count;
    }
    if (minimum_us != NULL) {
        *minimum_us = count > 0 ? s_poll_timing_min_us : 0;
    }
    if (maximum_us != NULL) {
        *maximum_us = count > 0 ? s_poll_timing_max_us : 0;
    }
    if (average_us != NULL) {
        *average_us = count > 0
                    ? (uint32_t)(s_poll_timing_total_us / count) : 0;
    }
}
