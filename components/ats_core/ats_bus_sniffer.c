#include <ctype.h>
#include <stdatomic.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#include "ats_bus_capture.h"
#include "driver/gpio.h"
#include "driver/uart.h"
#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "nvs_flash.h"
#include "sdkconfig.h"

#include "ats_bus_sniffer.h"
#include "ats_mqtt.h"
#include "ats_panel_engine.h"
#include "ats_protocol.h"
#include "ats_ras_emulator.h"

#define ATS_UART                    UART_NUM_1
#define UART_RX_BUFFER_BYTES        4096
#define UART_EVENT_QUEUE_LENGTH     32
#define READ_CHUNK_BYTES            64

#define EMPTY_RAS_POLL_BYTES        4
#define EMPTY_RAS_EXCHANGE_BYTES    5

#if CONFIG_ATS_BUS_PARITY_EVEN
#define ATS_UART_PARITY             UART_PARITY_EVEN
#define ATS_UART_FORMAT             "8E1"
#elif CONFIG_ATS_BUS_PARITY_ODD
#define ATS_UART_PARITY             UART_PARITY_ODD
#define ATS_UART_FORMAT             "8O1"
#else
#define ATS_UART_PARITY             UART_PARITY_DISABLE
#define ATS_UART_FORMAT             "8N1"
#endif

static const char *TAG = "ats_touch";

typedef struct {
    uint64_t bytes;
    uint64_t blocks;
    uint64_t hidden_poll_exchanges;
    uint32_t frame_errors;
    uint32_t parity_errors;
    uint32_t breaks;
    uint32_t fifo_overflows;
    uint32_t buffer_full;
} sniffer_stats_t;

static QueueHandle_t s_uart_queue;
static sniffer_stats_t s_stats;
static int64_t s_last_block_us;
/* Uptime in ms of the last received block, 0 = none yet; read by the web
 * status from another task, so a single atomic word. */
static _Atomic uint32_t s_last_rx_ms;
static bool s_have_printed_block;
static uint8_t s_rx_block[UART_RX_BUFFER_BYTES];

#if CONFIG_ATS_BUS_HIDE_EMPTY_RAS_POLLS
typedef struct {
    bool valid;
    uint8_t data[EMPTY_RAS_POLL_BYTES];
    int64_t time_us;
    int64_t gap_us;
} pending_poll_t;

static pending_poll_t s_pending_poll;
#endif

#if CONFIG_ATS_BUS_DE_GPIO >= 0
#if CONFIG_ATS_BUS_DE_GPIO == CONFIG_ATS_BUS_DIRECTION_GPIO \
    || CONFIG_ATS_BUS_DE_GPIO == CONFIG_ATS_BUS_RX_GPIO
#error "ATS_BUS_DE_GPIO must differ from the RS485 TX and RX GPIOs"
#endif

/*
 * Transmitter enable on boards with a separate DE pin (ESP32-S3-RS485-CAN:
 * GPIO21 -> isolator -> DE and /RE together). High = transmit with the
 * receiver off, low = receive. A pull-up on the isolated side turns the
 * transmitter on while this pin is undriven, so it is driven low first.
 *
 * Direction control choice: UART_MODE_RS485_HALF_DUPLEX with DE as the UART
 * RTS signal, rather than toggling the pin around uart_write_bytes() in the
 * RAS emulator. The driver raises RTS when it loads the TX FIFO and drops it
 * from the TX_DONE interrupt, i.e. right after the last stop bit, without a
 * task switch in between. Manual toggling would release the bus only when
 * the emulator task returns from uart_wait_tx_done(), and any early return
 * there would need its own cleanup.
 *
 * Polarity, from ESP-IDF 6.1 source: uart_ll_set_mode_rs485_half_duplex()
 * (esp_hal_uart/esp32s3/include/hal/uart_ll.h) sets conf0.sw_rts = 1, which
 * "generates low level on RTS pin". uart_enable_tx_write_fifo()
 * (esp_driver_uart/src/uart.c) sets sw_rts = 0 (RTS pin high) before
 * writing the TX FIFO, and uart_rx_intr_handler_default() sets sw_rts = 1
 * (RTS pin low) on TX_DONE. So RTS is high exactly while transmitting:
 * no UART_SIGNAL_RTS_INV needed.
 */
static void prepare_rs485_enable_receive(void)
{
    const gpio_config_t enable_pin = {
        .pin_bit_mask = 1ULL << CONFIG_ATS_BUS_DE_GPIO,
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_ENABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };

    /* Latch receive before output mode is enabled, as the automatic-direction
     * variant does for its TX pin.
     * The pull-down keeps receive if the output is ever released again
     * (uart_driver_delete() disables output on the RTS pin). */
    ESP_ERROR_CHECK(gpio_set_level(CONFIG_ATS_BUS_DE_GPIO, 0));
    ESP_ERROR_CHECK(gpio_config(&enable_pin));
    ESP_ERROR_CHECK(gpio_set_level(CONFIG_ATS_BUS_DE_GPIO, 0));
}
#else
static void prepare_rs485_receive_idle(void)
{
    /*
     * On the Waveshare automatic-direction circuit, a high RS485_TX signal
     * pulls DE low and /RE low: transmitter disabled, receiver enabled.
     * The runtime role either leaves the pin here permanently or later routes
     * the UART TX signal to it; UART idle is also high.
     */
    const gpio_config_t direction_pin = {
        .pin_bit_mask = 1ULL << CONFIG_ATS_BUS_DIRECTION_GPIO,
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };

    /*
     * Preload the output latch before enabling output mode. GPIO44 is pulled
     * high by the board at reset; doing this in the opposite order could
     * create a very short low pulse while gpio_config() changes the mode.
     */
    ESP_ERROR_CHECK(gpio_set_level(CONFIG_ATS_BUS_DIRECTION_GPIO, 1));
    ESP_ERROR_CHECK(gpio_config(&direction_pin));
    ESP_ERROR_CHECK(gpio_set_level(CONFIG_ATS_BUS_DIRECTION_GPIO, 1));
}
#endif

void ats_bus_sniffer_prepare_receive_idle(void)
{
#if CONFIG_ATS_BUS_DE_GPIO >= 0
    prepare_rs485_enable_receive();
#else
    prepare_rs485_receive_idle();
#endif
}

static void print_rx_chunk(const uint8_t *data, size_t length,
                           size_t offset, size_t block_length,
                           int64_t block_time_us, int64_t gap_us)
{
    char hex[(READ_CHUNK_BYTES * 3) + 1];
    char ascii[READ_CHUNK_BYTES + 1];
    size_t hex_pos = 0;

    for (size_t i = 0; i < length; ++i) {
        const int written = snprintf(hex + hex_pos, sizeof(hex) - hex_pos,
                                     "%02X%s", data[i],
                                     (i + 1 == length) ? "" : " ");
        if (written > 0) {
            hex_pos += (size_t)written;
        }
        ascii[i] = isprint((unsigned char)data[i]) ? (char)data[i] : '.';
    }
    ascii[length] = '\0';

    if (offset == 0) {
        if (!s_have_printed_block) {
            printf("RX t=%" PRId64 ".%03" PRId64
                   "s gap=first len=%zu  %s |%s|\n",
                   block_time_us / 1000000,
                   (block_time_us / 1000) % 1000,
                   block_length, hex, ascii);
        } else {
            printf("RX t=%" PRId64 ".%03" PRId64
                   "s gap=%" PRId64 ".%03" PRId64
                   "ms len=%zu  %s |%s|\n",
                   block_time_us / 1000000,
                   (block_time_us / 1000) % 1000,
                   gap_us / 1000,
                   gap_us % 1000,
                   block_length, hex, ascii);
        }
    } else {
        printf("RX +%04zu/%zu  %s |%s|\n",
               offset, block_length, hex, ascii);
    }
}

static void print_rx_block(const uint8_t *data, size_t length,
                           int64_t block_time_us, int64_t gap_us)
{
    size_t offset = 0;

    while (offset < length) {
        const size_t remaining = length - offset;
        const size_t chunk = remaining < READ_CHUNK_BYTES
                           ? remaining : READ_CHUNK_BYTES;
        print_rx_chunk(data + offset, chunk, offset, length,
                       block_time_us, gap_us);
        offset += chunk;
    }

    s_have_printed_block = true;
    fflush(stdout);
}

static bool is_sensitive_key_echo(const uint8_t *data, size_t length)
{
    uint8_t key_code = 0;
    if (!ats_ras_emulator_sensitive_transaction_active()
            || !ats_is_key_response(data, length, &key_code)) {
        return false;
    }
    /* Only the digits of a PIN have to stay out of the diagnostics. */
    return key_code >= '0' && key_code <= '9';
}

#if CONFIG_ATS_BUS_HIDE_EMPTY_RAS_POLLS
static bool is_configured_ras_poll(const uint8_t *data, size_t length)
{
    return ats_is_poll_frame(data, length)
        && data[1] == ats_group(ATS_GROUP_POLL_BASE,
                                ats_mqtt_get_panel_id());
}

static bool contains_only_combined_empty_ras_exchanges(const uint8_t *data,
                                                        size_t length)
{
    if (length == 0 || length % EMPTY_RAS_EXCHANGE_BYTES != 0) {
        return false;
    }

    for (size_t offset = 0; offset < length;
         offset += EMPTY_RAS_EXCHANGE_BYTES) {
        if (!ats_is_poll_frame(data + offset, EMPTY_RAS_POLL_BYTES)
                || data[offset + EMPTY_RAS_POLL_BYTES] != 0x00) {
            return false;
        }
    }
    return true;
}

static void filter_or_print_rx_block(const uint8_t *data, size_t length,
                                     int64_t block_time_us, int64_t gap_us,
                                     bool local_empty_poll_ack_sent)
{
    (void)local_empty_poll_ack_sent;

    if (s_pending_poll.valid) {
        if (length == 1 && data[0] == 0x00) {
            s_pending_poll.valid = false;
            ++s_stats.hidden_poll_exchanges;
            return;
        }

        print_rx_block(s_pending_poll.data, sizeof(s_pending_poll.data),
                       s_pending_poll.time_us, s_pending_poll.gap_us);
        s_pending_poll.valid = false;
    }

    /*
     * Automatic-direction hardware does not normally receive its own reply.
     * Hide the addressed poll itself; emulator TX/key/error diagnostics
     * still report the meaningful result of handling it.
     */
    if (is_configured_ras_poll(data, length)) {
        ++s_stats.hidden_poll_exchanges;
        return;
    }

    if (contains_only_combined_empty_ras_exchanges(data, length)) {
        s_stats.hidden_poll_exchanges += length / EMPTY_RAS_EXCHANGE_BYTES;
        return;
    }

    if (ats_is_poll_frame(data, length)) {
        for (size_t i = 0; i < sizeof(s_pending_poll.data); ++i) {
            s_pending_poll.data[i] = data[i];
        }
        s_pending_poll.time_us = block_time_us;
        s_pending_poll.gap_us = gap_us;
        s_pending_poll.valid = true;
        return;
    }

    print_rx_block(data, length, block_time_us, gap_us);
}
#endif

static void read_and_print_block(size_t block_length)
{
    const int64_t now_us = esp_timer_get_time();
    const int64_t gap_us = s_last_block_us == 0 ? 0 : now_us - s_last_block_us;
    const size_t wanted = block_length < sizeof(s_rx_block)
                        ? block_length : sizeof(s_rx_block);
    size_t offset = 0;

    while (offset < wanted) {
        const int received = uart_read_bytes(ATS_UART, s_rx_block + offset,
                                             wanted - offset,
                                             pdMS_TO_TICKS(100));
        if (received <= 0) {
            break;
        }
        offset += (size_t)received;
    }

    if (offset != block_length) {
        ESP_LOGW(TAG, "RX event promised %zu bytes, read %zu",
                 block_length, offset);
    }
    if (block_length > sizeof(s_rx_block)) {
        ESP_LOGE(TAG, "RX block exceeds %zu-byte capture buffer; tail discarded",
                 sizeof(s_rx_block));
        uart_flush_input(ATS_UART);
    }

    if (offset > 0) {
        s_stats.bytes += offset;
        ++s_stats.blocks;
        s_last_block_us = now_us;
        const uint32_t now_ms = (uint32_t)(now_us / 1000);
        atomic_store(&s_last_rx_ms, now_ms == 0U ? 1U : now_ms);
        ats_bus_capture_record(ATS_BUS_CAPTURE_RX, 0, now_us, s_rx_block,
                               offset);

        const bool local_empty_poll_ack_sent =
            ats_ras_emulator_process_rx_block(s_rx_block, offset);
        ats_panel_engine_process_rx_block(s_rx_block, offset);

        if (is_sensitive_key_echo(s_rx_block, offset)) {
            return;
        }

#if CONFIG_ATS_BUS_HIDE_EMPTY_RAS_POLLS
        filter_or_print_rx_block(s_rx_block, offset, now_us, gap_us,
                                 local_empty_poll_ack_sent);
#else
        (void)local_empty_poll_ack_sent;
        print_rx_block(s_rx_block, offset, now_us, gap_us);
#endif
    }
}

static void print_stats(void)
{
    uint32_t ras_tx_frames = 0;
    uint32_t ras_tx_errors = 0;
    uint32_t keys_queued = 0;
    uint32_t keys_sent = 0;
    uint8_t last_key_sent = 0;
    uint32_t display_text_frames = 0;
    uint32_t display_led_frames = 0;
    uint32_t display_dropped_frames = 0;
    uint32_t poll_timing_samples = 0;
    uint32_t poll_timing_min_us = 0;
    uint32_t poll_timing_max_us = 0;
    uint32_t poll_timing_average_us = 0;
    nvs_stats_t nvs_stats = {0};
    const esp_err_t nvs_stats_result = nvs_get_stats(NULL, &nvs_stats);
    ats_ras_emulator_get_tx_stats(&ras_tx_frames, &ras_tx_errors);
    ats_ras_emulator_get_key_stats(&keys_queued, &keys_sent, &last_key_sent);
    ats_ras_emulator_get_poll_timing_stats(&poll_timing_samples,
                                           &poll_timing_min_us,
                                           &poll_timing_max_us,
                                           &poll_timing_average_us);
    ats_panel_engine_get_frame_stats(&display_text_frames,
                                     &display_led_frames,
                                     &display_dropped_frames);

    ESP_LOGI(TAG,
             "stats: bytes=%" PRIu64 " blocks=%" PRIu64
             " hidden_poll_exchanges=%" PRIu64
             " ras_tx=%" PRIu32 " ras_tx_errors=%" PRIu32
             " key_queued=%" PRIu32 " key_tx=%" PRIu32 " last_key=%02X"
             " frame=%" PRIu32 " parity=%" PRIu32
             " break=%" PRIu32 " fifo_overflow=%" PRIu32
             " buffer_full=%" PRIu32
             " heap_free=%" PRIu32 " heap_largest=%" PRIu32
             " nvs_used=%zu nvs_free=%zu"
             " poll_response_min_us=%" PRIu32
             " poll_response_avg_us=%" PRIu32
             " poll_response_max_us=%" PRIu32 " poll_samples=%" PRIu32
             " display_text=%" PRIu32 " display_led=%" PRIu32
             " display_dropped=%" PRIu32,
             s_stats.bytes, s_stats.blocks, s_stats.hidden_poll_exchanges,
             ras_tx_frames, ras_tx_errors,
             keys_queued, keys_sent, last_key_sent,
             s_stats.frame_errors, s_stats.parity_errors, s_stats.breaks,
             s_stats.fifo_overflows, s_stats.buffer_full,
             heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
             heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL |
                                              MALLOC_CAP_8BIT),
             nvs_stats_result == ESP_OK ? nvs_stats.used_entries : 0,
             nvs_stats_result == ESP_OK ? nvs_stats.free_entries : 0,
             poll_timing_min_us, poll_timing_average_us,
             poll_timing_max_us, poll_timing_samples,
             display_text_frames, display_led_frames,
             display_dropped_frames);
}

static void sniffer_task(void *argument)
{
    (void)argument;
    uart_event_t event;
    int64_t next_stats_us = esp_timer_get_time()
                          + (int64_t)CONFIG_ATS_BUS_STATS_INTERVAL_SECONDS * 1000000;

    for (;;) {
        if (xQueueReceive(s_uart_queue, &event, pdMS_TO_TICKS(250)) == pdTRUE) {
            switch (event.type) {
            case UART_DATA:
                if (event.size > 0) {
                    read_and_print_block(event.size);
                }
                break;

            case UART_FIFO_OVF:
                ++s_stats.fifo_overflows;
                ats_bus_capture_record(ATS_BUS_CAPTURE_EVENT,
                                       ATS_BUS_CAPTURE_EV_FIFO_OVERFLOW,
                                       esp_timer_get_time(), NULL, 0);
                ESP_LOGE(TAG, "UART FIFO overflow; unread bytes were discarded");
                uart_flush_input(ATS_UART);
                xQueueReset(s_uart_queue);
                break;

            case UART_BUFFER_FULL:
                ++s_stats.buffer_full;
                ats_bus_capture_record(ATS_BUS_CAPTURE_EVENT,
                                       ATS_BUS_CAPTURE_EV_BUFFER_FULL,
                                       esp_timer_get_time(), NULL, 0);
                ESP_LOGE(TAG, "UART ring buffer full; unread bytes were discarded");
                uart_flush_input(ATS_UART);
                xQueueReset(s_uart_queue);
                break;

            case UART_FRAME_ERR:
                ++s_stats.frame_errors;
                ats_bus_capture_record(ATS_BUS_CAPTURE_EVENT,
                                       ATS_BUS_CAPTURE_EV_FRAME_ERROR,
                                       esp_timer_get_time(), NULL, 0);
                ESP_LOGW(TAG, "framing error (check baud rate, A/B polarity and noise)");
                break;

            case UART_PARITY_ERR:
                ++s_stats.parity_errors;
                ats_bus_capture_record(ATS_BUS_CAPTURE_EVENT,
                                       ATS_BUS_CAPTURE_EV_PARITY_ERROR,
                                       esp_timer_get_time(), NULL, 0);
                ESP_LOGW(TAG, "parity error (check character format and noise)");
                break;

            case UART_BREAK:
                ++s_stats.breaks;
                ats_bus_capture_record(ATS_BUS_CAPTURE_EVENT,
                                       ATS_BUS_CAPTURE_EV_BREAK,
                                       esp_timer_get_time(), NULL, 0);
                ESP_LOGW(TAG, "break/line-low condition detected");
                break;

            default:
                ESP_LOGD(TAG, "ignored UART event type %d", event.type);
                break;
            }
        }

        const int64_t now_us = esp_timer_get_time();
        if (now_us >= next_stats_us) {
            print_stats();
            next_stats_us = now_us
                          + (int64_t)CONFIG_ATS_BUS_STATS_INTERVAL_SECONDS * 1000000;
        }
    }
}


void ats_bus_sniffer_start(void)
{
    const bool monitor_mode = ats_mqtt_get_bus_monitor_mode();
    const uart_config_t uart_config = {
        .baud_rate = CONFIG_ATS_BUS_BAUD_RATE,
        .data_bits = UART_DATA_8_BITS,
        .parity = ATS_UART_PARITY,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .rx_flow_ctrl_thresh = 0,
        .source_clk = UART_SCLK_DEFAULT,
    };

    ESP_ERROR_CHECK(uart_driver_install(ATS_UART, UART_RX_BUFFER_BYTES, 0,
                                        UART_EVENT_QUEUE_LENGTH,
                                        &s_uart_queue, 0));
    ESP_ERROR_CHECK(uart_param_config(ATS_UART, &uart_config));
#if CONFIG_ATS_BUS_DE_GPIO >= 0
    /* In monitoring mode neither TX nor RTS is routed: the enable pin stays
     * the plain GPIO that ats_bus_sniffer_prepare_receive_idle() holds low,
     * so the transmitter cannot be switched on by any UART write.
     * Otherwise half-duplex mode goes first: it sets sw_rts so the RTS
     * output is low (receive) before uart_set_pin() hands the enable pin
     * from the GPIO latch to the UART RTS signal. The reset value of sw_rts
     * would drive RTS, and with it the transmitter, high. */
    if (!monitor_mode) {
        ESP_ERROR_CHECK(uart_set_mode(ATS_UART, UART_MODE_RS485_HALF_DUPLEX));
    }
    ESP_ERROR_CHECK(uart_set_pin(ATS_UART,
                                 monitor_mode ? UART_PIN_NO_CHANGE
                                              : CONFIG_ATS_BUS_DIRECTION_GPIO,
                                 CONFIG_ATS_BUS_RX_GPIO,
                                 monitor_mode ? UART_PIN_NO_CHANGE
                                              : CONFIG_ATS_BUS_DE_GPIO,
                                 UART_PIN_NO_CHANGE));
#else
    /* In monitoring mode the TX pin is left disconnected from the UART
     * altogether -- prepare_rs485_receive_idle() already latched it as a
     * plain GPIO held high (receiver enabled), and never routing it to
     * the UART peripheral means no write to this UART can ever reach the
     * transceiver, not just that nothing currently tries to. */
    ESP_ERROR_CHECK(uart_set_pin(ATS_UART,
                                 monitor_mode ? UART_PIN_NO_CHANGE
                                              : CONFIG_ATS_BUS_DIRECTION_GPIO,
                                 CONFIG_ATS_BUS_RX_GPIO,
                                 UART_PIN_NO_CHANGE,
                                 UART_PIN_NO_CHANGE));
#endif
    ESP_ERROR_CHECK(uart_set_rx_timeout(
        ATS_UART, CONFIG_ATS_BUS_RX_TIMEOUT_SYMBOLS));

    if (monitor_mode) {
        ESP_LOGW(TAG,
                 "ATS Touch monitoring RAS address %d; RS485 transmit "
                 "pin left disconnected, this panel can only listen",
                 ats_mqtt_get_panel_id());
    } else {
        ESP_ERROR_CHECK(ats_ras_emulator_init(ATS_UART));
        ESP_LOGW(TAG, "ATS Touch RAS responder started at address %d",
                 ats_mqtt_get_panel_id());
    }
#if CONFIG_ATS_BUS_DE_GPIO >= 0
    ESP_LOGI(TAG,
             "%d baud, %s, RX=GPIO%d, TX=GPIO%d, DE=GPIO%d half-duplex RTS",
             CONFIG_ATS_BUS_BAUD_RATE, ATS_UART_FORMAT,
             CONFIG_ATS_BUS_RX_GPIO, CONFIG_ATS_BUS_DIRECTION_GPIO,
             CONFIG_ATS_BUS_DE_GPIO);
#else
    ESP_LOGI(TAG,
             "%d baud, %s, RX=GPIO%d, TX=GPIO%d automatic direction",
             CONFIG_ATS_BUS_BAUD_RATE, ATS_UART_FORMAT,
             CONFIG_ATS_BUS_RX_GPIO, CONFIG_ATS_BUS_DIRECTION_GPIO);
#endif
#if CONFIG_ATS_BUS_HIDE_EMPTY_RAS_POLLS
    ESP_LOGI(TAG,
             "output filter enabled: routine RAS polling is hidden"
             " (local address %d included)", ats_mqtt_get_panel_id());
#else
    ESP_LOGI(TAG, "output filter disabled: all receive blocks are printed");
#endif

    /* Keep RS485 on CPU 1, away from the CPU-0 Wi-Fi and LVGL tasks.
     * Its priority 10 preempts OTA and pairing work on this core. */
    BaseType_t created = xTaskCreatePinnedToCore(
        sniffer_task, "ats_bus", 4096, NULL, 10, NULL, 1);
    if (created != pdPASS) {
        ESP_LOGE(TAG, "failed to create ATS bus task");
        abort();
    }
    ESP_LOGI(TAG, "panel role=wired; RS485 active%s",
             monitor_mode ? " (monitoring, receive-only)" : "");
}

int32_t ats_bus_sniffer_rx_age_ms(void)
{
    const uint32_t last = atomic_load(&s_last_rx_ms);
    if (last == 0U) {
        return -1;
    }
    const uint32_t age = (uint32_t)(esp_timer_get_time() / 1000) - last;
    return age > (uint32_t)INT32_MAX ? INT32_MAX : (int32_t)age;
}
