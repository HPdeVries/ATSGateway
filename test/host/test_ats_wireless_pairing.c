#include <string.h>

#include "ats_wireless_pairing.h"
#include "test_util.h"

static const char k_certificate[] =
    "-----BEGIN CERTIFICATE-----\n"
    "UEFJUklORyBURVNU\n"
    "-----END CERTIFICATE-----\n";

static void build_request(ats_wireless_pair_message_t *message)
{
    memset(message, 0, sizeof(*message));
    message->type = ATS_WIRELESS_PAIR_REQUEST;
    memcpy(message->device_id, "slave-1", sizeof("slave-1"));
    memcpy(message->name, "Paneel boven", sizeof("Paneel boven"));
    memcpy(message->certificate_pem, k_certificate,
           sizeof(k_certificate));
    for (size_t index = 0U; index < sizeof(message->nonce); ++index) {
        message->nonce[index] = (uint8_t)(index + 1U);
    }
}

static void expect_message_equal(const ats_wireless_pair_message_t *left,
                                 const ats_wireless_pair_message_t *right)
{
    EXPECT(left->type == right->type);
    EXPECT(strcmp(left->device_id, right->device_id) == 0);
    EXPECT(strcmp(left->name, right->name) == 0);
    EXPECT(strcmp(left->certificate_pem, right->certificate_pem) == 0);
    EXPECT(memcmp(left->nonce, right->nonce, sizeof(left->nonce)) == 0);
    EXPECT(left->accepted == right->accepted);
    if (left->type == ATS_WIRELESS_PAIR_RESULT) {
        EXPECT(left->result_code == right->result_code);
    }
}

static void test_message_roundtrip(void)
{
    ats_wireless_pair_message_t expected;
    build_request(&expected);
    uint8_t frame[ATS_WIRELESS_PAIRING_MAX_FRAME + 4U];
    size_t frame_length = 0U;
    EXPECT(ats_wireless_pair_message_encode(
        &expected, frame, sizeof(frame), &frame_length));
    ats_wireless_pair_message_t decoded;
    EXPECT(ats_wireless_pair_message_decode(
        frame + 4U, frame_length - 4U, &decoded));
    expect_message_equal(&expected, &decoded);

    expected.type = ATS_WIRELESS_PAIR_CONFIRM;
    expected.device_id[0] = '\0';
    expected.name[0] = '\0';
    expected.certificate_pem[0] = '\0';
    memset(expected.nonce, 0, sizeof(expected.nonce));
    expected.accepted = true;
    EXPECT(ats_wireless_pair_message_encode(
        &expected, frame, sizeof(frame), &frame_length));
    EXPECT(ats_wireless_pair_message_decode(
        frame + 4U, frame_length - 4U, &decoded));
    expect_message_equal(&expected, &decoded);
}

typedef struct {
    size_t count;
    ats_wireless_pair_message_t message;
} capture_t;

static bool capture_message(const ats_wireless_pair_message_t *message,
                            void *context)
{
    capture_t *capture = context;
    ++capture->count;
    capture->message = *message;
    return true;
}

static void test_segmented_stream(void)
{
    ats_wireless_pair_message_t expected;
    build_request(&expected);
    uint8_t frame[ATS_WIRELESS_PAIRING_MAX_FRAME + 4U];
    size_t frame_length = 0U;
    EXPECT(ats_wireless_pair_message_encode(
        &expected, frame, sizeof(frame), &frame_length));
    ats_wireless_pair_stream_t stream;
    ats_wireless_pair_stream_init(&stream);
    capture_t capture = {0};
    for (size_t index = 0U; index < frame_length; ++index) {
        EXPECT(ats_wireless_pair_stream_feed(
            &stream, frame + index, 1U, capture_message, &capture));
    }
    EXPECT(capture.count == 1U);
    expect_message_equal(&expected, &capture.message);

    ats_wireless_pair_stream_init(&stream);
    memset(frame, 0, 4U);
    EXPECT(!ats_wireless_pair_stream_feed(
        &stream, frame, 4U, capture_message, &capture));
}

static void test_transcript_binds_both_peers_and_nonces(void)
{
    uint8_t master_fingerprint[ATS_PAIRING_FINGERPRINT_SIZE];
    uint8_t slave_fingerprint[ATS_PAIRING_FINGERPRINT_SIZE];
    uint8_t master_nonce[ATS_WIRELESS_PAIRING_NONCE_SIZE];
    uint8_t slave_nonce[ATS_WIRELESS_PAIRING_NONCE_SIZE];
    memset(master_fingerprint, 0x11, sizeof(master_fingerprint));
    memset(slave_fingerprint, 0x22, sizeof(slave_fingerprint));
    memset(master_nonce, 0x33, sizeof(master_nonce));
    memset(slave_nonce, 0x44, sizeof(slave_nonce));
    uint8_t first[256];
    uint8_t second[256];
    size_t first_length = 0U;
    size_t second_length = 0U;
    EXPECT(ats_wireless_pair_build_transcript(
        "master-1", master_fingerprint, master_nonce,
        "slave-1", slave_fingerprint, slave_nonce,
        first, sizeof(first), &first_length));
    slave_nonce[7] ^= 1U;
    EXPECT(ats_wireless_pair_build_transcript(
        "master-1", master_fingerprint, master_nonce,
        "slave-1", slave_fingerprint, slave_nonce,
        second, sizeof(second), &second_length));
    EXPECT(first_length == second_length);
    EXPECT(memcmp(first, second, first_length) != 0);
    EXPECT(!ats_wireless_pair_build_transcript(
        "master-1", master_fingerprint, master_nonce,
        "bad id", slave_fingerprint, slave_nonce,
        second, sizeof(second), &second_length));

    uint8_t digest[ATS_WIRELESS_PAIRING_DIGEST_SIZE] = {0};
    digest[0] = 0x12U;
    digest[1] = 0x34U;
    digest[2] = 0x56U;
    digest[3] = 0x78U;
    char code[ATS_WIRELESS_PAIRING_CODE_CAPACITY];
    EXPECT(ats_wireless_pair_code_from_digest(digest, code));
    EXPECT(strlen(code) == 6U);
    EXPECT(strcmp(code, "419896") == 0);
}

int main(void)
{
    test_message_roundtrip();
    test_segmented_stream();
    test_transcript_binds_both_peers_and_nonces();
    return test_summary("test_ats_wireless_pairing");
}
