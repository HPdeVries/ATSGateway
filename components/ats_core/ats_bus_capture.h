#pragma once

/* Bus capture: every RS485 block received, every frame sent and every UART
 * error, timestamped, in a PSRAM ring (CONFIG_ATS_BUS_CAPTURE_KB, 0 = not
 * built). Unfiltered: key presses, PIN digits included, are recorded as
 * they appear on the bus. Recording starts and stops on request; the
 * buffer is allocated on the first start.
 *
 * Download format (little endian): the 16-byte file header "ATSCAP01",
 * u32 header version 1, u32 record count; then records of
 * u64 t_us (since boot), u8 type, u8 code, u16 length, payload. */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define ATS_BUS_CAPTURE_RX    1U
#define ATS_BUS_CAPTURE_TX    2U
#define ATS_BUS_CAPTURE_EVENT 3U

/* Codes for ATS_BUS_CAPTURE_EVENT. */
#define ATS_BUS_CAPTURE_EV_FIFO_OVERFLOW 1U
#define ATS_BUS_CAPTURE_EV_BUFFER_FULL   2U
#define ATS_BUS_CAPTURE_EV_FRAME_ERROR   3U
#define ATS_BUS_CAPTURE_EV_PARITY_ERROR  4U
#define ATS_BUS_CAPTURE_EV_BREAK         5U
#define ATS_BUS_CAPTURE_EV_STARTED       6U
#define ATS_BUS_CAPTURE_EV_TX_FAILED     7U

#define ATS_BUS_CAPTURE_FILE_HEADER 16U

typedef struct {
    bool available;      /* built in and the buffer could be allocated */
    bool running;
    size_t capacity;
    size_t used;
    uint32_t records;
    uint32_t evicted;    /* oldest records overwritten */
    uint32_t dropped;    /* records lost while paused for a download or busy */
} ats_bus_capture_status_t;

/* From the bus tasks; returns at once when not recording. */
void ats_bus_capture_record(uint8_t type, uint8_t code, int64_t t_us,
                            const uint8_t *data, size_t length);

bool ats_bus_capture_set_running(bool running);
void ats_bus_capture_clear(void);
void ats_bus_capture_get_status(ats_bus_capture_status_t *status);

/* Download: pause recording, read the file header plus ring from offset 0
 * upward until 0 is returned, then resume. Only one reader at a time. */
bool ats_bus_capture_read_begin(void);
size_t ats_bus_capture_read(size_t offset, uint8_t *out, size_t capacity);
void ats_bus_capture_read_end(void);
