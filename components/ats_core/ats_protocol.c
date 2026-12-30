#include "ats_protocol.h"

#define ATS_PANEL_ID_MIN 1U
#define ATS_PANEL_ID_MAX 16U

uint8_t ats_wire_address(uint8_t panel_id)
{
    if (panel_id < ATS_PANEL_ID_MIN) {
        panel_id = ATS_PANEL_ID_MIN;
    } else if (panel_id > ATS_PANEL_ID_MAX) {
        panel_id = ATS_PANEL_ID_MAX;
    }
    return (uint8_t)(panel_id - 1U);
}

uint8_t ats_group(uint8_t base, uint8_t panel_id)
{
    return (uint8_t)(base | ats_wire_address(panel_id));
}

bool ats_frame_checksum_valid(const uint8_t *frame, size_t length)
{
    if (frame == NULL || length < 2U || frame[0] != ATS_SYNC) {
        return false;
    }

    uint8_t checksum_xor = 0;
    for (size_t i = 1; i < length; ++i) {
        checksum_xor ^= frame[i];
    }
    return checksum_xor == ATS_CHECKSUM_XOR;
}

uint8_t ats_response_checksum(const uint8_t *data,
                              size_t length_without_checksum)
{
    uint8_t checksum = ATS_CHECKSUM_XOR;
    for (size_t i = 0; i < length_without_checksum; ++i) {
        checksum ^= data[i];
    }
    return checksum;
}

/*
 * Polls (9x) and follow-ups (Dx) are fixed four-byte requests: they have no
 * payload-length byte, so they must be recognized by shape before byte three
 * is interpreted. Subcommand 0x00 is unique to them among the captured
 * groups, which keeps this test from claiming a length-prefixed frame.
 */
static bool is_short_request(const uint8_t *frame, size_t available)
{
    if (available < ATS_POLL_FRAME_LENGTH || frame[2] != 0x00) {
        return false;
    }

    const uint8_t group = (uint8_t)(frame[1] & ATS_GROUP_MASK);
    if (group != ATS_GROUP_POLL_BASE && group != ATS_GROUP_FOLLOWUP_BASE) {
        return false;
    }
    return ats_frame_checksum_valid(frame, ATS_POLL_FRAME_LENGTH);
}

static void fill_frame(const uint8_t *frame, ats_frame_t *out)
{
    out->group = frame[1];
    out->subcommand = frame[2];
    out->payload_length = frame[3];
    out->payload = frame + 4;
    out->frame_length = (size_t)frame[3] + ATS_FRAME_OVERHEAD;
}

bool ats_frame_parse(const uint8_t *data, size_t length, ats_frame_t *out)
{
    if (data == NULL || out == NULL || length < ATS_FRAME_OVERHEAD
            || data[0] != ATS_SYNC) {
        return false;
    }

    const size_t frame_length = (size_t)data[3] + ATS_FRAME_OVERHEAD;
    if (frame_length > length || !ats_frame_checksum_valid(data, frame_length)) {
        return false;
    }

    fill_frame(data, out);
    return true;
}

/* The panel inserts 0xFF after every 0x5E past the sync byte, as seen on
 * the bus (5E A1 00 00 5E FF). Whether it does so everywhere is not proven,
 * so a frame is first read as it arrived and only on failure un-stuffed.
 * The un-stuffed bytes live here until the next scan: the bus task is the
 * only caller. */
static uint8_t s_unstuffed[255U + ATS_FRAME_OVERHEAD];

static bool scan_unstuffed(const uint8_t *frame, size_t available,
                           ats_frame_t *out, size_t *consumed)
{
    size_t raw = 0;
    size_t n = 0;
    size_t wanted = ATS_FRAME_OVERHEAD;
    bool stuffed = false;
    while (n < wanted) {
        if (raw >= available) {
            return false;
        }
        const uint8_t value = frame[raw++];
        s_unstuffed[n++] = value;
        if (n > 1U && value == ATS_SYNC && raw < available
                && frame[raw] == 0xFF) {
            ++raw;
            stuffed = true;
        }
        if (n == 4U) {
            wanted = (size_t)s_unstuffed[3] + ATS_FRAME_OVERHEAD;
        }
    }
    if (!stuffed || !ats_frame_checksum_valid(s_unstuffed, wanted)) {
        return false;
    }
    fill_frame(s_unstuffed, out);
    out->frame_length = raw;
    *consumed = raw;
    return true;
}

ats_scan_result_t ats_frame_scan(const uint8_t *data, size_t length,
                                 size_t *offset, ats_frame_t *out)
{
    if (data == NULL || offset == NULL || out == NULL) {
        return ATS_SCAN_END;
    }

    while (*offset + ATS_POLL_FRAME_LENGTH <= length) {
        const uint8_t *frame = data + *offset;
        if (frame[0] != ATS_SYNC) {
            ++*offset;
            continue;
        }

        if (is_short_request(frame, length - *offset)) {
            out->group = frame[1];
            out->subcommand = frame[2];
            out->payload = NULL;
            out->payload_length = 0;
            out->frame_length = ATS_POLL_FRAME_LENGTH;
            *offset += ATS_POLL_FRAME_LENGTH;
            return ATS_SCAN_SHORT_FRAME;
        }

        if (*offset + ATS_FRAME_OVERHEAD > length) {
            return ATS_SCAN_TRUNCATED;
        }

        const size_t frame_length = (size_t)frame[3] + ATS_FRAME_OVERHEAD;
        const bool fits = frame_length <= length - *offset;
        if (!fits || !ats_frame_checksum_valid(frame, frame_length)) {
            size_t consumed = 0;
            if (scan_unstuffed(frame, length - *offset, out, &consumed)) {
                *offset += consumed;
                return ATS_SCAN_FRAME;
            }
        }
        if (!fits) {
            /* The block boundary is only a diagnostic silence gap, so a frame
             * may legitimately continue into the next one. */
            return ATS_SCAN_TRUNCATED;
        }

        fill_frame(frame, out);
        if (!ats_frame_checksum_valid(frame, frame_length)) {
            /* Resynchronize by one byte: the sync value can also occur inside
             * the payload of a frame whose header was corrupted. */
            ++*offset;
            return ATS_SCAN_BAD_CHECKSUM;
        }

        *offset += frame_length;
        return ATS_SCAN_FRAME;
    }

    return ATS_SCAN_END;
}

bool ats_is_poll_frame(const uint8_t *data, size_t length)
{
    return data != NULL
        && length == ATS_POLL_FRAME_LENGTH
        && (data[1] & ATS_GROUP_MASK) == ATS_GROUP_POLL_BASE
        && data[2] == 0x00
        && ats_frame_checksum_valid(data, length);
}

bool ats_is_key_response(const uint8_t *data, size_t length,
                         uint8_t *key_code)
{
    if (data == NULL
            || length != ATS_KEY_RESPONSE_LENGTH
            || data[0] != ATS_KEY_RESPONSE_MARKER
            || data[1] != ATS_KEY_RESPONSE_PAYLOAD_LENGTH
            || ats_response_checksum(data, length - 1U) != data[length - 1U]) {
        return false;
    }

    if (key_code != NULL) {
        *key_code = data[2];
    }
    return true;
}
