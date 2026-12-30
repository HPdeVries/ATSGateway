#pragma once

/* Portable ATS Classic RAS wire-format helpers. This module deliberately has
 * no ESP-IDF dependencies so the frame layout, checksum rule and resynchro-
 * nization behaviour can be covered by host tests. */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define ATS_SYNC                    0x5E
#define ATS_CHECKSUM_XOR            0xFF

/* sync, command group, subcommand, payload length and checksum. */
#define ATS_FRAME_OVERHEAD          5U
#define ATS_POLL_FRAME_LENGTH       4U
#define ATS_KEY_RESPONSE_LENGTH     4U

#define ATS_GROUP_MASK              0xF0
#define ATS_GROUP_OUTPUT_BASE       0x10
#define ATS_GROUP_STARTUP_BASE      0x50
#define ATS_GROUP_POLL_BASE         0x90
#define ATS_GROUP_FOLLOWUP_BASE     0xD0

#define ATS_SUBCOMMAND_TEXT         0x01
#define ATS_SUBCOMMAND_LED_CONTROL  0x11
#define ATS_SUBCOMMAND_SHORT_CONTROL 0x14
#define ATS_SUBCOMMAND_REMOTE_KEY   0x50
#define ATS_SUBCOMMAND_REMOTE_ACCESS 0x51

#define ATS_KEY_RESPONSE_MARKER     0x07
#define ATS_KEY_RESPONSE_PAYLOAD_LENGTH 0x01

/**
 * Panel addresses are 1..16; the wire encodes them as a zero-based low
 * nibble of the command group. Out-of-range ids are clamped into 1..16 so a
 * corrupt stored setting can never produce a group for another address.
 */
uint8_t ats_wire_address(uint8_t panel_id);
uint8_t ats_group(uint8_t base, uint8_t panel_id);

/** The XOR of every byte after the sync byte, checksum included, is 0xFF. */
bool ats_frame_checksum_valid(const uint8_t *frame, size_t length);

/** Checksum byte completing a response of length_without_checksum bytes. */
uint8_t ats_response_checksum(const uint8_t *data,
                              size_t length_without_checksum);

/** One length-prefixed panel frame: 5E <group> <sub> <len> <payload> <xor>. */
typedef struct {
    uint8_t        group;
    uint8_t        subcommand;
    /* Into the caller's buffer, or for a byte-stuffed frame (5E FF on the
     * wire for every 5E) into a scanner buffer valid until the next scan. */
    const uint8_t *payload;
    uint8_t        payload_length;
    size_t         frame_length;   /* bytes consumed on the wire */
} ats_frame_t;

typedef enum {
    ATS_SCAN_END,           /* no further candidate in this block */
    ATS_SCAN_FRAME,         /* a complete, checksum-valid frame */
    ATS_SCAN_SHORT_FRAME,   /* a four-byte poll or follow-up, no payload */
    ATS_SCAN_BAD_CHECKSUM,  /* plausible header, checksum mismatch */
    ATS_SCAN_TRUNCATED,     /* header valid but the block ends mid-frame */
} ats_scan_result_t;

/** Parse exactly one complete, checksum-valid frame starting at data[0]. */
bool ats_frame_parse(const uint8_t *data, size_t length, ats_frame_t *out);

/**
 * Advance through a receive block one candidate at a time. Loop until
 * ATS_SCAN_END or ATS_SCAN_TRUNCATED.
 *
 * The scanner owns *offset:
 *  - ATS_SCAN_FRAME and ATS_SCAN_SHORT_FRAME move it past the accepted
 *    frame, so the caller may simply continue looping;
 *  - ATS_SCAN_BAD_CHECKSUM moves it one byte on to resynchronize, and fills
 *    out->group/out->subcommand for diagnostics only. The payload of a frame
 *    that failed its checksum must not be acted on;
 *  - ATS_SCAN_TRUNCATED and ATS_SCAN_END leave it untouched.
 *
 * Bytes that do not start a plausible frame are skipped one at a time, so a
 * RAS response embedded in the same block cannot desynchronize the scan.
 *
 * Polls and follow-ups carry no length byte, so they are recognized by shape
 * before byte three is read as a payload length. Without that a poll such as
 * 5E 90 00 6F would be misread as a 116-byte frame and would swallow every
 * later frame in the same block.
 */
ats_scan_result_t ats_frame_scan(const uint8_t *data, size_t length,
                                 size_t *offset, ats_frame_t *out);

/** The routine four-byte poll 5E 9x 00 <xor>, which carries no length byte. */
bool ats_is_poll_frame(const uint8_t *data, size_t length);

/**
 * The RAS key response 07 01 <key> <xor>. key_code may be NULL; it is only
 * written when the response is valid.
 */
bool ats_is_key_response(const uint8_t *data, size_t length,
                         uint8_t *key_code);

#ifdef __cplusplus
}
#endif
