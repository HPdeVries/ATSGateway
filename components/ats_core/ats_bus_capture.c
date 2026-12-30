#include "ats_bus_capture.h"

#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "sdkconfig.h"

#include "ats_bus_capture_ring.h"

#ifndef CONFIG_ATS_BUS_CAPTURE_KB
#define CONFIG_ATS_BUS_CAPTURE_KB 0
#endif

static const char *TAG = "ats_bus_capture";

static ats_bus_capture_ring_t s_ring;
static SemaphoreHandle_t s_lock;
static volatile bool s_running;
static volatile bool s_reading;
static uint32_t s_dropped;
static uint32_t s_read_records;

static bool ensure_buffer(void)
{
    if (CONFIG_ATS_BUS_CAPTURE_KB <= 0) {
        return false;
    }
    if (s_lock == NULL) {
        s_lock = xSemaphoreCreateMutex();
        if (s_lock == NULL) {
            return false;
        }
    }
    if (s_ring.buffer == NULL) {
        const size_t size = (size_t)CONFIG_ATS_BUS_CAPTURE_KB * 1024U;
        uint8_t *memory = heap_caps_malloc(size, MALLOC_CAP_SPIRAM);
        if (memory == NULL) {
            ESP_LOGE(TAG, "no PSRAM for a %u KB capture buffer",
                     (unsigned)CONFIG_ATS_BUS_CAPTURE_KB);
            return false;
        }
        ats_bus_capture_ring_init(&s_ring, memory, size);
    }
    return true;
}

void ats_bus_capture_record(uint8_t type, uint8_t code, int64_t t_us,
                            const uint8_t *data, size_t length)
{
    if (!s_running) {
        return;
    }
    if (length > UINT16_MAX || xSemaphoreTake(s_lock, 0) != pdTRUE) {
        ++s_dropped;
        return;
    }
    if (s_reading) {
        /* A download holds the ring still. */
        ++s_dropped;
        xSemaphoreGive(s_lock);
        return;
    }
    if (!ats_bus_capture_ring_append(&s_ring, (uint64_t)t_us, type, code,
                                     data, (uint16_t)length)) {
        ++s_dropped;
    }
    xSemaphoreGive(s_lock);
}

bool ats_bus_capture_set_running(bool running)
{
    if (running && !ensure_buffer()) {
        return false;
    }
    if (running && !s_running) {
        s_running = true;
        ats_bus_capture_record(ATS_BUS_CAPTURE_EVENT,
                               ATS_BUS_CAPTURE_EV_STARTED,
                               esp_timer_get_time(), NULL, 0);
        ESP_LOGI(TAG, "bus capture started");
    } else if (!running && s_running) {
        s_running = false;
        ESP_LOGI(TAG, "bus capture stopped");
    }
    return true;
}

void ats_bus_capture_clear(void)
{
    if (s_lock == NULL || s_ring.buffer == NULL) {
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    ats_bus_capture_ring_clear(&s_ring);
    s_dropped = 0;
    xSemaphoreGive(s_lock);
}

void ats_bus_capture_get_status(ats_bus_capture_status_t *status)
{
    memset(status, 0, sizeof(*status));
    status->available = CONFIG_ATS_BUS_CAPTURE_KB > 0;
    status->running = s_running;
    status->capacity = (size_t)CONFIG_ATS_BUS_CAPTURE_KB * 1024U;
    if (s_lock == NULL || s_ring.buffer == NULL) {
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    status->used = s_ring.used;
    status->records = s_ring.records;
    status->evicted = s_ring.evicted;
    status->dropped = s_dropped;
    xSemaphoreGive(s_lock);
}

bool ats_bus_capture_read_begin(void)
{
    if (s_lock == NULL || s_ring.buffer == NULL || s_reading) {
        return false;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_reading = true;
    s_read_records = s_ring.records;
    xSemaphoreGive(s_lock);
    return true;
}

size_t ats_bus_capture_read(size_t offset, uint8_t *out, size_t capacity)
{
    size_t n = 0;
    if (offset < ATS_BUS_CAPTURE_FILE_HEADER) {
        uint8_t header[ATS_BUS_CAPTURE_FILE_HEADER] = "ATSCAP01";
        header[8] = 1;
        for (size_t i = 0; i < 4U; ++i) {
            header[12 + i] = (uint8_t)(s_read_records >> (8U * i));
        }
        n = ATS_BUS_CAPTURE_FILE_HEADER - offset;
        if (n > capacity) {
            n = capacity;
        }
        memcpy(out, &header[offset], n);
        return n;
    }
    /* s_reading keeps the writers out, so no lock is needed here. */
    return ats_bus_capture_ring_read(&s_ring,
                                     offset - ATS_BUS_CAPTURE_FILE_HEADER,
                                     out, capacity);
}

void ats_bus_capture_read_end(void)
{
    s_reading = false;
}
