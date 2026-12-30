#include <string.h>

#include "ats_protocol.h"
#include "test_util.h"

/* The confirmed startup print frame from a bus capture. */
static const uint8_t STARTUP_FRAME[] = {
    0x5E, 0x10, 0x01, 0x14, 0x0B, 0x47, 0x65, 0x65, 0x6E, 0x20, 0x61, 0x63,
    0x63, 0x75, 0x2C, 0x0A, 0x1B, 0x00, 0x43, 0x6F, 0x64, 0x65, 0x3A, 0x20,
    0xE6,
};

/* The shorter confirmed print frame that appends a single asterisk. */
static const uint8_t ASTERISK_FRAME[] = {0x5E, 0x10, 0x01, 0x01, 0x2A, 0xC5};

/* The confirmed routine poll for RAS address 1. */
static const uint8_t POLL_FRAME[] = {0x5E, 0x90, 0x00, 0x6F};

/* Complete a frame in place by writing its trailing checksum byte. */
static void finish_frame(uint8_t *frame, size_t frame_length)
{
    frame[frame_length - 1U] =
        ats_response_checksum(frame + 1, frame_length - 2U);
}

static void test_addressing(void)
{
    EXPECT(ats_wire_address(1) == 0);
    EXPECT(ats_wire_address(2) == 1);
    EXPECT(ats_wire_address(16) == 15);

    /* A corrupt stored panel id must never produce another address' group. */
    EXPECT(ats_wire_address(0) == 0);
    EXPECT(ats_wire_address(17) == 15);
    EXPECT(ats_wire_address(255) == 15);

    EXPECT(ats_group(ATS_GROUP_OUTPUT_BASE, 1) == 0x10);
    EXPECT(ats_group(ATS_GROUP_OUTPUT_BASE, 2) == 0x11);
    EXPECT(ats_group(ATS_GROUP_OUTPUT_BASE, 16) == 0x1F);
    EXPECT(ats_group(ATS_GROUP_POLL_BASE, 1) == 0x90);
    EXPECT(ats_group(ATS_GROUP_POLL_BASE, 16) == 0x9F);
    EXPECT(ats_group(ATS_GROUP_STARTUP_BASE, 2) == 0x51);
    EXPECT(ats_group(ATS_GROUP_FOLLOWUP_BASE, 2) == 0xD1);
}

static void test_checksum(void)
{
    EXPECT(ats_frame_checksum_valid(STARTUP_FRAME, sizeof(STARTUP_FRAME)));
    EXPECT(ats_frame_checksum_valid(ASTERISK_FRAME, sizeof(ASTERISK_FRAME)));
    EXPECT(ats_frame_checksum_valid(POLL_FRAME, sizeof(POLL_FRAME)));

    uint8_t corrupted[sizeof(STARTUP_FRAME)];
    memcpy(corrupted, STARTUP_FRAME, sizeof(corrupted));
    corrupted[6] ^= 0x01;
    EXPECT(!ats_frame_checksum_valid(corrupted, sizeof(corrupted)));

    /* A wrong sync byte is never a frame, however well the XOR works out. */
    memcpy(corrupted, STARTUP_FRAME, sizeof(corrupted));
    corrupted[0] = 0x5F;
    EXPECT(!ats_frame_checksum_valid(corrupted, sizeof(corrupted)));

    EXPECT(!ats_frame_checksum_valid(STARTUP_FRAME, 1));
    EXPECT(!ats_frame_checksum_valid(NULL, sizeof(STARTUP_FRAME)));

    /* response_checksum() must produce exactly the byte a frame needs. */
    EXPECT(ats_response_checksum(STARTUP_FRAME + 1,
                                 sizeof(STARTUP_FRAME) - 2U)
           == STARTUP_FRAME[sizeof(STARTUP_FRAME) - 1U]);
    EXPECT(ats_response_checksum(POLL_FRAME + 1, sizeof(POLL_FRAME) - 2U)
           == POLL_FRAME[sizeof(POLL_FRAME) - 1U]);
}

static void test_parse(void)
{
    ats_frame_t frame;
    EXPECT(ats_frame_parse(STARTUP_FRAME, sizeof(STARTUP_FRAME), &frame));
    EXPECT(frame.group == 0x10);
    EXPECT(frame.subcommand == ATS_SUBCOMMAND_TEXT);
    EXPECT(frame.payload_length == 0x14);
    EXPECT(frame.frame_length == sizeof(STARTUP_FRAME));
    EXPECT(frame.payload == STARTUP_FRAME + 4);
    EXPECT(frame.payload[0] == 0x0B);

    EXPECT(ats_frame_parse(ASTERISK_FRAME, sizeof(ASTERISK_FRAME), &frame));
    EXPECT(frame.payload_length == 1 && frame.payload[0] == 0x2A);
    EXPECT(frame.frame_length == sizeof(ASTERISK_FRAME));

    /* One byte short of the announced length is not a frame yet. */
    EXPECT(!ats_frame_parse(STARTUP_FRAME, sizeof(STARTUP_FRAME) - 1U,
                            &frame));
    EXPECT(!ats_frame_parse(STARTUP_FRAME, 4, &frame));
    EXPECT(!ats_frame_parse(NULL, sizeof(STARTUP_FRAME), &frame));
}

static void test_scan_single_and_sequential(void)
{
    ats_frame_t frame;
    size_t offset = 0;
    EXPECT(ats_frame_scan(STARTUP_FRAME, sizeof(STARTUP_FRAME), &offset,
                          &frame) == ATS_SCAN_FRAME);
    EXPECT(offset == sizeof(STARTUP_FRAME));
    EXPECT(ats_frame_scan(STARTUP_FRAME, sizeof(STARTUP_FRAME), &offset,
                          &frame) == ATS_SCAN_END);

    uint8_t block[sizeof(STARTUP_FRAME) + sizeof(ASTERISK_FRAME)];
    memcpy(block, STARTUP_FRAME, sizeof(STARTUP_FRAME));
    memcpy(block + sizeof(STARTUP_FRAME), ASTERISK_FRAME,
           sizeof(ASTERISK_FRAME));

    offset = 0;
    EXPECT(ats_frame_scan(block, sizeof(block), &offset, &frame)
           == ATS_SCAN_FRAME);
    EXPECT(frame.payload_length == 0x14);
    EXPECT(ats_frame_scan(block, sizeof(block), &offset, &frame)
           == ATS_SCAN_FRAME);
    EXPECT(frame.payload_length == 1 && frame.payload[0] == 0x2A);
    EXPECT(ats_frame_scan(block, sizeof(block), &offset, &frame)
           == ATS_SCAN_END);
}

static void test_scan_resynchronizes(void)
{
    ats_frame_t frame;

    /* Leading bytes that are not a frame must not hide the frame behind. */
    uint8_t block[3 + sizeof(ASTERISK_FRAME)];
    block[0] = 0x00;
    block[1] = 0x07;
    block[2] = 0x5E;   /* a stray sync byte with nothing valid behind it */
    memcpy(block + 3, ASTERISK_FRAME, sizeof(ASTERISK_FRAME));

    size_t offset = 0;
    ats_scan_result_t result;
    bool found = false;
    while ((result = ats_frame_scan(block, sizeof(block), &offset, &frame))
               != ATS_SCAN_END) {
        if (result == ATS_SCAN_FRAME) {
            found = true;
            EXPECT(frame.payload_length == 1 && frame.payload[0] == 0x2A);
        }
        if (result == ATS_SCAN_TRUNCATED) {
            break;
        }
    }
    EXPECT(found);

    /* A corrupted payload byte is reported, resynchronizes by one byte and
     * still exposes the header for diagnostics. */
    uint8_t corrupted[sizeof(ASTERISK_FRAME)];
    memcpy(corrupted, ASTERISK_FRAME, sizeof(corrupted));
    corrupted[4] ^= 0x01;
    offset = 0;
    EXPECT(ats_frame_scan(corrupted, sizeof(corrupted), &offset, &frame)
           == ATS_SCAN_BAD_CHECKSUM);
    EXPECT(offset == 1);
    EXPECT(frame.group == 0x10 && frame.subcommand == ATS_SUBCOMMAND_TEXT);
}

static void test_scan_truncated(void)
{
    ats_frame_t frame;
    size_t offset = 0;
    /* The block boundary is a silence gap, not a protocol boundary, so an
     * incomplete tail must be reported rather than resynchronized over. */
    EXPECT(ats_frame_scan(STARTUP_FRAME, sizeof(STARTUP_FRAME) - 1U, &offset,
                          &frame) == ATS_SCAN_TRUNCATED);
    EXPECT(offset == 0);
}

static void test_scan_skips_short_requests(void)
{
    ats_frame_t frame;

    /* A poll carries no length byte. Reading byte three as a payload length
     * would announce a 116-byte frame and swallow everything behind it. */
    uint8_t block[sizeof(POLL_FRAME) + 1U + sizeof(ASTERISK_FRAME)];
    memcpy(block, POLL_FRAME, sizeof(POLL_FRAME));
    block[sizeof(POLL_FRAME)] = 0x00;   /* the RAS answering the poll */
    memcpy(block + sizeof(POLL_FRAME) + 1U, ASTERISK_FRAME,
           sizeof(ASTERISK_FRAME));

    size_t offset = 0;
    EXPECT(ats_frame_scan(block, sizeof(block), &offset, &frame)
           == ATS_SCAN_SHORT_FRAME);
    EXPECT(frame.group == 0x90);
    EXPECT(frame.payload_length == 0 && frame.payload == NULL);
    EXPECT(frame.frame_length == ATS_POLL_FRAME_LENGTH);
    EXPECT(offset == sizeof(POLL_FRAME));

    EXPECT(ats_frame_scan(block, sizeof(block), &offset, &frame)
           == ATS_SCAN_FRAME);
    EXPECT(frame.payload_length == 1 && frame.payload[0] == 0x2A);
    EXPECT(ats_frame_scan(block, sizeof(block), &offset, &frame)
           == ATS_SCAN_END);

    /* The follow-up group behaves identically. */
    uint8_t followup[ATS_POLL_FRAME_LENGTH] = {0x5E, 0xD1, 0x00, 0x00};
    finish_frame(followup, sizeof(followup));
    offset = 0;
    EXPECT(ats_frame_scan(followup, sizeof(followup), &offset, &frame)
           == ATS_SCAN_SHORT_FRAME);
    EXPECT(frame.group == 0xD1);
}

static void test_led_frame(void)
{
    /* 5E 1x 11 07 <seven payload bytes> <xor>, the confirmed LED/control
     * frame. Built rather than hard-coded so the checksum stays honest. */
    uint8_t frame_bytes[ATS_FRAME_OVERHEAD + 7U] = {
        0x5E, 0x10, ATS_SUBCOMMAND_LED_CONTROL, 0x07,
        0x00, 0x05, 0x00, 0x05, 0x00, 0x00, 0x00,
    };
    finish_frame(frame_bytes, sizeof(frame_bytes));

    ats_frame_t frame;
    EXPECT(ats_frame_parse(frame_bytes, sizeof(frame_bytes), &frame));
    EXPECT(frame.subcommand == ATS_SUBCOMMAND_LED_CONTROL);
    EXPECT(frame.payload_length == 7);
    EXPECT(frame.payload[1] == 0x05);
    EXPECT(frame.frame_length == sizeof(frame_bytes));
}

static void test_poll_frame(void)
{
    EXPECT(ats_is_poll_frame(POLL_FRAME, sizeof(POLL_FRAME)));

    /* Every RAS address has its own poll group. */
    for (uint8_t panel_id = 1; panel_id <= 16; ++panel_id) {
        uint8_t poll[ATS_POLL_FRAME_LENGTH] = {
            0x5E, ats_group(ATS_GROUP_POLL_BASE, panel_id), 0x00, 0x00,
        };
        finish_frame(poll, sizeof(poll));
        EXPECT(ats_is_poll_frame(poll, sizeof(poll)));
    }

    uint8_t wrong_group[ATS_POLL_FRAME_LENGTH] = {0x5E, 0x80, 0x00, 0x00};
    finish_frame(wrong_group, sizeof(wrong_group));
    EXPECT(!ats_is_poll_frame(wrong_group, sizeof(wrong_group)));

    uint8_t bad_checksum[ATS_POLL_FRAME_LENGTH];
    memcpy(bad_checksum, POLL_FRAME, sizeof(bad_checksum));
    bad_checksum[3] ^= 0x01;
    EXPECT(!ats_is_poll_frame(bad_checksum, sizeof(bad_checksum)));

    EXPECT(!ats_is_poll_frame(POLL_FRAME, 3));
    EXPECT(!ats_is_poll_frame(ASTERISK_FRAME, sizeof(ASTERISK_FRAME)));
}

static void test_key_response(void)
{
    uint8_t response[ATS_KEY_RESPONSE_LENGTH] = {0x07, 0x01, '1', 0x00};
    response[3] = ats_response_checksum(response, 3);

    uint8_t key_code = 0;
    EXPECT(ats_is_key_response(response, sizeof(response), &key_code));
    EXPECT(key_code == '1');
    /* The key code is optional for callers that only need the shape. */
    EXPECT(ats_is_key_response(response, sizeof(response), NULL));

    response[3] ^= 0x01;
    EXPECT(!ats_is_key_response(response, sizeof(response), NULL));

    uint8_t wrong_marker[ATS_KEY_RESPONSE_LENGTH] = {0x08, 0x01, '1', 0x00};
    wrong_marker[3] = ats_response_checksum(wrong_marker, 3);
    EXPECT(!ats_is_key_response(wrong_marker, sizeof(wrong_marker), NULL));

    EXPECT(!ats_is_key_response(response, 3, NULL));
    EXPECT(!ats_is_key_response(NULL, sizeof(response), NULL));
}

/* Insert 0xFF after every 0x5E past the sync byte, as the panel does. */
static size_t stuff(const uint8_t *frame, size_t length, uint8_t *out)
{
    size_t n = 0;
    for (size_t i = 0; i < length; ++i) {
        out[n++] = frame[i];
        if (i > 0 && frame[i] == 0x5E) {
            out[n++] = 0xFF;
        }
    }
    return n;
}

static void test_scan_byte_stuffing(void)
{
    ats_frame_t frame;
    size_t offset;

    /* From a bench capture: a DGP poll whose checksum is 0x5E, plus the
     * 00 reply. Accepted as is; the stuffed FF is skipped. */
    const uint8_t dgp[] = {0x5E, 0xA1, 0x00, 0x00, 0x5E, 0xFF, 0x00};
    offset = 0;
    EXPECT(ats_frame_scan(dgp, sizeof(dgp), &offset, &frame) == ATS_SCAN_FRAME);
    EXPECT(frame.group == 0xA1 && frame.payload_length == 0 && offset == 5);
    EXPECT(ats_frame_scan(dgp, sizeof(dgp), &offset, &frame) == ATS_SCAN_END);

    /* Text with a 0x5E ('^') inside the payload. */
    uint8_t plain[8] = {0x5E, 0x10, 0x01, 0x03, 0x41, 0x5E, 0x42, 0};
    finish_frame(plain, sizeof(plain));
    uint8_t wire[32];
    size_t wire_length = stuff(plain, sizeof(plain), wire);
    EXPECT(wire_length == sizeof(plain) + 1U);
    offset = 0;
    EXPECT(ats_frame_scan(wire, wire_length, &offset, &frame) == ATS_SCAN_FRAME);
    EXPECT(frame.group == 0x10 && frame.subcommand == 0x01);
    EXPECT(frame.payload_length == 3 && offset == wire_length);
    EXPECT(frame.payload[0] == 0x41 && frame.payload[1] == 0x5E
           && frame.payload[2] == 0x42);
    EXPECT(frame.frame_length == wire_length);

    /* A stuffed length byte: 94-byte payload. */
    uint8_t big[99];
    memset(big, 0x20, sizeof(big));
    big[0] = 0x5E; big[1] = 0x10; big[2] = 0x01; big[3] = 0x5E;
    finish_frame(big, sizeof(big));
    uint8_t big_wire[128];
    const size_t big_length = stuff(big, sizeof(big), big_wire);
    offset = 0;
    EXPECT(ats_frame_scan(big_wire, big_length, &offset, &frame) == ATS_SCAN_FRAME);
    EXPECT(frame.payload_length == 94 && offset == big_length);

    /* An unstuffed frame that legitimately holds 5E FF stays as it is. */
    uint8_t raw[9] = {0x5E, 0x10, 0x01, 0x04, 0x41, 0x5E, 0xFF, 0x42, 0};
    finish_frame(raw, sizeof(raw));
    offset = 0;
    EXPECT(ats_frame_scan(raw, sizeof(raw), &offset, &frame) == ATS_SCAN_FRAME);
    EXPECT(frame.payload_length == 4 && frame.payload[2] == 0xFF
           && offset == sizeof(raw));

    /* Neither reading valid: still a bad checksum. */
    uint8_t broken[32];
    memcpy(broken, wire, wire_length);
    broken[4] ^= 0x01;
    offset = 0;
    EXPECT(ats_frame_scan(broken, wire_length, &offset, &frame)
           == ATS_SCAN_BAD_CHECKSUM);
}

int main(void)
{
    test_addressing();
    test_checksum();
    test_parse();
    test_scan_single_and_sequential();
    test_scan_resynchronizes();
    test_scan_truncated();
    test_scan_skips_short_requests();
    test_led_frame();
    test_poll_frame();
    test_key_response();
    test_scan_byte_stuffing();
    return test_summary("test_ats_protocol");
}
